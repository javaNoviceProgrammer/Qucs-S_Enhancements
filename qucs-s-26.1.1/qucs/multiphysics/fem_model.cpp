/*
 * fem_model.cpp - a multiphysics model: its node kinds, its tree, its file
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "fem_model.h"

#include "optimizer_core.h"
#include "fem_process.h"

#include <QCoreApplication>
#include <QHash>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <functional>

namespace qucs_s::fem {

namespace {

QString tr(const char* text)
{
    return QCoreApplication::translate("qucs_s::fem::Model", text);
}

const QString FormatName = QStringLiteral("qucs-s multiphysics 1");
/// A 3D model's (a .qfem3d's): the 2D file's shape, its component's space 3D.
const QString FormatName3D = QStringLiteral("qucs-s multiphysics 3d 1");

} // namespace

QString levelName(Level level)
{
    switch (level) {
    case Level::Domain: return QStringLiteral("domain");
    case Level::Boundary: return QStringLiteral("boundary");
    case Level::Point: return QStringLiteral("point");
    case Level::Edge: return QStringLiteral("edge");
    case Level::None: break;
    }
    return {};
}

QString levelNames(Level level)
{
    switch (level) {
    case Level::Domain: return QStringLiteral("domains");
    case Level::Boundary: return QStringLiteral("boundaries");
    case Level::Point: return QStringLiteral("points");
    case Level::Edge: return QStringLiteral("edges");
    case Level::None: break;
    }
    return {};
}

Level levelOf(const QString& name)
{
    if (name.startsWith(QLatin1String("domain"))) return Level::Domain;
    if (name.startsWith(QLatin1String("boundar"))) return Level::Boundary;
    if (name.startsWith(QLatin1String("point"))) return Level::Point;
    if (name.startsWith(QLatin1String("edge"))) return Level::Edge;
    return Level::None;
}

Dim PropertyDef::dim() const
{
    if (unit == QLatin1String("length")) return Dim::length();
    if (unit.isEmpty() || unit == QLatin1String("angle")) return Dim();
    const std::optional<Unit> u = parseUnit(unit);
    return u ? u->dim : Dim();
}

bool PropertyDef::choiceIn(int index, unsigned space) const
{
    return index < 0 || index >= choiceSpaces.size() || (choiceSpaces.at(index) & space) != 0;
}

const PropertyDef* NodeKind::property(const QString& key) const
{
    for (const PropertyDef& p : properties)
        if (p.key == key) return &p;
    return nullptr;
}

// ------------------------------------------------------------------ The kinds

namespace {

using P = PropertyDef;

P expr(const QString& key, const QString& label, const QString& unit, const QString& def, const QString& tip = {})
{
    P p;
    p.key = key;
    p.label = label;
    p.kind = P::Expression;
    p.unit = unit;
    p.defaultValue = def;
    p.tooltip = tip;
    return p;
}

P spatial(const QString& key, const QString& label, const QString& unit, const QString& def, const QString& tip = {})
{
    P p = expr(key, label, unit, def, tip);
    p.spatial = true;
    return p;
}

P pair(const QString& key, const QString& label, const QString& unit, const QString& x, const QString& y,
       const QString& tip = {})
{
    P p;
    p.key = key;
    p.label = label;
    p.kind = P::Pair;
    p.unit = unit;
    p.defaultValue = QJsonArray{x, y};
    p.tooltip = tip;
    return p;
}

P choice(const QString& key, const QString& label, const QStringList& choices, const QStringList& labels,
         const QString& def, const QString& tip = {})
{
    P p;
    p.key = key;
    p.label = label;
    p.kind = P::Choice;
    p.choices = choices;
    p.choiceLabels = labels;
    p.defaultValue = def;
    p.tooltip = tip;
    return p;
}

P flag(const QString& key, const QString& label, bool def, const QString& tip = {})
{
    P p;
    p.key = key;
    p.label = label;
    p.kind = P::Bool;
    p.defaultValue = def;
    p.tooltip = tip;
    return p;
}

P integer(const QString& key, const QString& label, int def, const QString& tip = {})
{
    P p;
    p.key = key;
    p.label = label;
    p.kind = P::Integer;
    p.defaultValue = def;
    p.tooltip = tip;
    return p;
}

P text(const QString& key, const QString& label, const QString& def, const QString& tip = {})
{
    P p;
    p.key = key;
    p.label = label;
    p.kind = P::Text;
    p.defaultValue = def;
    p.tooltip = tip;
    return p;
}

P selectionProp(const QJsonObject& def = QJsonObject{{QStringLiteral("all"), true}}, Level level = Level::None)
{
    P p;
    p.key = QStringLiteral("selection");
    p.label = tr("Selection");
    p.kind = P::Selection;
    p.defaultValue = def;
    p.level = level;
    return p;
}

P objects(const QString& key, const QString& label, const QString& tip = {})
{
    P p;
    p.key = key;
    p.label = label;
    p.kind = P::Objects;
    p.defaultValue = QJsonArray();
    p.tooltip = tip;
    return p;
}

P shownIf(P p, const QString& condition)
{
    p.showIf = condition;
    return p;
}

/// A property shown and read in \a spaces alone (Spaces): a 3D model's z
/// component.
P inSpaces(P p, unsigned spaces)
{
    p.spaces = spaces;
    return p;
}

/// A Choice that takes a value in its place too.
P orValue(P p)
{
    p.orValue = true;
    return p;
}

/// A B-H curve: rows of B and H.
P bhRows()
{
    P p;
    p.key = QStringLiteral("BH");
    p.label = tr("B-H curve");
    p.kind = P::Rows;
    p.choiceLabels = {tr("B (T)"), tr("H (A/m)")};
    p.defaultValue = QJsonArray();
    p.tooltip = tr("A soft magnetic material's curve: B in T and H in A/m (or with units) from (0, 0), rising; "
                   "beyond its last point H grows as in vacuum");
    return p;
}

/// The geometry features whose objects - a 3D model's solids - are named as
/// they are (or numbered from it, name_1...): those a colour of their own can
/// be found for.
const QStringList& objectColorKinds()
{
    static const QStringList kinds{QStringLiteral("rectangle"), QStringLiteral("circle"),   QStringLiteral("ellipse"),
                                   QStringLiteral("polygon"),   QStringLiteral("move"),     QStringLiteral("rotate"),
                                   QStringLiteral("scale"),     QStringLiteral("mirror"),   QStringLiteral("array"),
                                   QStringLiteral("union"),     QStringLiteral("difference"), QStringLiteral("intersection"),
                                   // (A 3D model's solids: named as their feature is.)
                                   QStringLiteral("box"),       QStringLiteral("cylinder"), QStringLiteral("extrude")};
    return kinds;
}

QList<NodeKind> makeKinds()
{
    QList<NodeKind> k;
    const QJsonObject none{{QStringLiteral("numbers"), QJsonArray()}};
    auto add = [&k](NodeKind kind) { k.append(std::move(kind)); };

    // The tree's own parts.
    add({QStringLiteral("model"), tr("Model"), QString(), QStringLiteral("model"), Level::None,
         {text(QStringLiteral("description"), tr("Description"), QString())},
         {QStringLiteral("study")}, {}, true, true, QString(), QString()});
    add({QStringLiteral("definitions"), tr("Global Definitions"), QString(), QStringLiteral("definitions"), Level::None, {},
         {QStringLiteral("analytic"), QStringLiteral("interpolation")}, {}, true, true, QString(),
         tr("The parameters and functions every part of the model may use.")});
    {
        P rows;
        rows.key = QStringLiteral("rows");
        rows.label = tr("Parameters");
        rows.kind = P::Rows;
        rows.defaultValue = QJsonArray();
        add({QStringLiteral("parameters"), tr("Parameters"), QString(), QStringLiteral("parameters"), Level::None, {rows}, {},
             {}, true, true, QString(),
             tr("Named values, each an expression of those above it: w = 3[mm]. Geometry, materials and physics use them; "
                "a sweep changes them. The constants each expression knows, with their units: %1.")
                 .arg(constantsText())});
    }
    add({QStringLiteral("analytic"), tr("Analytic Function"), QStringLiteral("function"), QStringLiteral("function"), Level::None,
         {text(QStringLiteral("name"), tr("Function name"), QStringLiteral("fn")),
          text(QStringLiteral("arguments"), tr("Arguments"), QStringLiteral("x"), tr("Its arguments' names, split by commas")),
          text(QStringLiteral("expression"), tr("Expression"), QStringLiteral("x"), tr("Of the arguments and the parameters")),
          text(QStringLiteral("argunits"), tr("Arguments' units"), QString(), tr("One per argument, split by commas: K, m...")),
          text(QStringLiteral("unit"), tr("Function's unit"), QString())},
         {}, {}, false, false, QStringLiteral("an"), tr("A function of its arguments: sigmaT(T) = sigma0/(1+alpha*(T-T0)).")});
    {
        P rows;
        rows.key = QStringLiteral("data");
        rows.label = tr("Table (x, f(x))");
        rows.kind = P::Rows;
        rows.defaultValue = QJsonArray();
        P grid;
        grid.key = QStringLiteral("grid");
        grid.label = tr("Table (x, y, f(x, y))");
        grid.kind = P::Rows;
        grid.choiceLabels = {QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("f")};
        grid.defaultValue = QJsonArray();
        grid.tooltip = tr("Every point of a rectilinear grid: each x with each y");
        P grid3;
        grid3.key = QStringLiteral("grid3");
        grid3.label = tr("Table (x, y, z, f(x, y, z))");
        grid3.kind = P::Rows;
        grid3.choiceLabels = {QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("z"), QStringLiteral("f")};
        grid3.defaultValue = QJsonArray();
        grid3.tooltip = tr("Every point of a rectilinear grid: each x with each y with each z");
        add({QStringLiteral("interpolation"), tr("Interpolation"), QStringLiteral("function"), QStringLiteral("function"), Level::None,
             {text(QStringLiteral("name"), tr("Function name"), QStringLiteral("int")),
              choice(QStringLiteral("dimension"), tr("Arguments"), {QStringLiteral("1"), QStringLiteral("2"), QStringLiteral("3")},
                     {tr("One: f(x)"), tr("Two: f(x, y) on a grid"), tr("Three: f(x, y, z) on a grid")}, QStringLiteral("1")),
              shownIf(rows, QStringLiteral("dimension=1")), shownIf(grid, QStringLiteral("dimension=2")),
              shownIf(grid3, QStringLiteral("dimension=3")),
              text(QStringLiteral("argunit"), tr("Arguments' units"), QString(),
                   tr("Split by commas, one each: um, um for f(x, y); um, um, um for f(x, y, z)")),
              text(QStringLiteral("unit"), tr("Function's unit"), QString())},
             {}, {}, false, false, QStringLiteral("ip"),
             tr("A function given by a table: of one argument, linear between its points; of two, on a grid of every x with "
                "every y, bilinear between them (an imported optical generation map); of three, on a grid of every x, y and z, "
                "trilinear (a 3D map); constant beyond them.")});
    }
    // (A 3D model's component is one too, its space 3D: not a choice of the
    // 2D panel's, and not shown in the 3D one.)
    add({QStringLiteral("component"), tr("Component (2D)"), QString(), QStringLiteral("component"), Level::None,
         {shownIf(choice(QStringLiteral("space"), tr("Space"), {QStringLiteral("2D"), QStringLiteral("axisymmetric")},
                         {tr("2D, in the plane"), tr("2D axisymmetric: about the y axis (r, z)")}, QStringLiteral("2D"),
                         tr("Axisymmetric: x is the distance r from the axis, y is z along it; what is integrated is integrated "
                            "round the axis (2πr)")),
                  QStringLiteral("space!=3D")),
          choice(QStringLiteral("unit"), tr("Length unit"),
                 {QStringLiteral("m"), QStringLiteral("cm"), QStringLiteral("mm"), QStringLiteral("um"), QStringLiteral("nm"),
                  QStringLiteral("in"), QStringLiteral("mil")},
                 {tr("m"), tr("cm"), tr("mm"), tr("µm"), tr("nm"), tr("in"), tr("mil")}, QStringLiteral("mm"),
                 tr("The geometry's unit: a plain number in it is in this unit")),
          shownIf(expr(QStringLiteral("thickness"), tr("Out-of-plane thickness"), QStringLiteral("m"), QStringLiteral("1[m]"),
                       tr("What a charge, a current, a power or a force of the 2D model is for: per this length out of the plane")),
                  QStringLiteral("space=2D"))},
         {QStringLiteral("electrostatics"), QStringLiteral("currents"), QStringLiteral("heat"), QStringLiteral("species"), QStringLiteral("solid"),
          QStringLiteral("flow"), QStringLiteral("acoustics"), QStringLiteral("magnetic"), QStringLiteral("modes"), QStringLiteral("waves"), QStringLiteral("resonator"), QStringLiteral("semiconductor"),
          QStringLiteral("rays"), QStringLiteral("quantum"), QStringLiteral("pde"), QStringLiteral("nernstplanck"), QStringLiteral("eme"),
          QStringLiteral("waves3"), QStringLiteral("waves3t"), QStringLiteral("waves25"), QStringLiteral("rf3")},
         {}, true, true, QString(), tr("The model's 2D space: its geometry, materials, physics and mesh.")});
    add({QStringLiteral("selections"), tr("Definitions"), QString(), QStringLiteral("definitions"), Level::None, {},
         {QStringLiteral("selection")}, {}, true, true, QString(), tr("Named selections, which the physics may use.")});
    {
        P level = choice(QStringLiteral("level"), tr("Level"),
                         {QStringLiteral("domain"), QStringLiteral("boundary"), QStringLiteral("point"), QStringLiteral("edge")},
                         {tr("Domains"), tr("Boundaries"), tr("Points"), tr("Edges")}, QStringLiteral("domain"),
                         tr("In a 3D model a boundary is a face, and an edge where faces meet"));
        level.choiceSpaces = {Spaces::All, Spaces::All, Spaces::All, Spaces::ThreeD};
        add({QStringLiteral("selection"), tr("Selection"), QStringLiteral("selection"), QStringLiteral("selection"), Level::Domain,
             {level, selectionProp(none)},
             {}, {}, false, false, QStringLiteral("sel"), tr("A named selection: {\"named\": \"its name\"} in a rule.")});
    }

    // Geometry.
    const QStringList geometryFeatures = {
        QStringLiteral("rectangle"), QStringLiteral("circle"), QStringLiteral("ellipse"), QStringLiteral("polygon"),
        QStringLiteral("point"), QStringLiteral("move"), QStringLiteral("rotate"), QStringLiteral("scale"),
        QStringLiteral("mirror"), QStringLiteral("array"), QStringLiteral("union"), QStringLiteral("difference"),
        QStringLiteral("intersection"), QStringLiteral("import"), QStringLiteral("crosssection"), QStringLiteral("process"),
        // (A 3D model's: layered solids.)
        QStringLiteral("stack"), QStringLiteral("box"), QStringLiteral("cylinder"), QStringLiteral("extrude"), QStringLiteral("solidimport")};
    add({QStringLiteral("geometry"), tr("Geometry"), QString(), QStringLiteral("geometry"), Level::None, {}, geometryFeatures,
         {QStringLiteral("form union")}, true, true, QString(),
         tr("A sequence of features, built in order: each makes objects of the parameters. Form Union makes them one: "
            "the domains, boundaries and points the physics are on.")});
    const P rotation = expr(QStringLiteral("rotation"), tr("Rotation"), QStringLiteral("angle"), QStringLiteral("0"),
                            tr("Degrees, counter-clockwise (or [rad])"));
    add({QStringLiteral("rectangle"), tr("Rectangle"), QStringLiteral("geometry"), QStringLiteral("rectangle"), Level::None,
         {choice(QStringLiteral("base"), tr("Position at"), {QStringLiteral("corner"), QStringLiteral("center")},
                 {tr("Corner"), tr("Center")}, QStringLiteral("corner")),
          pair(QStringLiteral("position"), tr("Position"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0")),
          pair(QStringLiteral("size"), tr("Width, height"), QStringLiteral("length"), QStringLiteral("1"), QStringLiteral("1")),
          rotation},
         {}, {}, false, false, QStringLiteral("r"), QString()});
    add({QStringLiteral("circle"), tr("Circle"), QStringLiteral("geometry"), QStringLiteral("circle"), Level::None,
         {pair(QStringLiteral("center"), tr("Center"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0")),
          expr(QStringLiteral("radius"), tr("Radius"), QStringLiteral("length"), QStringLiteral("1")),
          expr(QStringLiteral("sector"), tr("Sector angle"), QStringLiteral("angle"), QStringLiteral("360"),
               tr("Degrees: 360 a whole circle")),
          rotation},
         {}, {}, false, false, QStringLiteral("c"), QString()});
    add({QStringLiteral("ellipse"), tr("Ellipse"), QStringLiteral("geometry"), QStringLiteral("ellipse"), Level::None,
         {pair(QStringLiteral("center"), tr("Center"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0")),
          pair(QStringLiteral("semiaxes"), tr("Semiaxes"), QStringLiteral("length"), QStringLiteral("2"), QStringLiteral("1")),
          rotation},
         {}, {}, false, false, QStringLiteral("e"), QString()});
    {
        P points;
        points.key = QStringLiteral("points");
        points.label = tr("Corners (x, y)");
        points.kind = P::Points;
        points.unit = QStringLiteral("length");
        points.defaultValue = QJsonArray{QJsonArray{QStringLiteral("0"), QStringLiteral("0")},
                                         QJsonArray{QStringLiteral("1"), QStringLiteral("0")},
                                         QJsonArray{QStringLiteral("0"), QStringLiteral("1")}};
        add({QStringLiteral("polygon"), tr("Polygon"), QStringLiteral("geometry"), QStringLiteral("polygon"), Level::None,
             {points, flag(QStringLiteral("closed"), tr("Closed"), true, tr("Closed: a solid; open: a polyline, its segments boundaries"))},
             {}, {}, false, false, QStringLiteral("pol"), QString()});
    }
    add({QStringLiteral("point"), tr("Point"), QStringLiteral("geometry"), QStringLiteral("point"), Level::None,
         {pair(QStringLiteral("position"), tr("Position"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0"))},
         {}, {}, false, false, QStringLiteral("pt"), tr("A point of the geometry: for a point source, or a value there.")});
    const P input = objects(QStringLiteral("input"), tr("Input objects"));
    const P keep = flag(QStringLiteral("keep"), tr("Keep input objects"), false);
    add({QStringLiteral("move"), tr("Move"), QStringLiteral("geometry"), QStringLiteral("move"), Level::None,
         {input, pair(QStringLiteral("displacement"), tr("Displacement"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0")),
          shownIf(keep, QString())},
         {}, {}, false, false, QStringLiteral("mov"), tr("Moves objects (a copy, its input kept).")});
    add({QStringLiteral("rotate"), tr("Rotate"), QStringLiteral("geometry"), QStringLiteral("rotate"), Level::None,
         {input, expr(QStringLiteral("angle"), tr("Angle"), QStringLiteral("angle"), QStringLiteral("90"), tr("Degrees, counter-clockwise")),
          pair(QStringLiteral("center"), tr("About"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0")), keep},
         {}, {}, false, false, QStringLiteral("rot"), QString()});
    add({QStringLiteral("scale"), tr("Scale"), QStringLiteral("geometry"), QStringLiteral("scale"), Level::None,
         {input, pair(QStringLiteral("factor"), tr("Factor (x, y)"), QString(), QStringLiteral("1"), QStringLiteral("1")),
          pair(QStringLiteral("center"), tr("About"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0")), keep},
         {}, {}, false, false, QStringLiteral("sca"), QString()});
    add({QStringLiteral("mirror"), tr("Mirror"), QStringLiteral("geometry"), QStringLiteral("mirror"), Level::None,
         {input, pair(QStringLiteral("point"), tr("Point on the axis"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0")),
          pair(QStringLiteral("normal"), tr("Axis's normal"), QString(), QStringLiteral("1"), QStringLiteral("0")), keep},
         {}, {}, false, false, QStringLiteral("mir"), QString()});
    add({QStringLiteral("array"), tr("Array"), QStringLiteral("geometry"), QStringLiteral("array"), Level::None,
         {input, pair(QStringLiteral("count"), tr("Copies (x, y)"), QString(), QStringLiteral("2"), QStringLiteral("1")),
          pair(QStringLiteral("displacement"), tr("Displacement"), QStringLiteral("length"), QStringLiteral("1"), QStringLiteral("0"))},
         {}, {}, false, false, QStringLiteral("arr"), tr("Copies of objects in rows and columns.")});
    add({QStringLiteral("union"), tr("Union"), QStringLiteral("geometry"), QStringLiteral("union"), Level::None,
         {input, flag(QStringLiteral("interior"), tr("Keep interior boundaries"), false)},
         {}, {}, false, false, QStringLiteral("uni"), tr("Objects made one.")});
    add({QStringLiteral("difference"), tr("Difference"), QStringLiteral("geometry"), QStringLiteral("difference"), Level::None,
         {input, objects(QStringLiteral("tools"), tr("Objects to subtract")), keep},
         {}, {}, false, false, QStringLiteral("dif"), tr("Objects with others cut out of them.")});
    add({QStringLiteral("intersection"), tr("Intersection"), QStringLiteral("geometry"), QStringLiteral("intersection"), Level::None,
         {input, keep}, {}, {}, false, false, QStringLiteral("isc"), tr("What objects have in common.")});
    {
        P file;
        file.key = QStringLiteral("file");
        file.label = tr("File");
        file.kind = P::File;
        file.defaultValue = QString();
        file.tooltip = tr("A DXF or SVG drawing, or a GDSII or OASIS layout, its path relative to the model's folder");
        add({QStringLiteral("import"), tr("Import"), QStringLiteral("geometry"), QStringLiteral("import"), Level::None,
             {file,
              choice(QStringLiteral("format"), tr("Format"),
                     {QStringLiteral("auto"), QStringLiteral("dxf"), QStringLiteral("svg"), QStringLiteral("gds"), QStringLiteral("oasis")},
                     {tr("By its suffix"), tr("DXF (AutoCAD)"), tr("SVG"), tr("GDSII layout"), tr("OASIS layout")}, QStringLiteral("auto")),
              shownIf(text(QStringLiteral("layers"), tr("Layers"), QString(),
                           tr("A DXF's layers to read, split by commas; a layout's as layer/datatype: 1/0, 2/0, 3/* (empty: all)")),
                      QStringLiteral("format!=svg")),
              shownIf(text(QStringLiteral("cell"), tr("Cell"), QString(), tr("A layout's cell, flattened (empty: its largest top cell)")),
                      QStringLiteral("format!=svg&format!=dxf")),
              choice(QStringLiteral("unit"), tr("The file's unit"),
                     {QStringLiteral("auto"), QStringLiteral("m"), QStringLiteral("cm"), QStringLiteral("mm"), QStringLiteral("um"),
                      QStringLiteral("nm"), QStringLiteral("in"), QStringLiteral("mil"), QStringLiteral("px")},
                     {tr("As it says (else the geometry's)"), tr("m"), tr("cm"), tr("mm"), tr("µm"), tr("nm"), tr("in"), tr("mil"),
                      tr("px (1/96 in)")},
                     QStringLiteral("auto")),
              expr(QStringLiteral("scale"), tr("Scale"), QString(), QStringLiteral("1"), tr("Its coordinates times this")),
              pair(QStringLiteral("position"), tr("Displacement"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0")),
              choice(QStringLiteral("curves"), tr("Closed curves"), {QStringLiteral("solids"), QStringLiteral("curves")},
                     {tr("Solids (inner ones holes)"), tr("Curves only")}, QStringLiteral("solids"))},
             {}, {}, false, false, QStringLiteral("imp"),
             tr("A drawing's lines, arcs, circles, ellipses, polylines and splines (DXF), or its paths, rectangles, circles, "
                "ellipses, polygons and lines (SVG): its closed curves solids - one inside another a hole - the others "
                "curves. A layout's cell seen from above (GDSII, OASIS; in µm): an object for each layer, name_layer_datatype, "
                "its shapes made one. Read again when the file changes.")});
        P layout = file;
        layout.tooltip = tr("A GDSII or OASIS layout, its path relative to the model's folder");
        P stack;
        stack.key = QStringLiteral("stack");
        stack.label = tr("Layer stack");
        stack.kind = P::Rows;
        stack.choiceLabels = {tr("Name"), tr("Layer"), tr("z (µm)"), tr("Thickness (µm)")};
        stack.defaultValue = QJsonArray();
        stack.tooltip = tr("Each row an object of that name: where its layer (as 1/0) is under the cut, from z to z + thickness; "
                           "no layer: all along the cut (a substrate, an oxide, air). µm, or with units");
        add({QStringLiteral("crosssection"), tr("Layout Cross-Section"), QStringLiteral("geometry"), QStringLiteral("crosssection"), Level::None,
             {layout, text(QStringLiteral("cell"), tr("Cell"), QString(), tr("Flattened (empty: its largest top cell)")),
              pair(QStringLiteral("start"), tr("Cut from (x, y)"), QString(), QStringLiteral("0"), QStringLiteral("0"),
                   tr("In the layout's coordinates: µm, or with units")),
              pair(QStringLiteral("end"), tr("Cut to (x, y)"), QString(), QStringLiteral("10"), QStringLiteral("0")), stack,
              choice(QStringLiteral("origin"), tr("x = 0 at"), {QStringLiteral("start"), QStringLiteral("center")},
                     {tr("The cut's start"), tr("Its middle")}, QStringLiteral("start")),
              pair(QStringLiteral("position"), tr("Displacement"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0"))},
             {}, {}, false, false, QStringLiteral("xs"),
             tr("A slice of a layout along a cut line: x along the cut, y its layer stack's heights - each row of the stack a "
                "rectangle where its layer lies under the cut (a row without a layer: all along it). Its objects are named as the "
                "rows, for the materials and the physics. Read again when the layout changes.")});
    }
    {
        // A process flow: its steps in order on a cross-section.
        P layout;
        layout.key = QStringLiteral("file");
        layout.label = tr("Layout");
        layout.kind = P::File;
        layout.defaultValue = QString();
        layout.tooltip = tr("A GDSII or OASIS layout its masks are layers of, its path relative to the model's folder (empty: the "
                            "window below, the masks' openings typed in)");
        add({QStringLiteral("process"), tr("Process Flow"), QStringLiteral("geometry"), QStringLiteral("crosssection"), Level::None,
             {expr(QStringLiteral("grid"), tr("Process grid"), QStringLiteral("length"), QStringLiteral("1[nm]"),
                   tr("Every point of its regions on it, each step's result snapped")),
              expr(QStringLiteral("minimum"), tr("Thinnest region kept"), QStringLiteral("length"), QStringLiteral("1[nm]"),
                   tr("A piece of a region thinner than this everywhere - a sliver a step left - is dropped, said")),
              shownIf(expr(QStringLiteral("x0"), tr("Window from x"), QStringLiteral("length"), QStringLiteral("0")), QStringLiteral("file=")),
              shownIf(expr(QStringLiteral("width"), tr("Window's width"), QStringLiteral("length"), QStringLiteral("10")), QStringLiteral("file=")),
              layout, text(QStringLiteral("cell"), tr("Cell"), QString(), tr("Flattened (empty: its largest top cell)")),
              pair(QStringLiteral("start"), tr("Cut from (x, y)"), QString(), QStringLiteral("0"), QStringLiteral("0"),
                   tr("In the layout's coordinates: µm, or with units")),
              pair(QStringLiteral("end"), tr("Cut to (x, y)"), QString(), QStringLiteral("10"), QStringLiteral("0")),
              choice(QStringLiteral("origin"), tr("x = 0 at"), {QStringLiteral("start"), QStringLiteral("center")},
                     {tr("The cut's start"), tr("Its middle")}, QStringLiteral("start")),
              expr(QStringLiteral("dy"), tr("Dopants' cells: height"), QStringLiteral("length"), QStringLiteral("2[nm]"),
                   tr("The dopants' grid's rows near the surfaces (down to its depth below the lowest one, taller below)")),
              expr(QStringLiteral("dx"), tr("Dopants' cells: width"), QStringLiteral("length"), QString(),
                   tr("Its columns (empty: the window's 200th, no narrower than the height)")),
              expr(QStringLiteral("depth"), tr("Dopants' fine rows: depth"), QStringLiteral("length"), QStringLiteral("2[um]"),
                   tr("Below the lowest surface: the rows dy tall reach this far"))},
             {QStringLiteral("process/substrate"), QStringLiteral("process/stack"), QStringLiteral("process/deposit"), QStringLiteral("process/etch"),
              QStringLiteral("process/planarize"), QStringLiteral("process/strip"), QStringLiteral("process/epitaxy"), QStringLiteral("process/fill"),
              QStringLiteral("process/implant"), QStringLiteral("process/diffuse"), QStringLiteral("process/oxidize"), QStringLiteral("process/intermix")},
             {QStringLiteral("process/substrate")}, false, false, QStringLiteral("pf"),
             tr("A cross-section made by its steps in order: a substrate or an epitaxial stack, then deposits, etches, planarizing, "
                "strips, epitaxy, fills - its masks a layout's layers along its cut, or typed in - and its dopants: implants, anneals, "
                "oxidation, a quantum well's intermixing, on a grid of their own carried through every step. Its regions are the "
                "geometry's objects, each named by the step that made it (its label, else its tag; a stack's by its rows) for the "
                "materials and the physics; a semiconductor's doping \"From the process flow\" its dopants. Its window: x along the cut "
                "(or from x0, its width), the substrate's surface at y = 0 to start. Each step's result is snapped to the process grid; a "
                "sliver thinner than the minimum dropped, said.")});
        // A mask: a layout's layer along the cut, or openings typed in.
        const P mask = choice(QStringLiteral("mask"), tr("Mask"), {QStringLiteral("none"), QStringLiteral("layer"), QStringLiteral("openings")},
                              {tr("None"), tr("A layout's layer"), tr("Openings typed in")}, QStringLiteral("none"));
        const P maskLayer = shownIf(text(QStringLiteral("layer"), tr("Mask's layer"), QStringLiteral("1/0"), tr("Layer/datatype, as 1/0")),
                                    QStringLiteral("mask=layer"));
        const P polarity = shownIf(choice(QStringLiteral("polarity"), tr("Open"), {QStringLiteral("drawn"), QStringLiteral("undrawn")},
                                          {tr("Where the layer is drawn"), tr("Where it is not")}, QStringLiteral("drawn")),
                                   QStringLiteral("mask=layer"));
        const P openings = shownIf(text(QStringLiteral("openings"), tr("Openings"), QString(),
                                        tr("From, to x - pairs split by ';': \"1, 2; 4, 5.5\" (the geometry's unit, or with units)")),
                                   QStringLiteral("mask=openings"));
        const P bias = shownIf(expr(QStringLiteral("bias"), tr("Bias"), QStringLiteral("length"), QStringLiteral("0"),
                                    tr("Each opening grown by this at either edge (shrunk: less than 0) - the lithography's and the etch's")),
                               QStringLiteral("mask=layer|mask=openings"));
        const P resistThickness = shownIf(expr(QStringLiteral("resist"), tr("Resist's thickness"), QStringLiteral("length"), QStringLiteral("1[um]"),
                                               tr("Over the surface where the mask is closed, for the step alone")),
                                          QStringLiteral("mask=layer|mask=openings"));
        const P material = text(QStringLiteral("material"), tr("Material"), QStringLiteral("Silicon dioxide"),
                                tr("A library entry's name, as the materials take it"));
        const P orientation = choice(QStringLiteral("orientation"), tr("Wafer's surface"), {QStringLiteral("100"), QStringLiteral("110"), QStringLiteral("111")},
                                     {tr("(100)"), tr("(110)"), tr("(111)")}, QStringLiteral("100"),
                                     tr("Its crystal plane: what a crystal-plane etch's sidewalls are"));
        // A region's doping as it is made (a wafer's background, an
        // epitaxial layer's, a doped film's: a source for a drive-in).
        const P dopant = text(QStringLiteral("dopant"), tr("Doped with"), QString(),
                              tr("An element (B, P, As, Sb, Zn, Si...) in it as it is made; empty: undoped"));
        const P dopantConcentration = expr(QStringLiteral("concentration"), tr("Its concentration"), QStringLiteral("1/m^3"), QString(),
                                           tr("A plain number: cm⁻³"));
        add({QStringLiteral("process/substrate"), tr("Substrate"), QStringLiteral("process"), QStringLiteral("p:Sub"), Level::None,
             {text(QStringLiteral("material"), tr("Material"), QStringLiteral("Silicon"), tr("A library entry's name, as the materials take it")),
              expr(QStringLiteral("thickness"), tr("Thickness"), QStringLiteral("length"), QStringLiteral("2[um]"),
                   tr("Below the surface, y = 0: from -thickness to 0")),
              orientation, dopant, dopantConcentration},
             {}, {}, false, false, QStringLiteral("sub"),
             tr("The wafer: a crystal of a material, across the window, its surface at y = 0. Its region named as the step.")});
        P layers;
        layers.key = QStringLiteral("layers");
        layers.label = tr("Layers");
        layers.kind = P::Rows;
        layers.choiceLabels = {tr("Name"), tr("Material"), tr("Thickness"), tr("Dopant"), tr("Concentration")};
        layers.defaultValue = QJsonArray();
        layers.tooltip = tr("From the bottom: each layer a region of that name; the geometry's unit, or with units; doped (optional) with "
                            "an element at a concentration (a plain number: cm⁻³)");
        add({QStringLiteral("process/stack"), tr("Epitaxial Stack"), QStringLiteral("process"), QStringLiteral("p:Epi"), Level::None,
             {layers, orientation},
             {}, {}, false, false, QStringLiteral("stk"),
             tr("A wafer grown as a stack: its layers from the bottom up, each a crystal of its material across the window, the top's "
                "surface at y = 0. Each a region of its row's name.")});
        add({QStringLiteral("process/deposit"), tr("Deposit"), QStringLiteral("process"), QStringLiteral("p:+"), Level::None,
             {material, expr(QStringLiteral("thickness"), tr("Thickness"), QStringLiteral("length"), QStringLiteral("0.1[um]")),
              choice(QStringLiteral("mode"), tr("Coverage"), {QStringLiteral("conformal"), QStringLiteral("planar"), QStringLiteral("directional")},
                     {tr("Conformal (every surface)"), tr("Planar (filled to a level)"), tr("Directional (from above)")}, QStringLiteral("conformal"),
                     tr("Conformal: its thickness from every surface, sidewalls too (CVD, ALD); planar: filled to its thickness above the "
                        "highest point (spin-on); directional: on what is seen from straight above, its thickness upward (evaporation, "
                        "sputtering)")),
              mask, maskLayer, polarity, openings, bias, dopant, dopantConcentration},
             {}, {}, false, false, QStringLiteral("dep"),
             tr("A film over the surface, its region named as the step. With a mask, a lift-off: kept where it is open alone.")});
        P selectivity;
        selectivity.key = QStringLiteral("selectivity");
        selectivity.label = tr("Selectivity");
        selectivity.kind = P::Rows;
        selectivity.choiceLabels = {tr("Material"), tr("Selectivity")};
        selectivity.defaultValue = QJsonArray();
        selectivity.tooltip = tr("A material etched slower: its selectivity S, its rate 1/S of the etched ones'");
        add({QStringLiteral("process/etch"), tr("Etch"), QStringLiteral("process"), QStringLiteral("p:−"), Level::None,
             {expr(QStringLiteral("depth"), tr("Depth"), QStringLiteral("length"), QString(),
                   tr("Into a material it etches at its full rate (empty: until its stop is reached - one or the other given)")),
              text(QStringLiteral("stop"), tr("Stops on"), QString(), tr("A material (or a region's name) it does not etch; with no depth "
                                                                         "it runs until that is reached in every opening")),
              choice(QStringLiteral("mode"), tr("Profile"),
                     {QStringLiteral("anisotropic"), QStringLiteral("isotropic"), QStringLiteral("tapered"), QStringLiteral("crystal")},
                     {tr("Anisotropic (straight down)"), tr("Isotropic (every way, under the mask)"), tr("Tapered"),
                      tr("A crystal plane's")},
                     QStringLiteral("anisotropic"),
                     tr("Anisotropic: a dry etch, its walls upright; isotropic: a wet etch's, round, under the mask's edges; tapered: its "
                        "walls at an angle from the mask's edges; a crystal plane's: {111} sidewalls from the wafer's surface - 54.74° on "
                        "(100), upright on (110) - a V where they meet (KOH, TMAH; III-V mesas at their planes' angle, given)")),
              shownIf(expr(QStringLiteral("angle"), tr("Sidewalls' angle"), QStringLiteral("angle"), QStringLiteral("85"),
                           tr("From the surface, degrees: under 90 the trench narrows going down, over 90 it widens (a dovetail)")),
                      QStringLiteral("mode=tapered|mode=crystal")),
              text(QStringLiteral("materials"), tr("Etches"), QString(), tr("The materials (or regions) it etches, split by ','; empty: every "
                                                                            "one but its stop and its mask")),
              selectivity,
              expr(QStringLiteral("stopratio"), tr("Stop's rate"), QString(), QStringLiteral("0"), tr("Of the etched ones': 0, not at all")),
              expr(QStringLiteral("overetch"), tr("Over-etch"), QString(), QStringLiteral("0"),
                   tr("Its time this much longer - 0.2: 20 % - after its depth or its stop")),
              mask, maskLayer, polarity, openings, bias, resistThickness,
              shownIf(expr(QStringLiteral("maskratio"), tr("Mask's rate"), QString(), QStringLiteral("0"),
                           tr("The resist's, of the etched ones' (0: not etched)")),
                      QStringLiteral("mask=layer|mask=openings"))},
             {}, {}, false, false, QStringLiteral("etch"),
             tr("Material taken away where the mask is open: a front from the surface into each material at its rate - for a depth, or "
                "until its stop shows in every opening - then its over-etch. The regions it cuts keep their names.")});
        add({QStringLiteral("process/planarize"), tr("Planarize (CMP)"), QStringLiteral("process"), QStringLiteral("p:="), Level::None,
             {expr(QStringLiteral("height"), tr("To height y"), QStringLiteral("length"), QString(), tr("Empty: to its stop's top")),
              text(QStringLiteral("to"), tr("Stops on"), QString(), tr("A material (or a region): everything above its highest point taken away"))},
             {}, {}, false, false, QStringLiteral("cmp"), tr("Everything above a height cut away.")});
        add({QStringLiteral("process/strip"), tr("Strip"), QStringLiteral("process"), QStringLiteral("p:×"), Level::None,
             {text(QStringLiteral("material"), tr("Material"), QStringLiteral("Photoresist"), tr("A material, or a region's name"))},
             {}, {}, false, false, QStringLiteral("str"),
             tr("A material removed wherever it is exposed: each piece of it the air touches (a buried piece stays).")});
        add({QStringLiteral("process/epitaxy"), tr("Epitaxy"), QStringLiteral("process"), QStringLiteral("p:Epi"), Level::None,
             {text(QStringLiteral("material"), tr("Material"), QStringLiteral("Silicon"), tr("A library entry's name, as the materials take it")),
              expr(QStringLiteral("thickness"), tr("Thickness"), QStringLiteral("length"), QStringLiteral("0.1[um]")),
              flag(QStringLiteral("selective"), tr("On crystal alone"), true,
                   tr("Grown on exposed crystal only (a substrate's, a stack's, epitaxy's) - selective where a masking film bounds "
                      "it; off: on every surface")),
              dopant, dopantConcentration},
             {}, {}, false, false, QStringLiteral("epi"),
             tr("A crystal grown upward on the exposed crystal - planar: its thickness straight up -, its region named as the step.")});
        add({QStringLiteral("process/fill"), tr("Fill"), QStringLiteral("process"), QStringLiteral("p:▬"), Level::None,
             {text(QStringLiteral("material"), tr("Material"), QStringLiteral("BCB"), tr("A library entry's name, as the materials take it")),
              expr(QStringLiteral("height"), tr("To height y"), QStringLiteral("length"), QString(), tr("Empty: its thickness above the highest point")),
              shownIf(expr(QStringLiteral("thickness"), tr("Thickness"), QStringLiteral("length"), QStringLiteral("0.5[um]")), QStringLiteral("height="))},
             {}, {}, false, false, QStringLiteral("fill"),
             tr("A polymer or a glass spun on and reflowed: every open space filled to a level, its region named as the step.")});
        // The dopant steps.
        P recipe;
        recipe.key = QStringLiteral("recipe");
        recipe.label = tr("Recipe");
        recipe.kind = P::Rows;
        recipe.choiceLabels = {tr("Time"), tr("Temperature")};
        recipe.defaultValue = QJsonArray();
        recipe.tooltip = tr("Its temperature in time: each row a time (from 0) and the temperature reached then, ramps between - 0, 800[degC]; "
                            "10[min], 1000[degC]; 40[min], 1000[degC]; 50[min], 800[degC]. Empty: the temperature below for its time");
        const P temperature = expr(QStringLiteral("temperature"), tr("Temperature"), QStringLiteral("K"), QStringLiteral("1000[degC]"),
                                   tr("With no recipe: held for its time"));
        const P time = expr(QStringLiteral("time"), tr("Time"), QStringLiteral("s"), QStringLiteral("30[min]"));
        const P model = choice(QStringLiteral("model"), tr("Diffusion"), {QStringLiteral("fermi"), QStringLiteral("constant"), QStringLiteral("defects")},
                               {tr("Fermi level (several dopants, their field)"), tr("Intrinsic diffusivities"),
                                tr("Fermi level and interstitials (transient enhanced)")},
                               QStringLiteral("fermi"),
                               tr("In silicon, Fair's: a donor's D = D0 + D-(n/ni) + D=(n/ni)², an acceptor's D0 + D+(p/ni), n from all of them "
                                  "(ni 3.87e16 T^1.5 e^(-0.605 eV/kT) cm⁻³, Morin and Maita), each drifting in the field their own gradient "
                                  "makes; intrinsic: n = ni, no field; with interstitials: as the Fermi level's, times fI CI/CI* + (1 - fI) "
                                  "CI*/CI - an implant's +1 interstitials held in clusters that release them (their lifetime below), "
                                  "diffusing to the surfaces (TSUPREM-4's D_I and CI*)"));
        P parameters;
        parameters.key = QStringLiteral("parameters");
        parameters.label = tr("Parameters");
        parameters.kind = P::Rows;
        parameters.choiceLabels = {tr("Species"), tr("Material"), tr("Parameter"), tr("Value")};
        parameters.defaultValue = QJsonArray();
        parameters.tooltip = tr("A species' parameter in a material, over its default: D0, Ea (neutral), Dm0, Em (the - state), Dmm0, Emm (=), "
                                "Dp0, Ep (+); Dsq0, Esq, Cref (a square law, D (C/Cref)² - zinc's kick-out in InP); Css0, Ecss (its "
                                "solid solubility: the rest inactive), tau0, Etau (its clusters' time constant); loss (a surface's "
                                "dose loss, cm/s); fI (its share with interstitials); m:<material> (C here / C there at the "
                                "interface), h:<material> (its transport, cm/s). Plain numbers: cm²/s, eV, cm⁻³, s. Defaults: B, P, "
                                "As, Sb in silicon Fair's, segregation into its oxide B 0.3, P, As, Sb 10 (Grove et al.) - none "
                                "elsewhere: a species there does not move, said");
        const P source = text(QStringLiteral("source"), tr("Source at the surface"), QString(),
                              tr("A predeposition: this element held at the concentration below wherever a surface is exposed; empty: "
                                 "an inert anneal"));
        const P surface = expr(QStringLiteral("surface"), tr("Its surface concentration"), QStringLiteral("1/m^3"), QStringLiteral("1e20[1/cm^3]"),
                               tr("The source's (its solid solubility, typically); a plain number: cm⁻³"));
        const P clusterLife = shownIf(expr(QStringLiteral("clusterlife"), tr("Clusters' lifetime"), QStringLiteral("s"), QStringLiteral("10[min]"),
                                           tr("At the temperature below: an estimate from transient enhanced diffusion's known lengths "
                                              "(minutes at 800 °C, about a second at 1000 °C) - calibrate it")),
                                      QStringLiteral("model=defects"));
        const P clusterT = shownIf(expr(QStringLiteral("clustertemperature"), tr("At"), QStringLiteral("K"), QStringLiteral("800[degC]")),
                                   QStringLiteral("model=defects"));
        const P clusterE = shownIf(expr(QStringLiteral("clusterenergy"), tr("Its activation energy"), QStringLiteral("eV"), QStringLiteral("3.8[eV]"),
                                        tr("{311} clusters' dissolution: Eaglesham et al. (Appl. Phys. Lett. 65, 2305, 1994); 3.6 to 4.2 eV "
                                           "reported")),
                                   QStringLiteral("model=defects"));
        P moments;
        moments.key = QStringLiteral("moments");
        moments.label = tr("Moments given");
        moments.kind = P::Rows;
        moments.choiceLabels = {tr("Material"), tr("Rp"), tr("ΔRp"), tr("γ"), tr("β"), tr("Lateral")};
        moments.defaultValue = QJsonArray();
        moments.tooltip = tr("A material's moments over those found (empty cells found): lengths with units, or µm");
        P channel;
        channel.key = QStringLiteral("channel");
        channel.label = tr("Channelled part");
        channel.kind = P::Rows;
        channel.choiceLabels = {tr("Material"), tr("Fraction"), tr("Rp"), tr("ΔRp"), tr("γ"), tr("β")};
        channel.defaultValue = QJsonArray();
        channel.tooltip = tr("In a crystal: the share of the dose channelled and its Pearson's moments (its tilt's, twist's, screen's - no "
                             "defaults); none where the implant makes the crystal amorphous");
        add({QStringLiteral("process/implant"), tr("Implant"), QStringLiteral("process"), QStringLiteral("p:↓"), Level::None,
             {text(QStringLiteral("species"), tr("Ion"), QStringLiteral("B"),
                   tr("An element's symbol - B, P, As, Sb, In, Ga, Zn, Be, Mg, Si, Se, Te, S, Ge, N, F, C, O, H, He... - or BF2 (its boron at "
                      "11/49 of the energy)")),
              expr(QStringLiteral("energy"), tr("Energy"), QStringLiteral("eV"), QStringLiteral("40[keV]"), tr("A plain number: keV")),
              expr(QStringLiteral("dose"), tr("Dose"), QStringLiteral("1/m^2"), QStringLiteral("1e15[1/cm^2]"), tr("A plain number: cm⁻²")),
              expr(QStringLiteral("tilt"), tr("Tilt"), QStringLiteral("angle"), QStringLiteral("0"),
                   tr("From the normal, degrees, the beam toward +x as it goes down: shadowed by sidewalls")),
              expr(QStringLiteral("rotation"), tr("Rotation"), QStringLiteral("angle"), QStringLiteral("0"),
                   tr("The wafer's, degrees: from its ⟨110⟩ flat to the way the beam tilts (+x) - which crystal planes and axes the beam "
                      "meets. The crystal profile's: a Pearson profile has no crystal (7° tilt, 22° rotation: off every axis and plane)")),
              choice(QStringLiteral("profile"), tr("Profile"),
                     {QStringLiteral("pearson"), QStringLiteral("gaussian"), QStringLiteral("dual"), QStringLiteral("crystal")},
                     {tr("Pearson IV"), tr("Gaussian"), tr("Dual Pearson (channelling)"), tr("Monte Carlo (crystal)")}, QStringLiteral("pearson"),
                     tr("Along the beam, its four moments; Gaussian: Rp and ΔRp alone; dual: a channelled part too, given; Monte Carlo: "
                        "binary collisions through the crystal itself - its channelling worked out, not given (silicon; checked "
                        "against SIMS for phosphorus into (100), 15 to 200 keV)")),
              shownIf(flag(QStringLiteral("normal"), tr("Moments along the normal"), false,
                           tr("The moments given (and the channelled part's) are along the wafer's normal - a Monte Carlo's or a SIMS's "
                              "taken at the tilt -: not projected by the tilt again. Off: along the beam, the tilt projecting them")),
                      QStringLiteral("profile=pearson|profile=gaussian|profile=dual")),
              shownIf(moments, QStringLiteral("profile=pearson|profile=gaussian|profile=dual")), shownIf(channel, QStringLiteral("profile=dual")),
              shownIf(expr(QStringLiteral("divergence"), tr("Divergence"), QStringLiteral("angle"), QStringLiteral("1"),
                           tr("The beam's spread, degrees: a uniform cone of this half-angle about its direction (1° as an implanter's; "
                              "0: parallel, the channelled tail deeper)")),
                      QStringLiteral("profile=crystal")),
              shownIf(expr(QStringLiteral("temperature"), tr("Wafer's temperature"), QStringLiteral("K"), QStringLiteral("300[K]"),
                           tr("Its atoms' thermal vibration (Debye's, 0.075 Å at 300 K): hotter, less channelling")),
                      QStringLiteral("profile=crystal")),
              shownIf(expr(QStringLiteral("ions"), tr("Ions"), QString(), QStringLiteral("50000"),
                           tr("How many the Monte Carlo follows: 50000 a few seconds on a desktop's cores; the deep tail's noise as "
                              "1/√ions there - 300000 for a tail at 1e-4 of the peak. Run once for each beam and cover: kept while the "
                              "program runs")),
                      QStringLiteral("profile=crystal")),
              shownIf(expr(QStringLiteral("seed"), tr("Random seed"), QString(), QStringLiteral("1"),
                           tr("The Monte Carlo's random numbers: the same seed the same profile, on any number of threads; another "
                              "seed shows its noise")),
                      QStringLiteral("profile=crystal")),
              expr(QStringLiteral("plus"), tr("Interstitials an ion leaves"), QString(), QStringLiteral("1"),
                   tr("Giles's +1: beyond the amorphous layer, clustered, released in an anneal with interstitials (TED)")),
              expr(QStringLiteral("amorphize"), tr("Amorphous above"), QStringLiteral("eV/cm^3"), QStringLiteral("6e23[eV/cm^3]"),
                   tr("The nuclear energy a crystal takes to go amorphous: Dennis and Hale's critical density (J. Appl. Phys. 49, 1119, "
                      "1978)")),
              mask, maskLayer, polarity, openings, bias, resistThickness},
             {}, {}, false, false, QStringLiteral("imp"),
             tr("Ions through the actual surface: along each column of the beam a Pearson profile in each layer it crosses - "
                "its moments its own in that material, dose-matched from layer to layer (Ryssel et al.) -, spread across with the "
                "lateral straggle its depth has; a mask's resist stops them, sidewalls shadow a tilted beam. Moments: boron, "
                "phosphorus, arsenic in silicon from Plummer et al.'s LSS tables (their skewness, kurtosis and lateral straggle by "
                "transport theory); every other ion and target by transport theory (the ZBL potential's scattering, Lindhard and "
                "Scharff's electronic stopping - fitted to the tables for those ions; Bragg's rule for compounds). Its damage: the "
                "energy into nuclear collisions where it goes, amorphous above the critical density (no channelling then), +1 "
                "interstitials beyond. Moments taken at the tilt (a Monte Carlo's, a SIMS's) are along the normal already: tick "
                "Moments along the normal, or the tilt projects them twice. The Monte Carlo (crystal) profile: a binary-collision "
                "Monte Carlo (MARLOWE's way) through the wafer's crystal - its surface the substrate's orientation, (100), (110) or "
                "(111) - and the amorphous films over it (a native oxide, a screen, a mask's resist), at the beam's tilt, rotation "
                "and divergence: the ZBL potential's scattering, Cai et al.'s electronic stopping along the crystal's own electron "
                "density, Firsov's loss in each collision, the atoms' thermal vibration; nothing fitted. Its histogram is the "
                "profile, the tilt in it already (not projected again); across the beam its own straggle. Silicon alone; checked "
                "against SIMS for phosphorus into (100) from 15 to 200 keV (0.07 to 0.13 decades rms, the deep tail at 100 and 200 "
                "keV on axis 16 to 20 % short) - other ions and surfaces warned of, hydrogen, helium and other crystals refused. "
                "Its run is a background job, kept for the same beam and cover.")});
        add({QStringLiteral("process/diffuse"), tr("Diffuse (Anneal)"), QStringLiteral("process"), QStringLiteral("p:≈"), Level::None,
             {recipe, temperature, time, model, source, surface, parameters, clusterLife, clusterT, clusterE},
             {}, {}, false, false, QStringLiteral("anl"),
             tr("The dopants moved in time by their recipe's temperatures: in silicon by the Fermi level (several dopants, their "
                "field), elsewhere as their parameters say; at interfaces segregated, at surfaces a source held or dose lost; "
                "each's active part by its solubility. Peaceman and Rachford's alternating directions on the dopants' grid.")});
        add({QStringLiteral("process/oxidize"), tr("Oxidize"), QStringLiteral("process"), QStringLiteral("p:Ox"), Level::None,
             {choice(QStringLiteral("ambient"), tr("Ambient"), {QStringLiteral("dry"), QStringLiteral("wet")}, {tr("Dry (O2)"), tr("Wet (H2O)")},
                     QStringLiteral("dry")),
              shownIf(choice(QStringLiteral("rates"), tr("Rates"), {QStringLiteral("massoud"), QStringLiteral("dealgrove")},
                             {tr("Massoud's (thin-regime terms)"), tr("Deal and Grove's")}, QStringLiteral("massoud"),
                             tr("Dry: Massoud, Plummer and Irene's B and B/A with Massoud and Plummer's thin-regime terms (800 to "
                                "1000 °C; as Hollauer's thesis tabulates them), or Deal and Grove's with their initial 25 nm. Wet: "
                                "Deal and Grove's")),
                      QStringLiteral("ambient=dry")),
              recipe, temperature, time,
              expr(QStringLiteral("pressure"), tr("Oxidant's pressure"), QStringLiteral("Pa"), QStringLiteral("1[atm]"),
                   tr("Both rates go as it (Henry's law)")),
              expr(QStringLiteral("factor"), tr("Rates' factor"), QString(), QStringLiteral("1"), tr("On both (HCl's, measured)")),
              text(QStringLiteral("material"), tr("Oxide's material"), QStringLiteral("Silicon dioxide")),
              expr(QStringLiteral("beak"), tr("Bird's beak length"), QStringLiteral("length"), QString(),
                   tr("Under a mask's edge the oxide falls as erfc(d/L) - an analytic taper, approximate; empty: L the oxide's thickness")),
              expr(QStringLiteral("B"), tr("B given"), QStringLiteral("m^2/s"), QString(), tr("Deal and Grove's parabolic rate (a plain number: µm²/h), with B/A")),
              expr(QStringLiteral("BA"), tr("B/A given"), QStringLiteral("m/s"), QString(), tr("Its linear rate (a plain number: µm/h); both empty: found")),
              mask, maskLayer, polarity, openings, bias, model, parameters, clusterLife, clusterT, clusterE},
             {}, {}, false, false, QStringLiteral("ox"),
             tr("Silicon exposed to the oxidant (bare, or under oxide; not under nitride or a mask) grown into oxide - planar, each "
                "column's thickness from its own start: 0.44 of it silicon consumed, the rest lifting what is above; under a mask's "
                "edge a bird's beak (approximate). The dopants move meanwhile, the interface sweeping them: the oxide takes C/m of "
                "the silicon's (B depleted, P and As piling up). Its region named as the step.")});
        add({QStringLiteral("process/intermix"), tr("Intermix (QWI)"), QStringLiteral("process"), QStringLiteral("p:QW"), Level::None,
             {recipe, expr(QStringLiteral("temperature"), tr("Temperature"), QStringLiteral("K"), QStringLiteral("750[degC]"), tr("With no recipe: held for its time")),
              expr(QStringLiteral("time"), tr("Time"), QStringLiteral("s"), QStringLiteral("2[min]")),
              expr(QStringLiteral("diii"), tr("Group III's D"), QStringLiteral("m^2/s"), QStringLiteral("9.5e-23[m^2/s]"),
                   tr("At the reference temperature: Peyre et al.'s InGaAs/InGaAsP wells, one D for every atom (J. Appl. Phys. 73, 3760, "
                      "1993: 9.5e-3 Å²/s at 650 °C, 2.54 eV); a plain number: cm²/s")),
              expr(QStringLiteral("eiii"), tr("Its activation energy"), QStringLiteral("eV"), QStringLiteral("2.54[eV]")),
              expr(QStringLiteral("dv"), tr("Group V's D"), QStringLiteral("m^2/s"), QStringLiteral("9.5e-23[m^2/s]")),
              expr(QStringLiteral("ev"), tr("Its activation energy"), QStringLiteral("eV"), QStringLiteral("2.54[eV]")),
              expr(QStringLiteral("tref"), tr("Reference temperature"), QStringLiteral("K"), QStringLiteral("650[degC]")),
              mask, maskLayer, polarity, openings, bias,
              shownIf(expr(QStringLiteral("enhance"), tr("Where open: D times"), QString(), QStringLiteral("1"),
                           tr("A cap's or an implant's enhancement in the mask's openings (no default: it depends on the cap)")),
                      QStringLiteral("mask=layer|mask=openings"))},
             {}, {}, false, false, QStringLiteral("qwi"),
             tr("A III-V stack's sublattices interdiffused by an anneal: each element's share on its sublattice (group III's, "
                "group V's) diffusing in the III-V layers alone. The quantum wells physics reads the composition: its bands at "
                "each point those of the alloy there (the edges moved; the masses the layer's).")});
    }
    add({QStringLiteral("form union"), tr("Form Union"), QStringLiteral("geometry"), QStringLiteral("formunion"), Level::None,
         {expr(QStringLiteral("tolerance"), tr("Repair tolerance"), QString(), QStringLiteral("1e-6"),
               tr("Relative to the geometry's size: points nearer than this are one"))},
         {}, {}, true, true, QStringLiteral("fin"),
         tr("Every object's edges, split where they cross: the domains they close, the boundaries and points.")});
    // A 3D model's solids: layered, each a region of the plan from a bottom z
    // up through a height, made one slab by slab (fem3_geometry.h).
    {
        const P bottom = expr(QStringLiteral("z"), tr("Bottom z"), QStringLiteral("length"), QStringLiteral("0"));
        const P height = expr(QStringLiteral("height"), tr("Height"), QStringLiteral("length"), QStringLiteral("1"),
                              tr("Up from its bottom, along z"));
        add({QStringLiteral("box"), tr("Box"), QStringLiteral("geometry"), QStringLiteral("box"), Level::None,
             {choice(QStringLiteral("base"), tr("Position at"), {QStringLiteral("corner"), QStringLiteral("center")},
                     {tr("Corner"), tr("Center")}, QStringLiteral("corner"), tr("Of its footprint, in x and y")),
              pair(QStringLiteral("position"), tr("Position (x, y)"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0")),
              pair(QStringLiteral("size"), tr("Width, depth"), QStringLiteral("length"), QStringLiteral("1"), QStringLiteral("1")),
              bottom, height, rotation},
             {}, {}, false, false, QStringLiteral("blk"),
             tr("A box along z: a rectangle of the plan (turned about z by its rotation) from its bottom up through its height.")});
        add({QStringLiteral("cylinder"), tr("Cylinder"), QStringLiteral("geometry"), QStringLiteral("cylinder"), Level::None,
             {pair(QStringLiteral("center"), tr("Center (x, y)"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0")),
              expr(QStringLiteral("radius"), tr("Radius"), QStringLiteral("length"), QStringLiteral("1")), bottom, height},
             {}, {}, false, false, QStringLiteral("cyl"),
             tr("A cylinder along z: a circle of the plan from its bottom up through its height.")});
        const QStringList sketchFeatures = {
            QStringLiteral("rectangle"), QStringLiteral("circle"), QStringLiteral("ellipse"), QStringLiteral("polygon"),
            QStringLiteral("move"), QStringLiteral("rotate"), QStringLiteral("scale"), QStringLiteral("mirror"), QStringLiteral("array"),
            QStringLiteral("union"), QStringLiteral("difference"), QStringLiteral("intersection"), QStringLiteral("import")};
        add({QStringLiteral("extrude"), tr("Extrude"), QStringLiteral("geometry"), QStringLiteral("extrude"), Level::None,
             {bottom, height}, sketchFeatures, {}, false, false, QStringLiteral("ext"),
             tr("A sketch of the plan - rectangles, circles, ellipses, polygons, a drawing's or a layout's shapes imported, moved, "
                "turned, arrayed, united, cut - extruded along z from its bottom up through its height: each object the sketch ends "
                "with a solid of its name, the extrude's name all of them. Its features use its own objects alone.")});
        P layout;
        layout.key = QStringLiteral("file");
        layout.label = tr("Layout");
        layout.kind = P::File;
        layout.defaultValue = QString();
        layout.tooltip = tr("A GDSII or OASIS layout whose layers rows may name, its path relative to the model's folder (empty: "
                            "every row across the window)");
        P rows;
        rows.key = QStringLiteral("stack");
        rows.label = tr("Layers");
        rows.kind = P::Rows;
        rows.choiceLabels = {tr("Name"), tr("Layer"), tr("z (µm)"), tr("Thickness (µm)")};
        rows.defaultValue = QJsonArray();
        rows.tooltip = tr("Each row a solid of that name from z up through its thickness: where the layout draws its layer (as 1/0) "
                          "in the window, or with no layer across the whole window (a substrate, an oxide, air). µm, or with units - "
                          "a Layout Cross-Section's stack");
        add({QStringLiteral("stack"), tr("Layer Stack"), QStringLiteral("geometry"), QStringLiteral("stack"), Level::None,
             {rows, layout,
              shownIf(text(QStringLiteral("cell"), tr("Cell"), QString(), tr("Flattened (empty: its largest top cell)")), QStringLiteral("file!=")),
              choice(QStringLiteral("window"), tr("Window"), {QStringLiteral("auto"), QStringLiteral("box")},
                     {tr("Round the other solids and the layout's shapes"), tr("A box")}, QStringLiteral("auto")),
              shownIf(expr(QStringLiteral("margin"), tr("Margin (µm)"), QString(), QStringLiteral("0"),
                           tr("Beyond what the window is round, on each side: µm, or with units")),
                      QStringLiteral("window=auto")),
              shownIf(pair(QStringLiteral("from"), tr("Window from (x, y)"), QString(), QStringLiteral("0"), QStringLiteral("0"),
                           tr("In the plan: µm, or with units (a layout's coordinates)")),
                      QStringLiteral("window=box")),
              shownIf(pair(QStringLiteral("to"), tr("Window to (x, y)"), QString(), QStringLiteral("100"), QStringLiteral("100")),
                      QStringLiteral("window=box"))},
             {}, {}, false, false, QStringLiteral("stk"),
             tr("A chip's layers from the bottom up: each row a solid of its name from its z up through its thickness, across a window "
                "of the plan - or, its layer named, where a layout draws that layer in the window. Where rows meet (a trace in its "
                "oxide) the overlap is a domain of its own, as where any solids meet. The stack's name all of its rows.")});
        P solids;
        solids.key = QStringLiteral("file");
        solids.label = tr("File");
        solids.kind = P::File;
        solids.defaultValue = QString();
        solids.tooltip = tr("An STL (ASCII or binary) or a Wavefront OBJ of closed solids, its path relative to the model's folder");
        add({QStringLiteral("solidimport"), tr("CAD Import"), QStringLiteral("geometry"), QStringLiteral("solidimport"), Level::None,
             {solids,
              choice(QStringLiteral("unit"), tr("Its unit"), {QStringLiteral("mm"), QStringLiteral("m"), QStringLiteral("cm"), QStringLiteral("um"),
                                                              QStringLiteral("in"), QStringLiteral("model")},
                     {tr("mm"), tr("m"), tr("cm"), tr("µm"), tr("inch"), tr("The model's")}, QStringLiteral("mm"),
                     tr("What a unit of the file's coordinates is (STL and OBJ say none)")),
              expr(QStringLiteral("dx"), tr("Moved along x"), QStringLiteral("m"), QStringLiteral("0"), tr("In the model's unit, or with units")),
              expr(QStringLiteral("dy"), tr("Moved along y"), QStringLiteral("m"), QStringLiteral("0")),
              expr(QStringLiteral("dz"), tr("Moved along z"), QStringLiteral("m"), QStringLiteral("0")),
              integer(QStringLiteral("slices"), tr("Slices of a solid not prismatic"), 10,
                      tr("A solid whose faces are not all level or upright (a sphere, a cone): cut into this many slabs of its height, "
                         "each its section at its middle - a staircase; a prismatic one is cut at its own levels, exactly. A thousand "
                         "at most"))},
             {}, {}, false, false, QStringLiteral("cad"),
             tr("Closed solids read from an STL or OBJ (another CAD tool's export), each a solid of the model: cut into slabs where its "
                "faces change, each slab its section of the plan extruded - a prismatic solid (its faces level or upright) exactly, any "
                "other as a stack of slices. Several solids in the file: one each, named after it (_1, _2...).")});
    }

    // Materials.
    add({QStringLiteral("materials"), tr("Materials"), QString(), QStringLiteral("materials"), Level::None, {},
         {QStringLiteral("material")}, {}, true, true, QString(),
         tr("Each material on its domains; a later one overrides an earlier on the domains they share.")});
    // (A tensor of a crystal: in its own axes, turned into the model's by
    // its orientation.)
    const QString tensor = tr("One value, or a tensor in the crystal's axes split by ';': three along them (x; y; z), six symmetric "
                              "(xx; yy; zz; yz; xz; xy), nine row by row");
    const QString alongAxes = tr("One value, or three along the crystal's axes split by ';' (x; y; z: an ordinary and an extraordinary "
                                 "ray's no; no; ne)");
    add({QStringLiteral("material"), tr("Material"), QStringLiteral("material"), QStringLiteral("material"), Level::Domain,
         {selectionProp(none), text(QStringLiteral("library"), tr("From the library"), QString()),
          choice(QStringLiteral("orientation"), tr("Crystal orientation"), {QStringLiteral("none"), QStringLiteral("cut"), QStringLiteral("euler")},
                 {tr("Its axes the model's"), tr("A wafer's cut"), tr("Euler's angles")}, QStringLiteral("none"),
                 tr("Where an anisotropic crystal's axes lie in the model (x across, y up - a wafer's normal -, z out of the plane, along a "
                    "waveguide): its tensors - permittivity, conductivities, index, stiffness, the piezoelectric, electro-optic and "
                    "photoelastic ones - turned into the model's axes in every physics")),
          shownIf(choice(QStringLiteral("cut"), tr("Crystal axis up (y)"), {QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("z")},
                         {tr("x: x-cut"), tr("y: y-cut"), tr("z: z-cut")}, QStringLiteral("x"), tr("The crystal's axis along the wafer's normal")),
                  QStringLiteral("orientation=cut")),
          shownIf(choice(QStringLiteral("along"), tr("Crystal axis along z"), {QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("z")},
                         {tr("x: x-propagating"), tr("y: y-propagating"), tr("z: z-propagating")}, QStringLiteral("y"),
                         tr("The crystal's axis along the waveguide, out of the plane; the third lies along x (x-cut, y-propagating "
                            "lithium niobate: its z, the optic axis, across)")),
                  QStringLiteral("orientation=cut")),
          shownIf(expr(QStringLiteral("euler_phi"), tr("Euler angle φ"), QStringLiteral("angle"), QStringLiteral("0"),
                       tr("z-x-z: the crystal turned φ about z, then θ about its new x, then ψ about its new z (degrees, or [rad])")),
                  QStringLiteral("orientation=euler")),
          shownIf(expr(QStringLiteral("euler_theta"), tr("Euler angle θ"), QStringLiteral("angle"), QStringLiteral("0")), QStringLiteral("orientation=euler")),
          shownIf(expr(QStringLiteral("euler_psi"), tr("Euler angle ψ"), QStringLiteral("angle"), QStringLiteral("0")), QStringLiteral("orientation=euler")),
          spatial(QStringLiteral("epsilonr"), tr("Relative permittivity εr"), QString(), QString(), tensor),
          spatial(QStringLiteral("sigma"), tr("Electrical conductivity σ"), QStringLiteral("S/m"), QString(), tensor),
          spatial(QStringLiteral("k"), tr("Thermal conductivity k"), QStringLiteral("W/(m*K)"), QString(), tensor),
          spatial(QStringLiteral("rho"), tr("Density ρ"), QStringLiteral("kg/m^3"), QString()),
          spatial(QStringLiteral("Cp"), tr("Heat capacity Cp"), QStringLiteral("J/(kg*K)"), QString()),
          spatial(QStringLiteral("mu"), tr("Dynamic viscosity µ"), QStringLiteral("Pa*s"), QString(), tr("A fluid's: what laminar flow takes")),
          spatial(QStringLiteral("cs"), tr("Speed of sound c"), QStringLiteral("m/s"), QString(), tr("A fluid's: what pressure acoustics takes")),
          spatial(QStringLiteral("tand"), tr("Loss tangent tan δ"), QString(), QString(),
                  tr("Of a dielectric: a line's conductance per metre G = ω C tan δ. %1").arg(alongAxes)),
          spatial(QStringLiteral("mur"), tr("Relative permeability µr"), QString(), QString(), tensor),
          bhRows(),
          expr(QStringLiteral("Br"), tr("Remanent flux density Br"), QStringLiteral("T"), QString(), tr("Of a permanent magnet")),
          spatial(QStringLiteral("E"), tr("Young's modulus E"), QStringLiteral("Pa"), QString()),
          spatial(QStringLiteral("nu"), tr("Poisson's ratio ν"), QString(), QString()),
          text(QStringLiteral("C"), tr("Stiffness Cij"), QString(),
               tr("An anisotropic solid's, in Voigt's notation and the crystal's axes, by entries split by ';': C11=198[GPa]; "
                  "C12=55[GPa]; C13=65[GPa]; C33=227[GPa]; C44=60[GPa]; ... (each Cij named once, Cji alike; those not named "
                  "nought). Given, it is what solid mechanics uses over E and ν")),
          spatial(QStringLiteral("alpha"), tr("Thermal expansion α"), QStringLiteral("1/K"), QString(), tensor),
          spatial(QStringLiteral("S"), tr("Seebeck coefficient S"), QStringLiteral("V/K"), QString(),
                  tr("A thermoelectric's: E = J/σ + S ∇T, its Peltier coefficient S T (a p-type's above 0, an n-type's below). %1").arg(tensor)),
          text(QStringLiteral("e"), tr("Piezoelectric stress constants eij"), QString(),
               tr("C/m², Voigt's, the crystal's axes: e15=3.7[C/m^2]; e22=2.4[C/m^2]; e31=0.2[C/m^2]; e33=1.3[C/m^2]; ... - D = e S + "
                  "ε E, σ = C S - eᵀ E (each eij named, the rest nought; a crystal's symmetry gives each that is the same: e16 = "
                  "-e22 too)")),
          text(QStringLiteral("d"), tr("Piezoelectric strain constants dij"), QString(),
               tr("C/N (pC/N), Voigt's, the crystal's axes: d15=69.2[pC/N]; d16=-41.6[pC/N]; ... - S = sᴱ σ + dᵀ E, a datasheet's "
                  "form; without e, e = d C (its stiffness Cij needed)")),
          spatial(QStringLiteral("n"), tr("Refractive index n"), QString(), QString(), alongAxes),
          spatial(QStringLiteral("kappa"), tr("Extinction coefficient κ"), QString(), QString(),
                  tr("The refractive index's imaginary part: n - jκ. %1").arg(alongAxes)),
          expr(QStringLiteral("dndT"), tr("Thermo-optic coefficient dn/dT"), QStringLiteral("1/K"), QString(), alongAxes),
          text(QStringLiteral("r"), tr("Electro-optic coefficients rij"), QString(),
               tr("Pockels', m/V (pm/V), Voigt's, the crystal's axes: Δ(1/ε)_i = Σ r_ij E_j - r13=9.6[pm/V]; r22=6.8[pm/V]; "
                  "r33=30.9[pm/V]; r51=32.6[pm/V]; ... (each named; the same by symmetry too: r23, r12 = -r22, r42)")),
          text(QStringLiteral("p"), tr("Photoelastic coefficients pij"), QString(),
               tr("Pockels', Voigt's, the crystal's axes: Δ(1/ε)_i = Σ p_ij S_j (S an engineering strain) - p11=-0.094; "
                  "p12=0.017; p44=-0.051 (silicon's; p22, p13, p55... the same by symmetry, named too; pji is pij where it is not named)")),
          expr(QStringLiteral("g"), tr("Gyration g"), QString(), QString(),
               tr("A magneto-optic material's, magnetized: ε's off-diagonal j g along the magnetization (Ce:YIG's about 0.009 at "
                  "1550 nm) - a wave feature's Magneto-optic option")),
          expr(QStringLiteral("Eg"), tr("Band gap Eg"), QStringLiteral("eV"), QString(),
               tr("A semiconductor's (an insulator has none). Given, it is the gap every physics uses, over its compound's - at "
                  "300 K: quantum wells at another temperature move it as the compound's moves. With a compound, the valence band "
                  "stays at the compound's VBO, so a gap given moves the conduction band (give VBO too to move the other)")),
          expr(QStringLiteral("lambdag"), tr("Gap wavelength λg"), QStringLiteral("m"), QString(),
               tr("Eg = hc/λg when Eg is not given: a quaternary named by its gap's wavelength (\"1.3Q\": 1.3[um]) - its masses "
                  "and deformation potentials still its compound's at the composition given; or, its composition solved for "
                  "the gap (Composition), all of them of that composition")),
          expr(QStringLiteral("chi"), tr("Electron affinity χ"), QStringLiteral("eV"), QString()),
          expr(QStringLiteral("Nc"), tr("Effective density of states Nc"), QStringLiteral("1/m^3"), QString()),
          expr(QStringLiteral("Nv"), tr("Effective density of states Nv"), QStringLiteral("1/m^3"), QString()),
          expr(QStringLiteral("mun"), tr("Electron mobility µn"), QStringLiteral("m^2/(V*s)"), QString()),
          expr(QStringLiteral("mup"), tr("Hole mobility µp"), QStringLiteral("m^2/(V*s)"), QString()),
          expr(QStringLiteral("taun"), tr("Electron lifetime τn"), QStringLiteral("s"), QString()),
          expr(QStringLiteral("taup"), tr("Hole lifetime τp"), QStringLiteral("s"), QString()),
          expr(QStringLiteral("Egd"), tr("Direct gap Egd"), QStringLiteral("eV"), QString(),
               tr("Of an indirect semiconductor: its direct gap, where light is absorbed strongly (germanium's 0.80 eV)")),
          expr(QStringLiteral("mr"), tr("Direct gap's reduced mass µ (m0)"), QString(), QString(), tr("The Franz-Keldysh effect's")),
          expr(QStringLiteral("Afk"), tr("Direct gap's strength A"), QStringLiteral("1/m"), QString(),
               tr("α = A √((ħω - Egd)/1 eV) (1 eV/ħω) without a field")),
          text(QStringLiteral("compound"), tr("III-V compound"), QString(),
               tr("GaAs, AlAs, InAs, InP, GaP, GaSb, AlSb, InSb or an alloy of them - AlGaAs, InGaAs, InAlAs, GaInP, GaAsP, InAsP, "
                  "GaAsSb, InGaAsP, AlGaInAs: its band parameters at its composition, for quantum wells and the semiconductor; "
                  "each property given on the material (or its library entry) is used over the compound's, in every physics")),
          choice(QStringLiteral("bands"), tr("Band gaps"), {QStringLiteral("vurgaftman"), QStringLiteral("measured")},
                 {tr("Vurgaftman et al. (2001)"), tr("Fitted to gaps measured at 300 K")}, QStringLiteral("vurgaftman"),
                 tr("Vurgaftman's: 0 K values and Varshni's law, 9-16 meV off at 300 K in the InP family (InP 1.353 eV, "
                    "In0.53Ga0.47As 0.737), 43 meV high for Al0.3Ga0.7As (1.841). The fit: InP 1.344, In0.53Ga0.47As 0.750, "
                    "In0.52Al0.48As 1.46, InGaAsP on InP's lattice within 7 meV of Nahory's, the 1.3 µm AlGaInAs 0.954, AlGaAs "
                    "Casey and Panish's 1.424 + 1.247x (x below 0.45: Al0.3Ga0.7As 1.798) - Varshni's slope kept; the masses, "
                    "offsets and deformation potentials Vurgaftman's either way")),
          expr(QStringLiteral("x"), tr("Composition x"), QString(), QString(),
               tr("An alloy's: AlGaAs, Al's share; InGaAs, InAlAs, In's; GaInP, Ga's; GaAsP, InAsP, GaAsSb, As's; InGaAsP "
                  "(In1-x Gax Asy P1-y), Ga's; AlGaInAs (Alx Gay In1-x-y As), Al's")),
          expr(QStringLiteral("y"), tr("Composition y"), QString(), QString(), tr("InGaAsP, As's share; AlGaInAs, Ga's")),
          choice(QStringLiteral("composition"), tr("Composition"), {QStringLiteral("given"), QStringLiteral("gap")},
                 {tr("As given (x, y)"), tr("Solved for its gap λg (a quaternary on a lattice)")}, QStringLiteral("given"),
                 tr("Solved: the alloy whose gap at 300 K is hc/λg in its band set - a ternary's x; a quaternary's x and y on "
                    "the lattice below (InGaAsP along As and P, AlGaInAs and AlGaInP along Al and Ga) -, its gap, masses, "
                    "offsets and deformation potentials all of that composition (the 1.3Q's of the 300 K fit: In0.72 Ga0.28 As0.60 P0.40)")),
          shownIf(text(QStringLiteral("lattice"), tr("Lattice-matched to"), QStringLiteral("InP"), tr("A binary: InP, GaAs...")),
                  QStringLiteral("composition=gap")),
          expr(QStringLiteral("me"), tr("Electron effective mass (m0)"), QString(), QString()),
          expr(QStringLiteral("gamma1"), tr("Luttinger parameter γ1"), QString(), QString(),
               tr("The holes' masses: heavy 1/(γ1 - 2γ2) along the growth axis, 1/(γ1 + γ2) across it; light 1/(γ1 + 2γ2), 1/(γ1 - γ2)")),
          expr(QStringLiteral("gamma2"), tr("Luttinger parameter γ2"), QString(), QString()),
          expr(QStringLiteral("gamma3"), tr("Luttinger parameter γ3"), QString(), QString()),
          expr(QStringLiteral("VBO"), tr("Valence band offset"), QStringLiteral("eV"), QString(),
               tr("The valence band's top on one scale for all (Vurgaftman's: InSb's at 0); without it, the affinity's rule")),
          expr(QStringLiteral("Ep"), tr("Kane energy Ep"), QStringLiteral("eV"), QString(), tr("The interband momentum's: 2 P²/m0")),
          expr(QStringLiteral("Delta"), tr("Split-off energy Δ"), QStringLiteral("eV"), QString()),
          expr(QStringLiteral("a0"), tr("Lattice constant"), QStringLiteral("m"), QString()),
          expr(QStringLiteral("ac"), tr("Conduction band deformation potential ac"), QStringLiteral("eV"), QString()),
          expr(QStringLiteral("av"), tr("Valence band deformation potential av"), QStringLiteral("eV"), QString(),
               tr("Chuang's sign: the gap opens by (ac - av) times the volume's relative change")),
          expr(QStringLiteral("b"), tr("Shear deformation potential b"), QStringLiteral("eV"), QString()),
          expr(QStringLiteral("C11"), tr("Elastic constant C11"), QStringLiteral("Pa"), QString()),
          expr(QStringLiteral("C12"), tr("Elastic constant C12"), QStringLiteral("Pa"), QString())},
         {}, {}, false, false, QStringLiteral("mat"),
         tr("Its properties, each an expression (of T too, for a temperature-dependent one). Those empty are not defined.")});

    // Electrostatics.
    // (A scalar physics' coefficient as given: one, or a tensor in the
    // plane - its xx, yy and xy, the model's axes.)
    auto planeTensor = [](const QString& key, const QString& symbol, const QString& unit, const QString& def) {
        const QString user = QStringLiteral("source=user&anisotropy!=isotropic");
        // (A 3D model's z, and its cross terms with z: its own.)
        auto inThreeD = [](P p) {
            p.spaces = Spaces::ThreeD;
            return p;
        };
        return QList<P>{
            shownIf(choice(QStringLiteral("anisotropy"), tr("Anisotropy"),
                           {QStringLiteral("isotropic"), QStringLiteral("diagonal"), QStringLiteral("symmetric")},
                           {tr("Isotropic"), tr("Diagonal: xx, yy (zz in 3D)"), tr("Symmetric: xx, yy, xy (zz, xz, yz in 3D)")},
                           QStringLiteral("isotropic"),
                           tr("In the model's axes (r and z about an axis; x, y and z in 3D); a material's tensor is its own, turned by "
                              "its orientation")),
                    QStringLiteral("source=user")),
            shownIf(spatial(key + QStringLiteral("xx"), symbol + QStringLiteral(", xx"), unit, def), user),
            shownIf(spatial(key + QStringLiteral("yy"), symbol + QStringLiteral(", yy"), unit, def), user),
            inThreeD(shownIf(spatial(key + QStringLiteral("zz"), symbol + QStringLiteral(", zz"), unit, def), user)),
            shownIf(spatial(key + QStringLiteral("xy"), symbol + QStringLiteral(", xy"), unit, QStringLiteral("0")),
                    QStringLiteral("source=user&anisotropy=symmetric")),
            inThreeD(shownIf(spatial(key + QStringLiteral("xz"), symbol + QStringLiteral(", xz"), unit, QStringLiteral("0")),
                             QStringLiteral("source=user&anisotropy=symmetric"))),
            inThreeD(shownIf(spatial(key + QStringLiteral("yz"), symbol + QStringLiteral(", yz"), unit, QStringLiteral("0")),
                             QStringLiteral("source=user&anisotropy=symmetric")))};
    };
    const P source = choice(QStringLiteral("source"), tr("From"), {QStringLiteral("material"), QStringLiteral("user")},
                            {tr("Material"), tr("User defined")}, QStringLiteral("material"));
    add({QStringLiteral("electrostatics"), tr("Electrostatics"), QStringLiteral("physics"), QStringLiteral("es"), Level::Domain,
         {selectionProp(),
          choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")}, {tr("Linear"), tr("Quadratic")},
                 QStringLiteral("2"))},
         {QStringLiteral("electrostatics/charge"), QStringLiteral("electrostatics/spacecharge"), QStringLiteral("electrostatics/zerocharge"),
          QStringLiteral("electrostatics/ground"), QStringLiteral("electrostatics/potential"), QStringLiteral("electrostatics/terminal"),
          QStringLiteral("electrostatics/surfacecharge"), QStringLiteral("electrostatics/floating")},
         {QStringLiteral("electrostatics/charge"), QStringLiteral("electrostatics/zerocharge")}, false, false, QStringLiteral("es"),
         tr("The electric potential V of charges at rest: -∇·(ε0 εr ∇V) = ρ. Terminals give a capacitance matrix.")});
    add({QStringLiteral("electrostatics/charge"), tr("Charge Conservation"), QStringLiteral("es"), QStringLiteral("domainfeature"),
         Level::Domain,
         QList<P>{selectionProp(), source,
                  shownIf(spatial(QStringLiteral("epsilonr"), tr("Relative permittivity εr"), QString(), QStringLiteral("1")),
                          QStringLiteral("source=user&anisotropy=isotropic"))}
             + planeTensor(QStringLiteral("eps"), tr("εr"), QString(), QStringLiteral("1")),
         {}, {}, false, false, QStringLiteral("ccn"),
         tr("D = ε0 εr E on its domains, εr from their material or as given - a tensor too: an anisotropic crystal's (lithium "
            "niobate, sapphire, quartz), its loss tangent along its axes too.")});
    add({QStringLiteral("electrostatics/spacecharge"), tr("Space Charge Density"), QStringLiteral("es"), QStringLiteral("domainfeature"),
         Level::Domain, {selectionProp(none), spatial(QStringLiteral("rho"), tr("Space charge density ρv"), QStringLiteral("C/m^3"), QStringLiteral("0"))},
         {}, {}, false, false, QStringLiteral("scd"), QString()});
    add({QStringLiteral("electrostatics/zerocharge"), tr("Zero Charge"), QStringLiteral("es"), QStringLiteral("boundaryfeature"),
         Level::Boundary, {selectionProp()}, {}, {}, false, false, QStringLiteral("zc"),
         tr("No charge on the boundary: n·D = 0. Where no other condition is.")});
    add({QStringLiteral("electrostatics/ground"), tr("Ground"), QStringLiteral("es"), QStringLiteral("ground"), Level::Boundary,
         {selectionProp(none)}, {}, {}, false, false, QStringLiteral("gnd"), tr("V = 0.")});
    add({QStringLiteral("electrostatics/potential"), tr("Electric Potential"), QStringLiteral("es"), QStringLiteral("boundaryfeature"),
         Level::Boundary, {selectionProp(none), spatial(QStringLiteral("V0"), tr("Electric potential V0"), QStringLiteral("V"), QStringLiteral("1[V]"))},
         {}, {}, false, false, QStringLiteral("pot"), QString()});
    add({QStringLiteral("electrostatics/terminal"), tr("Terminal"), QStringLiteral("es"), QStringLiteral("terminal"), Level::Boundary,
         {selectionProp(none), text(QStringLiteral("name"), tr("Terminal name"), QStringLiteral("1")),
          expr(QStringLiteral("V0"), tr("Voltage"), QStringLiteral("V"), QStringLiteral("1[V]"))},
         {}, {}, false, false, QStringLiteral("term"),
         tr("A conductor at a voltage. Its charge is es.Q_<name>; with terminals, each at 1 V in turn gives the "
            "capacitance matrix es.C<i><j> (es.C_i_j).")});
    add({QStringLiteral("electrostatics/surfacecharge"), tr("Surface Charge Density"), QStringLiteral("es"),
         QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none), spatial(QStringLiteral("rhos"), tr("Surface charge density ρs"), QStringLiteral("C/m^2"), QStringLiteral("0"))},
         {}, {}, false, false, QStringLiteral("sc"), QString()});
    add({QStringLiteral("electrostatics/floating"), tr("Floating Potential"), QStringLiteral("es"), QStringLiteral("terminal"),
         Level::Boundary,
         {selectionProp(none), expr(QStringLiteral("Q0"), tr("Charge"), QStringLiteral("C"), QStringLiteral("0"),
                                    tr("Over the out-of-plane thickness"))},
         {}, {}, false, false, QStringLiteral("fp"), tr("A conductor not connected: one potential, of the charge given.")});

    // Electric currents.
    add({QStringLiteral("currents"), tr("Electric Currents"), QStringLiteral("physics"), QStringLiteral("ec"), Level::Domain,
         {selectionProp(),
          choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")}, {tr("Linear"), tr("Quadratic")},
                 QStringLiteral("2")),
          inSpaces(flag(QStringLiteral("displacement"), tr("Displacement current (ε ∂E/∂t)"), false,
                        tr("In time -∇·(σ ∇V + ε ∇∂V/∂t) = 0, solved at rest at its start; in a Frequency Domain step "
                           "-∇·((σ + jωε) ∇V) = 0, its terminals' admittances (2D)")),
                   Spaces::TwoD)},
         {QStringLiteral("currents/conservation"), QStringLiteral("currents/source"), QStringLiteral("currents/insulation"),
          QStringLiteral("currents/ground"), QStringLiteral("currents/potential"), QStringLiteral("currents/terminal"),
          QStringLiteral("currents/normalcurrent"), QStringLiteral("currents/floating"), QStringLiteral("currents/thermoelectric")},
         {QStringLiteral("currents/conservation"), QStringLiteral("currents/insulation")}, false, false, QStringLiteral("ec"),
         tr("Steady currents in conductors: -∇·(σ ∇V) = Qj. Terminals give a conductance matrix and resistances. In 2D with its "
            "displacement current, ε ∂E/∂t: charges relaxing in time, and in a Frequency Domain step the terminals' admittance "
            "matrix Y = G + jωC (ec.Y_a_b, ec.G_a_b, ec.C_a_b).")});
    add({QStringLiteral("currents/conservation"), tr("Current Conservation"), QStringLiteral("ec"), QStringLiteral("domainfeature"),
         Level::Domain,
         QList<P>{selectionProp(), source,
                  shownIf(spatial(QStringLiteral("sigma"), tr("Electrical conductivity σ"), QStringLiteral("S/m"), QStringLiteral("1[S/m]")),
                          QStringLiteral("source=user&anisotropy=isotropic"))}
             + planeTensor(QStringLiteral("sigma"), tr("σ"), QStringLiteral("S/m"), QStringLiteral("1[S/m]"))
             + QList<P>{inSpaces(shownIf(spatial(QStringLiteral("epsilonr"), tr("Relative permittivity εr"), QString(), QStringLiteral("1"),
                                                 tr("Its displacement current's (the physics' Displacement current)")),
                                         QStringLiteral("source=user")),
                                 Spaces::TwoD)},
         {}, {}, false, false, QStringLiteral("cuc"), tr("J = σ E on its domains, σ from their material or as given - a tensor too.")});
    add({QStringLiteral("currents/source"), tr("Current Source"), QStringLiteral("ec"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(none), spatial(QStringLiteral("Qj"), tr("Current source Qj"), QStringLiteral("A/m^3"), QStringLiteral("0"))},
         {}, {}, false, false, QStringLiteral("cs"), QString()});
    add({QStringLiteral("currents/insulation"), tr("Electric Insulation"), QStringLiteral("ec"), QStringLiteral("boundaryfeature"),
         Level::Boundary, {selectionProp()}, {}, {}, false, false, QStringLiteral("ei"),
         tr("No current through the boundary: n·J = 0. Where no other condition is.")});
    add({QStringLiteral("currents/ground"), tr("Ground"), QStringLiteral("ec"), QStringLiteral("ground"), Level::Boundary,
         {selectionProp(none)}, {}, {}, false, false, QStringLiteral("gnd"), tr("V = 0.")});
    add({QStringLiteral("currents/potential"), tr("Electric Potential"), QStringLiteral("ec"), QStringLiteral("boundaryfeature"),
         Level::Boundary, {selectionProp(none), spatial(QStringLiteral("V0"), tr("Electric potential V0"), QStringLiteral("V"), QStringLiteral("1[V]"))},
         {}, {}, false, false, QStringLiteral("pot"), QString()});
    add({QStringLiteral("currents/terminal"), tr("Terminal"), QStringLiteral("ec"), QStringLiteral("terminal"), Level::Boundary,
         {selectionProp(none), text(QStringLiteral("name"), tr("Terminal name"), QStringLiteral("1")),
          choice(QStringLiteral("drive"), tr("Driven by"), {QStringLiteral("voltage"), QStringLiteral("current")},
                 {tr("Voltage"), tr("Current")}, QStringLiteral("voltage")),
          shownIf(expr(QStringLiteral("V0"), tr("Voltage"), QStringLiteral("V"), QStringLiteral("1[V]")), QStringLiteral("drive=voltage")),
          shownIf(expr(QStringLiteral("I0"), tr("Current"), QStringLiteral("A"), QStringLiteral("1[A]"),
                       tr("Into the domain, over the out-of-plane thickness")),
                  QStringLiteral("drive=current"))},
         {}, {}, false, false, QStringLiteral("term"),
         tr("A contact at a voltage, or fed a current. Its current is ec.I_<name>; with terminals, each at 1 V in turn "
            "gives the conductance matrix ec.G<i><j> and, of two, the resistance ec.R.")});
    add({QStringLiteral("currents/normalcurrent"), tr("Normal Current Density"), QStringLiteral("ec"), QStringLiteral("boundaryfeature"),
         Level::Boundary,
         {selectionProp(none), spatial(QStringLiteral("Jn"), tr("Normal current density (inward)"), QStringLiteral("A/m^2"), QStringLiteral("0"))},
         {}, {}, false, false, QStringLiteral("ncd"), QString()});
    add({QStringLiteral("currents/floating"), tr("Floating Potential"), QStringLiteral("ec"), QStringLiteral("terminal"),
         Level::Boundary,
         {selectionProp(none), expr(QStringLiteral("I0"), tr("Current"), QStringLiteral("A"), QStringLiteral("0"))},
         {}, {}, false, false, QStringLiteral("fp"), tr("A contact of one potential, fed the current given (none: a floating one).")});

    {
        P heat;
        heat.key = QStringLiteral("heat");
        heat.label = tr("Heat transfer");
        heat.kind = P::Physics;
        heat.defaultValue = QJsonArray{QStringLiteral("ht")};
        heat.tooltip = tr("The heat transfer whose temperature drives the Seebeck current, and whose heat the current carries");
        add({QStringLiteral("currents/thermoelectric"), tr("Thermoelectric Effect"), QStringLiteral("ec"), QStringLiteral("domainfeature"),
             Level::Domain,
             QList<P>{selectionProp(none), heat, source,
                      shownIf(spatial(QStringLiteral("S"), tr("Seebeck coefficient S"), QStringLiteral("V/K"), QStringLiteral("200e-6[V/K]")),
                              QStringLiteral("source=user&anisotropy=isotropic"))}
                 + planeTensor(QStringLiteral("S"), tr("S"), QStringLiteral("V/K"), QStringLiteral("200e-6[V/K]"))
                 + QList<P>{flag(QStringLiteral("joule"), tr("Joule heating"), true,
                                 tr("The heat J·E on its domains, in the heat transfer (do not give it a Heat Source of ec.Qrh there "
                                    "too)"))},
             {}, {}, false, false, QStringLiteral("te"),
             tr("The Seebeck and Peltier effects on its domains, the currents and a heat transfer solved in turn till they agree: "
                "J = σ (E - S ∇T), the heat flux q = -k ∇T + S T J, and (Joule heating) the heat J·E. S from their material or "
                "as given - a tensor too (Peltier's then T Sᵀ). A Peltier cooler's cold side, a thermoelectric generator's "
                "voltage (ec.V_<name>, a terminal fed no current) and power, a thermocouple's EMF: at its junctions the heat S T "
                "J changes with S - the Peltier heat. ec.Jx, ec.Jy, ec.Qrh and ec.P its current's; ec.Jsx, ec.Jsy the Seebeck "
                "part, -σ S ∇T; ht.qPx, ht.qPy the heat it carries. A heat transfer's Heat Flux on a boundary of it is the "
                "whole flux in, the heat carried too. Driven by a voltage, the two solved in turn change by about its ZT "
                "times the last round's change (at a small current): slowly near 1, and past it they run away - refused: drive "
                "such a one by a current. In the plane or about an axis; at rest or in time.")});
    }

    // Heat transfer.
    add({QStringLiteral("heat"), tr("Heat Transfer in Solids"), QStringLiteral("physics"), QStringLiteral("ht"), Level::Domain,
         {selectionProp(),
          choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")}, {tr("Linear"), tr("Quadratic")},
                 QStringLiteral("2"))},
         {QStringLiteral("heat/solid"), QStringLiteral("heat/fluid"), QStringLiteral("heat/init"), QStringLiteral("heat/source"),
          QStringLiteral("heat/insulation"), QStringLiteral("heat/temperature"), QStringLiteral("heat/flux"), QStringLiteral("heat/radiation"),
          QStringLiteral("heat/linesource")},
         {QStringLiteral("heat/solid"), QStringLiteral("heat/insulation"), QStringLiteral("heat/init")}, false, false, QStringLiteral("ht"),
         tr("The temperature T of conduction: ρ Cp ∂T/∂t - ∇·(k ∇T) = Q (at steady state without its first term).")});
    add({QStringLiteral("heat/solid"), tr("Solid"), QStringLiteral("ht"), QStringLiteral("domainfeature"), Level::Domain,
         QList<P>{selectionProp(), source,
          shownIf(spatial(QStringLiteral("k"), tr("Thermal conductivity k"), QStringLiteral("W/(m*K)"), QStringLiteral("1[W/(m*K)]")),
                  QStringLiteral("source=user&anisotropy=isotropic")),
          shownIf(spatial(QStringLiteral("rho"), tr("Density ρ"), QStringLiteral("kg/m^3"), QStringLiteral("1000[kg/m^3]")),
                  QStringLiteral("source=user")),
          shownIf(spatial(QStringLiteral("Cp"), tr("Heat capacity Cp"), QStringLiteral("J/(kg*K)"), QStringLiteral("1000[J/(kg*K)]")),
                  QStringLiteral("source=user"))}
             + planeTensor(QStringLiteral("k"), tr("k"), QStringLiteral("W/(m*K)"), QStringLiteral("1[W/(m*K)]")),
         {}, {}, false, false, QStringLiteral("sld"),
         tr("q = -k ∇T on its domains; k (and for a study in time ρ and Cp) from their material or as given - k a tensor too: a "
            "laminate's in its plane and across it, a crystal's along its axes.")});
    {
        P flowTag;
        flowTag.key = QStringLiteral("flow");
        flowTag.label = tr("Laminar flow");
        flowTag.kind = P::Physics;
        flowTag.defaultValue = QJsonArray{QStringLiteral("spf")};
        flowTag.tooltip = tr("The laminar flow whose velocity carries the heat");
        flowTag.showIf = QStringLiteral("velocity=flow");
        add({QStringLiteral("heat/fluid"), tr("Fluid"), QStringLiteral("ht"), QStringLiteral("domainfeature"), Level::Domain,
             {selectionProp(none), source,
              shownIf(spatial(QStringLiteral("k"), tr("Thermal conductivity k"), QStringLiteral("W/(m*K)"), QStringLiteral("0.0257[W/(m*K)]")),
                      QStringLiteral("source=user")),
              shownIf(spatial(QStringLiteral("rho"), tr("Density ρ"), QStringLiteral("kg/m^3"), QStringLiteral("1.204[kg/m^3]")),
                      QStringLiteral("source=user")),
              shownIf(spatial(QStringLiteral("Cp"), tr("Heat capacity Cp"), QStringLiteral("J/(kg*K)"), QStringLiteral("1005[J/(kg*K)]")),
                      QStringLiteral("source=user")),
              choice(QStringLiteral("velocity"), tr("Velocity"), {QStringLiteral("flow"), QStringLiteral("user")},
                     {tr("A laminar flow's"), tr("User defined")}, QStringLiteral("flow")),
              flowTag,
              shownIf(spatial(QStringLiteral("Prt"), tr("Turbulent Prandtl number Prt"), QString(), QStringLiteral("0.85"),
                              tr("A turbulent flow's (k-ε's): its eddies conduct Cp µt/Prt (ht.kt), and the thermal law of the "
                                 "wall takes it (air 0.85)")),
                      QStringLiteral("velocity=flow")),
              shownIf(spatial(QStringLiteral("ux"), tr("Velocity ux"), QStringLiteral("m/s"), QStringLiteral("0[m/s]")), QStringLiteral("velocity=user")),
              shownIf(spatial(QStringLiteral("uy"), tr("Velocity uy"), QStringLiteral("m/s"), QStringLiteral("0[m/s]")), QStringLiteral("velocity=user")),
              inSpaces(shownIf(spatial(QStringLiteral("uz"), tr("Velocity uz"), QStringLiteral("m/s"), QStringLiteral("0[m/s]")), QStringLiteral("velocity=user")),
                       Spaces::ThreeD)},
             {}, {}, false, false, QStringLiteral("fld"),
             tr("Heat a moving fluid carries as it conducts: ρ Cp (∂T/∂t + u·∇T) - ∇·(k ∇T) = Q, u a laminar flow's velocity (or as "
                "given) - streamline upwind stabilized (SUPG), so a flow fast against its conduction stays smooth. Its ρ and Cp "
                "needed at rest too. A turbulent flow's (k-ε) mean velocity, its eddies conducting too, k + Cp µt/Prt (ht.kt): on "
                "its walls ht.T its fluid's at δw, as its velocity is, the wall's own beyond the thermal law of the wall "
                "(Jayatilleke's), hw = ρ Cp uτ/T+ (ht.hw) - a Temperature there held beyond it, a Heat Flux's h in series with "
                "it, a heat flux given there taken in (the wall's own temperature ht.T + q/ht.hw). A solid beyond such a wall "
                "in the same heat transfer conducts to the wall's own temperature: the fluid's nodes on it twins of the "
                "solid's, the two hw apart (ht.T on the solid's side the wall's), a condition there the solid's (a temperature "
                "held there the wall's own). A pipe's Nusselt number Gnielinski's within "
                "3 %, a steel tube's round it too.")});
    }
    add({QStringLiteral("heat/init"), tr("Initial Values"), QStringLiteral("ht"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(), spatial(QStringLiteral("T0"), tr("Temperature T"), QStringLiteral("K"), QStringLiteral("293.15[K]"),
                                   tr("Of x and y: where a study in time starts, and Newton's first guess"))},
         {}, {}, false, false, QStringLiteral("init"), tr("The temperature at the start.")});
    add({QStringLiteral("heat/radiation"), tr("Surface-to-Ambient Radiation"), QStringLiteral("ht"), QStringLiteral("boundaryfeature"),
         Level::Boundary,
         {selectionProp(none), spatial(QStringLiteral("epsilon"), tr("Surface emissivity ε"), QString(), QStringLiteral("0.9")),
          spatial(QStringLiteral("Tamb"), tr("Ambient temperature"), QStringLiteral("K"), QStringLiteral("293.15[K]"))},
         {}, {}, false, false, QStringLiteral("rad"),
         tr("Heat radiated to surroundings at Tamb: -n·q = εσ(Tamb⁴ - T⁴). It makes the problem nonlinear: solved by Newton's "
            "method.")});
    add({QStringLiteral("heat/source"), tr("Heat Source"), QStringLiteral("ht"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(none),
          choice(QStringLiteral("kind"), tr("Given as"), {QStringLiteral("density"), QStringLiteral("power")},
                 {tr("Power density"), tr("Total power")}, QStringLiteral("density")),
          shownIf(spatial(QStringLiteral("Q0"), tr("Heat source Q0"), QStringLiteral("W/m^3"), QStringLiteral("0")), QStringLiteral("kind=density")),
          shownIf(expr(QStringLiteral("P0"), tr("Power"), QStringLiteral("W"), QStringLiteral("1[W]"),
                       tr("Over its domains and the out-of-plane thickness")),
                  QStringLiteral("kind=power"))},
         {}, {}, false, false, QStringLiteral("hs"), QString()});
    add({QStringLiteral("heat/insulation"), tr("Thermal Insulation"), QStringLiteral("ht"), QStringLiteral("boundaryfeature"),
         Level::Boundary, {selectionProp()}, {}, {}, false, false, QStringLiteral("ins"),
         tr("No heat through the boundary: -n·q = 0. Where no other condition is.")});
    add({QStringLiteral("heat/temperature"), tr("Temperature"), QStringLiteral("ht"), QStringLiteral("temperature"), Level::Boundary,
         {selectionProp(none), spatial(QStringLiteral("T0"), tr("Temperature T0"), QStringLiteral("K"), QStringLiteral("293.15[K]"))},
         {}, {}, false, false, QStringLiteral("temp"), QString()});
    add({QStringLiteral("heat/flux"), tr("Heat Flux"), QStringLiteral("ht"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none),
          choice(QStringLiteral("kind"), tr("Flux"), {QStringLiteral("general"), QStringLiteral("convective")},
                 {tr("General inward flux"), tr("Convective: h (Text - T)")}, QStringLiteral("convective")),
          shownIf(spatial(QStringLiteral("q0"), tr("Inward heat flux q0"), QStringLiteral("W/m^2"), QStringLiteral("0")), QStringLiteral("kind=general")),
          shownIf(spatial(QStringLiteral("h"), tr("Heat transfer coefficient h"), QStringLiteral("W/(m^2*K)"), QStringLiteral("10[W/(m^2*K)]")),
                  QStringLiteral("kind=convective")),
          shownIf(spatial(QStringLiteral("Text"), tr("External temperature Text"), QStringLiteral("K"), QStringLiteral("293.15[K]")),
                  QStringLiteral("kind=convective"))},
         {}, {}, false, false, QStringLiteral("hf"), QString()});
    add({QStringLiteral("heat/linesource"), tr("Boundary Heat Source"), QStringLiteral("ht"), QStringLiteral("boundaryfeature"),
         Level::Boundary,
         {selectionProp(none), spatial(QStringLiteral("Qb"), tr("Heat source per area Qb"), QStringLiteral("W/m^2"), QStringLiteral("0"))},
         {}, {}, false, false, QStringLiteral("bhs"), tr("Heat made on a boundary: a thin heater.")});

    // Transport of diluted species.
    add({QStringLiteral("species"), tr("Transport of Diluted Species"), QStringLiteral("physics"), QStringLiteral("tds"), Level::Domain,
         {selectionProp(),
          choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")}, {tr("Linear"), tr("Quadratic")},
                 QStringLiteral("2"))},
         {QStringLiteral("species/transport"), QStringLiteral("species/init"), QStringLiteral("species/reaction"),
          QStringLiteral("species/noflux"), QStringLiteral("species/concentration"), QStringLiteral("species/flux")},
         {QStringLiteral("species/transport"), QStringLiteral("species/noflux"), QStringLiteral("species/init")}, false, false,
         QStringLiteral("tds"),
         tr("The concentration c of a species diluted in a solvent or a gas, diffusing and carried by a flow: ∂c/∂t + u·∇c - "
            "∇·(D ∇c) = R (at steady state without its first term). Its reactions R of c, of other physics' fields - an "
            "Arrhenius rate of ht.T. A boundary with no condition passes no diffusive flux - a wall, or where a flow carries "
            "it out.")});
    {
        P flowTag;
        flowTag.key = QStringLiteral("flow");
        flowTag.label = tr("Laminar flow");
        flowTag.kind = P::Physics;
        flowTag.defaultValue = QJsonArray{QStringLiteral("spf")};
        flowTag.tooltip = tr("The laminar flow whose velocity carries the species");
        flowTag.showIf = QStringLiteral("velocity=flow");
        add({QStringLiteral("species/transport"), tr("Transport Properties"), QStringLiteral("tds"), QStringLiteral("domainfeature"), Level::Domain,
             {selectionProp(), spatial(QStringLiteral("D"), tr("Diffusion coefficient D"), QStringLiteral("m^2/s"), QStringLiteral("1e-9[m^2/s]"),
                                       tr("Of c, x and y and other physics' fields (a gas's some 1e-5 m²/s, a liquid's some 1e-9)")),
              choice(QStringLiteral("velocity"), tr("Velocity"), {QStringLiteral("none"), QStringLiteral("flow"), QStringLiteral("user")},
                     {tr("None (diffusion alone)"), tr("A laminar flow's"), tr("User defined")}, QStringLiteral("none")),
              flowTag,
              shownIf(spatial(QStringLiteral("Sct"), tr("Turbulent Schmidt number Sct"), QString(), QStringLiteral("0.7"),
                              tr("A turbulent flow's (k-ε's): its eddies diffuse µt/(ρ Sct) (tds.Dt), and the law of the wall "
                                 "takes it")),
                      QStringLiteral("velocity=flow")),
              shownIf(spatial(QStringLiteral("ux"), tr("Velocity ux"), QStringLiteral("m/s"), QStringLiteral("0[m/s]")), QStringLiteral("velocity=user")),
              shownIf(spatial(QStringLiteral("uy"), tr("Velocity uy"), QStringLiteral("m/s"), QStringLiteral("0[m/s]")), QStringLiteral("velocity=user"))},
             {}, {}, false, false, QStringLiteral("tp"),
             tr("The diffusive flux -D ∇c on its domains, and the velocity that carries c: a laminar flow's (or as given) - "
                "streamline upwind stabilized (SUPG), so a flow fast against its diffusion stays smooth. A turbulent flow's "
                "(k-ε) mean velocity, its eddies diffusing too, D + µt/(ρ Sct) (tds.Dt): on its walls tds.c its fluid's at δw, as "
                "its velocity is, the wall's own beyond the law of the wall (Jayatilleke's of the Schmidt number ν/D for "
                "the Prandtl number), km = uτ/c+ (tds.km) - a Concentration there held beyond it, a Flux's mass transfer "
                "coefficient in series with it, a flux given there taken in.")});
    }
    add({QStringLiteral("species/init"), tr("Initial Values"), QStringLiteral("tds"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(), spatial(QStringLiteral("c0"), tr("Concentration c"), QStringLiteral("mol/m^3"), QStringLiteral("0[mol/m^3]"),
                                   tr("Of x and y: where a study in time starts, and Newton's first guess"))},
         {}, {}, false, false, QStringLiteral("init"), tr("The concentration at the start.")});
    add({QStringLiteral("species/reaction"), tr("Reactions"), QStringLiteral("tds"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(none),
          spatial(QStringLiteral("R"), tr("Rate R"), QStringLiteral("mol/(m^3*s)"), QStringLiteral("0[mol/(m^3*s)]"),
                  tr("What is made (consumed: below nought) per volume and time - of tds.c too: a first-order one -k*tds.c, an "
                     "Arrhenius one -A*exp(-Ea/(R_const*ht.T))*tds.c; one reading c solved by Newton's method"))},
         {}, {}, false, false, QStringLiteral("reac"), tr("The species made or consumed on its domains; reactions on several add.")});
    add({QStringLiteral("species/noflux"), tr("No Flux"), QStringLiteral("tds"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp()}, {}, {}, false, false, QStringLiteral("nflx"),
         tr("No diffusive flux through the boundary: -n·(-D ∇c) = 0 - a wall, an outlet the flow carries c out by. Where no "
            "other condition is.")});
    add({QStringLiteral("species/concentration"), tr("Concentration"), QStringLiteral("tds"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none), spatial(QStringLiteral("c0"), tr("Concentration c0"), QStringLiteral("mol/m^3"), QStringLiteral("1[mol/m^3]"))},
         {}, {}, false, false, QStringLiteral("conc"), tr("The concentration held: an inlet's, a surface a reaction keeps at nought.")});
    add({QStringLiteral("species/flux"), tr("Flux"), QStringLiteral("tds"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none),
          choice(QStringLiteral("kind"), tr("Flux"), {QStringLiteral("general"), QStringLiteral("masstransfer")},
                 {tr("General inward flux"), tr("Mass transfer: kc (cb - c)")}, QStringLiteral("general")),
          shownIf(spatial(QStringLiteral("N0"), tr("Inward flux N0"), QStringLiteral("mol/(m^2*s)"), QStringLiteral("0[mol/(m^2*s)]")),
                  QStringLiteral("kind=general")),
          shownIf(spatial(QStringLiteral("kc"), tr("Mass transfer coefficient kc"), QStringLiteral("m/s"), QStringLiteral("1e-3[m/s]")),
                  QStringLiteral("kind=masstransfer")),
          shownIf(spatial(QStringLiteral("cb"), tr("Bulk concentration cb"), QStringLiteral("mol/m^3"), QStringLiteral("0[mol/m^3]")),
                  QStringLiteral("kind=masstransfer"))},
         {}, {}, false, false, QStringLiteral("flx"),
         tr("A flux into the domain: given (mol/(m²s)), or exchanged with a bulk concentration beyond, kc (cb - c) - a surface "
            "reaction's -k c as kc k, cb 0.")});

    // Solid mechanics.
    add({QStringLiteral("solid"), tr("Solid Mechanics"), QStringLiteral("physics"), QStringLiteral("solid"), Level::Domain,
         {selectionProp(),
          inSpaces(choice(QStringLiteral("model"), tr("2D approximation"), {QStringLiteral("planestrain"), QStringLiteral("planestress")},
                          {tr("Plane strain (long in z: no strain out of the plane)"), tr("Plane stress (thin in z: no stress out of the plane)")},
                          QStringLiteral("planestrain")),
                   Spaces::TwoD),
          choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")}, {tr("Linear"), tr("Quadratic")},
                 QStringLiteral("2"),
                 tr("Linear elements lock where a thin part bends - too stiff: a bridge 1 µm thick on elements of 0.5 µm moved 40 % "
                    "short of the quadratic ones' (5 % on elements a quarter that size)")),
          inSpaces(choice(QStringLiteral("time"), tr("In time"), {QStringLiteral("static"), QStringLiteral("dynamic")},
                          {tr("Quasi-static: at rest at each time"), tr("Dynamic: its inertia, ρ ∂²u/∂t²")}, QStringLiteral("static"),
                          tr("In a Time Dependent step: at rest at each time under its loads then (a thermal stress), or moving - "
                             "M ü + (αdM M + βdK K) u̇ + K u = F, from rest at its first time, its velocity solid.ut, solid.vt "
                             "and kinetic energy solid.Wk; its density needed, a loss factor η left out")),
                   Spaces::TwoD),
          inSpaces(flag(QStringLiteral("large"), tr("Large deformation"), false,
                        tr("Geometric nonlinearity: the Green-Lagrange strain, Saint Venant-Kirchhoff's stress of it, by Newton's "
                           "method in load steps - large rotations and stretches (its loads dead: the body at rest's area and "
                           "normal). At rest; its frequency response and modes about where it is at rest")),
                   Spaces::ThreeD),
          inSpaces(shownIf(choice(QStringLiteral("hyperelastic"), tr("Material"), {QStringLiteral("svk"), QStringLiteral("neohookean")},
                                  {tr("Saint Venant-Kirchhoff (its linear material of the Green-Lagrange strain)"),
                                   tr("Neo-Hookean, compressible (of its E and ν; rubber, large strains)")},
                                  QStringLiteral("svk"),
                                  tr("Neo-Hookean: ψ = µ/2 (I1 - 3) - µ ln J + λ/2 (ln J)², λ and µ of its E and ν - stiffening in "
                                     "compression where Saint Venant-Kirchhoff's softens")),
                           QStringLiteral("large=true")),
                   Spaces::ThreeD)},
         {QStringLiteral("solid/elastic"), QStringLiteral("solid/free"), QStringLiteral("solid/fixed"), QStringLiteral("solid/displacement"),
          QStringLiteral("solid/roller"), QStringLiteral("solid/load"), QStringLiteral("solid/bodyload"), QStringLiteral("solid/piezo"),
          QStringLiteral("solid/damping"), QStringLiteral("solid/contact"), QStringLiteral("solid/esforce")},
         {QStringLiteral("solid/elastic"), QStringLiteral("solid/free")}, false, false, QStringLiteral("solid"),
         tr("The displacement (u, v) of a linear elastic solid: -∇·σ = f, σ = D (ε - ε0), ε0 a thermal strain. In the plane, "
            "in plane strain or plane stress; about an axis, axisymmetric (the component's space); in 3D (u, v, w) on prisms, "
            "order 2 for bending (a linear prism locks). Its natural frequencies in an Eigenfrequency step, its response in a "
            "Frequency Domain step - its density ρ its mass; in the plane its motion in time too (In time: Dynamic).")});
    add({QStringLiteral("solid/elastic"), tr("Linear Elastic Material"), QStringLiteral("solid"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(), source,
          shownIf(choice(QStringLiteral("anisotropy"), tr("Anisotropy"), {QStringLiteral("isotropic"), QStringLiteral("anisotropic")},
                         {tr("Isotropic (E, ν)"), tr("Anisotropic (Cij)")}, QStringLiteral("isotropic"),
                         tr("In the model's axes; a material's stiffness Cij is its crystal's, turned by its orientation")),
                  QStringLiteral("source=user")),
          shownIf(spatial(QStringLiteral("E"), tr("Young's modulus E"), QStringLiteral("Pa"), QStringLiteral("200[GPa]")),
                  QStringLiteral("source=user&anisotropy=isotropic")),
          shownIf(spatial(QStringLiteral("nu"), tr("Poisson's ratio ν"), QString(), QStringLiteral("0.3")), QStringLiteral("source=user&anisotropy=isotropic")),
          shownIf(text(QStringLiteral("C"), tr("Stiffness Cij"), QStringLiteral("C11=165.7[GPa]; C12=63.9[GPa]; C13=63.9[GPa]; C22=165.7[GPa]; C23=63.9[GPa]; C33=165.7[GPa]; C44=79.6[GPa]; C55=79.6[GPa]; C66=79.6[GPa]"),
                       tr("Voigt's, the model's axes (xx, yy, zz, yz, xz, xy), entries split by ';' - silicon's along its cube's axes "
                          "by default. In 3D all 21 of a triclinic crystal's may be named (C14, C15...)")),
                  QStringLiteral("source=user&anisotropy=anisotropic")),
          shownIf(spatial(QStringLiteral("rho"), tr("Density ρ"), QStringLiteral("kg/m^3"), QStringLiteral("7850[kg/m^3]"),
                          tr("Its mass: an Eigenfrequency or a Frequency Domain step's")),
                  QStringLiteral("source=user")),
          flag(QStringLiteral("thermal"), tr("Thermal expansion"), false, tr("A strain α (T - Tref), T from a heat physics or as given")),
          shownIf(spatial(QStringLiteral("alpha"), tr("Coefficient of thermal expansion α"), QStringLiteral("1/K"), QStringLiteral("1e-5[1/K]"),
                          tr("One, or a tensor: x; y; z (or six, symmetric)")),
                  QStringLiteral("source=user")),
          shownIf(spatial(QStringLiteral("T"), tr("Temperature"), QStringLiteral("K"), QStringLiteral("T"),
                          tr("An expression: T (a heat physics' field), ht.T, or a value")),
                  QStringLiteral("thermal=true")),
          shownIf(spatial(QStringLiteral("Tref"), tr("Strain-free temperature Tref"), QStringLiteral("K"), QStringLiteral("293.15[K]")),
                  QStringLiteral("thermal=true")),
          inSpaces(flag(QStringLiteral("plastic"), tr("Plasticity"), false,
                        tr("von Mises (J2) plasticity, isotropic hardening linear: past its yield stress it flows, the strain it "
                           "keeps solid.epeq - small strain, an isotropic material, in load steps of a tenth, each solve from rest "
                           "(loading alone: unloading and cycles not followed)")),
                   Spaces::ThreeD),
          inSpaces(shownIf(expr(QStringLiteral("sigmay"), tr("Yield stress σy"), QStringLiteral("Pa"), QStringLiteral("250[MPa]")),
                           QStringLiteral("plastic=true")),
                   Spaces::ThreeD),
          inSpaces(shownIf(expr(QStringLiteral("Et"), tr("Tangent modulus Et"), QStringLiteral("Pa"), QStringLiteral("0[Pa]"),
                                tr("The stress-strain curve's slope past yield, uniaxial (0: perfectly plastic); less than E")),
                           QStringLiteral("plastic=true")),
                   Spaces::ThreeD)},
         {}, {}, false, false, QStringLiteral("lemm"),
         tr("Hooke's law on its domains: E and ν (and α) from their material or as given - or an anisotropic crystal's stiffness "
            "Cij (silicon's cubic one, lithium niobate's trigonal one), turned by its orientation: plane strain takes its xx, yy, "
            "xy part, plane stress what is left with no stress out of the plane.")});
    {
        P es;
        es.key = QStringLiteral("es");
        es.label = tr("Electrostatics");
        es.kind = P::Physics;
        es.defaultValue = QJsonArray{QStringLiteral("es")};
        es.tooltip = tr("The electrostatics whose field it feels and whose charge its strain makes");
        add({QStringLiteral("solid/piezo"), tr("Piezoelectric Effect"), QStringLiteral("solid"), QStringLiteral("domainfeature"), Level::Domain,
             {selectionProp(none), es, source,
              shownIf(text(QStringLiteral("e"), tr("Piezoelectric stress constants eij"), QStringLiteral("e33=1.3[C/m^2]"),
                           tr("C/m², Voigt's, the model's axes: e15=3.7[C/m^2]; e22=2.4[C/m^2]; ... (the material's, turned, when it "
                              "is from the material)")),
                      QStringLiteral("source=user"))},
             {}, {}, false, false, QStringLiteral("pze"),
             tr("A piezoelectric solid, its stress and charge in one: σ = C S - eᵀ E, D = εS E + e S - the solid's stiffness the "
                "one at a constant field, the electrostatics' permittivity the clamped one (εS). The two physics solved in turn "
                "till they agree, at rest; in plane strain or about an axis. Its terminals' capacitance es.C11 the clamped one; "
                "es.Q_<name> over its voltage, the free one. In a Frequency Domain step, above 0, the two solved as one with the "
                "solid's mass and damping (a resonator's resonance and antiresonance): the potential complex, es.V_im and "
                "es.Ex_im its imaginary parts, each terminal's current es.I_<name> = jω Q and admittance es.Y_<name> = I / V, "
                "with their _im parts.")});
    }
    {
        P es;
        es.key = QStringLiteral("es");
        es.label = tr("Electrostatics");
        es.kind = P::Physics;
        es.defaultValue = QJsonArray{QStringLiteral("es")};
        es.tooltip = tr("The electrostatics whose field pulls on these boundaries, and whose gap moves with the solid");
        add({QStringLiteral("solid/esforce"), tr("Electrostatic Force"), QStringLiteral("solid"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp(none), es}, {}, {}, false, false, QStringLiteral("esf"),
             tr("An electrostatics' field pulling on the solid's boundaries chosen - Maxwell's stress, ε (E E - |E|²/2 I), on each "
                "side - and its gap moving with the solid: the electrostatics solved where the solid has put its boundaries, the "
                "air between them stretched to follow. The two solved in turn till they agree, at rest: a MEMS actuator's "
                "travel, a capacitive switch's or varactor's capacitance at its voltage (es.C11, es.Q_<name>), the force "
                "solid.Fesx, solid.Fesy (about an axis solid.Fesz). Its field is shown where its air was: at each point, the "
                "field where that air has gone (beside the solid, at its boundary as it is now); integrals and averages over its "
                "domains are over the air as it is now (of another physics there, solved where the air was drawn: over it as "
                "drawn). Past its pull-in voltage the gap closes: refused, so said. Within a few tenths of a percent of it the two solved in turn come slowly to where they balance and may then run away from "
                "it (refused alike): a looser tolerance stops them there. The air's sides that are straight along x "
                "or y slide along themselves; its other sides, and corners, hold. A dielectric of the electrostatics other than "
                "air that does not touch the solid (a film on the far electrode) is held where it is drawn; one beside it moves "
                "with the air, as a fluid would (said in the log). At a corner of a dielectric the field is singular and the "
                "pull converges slowly with the elements there: a slab drawn into a capacitor came 8 % short on elements a tenth "
                "of its gap, 0.6 % with a Size at its corners' points a thousandth of it - refine at them. In plane strain, "
                "plane stress or about an axis; at rest alone (a Frequency Domain or Eigenfrequency step's solid does not feel "
                "it).")});
    }
    add({QStringLiteral("solid/free"), tr("Free"), QStringLiteral("solid"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp()}, {}, {}, false, false, QStringLiteral("free"), tr("No load, no constraint: where no other condition is.")});
    add({QStringLiteral("solid/fixed"), tr("Fixed Constraint"), QStringLiteral("solid"), QStringLiteral("ground"), Level::Boundary,
         {selectionProp(none)}, {}, {}, false, false, QStringLiteral("fix"), tr("u = v = 0.")});
    add({QStringLiteral("solid/displacement"), tr("Prescribed Displacement"), QStringLiteral("solid"), QStringLiteral("boundaryfeature"),
         Level::Boundary,
         {selectionProp(none), flag(QStringLiteral("x"), tr("Prescribed in x (r)"), true),
          shownIf(spatial(QStringLiteral("u0"), tr("Displacement u0"), QStringLiteral("m"), QStringLiteral("0[m]")), QStringLiteral("x=true")),
          flag(QStringLiteral("y"), tr("Prescribed in y (z)"), true),
          shownIf(spatial(QStringLiteral("v0"), tr("Displacement v0"), QStringLiteral("m"), QStringLiteral("0[m]")), QStringLiteral("y=true")),
          inSpaces(flag(QStringLiteral("z"), tr("Prescribed in z"), true), Spaces::ThreeD),
          inSpaces(shownIf(spatial(QStringLiteral("w0"), tr("Displacement w0"), QStringLiteral("m"), QStringLiteral("0[m]")), QStringLiteral("z=true")),
                   Spaces::ThreeD)},
         {}, {}, false, false, QStringLiteral("disp"), tr("A displacement given, in x, in y (and in z in 3D) or each: of x, y (z) and t.")});
    add({QStringLiteral("solid/roller"), tr("Roller"), QStringLiteral("solid"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none)}, {}, {}, false, false, QStringLiteral("rol"),
         tr("No displacement across the boundary, free along it: a symmetry plane.")});
    add({QStringLiteral("solid/load"), tr("Boundary Load"), QStringLiteral("solid"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none),
          choice(QStringLiteral("kind"), tr("Load"), {QStringLiteral("force"), QStringLiteral("pressure")},
                 {tr("Force per area (Fx, Fy)"), tr("Pressure (pushing in)")}, QStringLiteral("force")),
          shownIf(spatial(QStringLiteral("Fx"), tr("Fx"), QStringLiteral("N/m^2"), QStringLiteral("0[N/m^2]")), QStringLiteral("kind=force")),
          shownIf(spatial(QStringLiteral("Fy"), tr("Fy"), QStringLiteral("N/m^2"), QStringLiteral("0[N/m^2]")), QStringLiteral("kind=force")),
          inSpaces(shownIf(spatial(QStringLiteral("Fz"), tr("Fz"), QStringLiteral("N/m^2"), QStringLiteral("0[N/m^2]")), QStringLiteral("kind=force")),
                   Spaces::ThreeD),
          shownIf(spatial(QStringLiteral("p"), tr("Pressure p"), QStringLiteral("Pa"), QStringLiteral("0[Pa]")), QStringLiteral("kind=pressure"))},
         {}, {}, false, false, QStringLiteral("bndl"), tr("A force on the boundary, per area (per length times the thickness). Another physics' field in it is read on "
                                                                                   "the solid's side of the boundary.")});
    add({QStringLiteral("solid/bodyload"), tr("Body Load"), QStringLiteral("solid"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(none), spatial(QStringLiteral("fx"), tr("fx"), QStringLiteral("N/m^3"), QStringLiteral("0[N/m^3]")),
          spatial(QStringLiteral("fy"), tr("fy"), QStringLiteral("N/m^3"), QStringLiteral("0[N/m^3]"),
                  tr("Its weight: -rho*g_const, with rho a parameter or a value")),
          inSpaces(spatial(QStringLiteral("fz"), tr("fz"), QStringLiteral("N/m^3"), QStringLiteral("0[N/m^3]"),
                           tr("A 3D model's weight is along -z: -rho*g_const")),
                   Spaces::ThreeD)},
         {}, {}, false, false, QStringLiteral("bl"), tr("A force per volume: weight, an inertial force.")});
    add({QStringLiteral("solid/contact"), tr("Contact"), QStringLiteral("solid"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none),
          expr(QStringLiteral("penalty"), tr("Penalty factor"), QString(), QStringLiteral("100"),
               tr("Its stiffness: this times the largest Young's modulus over the faces' size - larger, less interpenetration "
                  "(solid.gapmin) and a stiffer system")),
          expr(QStringLiteral("search"), tr("Search distance"), QStringLiteral("m"), QString(),
               tr("How far apart faces are paired (empty: a twentieth of the model's largest side)"))},
         {}, {}, false, false, QStringLiteral("cnt"),
         tr("Frictionless contact between the faces chosen: each face of one domain against the faces of another that face "
            "it, pushing them apart where they would pass into each other - by a penalty, the pairs found at rest (small "
            "sliding). At rest, and in large deformation; solid.Fn its force.")});
    add({QStringLiteral("solid/damping"), tr("Damping"), QStringLiteral("solid"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(none),
          choice(QStringLiteral("kind"), tr("Damping"), {QStringLiteral("loss"), QStringLiteral("rayleigh")},
                 {tr("Loss factor: the stiffness E (1 + jη)"), tr("Rayleigh: αdM + βdK")}, QStringLiteral("loss")),
          shownIf(expr(QStringLiteral("eta"), tr("Loss factor η"), QString(), QStringLiteral("0.01"),
                       tr("Of a resonance, 1/Q: its half-power width over its frequency")),
                  QStringLiteral("kind=loss")),
          shownIf(expr(QStringLiteral("alphadM"), tr("Mass damping αdM"), QStringLiteral("1/s"), QStringLiteral("0[1/s]")), QStringLiteral("kind=rayleigh")),
          shownIf(expr(QStringLiteral("betadK"), tr("Stiffness damping βdK"), QStringLiteral("s"), QStringLiteral("0[s]")), QStringLiteral("kind=rayleigh"))},
         {}, {}, false, false, QStringLiteral("dmp"),
         tr("A solid's damping in a Frequency Domain step: (K (1 + jη) + jω (αdM M + βdK K) - ω² M) u = F; in time, its "
            "inertia taken, Rayleigh's (αdM M + βdK K) u̇ (a loss factor is the frequency domain's). At rest and in its "
            "eigenfrequencies it does nothing.")});

    // Pressure acoustics.
    add({QStringLiteral("acoustics"), tr("Pressure Acoustics"), QStringLiteral("physics"), QStringLiteral("acpr"), Level::Domain,
         {selectionProp(),
          choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")}, {tr("Linear"), tr("Quadratic")},
                 QStringLiteral("2"))},
         {QStringLiteral("acoustics/model"), QStringLiteral("acoustics/hard"), QStringLiteral("acoustics/soft"), QStringLiteral("acoustics/pressure"),
          QStringLiteral("acoustics/velocity"), QStringLiteral("acoustics/impedance"), QStringLiteral("acoustics/radiation"),
          QStringLiteral("acoustics/structure"), QStringLiteral("acoustics/init")},
         {QStringLiteral("acoustics/model"), QStringLiteral("acoustics/hard")}, false, false, QStringLiteral("acpr"),
         tr("The acoustic pressure p of sound in a fluid at each frequency of a Frequency Domain step: -∇·(∇p/ρ) - ω² p/(ρ c²) = 0, "
            "complex (acpr.p_im its imaginary part); in the plane, about an axis or in 3D. Its velocity v = -∇p/(jωρ) (acpr.vx, acpr.vy), "
            "its intensity, its sound pressure level acpr.Lp. With an Acoustic-Structure Boundary a solid's response and its sound "
            "solved as one. In 3D an Eigenfrequency step finds its cavity's modes. In 2D a Time Dependent step solves the wave "
            "equation, (1/(ρ c²)) ∂²p/∂t² - ∇·(∇p/ρ) = 0, from its Initial Values, the fluid at rest: p, its rate acpr.pt, its "
            "velocity -∇(∫ p dt)/ρ, its energy acpr.W (the implicit midpoint rule keeps it; BDF damps a wave a little).")});
    add({QStringLiteral("acoustics/model"), tr("Pressure Acoustics Model"), QStringLiteral("acpr"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(), source,
          shownIf(spatial(QStringLiteral("rho"), tr("Density ρ"), QStringLiteral("kg/m^3"), QStringLiteral("1.204[kg/m^3]")), QStringLiteral("source=user")),
          shownIf(spatial(QStringLiteral("cs"), tr("Speed of sound c"), QStringLiteral("m/s"), QStringLiteral("343.2[m/s]")), QStringLiteral("source=user")),
          spatial(QStringLiteral("eta"), tr("Loss factor η"), QString(), QStringLiteral("0"),
                  tr("Its bulk modulus ρ c² (1 + jη): a wave's amplitude e^{-πη} of itself a wavelength on (η small)"))},
         {}, {}, false, false, QStringLiteral("pam"), tr("ρ and c of its domains, from their material or as given, and a loss.")});
    add({QStringLiteral("acoustics/init"), tr("Initial Values"), QStringLiteral("acpr"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(), spatial(QStringLiteral("p0"), tr("Pressure p"), QStringLiteral("Pa"), QStringLiteral("0[Pa]"),
                                   tr("Of x and y: where a study in time starts (2D), the fluid at rest"))},
         {}, {}, false, false, QStringLiteral("init"), tr("The pressure at the start of a study in time, the fluid at rest.")});
    add({QStringLiteral("acoustics/hard"), tr("Sound Hard Boundary (Wall)"), QStringLiteral("acpr"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp()}, {}, {}, false, false, QStringLiteral("shb"),
         tr("A rigid wall, no velocity across it: ∂p/∂n = 0. Where no other condition is.")});
    add({QStringLiteral("acoustics/soft"), tr("Sound Soft Boundary"), QStringLiteral("acpr"), QStringLiteral("ground"), Level::Boundary,
         {selectionProp(none)}, {}, {}, false, false, QStringLiteral("ssb"), tr("p = 0: a pressure release, water's free surface.")});
    add({QStringLiteral("acoustics/pressure"), tr("Pressure"), QStringLiteral("acpr"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none), spatial(QStringLiteral("p0"), tr("Pressure p0"), QStringLiteral("Pa"), QStringLiteral("1[Pa]"))},
         {}, {}, false, false, QStringLiteral("pr"), tr("p = p0, its amplitude (in time p0 of t).")});
    add({QStringLiteral("acoustics/velocity"), tr("Normal Velocity"), QStringLiteral("acpr"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none), spatial(QStringLiteral("vn"), tr("Normal velocity vn (inward)"), QStringLiteral("m/s"), QStringLiteral("1[mm/s]"))},
         {}, {}, false, false, QStringLiteral("nvel"),
         tr("The fluid's velocity across the boundary into its domain, its amplitude - a piston, a loudspeaker's cone: (1/ρ) ∂p/∂n "
            "= jω vn, n out of the domain. In time vn of t: (1/ρ) ∂p/∂n = ∂vn/∂t.")});
    add({QStringLiteral("acoustics/impedance"), tr("Impedance"), QStringLiteral("acpr"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none), spatial(QStringLiteral("Z"), tr("Impedance Z"), QStringLiteral("Pa*s/m"), QStringLiteral("413.2[Pa*s/m]")),
          spatial(QStringLiteral("Zim"), tr("Its imaginary part"), QStringLiteral("Pa*s/m"), QStringLiteral("0[Pa*s/m]"),
                  tr("A mass's positive, a stiffness's negative (e^{jωt})"))},
         {}, {}, false, false, QStringLiteral("imp"),
         tr("p = Z v·n, v·n out of the domain: an absorber, a duct's end. Its fluid's ρ c (air's 413 Pa·s/m) takes a plane wave "
            "coming straight at it whole; another Z reflects (Z - ρc)/(Z + ρc) of it. In time Z real (its imaginary part left out).")});
    add({QStringLiteral("acoustics/radiation"), tr("Radiation"), QStringLiteral("acpr"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none),
          choice(QStringLiteral("wave"), tr("Waves going out"), {QStringLiteral("plane"), QStringLiteral("cylindrical"), QStringLiteral("spherical")},
                 {tr("Plane, along the normal"), tr("Cylindrical, from a centre (in the plane; in 3D from a vertical axis through it)"),
                  tr("Spherical, from a centre (about an axis: on it)")},
                 QStringLiteral("plane")),
          shownIf(pair(QStringLiteral("center"), tr("Centre"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0"),
                       tr("Where the waves come from, in the geometry's unit")),
                  QStringLiteral("wave!=plane")),
          inSpaces(shownIf(expr(QStringLiteral("cz"), tr("Centre's z"), QStringLiteral("length"), QStringLiteral("0"),
                                tr("A 3D model's spherical waves' centre's height, in the geometry's unit")),
                           QStringLiteral("wave=spherical")),
                   Spaces::ThreeD),
          shownIf(spatial(QStringLiteral("pin"), tr("Incident pressure pin"), QStringLiteral("Pa"), QStringLiteral("0[Pa]"),
                          tr("A plane wave coming in along the inward normal: its amplitude here")),
                  QStringLiteral("wave=plane"))},
         {}, {}, false, false, QStringLiteral("rad"),
         tr("The waves go out unreflected: ∂p/∂n = -jk p for a plane wave along n; -(jk + 1/r) p along r for a spherical one, a "
            "pulsating sphere's exactly; -(jk + 1/2r) p for a cylindrical one, far from its source. A plane wave comes in too "
            "where pin is given (in time pin of t, the wave's pressure here). In 3D cylindrical waves come from the vertical axis "
            "through the centre.")});
    add({QStringLiteral("acoustics/structure"), tr("Acoustic-Structure Boundary"), QStringLiteral("acpr"), QStringLiteral("boundaryfeature"),
         Level::Boundary,
         {selectionProp(none), text(QStringLiteral("solid"), tr("Solid"), QStringLiteral("solid"), tr("The tag of the Solid Mechanics across it"))},
         {}, {}, false, false, QStringLiteral("asb"),
         tr("Between its fluid and a solid: the solid pushed by -p n, the fluid by the solid's acceleration, (1/ρ) ∂p/∂n = ω² u·n "
            "(n out of the solid). In a Frequency Domain step the two solved as one (a piezoelectric solid's electrostatics with "
            "them); the solid not solved with it, a hard wall - in a 3D cavity's modes and in time too.")});

    // Laminar flow.
    add({QStringLiteral("flow"), tr("Laminar Flow"), QStringLiteral("physics"), QStringLiteral("flow"), Level::Domain,
         {selectionProp(),
          flag(QStringLiteral("inertia"), tr("Inertia (Navier-Stokes)"), true,
               tr("Its inertial term ρ(u·∇)u: off, Stokes (creeping) flow - slow, viscous, linear")),
          inSpaces(choice(QStringLiteral("turbulence"), tr("Turbulence model"), {QStringLiteral("none"), QStringLiteral("kepsilon")},
                          {tr("None (laminar)"), tr("k-ε, wall functions")}, QStringLiteral("none"),
                          tr("k-ε: the mean flow of a turbulent one (a Reynolds number of some thousands and more), its eddies' "
                             "viscosity µt = ρ Cµ k²/ε from their kinetic energy k and its dissipation ε - Launder and Spalding's "
                             "standard model and their wall functions: a wall's first cell in the log layer, the fluid slipping on "
                             "it against the log law's friction (no layer to mesh). Its walls δw from the mesh's, δw half the first "
                             "cell's height - keep δw+ = uτ δw/ν over 11 (30 to 300 best). A developed channel's wall shear is "
                             "under Dean's by k-ε's own 7 % and about 1 % for each percent of the half-height δw is: 0.87 of it at "
                             "δw 8 %, 0.89 at 4 %; a pipe's 0.88 of Blasius' at 8 %. In the plane and about an axis, at rest "
                             "(a stationary step); its walls on the flow's edge (no thin walls)")),
                   Spaces::TwoD),
          inSpaces(shownIf(integer(QStringLiteral("turns"), tr("Most turns"), 300,
                                   tr("The mean flow and k-ε solved in turn, each with the other's as it stands, by steps of "
                                      "pseudo-time (k and ε together by Newton's method), until both rest - a channel in 20")),
                           QStringLiteral("turbulence=kepsilon")),
                   Spaces::TwoD),
          inSpaces(shownIf(expr(QStringLiteral("turbtol"), tr("Turns' tolerance"), QString(), QStringLiteral("1e-4"),
                                tr("At rest when a turn moves the velocity, k and ε less than this of their largest")),
                           QStringLiteral("turbulence=kepsilon")),
                   Spaces::TwoD)},
         {QStringLiteral("flow/fluid"), QStringLiteral("flow/init"), QStringLiteral("flow/wall"), QStringLiteral("flow/inlet"),
          QStringLiteral("flow/outlet"), QStringLiteral("flow/symmetry"), QStringLiteral("flow/fan"), QStringLiteral("flow/force"),
          QStringLiteral("flow/porous")},
         {QStringLiteral("flow/fluid"), QStringLiteral("flow/wall"), QStringLiteral("flow/init")}, false, false, QStringLiteral("spf"),
         tr("The velocity (u, v) and pressure p of an incompressible Newtonian fluid: ρ(∂u/∂t + (u·∇)u) = -∇p + µ∇²u + F, ∇·u = 0 - "
            "on Taylor-Hood elements (the velocity quadratic, the pressure linear), by Newton's method; in the plane, about an "
            "axis, or in 3D (u, v, w) on prisms. Laminar unless its turbulence model is k-ε (in the plane and about an axis): "
            "air through a fan (a Reynolds number of 10⁴ and more) is turbulent, and the laminar flow there indicative. With "
            "k-ε also spf.k, spf.ep and spf.mut; its p then p + 2ρk/3. Heat Transfer's Fluid and a diluted species' "
            "Transport Properties take its velocity, and with k-ε its eddies' heat and species and its walls' wall functions.")});
    add({QStringLiteral("flow/fluid"), tr("Fluid Properties"), QStringLiteral("spf"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(), source,
          shownIf(spatial(QStringLiteral("rho"), tr("Density ρ"), QStringLiteral("kg/m^3"), QStringLiteral("1.204[kg/m^3]")),
                  QStringLiteral("source=user")),
          shownIf(spatial(QStringLiteral("mu"), tr("Dynamic viscosity µ"), QStringLiteral("Pa*s"), QStringLiteral("1.814e-5[Pa*s]"),
                          tr("Of the temperature too (ht.T): taken where it is, its gradient's own term left out")),
                  QStringLiteral("source=user"))},
         {}, {}, false, false, QStringLiteral("fp"),
         tr("ρ and µ on its domains, from their material or as given.")});
    add({QStringLiteral("flow/init"), tr("Initial Values"), QStringLiteral("spf"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(),
          spatial(QStringLiteral("u0"), tr("Velocity u (x)"), QStringLiteral("m/s"), QStringLiteral("0[m/s]")),
          spatial(QStringLiteral("v0"), tr("Velocity v (y)"), QStringLiteral("m/s"), QStringLiteral("0[m/s]")),
          inSpaces(spatial(QStringLiteral("w0"), tr("Velocity w (z)"), QStringLiteral("m/s"), QStringLiteral("0[m/s]")), Spaces::ThreeD),
          spatial(QStringLiteral("p0"), tr("Pressure p"), QStringLiteral("Pa"), QStringLiteral("0[Pa]")),
          inSpaces(spatial(QStringLiteral("k0"), tr("Turbulent kinetic energy k (k-ε)"), QStringLiteral("m^2/s^2"), QString(),
                           tr("Empty: 5 % turbulence of the largest speed its boundaries give (1 m/s if none), 1.5 (0.05 U)²")),
                   Spaces::TwoD),
          inSpaces(spatial(QStringLiteral("ep0"), tr("Its dissipation rate ε (k-ε)"), QStringLiteral("m^2/s^3"), QString(),
                           tr("Empty: its eddies' viscosity ten times the fluid's, ρ Cµ k²/(10 µ)")),
                   Spaces::TwoD)},
         {}, {}, false, false, QStringLiteral("init"),
         tr("The velocity and pressure (and a turbulent flow's k and ε) at the start: a study in time's, and Newton's first guess.")});
    add({QStringLiteral("flow/wall"), tr("Wall"), QStringLiteral("spf"), QStringLiteral("ground"), Level::Boundary,
         {selectionProp(),
          flag(QStringLiteral("moving"), tr("Moving wall"), false, tr("The wall moves along itself (a lid, a belt): the fluid on it moves with it")),
          shownIf(spatial(QStringLiteral("uw"), tr("Wall velocity uw (x)"), QStringLiteral("m/s"), QStringLiteral("0[m/s]")), QStringLiteral("moving=true")),
          shownIf(spatial(QStringLiteral("vw"), tr("Wall velocity vw (y)"), QStringLiteral("m/s"), QStringLiteral("0[m/s]")), QStringLiteral("moving=true")),
          inSpaces(shownIf(spatial(QStringLiteral("ww"), tr("Wall velocity ww (z)"), QStringLiteral("m/s"), QStringLiteral("0[m/s]")), QStringLiteral("moving=true")),
                   Spaces::ThreeD)},
         {}, {}, false, false, QStringLiteral("wall"),
         tr("No slip: the fluid at rest on it, or moving with it. Where no other condition is - on the boundaries of the flow; "
            "an interior boundary, the fluid on both sides, only where chosen by its number or object: a thin wall.")});
    add({QStringLiteral("flow/inlet"), tr("Inlet"), QStringLiteral("spf"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none),
          choice(QStringLiteral("kind"), tr("Given"), {QStringLiteral("normal"), QStringLiteral("velocity"), QStringLiteral("pressure")},
                 {tr("Normal inflow velocity U0"), tr("Velocity (u0, v0)"), tr("Pressure p0")}, QStringLiteral("normal")),
          shownIf(spatial(QStringLiteral("U0"), tr("Normal inflow velocity U0"), QStringLiteral("m/s"), QStringLiteral("0.1[m/s]"),
                          tr("Into the domain, along its normal: of x, y and t - a developed channel's parabola across a height H, 6*U*y*(H-y)/H^2 (U its mean)")),
                  QStringLiteral("kind=normal")),
          shownIf(spatial(QStringLiteral("u0"), tr("Velocity u0 (x)"), QStringLiteral("m/s"), QStringLiteral("0[m/s]")), QStringLiteral("kind=velocity")),
          shownIf(spatial(QStringLiteral("v0"), tr("Velocity v0 (y)"), QStringLiteral("m/s"), QStringLiteral("0[m/s]")), QStringLiteral("kind=velocity")),
          inSpaces(shownIf(spatial(QStringLiteral("w0"), tr("Velocity w0 (z)"), QStringLiteral("m/s"), QStringLiteral("0[m/s]")), QStringLiteral("kind=velocity")),
                   Spaces::ThreeD),
          shownIf(spatial(QStringLiteral("p0"), tr("Pressure p0"), QStringLiteral("Pa"), QStringLiteral("0[Pa]"),
                          tr("The total pressure of the fluid at rest outside, no viscous stress across it: where it comes in its "
                             "pressure ρ(u·n)²/2 less (Navier-Stokes'), the flow through it what the pressure makes")),
                  QStringLiteral("kind=pressure")),
          inSpaces(expr(QStringLiteral("IT"), tr("Turbulence intensity (k-ε)"), QString(), QStringLiteral("0.05"),
                        tr("A turbulent flow's: its velocity's fluctuations over its speed, k = 1.5 (IT |u|)²")),
                   Spaces::TwoD),
          inSpaces(expr(QStringLiteral("LT"), tr("Turbulence length scale (k-ε)"), QStringLiteral("m"), QStringLiteral("0.01[m]"),
                        tr("A turbulent flow's: its eddies' size, ε = Cµ^¾ k^1.5/LT - in a duct about 0.07 of its hydraulic diameter")),
                   Spaces::TwoD)},
         {}, {}, false, false, QStringLiteral("inl"),
         tr("Where the fluid comes in: at a velocity given, or a pressure (a turbulent flow's k and ε by its intensity and length "
            "scale). spf.Q_<tag> the flow in through it.")});
    add({QStringLiteral("flow/outlet"), tr("Outlet"), QStringLiteral("spf"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none), spatial(QStringLiteral("p0"), tr("Pressure p0"), QStringLiteral("Pa"), QStringLiteral("0[Pa]"))},
         {}, {}, false, false, QStringLiteral("out"),
         tr("Where the fluid leaves, at pressure p0, no viscous stress across it: µ ∂u/∂n - p n = -p0 n - a developed profile leaves "
            "undisturbed; where an eddy brings fluid back in through it, the energy it would bring taken out (ρ/2 (u·n) u: p0 "
            "its total pressure there). "
            "spf.Q_<tag> the flow out through it.")});
    add({QStringLiteral("flow/symmetry"), tr("Symmetry / Slip"), QStringLiteral("spf"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none)}, {}, {}, false, false, QStringLiteral("sym"),
         tr("No flow across it (u·n = 0), no shear along it: a line of symmetry, or a wall the fluid slips on.")});
    {
        P points;
        points.key = QStringLiteral("points");
        points.label = tr("Fan curve");
        points.kind = P::Rows;
        points.choiceLabels = {tr("Q (m³/s)"), tr("Δp (Pa)")};
        points.defaultValue = QJsonArray();
        points.tooltip = tr("Its datasheet's points: flow and pressure rise, the flow rising (numbers in m³/s and Pa, or with units) - "
                            "straight between, held beyond");
        points.showIf = QStringLiteral("curve=table");
        add({QStringLiteral("flow/fan"), tr("Fan"), QStringLiteral("spf"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp(none),
              pair(QStringLiteral("direction"), tr("Blows toward"), QString(), QStringLiteral("1"), QStringLiteral("0"),
                   tr("The direction it blows the air through the boundary (x, y); on the edge of the flow, in (an intake) or out "
                      "(an exhaust)")),
              inSpaces(expr(QStringLiteral("dirz"), tr("Blows toward, z"), QString(), QStringLiteral("0"), tr("A 3D model's direction's z")),
                       Spaces::ThreeD),
              choice(QStringLiteral("curve"), tr("Fan curve"), {QStringLiteral("linear"), QStringLiteral("table")},
                     {tr("Linear: Δp0 at no flow, none at Qmax"), tr("Points (Q, Δp)")}, QStringLiteral("linear")),
              shownIf(expr(QStringLiteral("dp0"), tr("Static pressure at no flow Δp0"), QStringLiteral("Pa"), QStringLiteral("50[Pa]")),
                      QStringLiteral("curve=linear")),
              shownIf(expr(QStringLiteral("Qmax"), tr("Free delivery Qmax"), QStringLiteral("m^3/s"), QStringLiteral("0.01[m^3/s]"),
                           tr("The flow with no pressure against it. A 2D model's flow is through its out-of-plane thickness")),
                      QStringLiteral("curve=linear")),
              points,
              expr(QStringLiteral("p0"), tr("Ambient pressure p0"), QStringLiteral("Pa"), QStringLiteral("0[Pa]"),
                   tr("On the edge of the flow: the pressure outside, the fan's other side"))},
             {}, {}, false, false, QStringLiteral("fan"),
             tr("A fan on a boundary: its pressure rise Δp(Q) by its curve, at the flow Q through it along its direction - inside the "
                "flow (an interior boundary: a fan in a duct) a jump of Δp across it, on its edge (an intake or exhaust fan) the "
                "pressure p0 ± Δp, the air drawn in from rest (its pressure ρ(u·n)²/2 less where it comes in). Q in m³/s: a 2D "
                "model's through its thickness, about an axis all round. Its operating point spf.Q_<tag> and spf.dp_<tag>.")});
    }
    add({QStringLiteral("flow/force"), tr("Volume Force"), QStringLiteral("spf"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(none), spatial(QStringLiteral("Fx"), tr("Fx"), QStringLiteral("N/m^3"), QStringLiteral("0[N/m^3]")),
          spatial(QStringLiteral("Fy"), tr("Fy"), QStringLiteral("N/m^3"), QStringLiteral("0[N/m^3]"),
                  tr("Its weight: -spf.rho*g_const; buoyancy about a reference T0 (Boussinesq's): spf.rho*g_const*beta*(ht.T - T0)")),
          inSpaces(spatial(QStringLiteral("Fz"), tr("Fz"), QStringLiteral("N/m^3"), QStringLiteral("0[N/m^3]"), tr("A 3D model's weight is along -z")),
                   Spaces::ThreeD)},
         {}, {}, false, false, QStringLiteral("vf"), tr("A force per volume on the fluid: its weight, buoyancy.")});
    add({QStringLiteral("flow/porous"), tr("Porous Matrix"), QStringLiteral("spf"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(none),
          spatial(QStringLiteral("epsilon"), tr("Porosity εp"), QString(), QStringLiteral("0.4"),
                  tr("The share of its volume open to the fluid: more than 0, at most 1")),
          choice(QStringLiteral("kind"), tr("Drag"), {QStringLiteral("given"), QStringLiteral("ergun")},
                 {tr("Permeability κ (and Forchheimer's βF)"), tr("A packed bed of particles (Ergun)")}, QStringLiteral("given")),
          shownIf(spatial(QStringLiteral("kappa"), tr("Permeability κ"), QStringLiteral("m^2"), QStringLiteral("1e-9[m^2]"),
                          tr("Darcy's: the flow u = -(κ/µ)∇p a pressure gradient drives through it")),
                  QStringLiteral("kind=given")),
          shownIf(spatial(QStringLiteral("betaF"), tr("Forchheimer coefficient βF"), QStringLiteral("kg/m^4"), QStringLiteral("0[kg/m^4]"),
                          tr("Its inertial drag βF|u|u, beyond Darcy's: 0, none")),
                  QStringLiteral("kind=given")),
          shownIf(expr(QStringLiteral("dp"), tr("Particle diameter dp"), QStringLiteral("m"), QStringLiteral("1[mm]"),
                       tr("Ergun's: κ = dp² εp³/(150 (1 - εp)²), βF = 1.75 ρ (1 - εp)/(dp εp³)")),
                  QStringLiteral("kind=ergun"))},
         {}, {}, false, false, QStringLiteral("pm"),
         tr("Its domains a porous matrix the fluid flows through (Brinkman's equations): u the superficial velocity, the flow "
            "per area of the whole, (ρ/εp)∂u/∂t + (ρ/εp²)(u·∇)u = -∇p + (µ/εp)∇²u - (µ/κ + βF|u|)u + F, its drag Darcy's "
            "and Forchheimer's - across a deep bed Darcy's law, along its edge a layer √(κ/εp) thick. In the plane and "
            "about an axis; a laminar flow's.")});

    // Magnetic fields.
    add({QStringLiteral("magnetic"), tr("Magnetic Fields"), QStringLiteral("physics"), QStringLiteral("mf"), Level::Domain,
         {selectionProp(),
          choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")}, {tr("Linear"), tr("Quadratic")},
                 QStringLiteral("2")),
          inSpaces(text(QStringLiteral("reference"), tr("Reference coil"), QString(),
                        tr("A coil's name: the coils' matrix reduced against it - each coil's current returning in it, the voltage "
                           "between them: mf.Lr_i_j, mf.Rr_i_j = Z_ij - Z_ir - Z_rj + Z_rr (empty: none)")),
                   Spaces::TwoD)},
         {QStringLiteral("magnetic/ampere"), QStringLiteral("magnetic/current"), QStringLiteral("magnetic/coil"),
          QStringLiteral("magnetic/magnet"), QStringLiteral("magnetic/insulation"), QStringLiteral("magnetic/potential"),
          QStringLiteral("magnetic/pmc"), QStringLiteral("magnetic/surfacecurrent"), QStringLiteral("magnetic/force")},
         {QStringLiteral("magnetic/ampere"), QStringLiteral("magnetic/insulation")}, false, false, QStringLiteral("mf"),
         tr("The magnetic vector potential A out of the plane (round the axis): ∇×(µ⁻¹ ∇×A) = J, with B-H curves at rest "
            "and in time, eddy currents σ ∂A/∂t in time (from rest at its first time, its coils' voltages with dΦ/dt) and jωσA in "
            "the frequency domain. Coils give an inductance or impedance matrix. In 3D, A on edge "
            "elements, ∇·A = 0 held by a nodal multiplier; its coils' currents a currents physics'; in the frequency domain "
            "eddy currents too, an electric potential V on its conductors' nodes, its coils' impedance matrix. Every layer of "
            "the 3D mesh has the plan's triangles: a wire's fine ones go through all the air above and below it - keep the "
            "air's box small, let its layers grow away from the wire (Distribution in z), or solve iteratively (the step's "
            "Solver).")});
    add({QStringLiteral("magnetic/ampere"), tr("Ampère's Law"), QStringLiteral("mf"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(),
          choice(QStringLiteral("constitutive"), tr("Magnetization model"), {QStringLiteral("mur"), QStringLiteral("bh")},
                 {tr("Relative permeability"), tr("B-H curve")}, QStringLiteral("mur"),
                 tr("A B-H curve is solved by Newton's method: at rest, and in time (in 3D at rest at each time, where nothing "
                    "conducts); in 3D in the frequency domain too, by an effective µr of B's amplitude")),
          source,
          shownIf(choice(QStringLiteral("anisotropy"), tr("Anisotropy"), {QStringLiteral("isotropic"), QStringLiteral("diagonal"), QStringLiteral("symmetric")},
                         {tr("Isotropic"), tr("Diagonal (x, y)"), tr("Symmetric (xx, yy, xy)")}, QStringLiteral("isotropic"),
                         tr("µr in the plane, the model's axes: a laminated core's along its sheets and across them")),
                  QStringLiteral("source=user&constitutive=mur")),
          shownIf(spatial(QStringLiteral("mur"), tr("Relative permeability µr"), QString(), QStringLiteral("1")),
                  QStringLiteral("source=user&constitutive=mur&anisotropy=isotropic")),
          shownIf(spatial(QStringLiteral("murxx"), tr("µr, xx"), QString(), QStringLiteral("1")),
                  QStringLiteral("source=user&constitutive=mur&anisotropy!=isotropic")),
          shownIf(spatial(QStringLiteral("muryy"), tr("µr, yy"), QString(), QStringLiteral("1")),
                  QStringLiteral("source=user&constitutive=mur&anisotropy!=isotropic")),
          inSpaces(shownIf(spatial(QStringLiteral("murzz"), tr("µr, zz"), QString(), QStringLiteral("1")),
                           QStringLiteral("source=user&constitutive=mur&anisotropy!=isotropic")),
                   Spaces::ThreeD),
          shownIf(spatial(QStringLiteral("murxy"), tr("µr, xy"), QString(), QStringLiteral("0")),
                  QStringLiteral("source=user&constitutive=mur&anisotropy=symmetric")),
          inSpaces(shownIf(spatial(QStringLiteral("murxz"), tr("µr, xz"), QString(), QStringLiteral("0")),
                           QStringLiteral("source=user&constitutive=mur&anisotropy=symmetric")),
                   Spaces::ThreeD),
          inSpaces(shownIf(spatial(QStringLiteral("muryz"), tr("µr, yz"), QString(), QStringLiteral("0")),
                           QStringLiteral("source=user&constitutive=mur&anisotropy=symmetric")),
                   Spaces::ThreeD),
          inSpaces(shownIf(spatial(QStringLiteral("murIm"), tr("µr'' (losses)"), QString(), QStringLiteral("0"),
                                   tr("µr = µr' - j µr'' in the frequency domain: a core's losses, mf.Qm and mf.Pm (on the diagonal)")),
                           QStringLiteral("source=user&constitutive=mur")),
                   Spaces::ThreeD),
          shownIf(bhRows(), QStringLiteral("source=user&constitutive=bh")),
          shownIf(spatial(QStringLiteral("sigma"), tr("Electrical conductivity σ"), QStringLiteral("S/m"), QStringLiteral("0[S/m]")),
                  QStringLiteral("source=user"))},
         {}, {}, false, false, QStringLiteral("al"),
         tr("H = B/(µ0 µr), or by a B-H curve; J = σ E where it conducts (eddy currents in time and in the frequency "
            "domain). From their material or as given.")});
    add({QStringLiteral("magnetic/current"), tr("External Current Density"), QStringLiteral("mf"), QStringLiteral("domainfeature"),
         Level::Domain,
         {selectionProp(none),
          inSpaces(spatial(QStringLiteral("Je"), tr("Current density Je"), QStringLiteral("A/m^2"), QStringLiteral("0[A/m^2]"),
                           tr("Out of the plane (round the axis)")),
                   Spaces::TwoD),
          inSpaces(spatial(QStringLiteral("Jex"), tr("Jex"), QStringLiteral("A/m^2"), QStringLiteral("0[A/m^2]"),
                           tr("A currents physics' ec.Jx, or any expression")),
                   Spaces::ThreeD),
          inSpaces(spatial(QStringLiteral("Jey"), tr("Jey"), QStringLiteral("A/m^2"), QStringLiteral("0[A/m^2]")), Spaces::ThreeD),
          inSpaces(spatial(QStringLiteral("Jez"), tr("Jez"), QStringLiteral("A/m^2"), QStringLiteral("0[A/m^2]")), Spaces::ThreeD)},
         {}, {}, false, false, QStringLiteral("ecd"), tr("A current density given: out of the plane, or round the axis; in 3D its three components.")});
    P coilCurrents;
    coilCurrents.key = QStringLiteral("ec");
    coilCurrents.label = tr("Electric currents");
    coilCurrents.kind = P::Physics;
    coilCurrents.defaultValue = QJsonArray{QStringLiteral("ec")};
    coilCurrents.tooltip = tr("The currents physics whose J, between its terminal and the rest, the coil carries: N I0 / I_ec times it");
    coilCurrents.spaces = Spaces::ThreeD;
    add({QStringLiteral("magnetic/coil"), tr("Coil"), QStringLiteral("mf"), QStringLiteral("coil"), Level::Domain,
         {selectionProp(none), text(QStringLiteral("name"), tr("Coil name"), QStringLiteral("1")), coilCurrents,
          inSpaces(text(QStringLiteral("terminal"), tr("Its terminal"), QString(),
                        tr("The currents physics' terminal whose current I_ec its J carries (empty: its first)")),
                   Spaces::ThreeD),
          choice(QStringLiteral("conductor"), tr("Conductor model"), {QStringLiteral("single"), QStringLiteral("multi")},
                 {tr("Single conductor"), tr("Homogenized multi-turn")}, QStringLiteral("single"),
                 tr("A single conductor: its current spread as its voltage drives it (the skin effect in the frequency domain); "
                    "turns of thin wire: evenly, no eddy currents")),
          shownIf(choice(QStringLiteral("role"), tr("Role"),
                         {QStringLiteral("current"), QStringLiteral("voltage"), QStringLiteral("floating"), QStringLiteral("grounded")},
                         {tr("Fixed current"), tr("Fixed voltage"), tr("Floating (no net current)"), tr("Grounded (no voltage)")},
                         QStringLiteral("current"),
                         tr("What holds it: its current (a port of the coils' matrix), its voltage, no net current, or none "
                            "between its ends - a ground whose current the fields set (an odd mode's half-model: its "
                            "return partly in the mirror signal, not a fixed -1 A). A conductor with no coil is grounded. In "
                            "3D, in the frequency domain: its ends its currents physics' terminal and ground; at rest it carries "
                            "I0 as that physics' J")),
                  QStringLiteral("conductor=single")),
          shownIf(expr(QStringLiteral("I0"), tr("Coil current"), QStringLiteral("A"), QStringLiteral("1[A]"),
                       tr("Of t too (a study in time's: 1[A]*sin(2*pi*50[Hz]*t)); its amplitude in the frequency domain; out of the "
                          "plane (round the axis)")),
                  QStringLiteral("conductor=multi|role=current")),
          shownIf(expr(QStringLiteral("V0"), tr("Coil voltage"), QStringLiteral("V"), QStringLiteral("1[V]"),
                       tr("Between its ends, over the model's thickness (round the axis: one turn; in 3D its terminal's potential "
                          "over its ground's); of t too, in time; its amplitude in the frequency domain")),
                  QStringLiteral("conductor=single&role=voltage")),
          shownIf(expr(QStringLiteral("N"), tr("Number of turns"), QString(), QStringLiteral("10")), QStringLiteral("conductor=multi")),
          inSpaces(shownIf(spatial(QStringLiteral("sigmaw"), tr("Wire conductivity"), QStringLiteral("S/m"), QString(),
                                   tr("Its wire's: its resistance ∫ |j1|²/(σw fill) over it, j1 its current density at 1 A - in its "
                                      "voltage R I and its impedance (empty: none)")),
                           QStringLiteral("conductor=multi")),
                   Spaces::ThreeD),
          inSpaces(shownIf(expr(QStringLiteral("fill"), tr("Fill factor"), QString(), QStringLiteral("1"),
                                tr("The wire's share of its section (copper over the whole)")),
                           QStringLiteral("conductor=multi")),
                   Spaces::ThreeD)},
         {}, {}, false, false, QStringLiteral("coil"),
         tr("A conductor fed a current (or held at a voltage, floating, grounded), the rest found: mf.I_<name>, "
            "mf.V_<name>, mf.R_<name>, mf.L_<name>; with coils swept, the inductance (impedance) matrix of those fed a "
            "current, mf.L_<i>_<j>, mf.R_<i>_<j> (the others as their roles hold them, a voltage at none) - against the "
            "physics' reference coil mf.Lr_<i>_<j>, mf.Rr_<i>_<j>. A half model whose symmetry plane (a Perfect Magnetic "
            "Conductor) cuts the coil along its current: the half carries I0, the whole twice it, so mf.L_<name> is twice the "
            "whole's L - the whole's is mf.L_<name>/2, not 2 mf.L_<name>.")});
    add({QStringLiteral("magnetic/magnet"), tr("Magnetization"), QStringLiteral("mf"), QStringLiteral("magnet"), Level::Domain,
         {selectionProp(none), source,
          shownIf(expr(QStringLiteral("Br"), tr("Remanent flux density Br"), QStringLiteral("T"), QStringLiteral("1[T]")),
                  QStringLiteral("source=user")),
          inSpaces(pair(QStringLiteral("direction"), tr("Direction (x, y)"), QString(), QStringLiteral("0"), QStringLiteral("1"),
                        tr("Its magnetization's direction: (r, z) about the axis")),
                   Spaces::TwoD),
          inSpaces(expr(QStringLiteral("dx"), tr("Direction, x"), QString(), QStringLiteral("0")), Spaces::ThreeD),
          inSpaces(expr(QStringLiteral("dy"), tr("Direction, y"), QString(), QStringLiteral("0")), Spaces::ThreeD),
          inSpaces(expr(QStringLiteral("dz"), tr("Direction, z"), QString(), QStringLiteral("1")), Spaces::ThreeD)},
         {}, {}, false, false, QStringLiteral("mag"),
         tr("A permanent magnet: B = µ0 µr H + Br, µr (its recoil permeability) from Ampère's Law.")});
    add({QStringLiteral("magnetic/insulation"), tr("Magnetic Insulation"), QStringLiteral("mf"), QStringLiteral("ground"), Level::Boundary,
         {selectionProp()}, {}, {}, false, false, QStringLiteral("mi"),
         tr("A = 0: no flux crosses it (a perfect conductor). On the physics' outer boundaries.")});
    add({QStringLiteral("magnetic/potential"), tr("Magnetic Potential"), QStringLiteral("mf"), QStringLiteral("boundaryfeature"),
         Level::Boundary,
         {selectionProp(none),
          inSpaces(spatial(QStringLiteral("A0"), tr("Magnetic vector potential A0"), QStringLiteral("Wb/m"), QStringLiteral("0[Wb/m]")), Spaces::TwoD),
          inSpaces(spatial(QStringLiteral("A0x"), tr("A0x"), QStringLiteral("Wb/m"), QStringLiteral("0[Wb/m]"),
                           tr("Its tangential part held: a uniform B0 is A0 = B0 × r / 2, or (0, 0, B0 y) for B0 along x")),
                   Spaces::ThreeD),
          inSpaces(spatial(QStringLiteral("A0y"), tr("A0y"), QStringLiteral("Wb/m"), QStringLiteral("0[Wb/m]")), Spaces::ThreeD),
          inSpaces(spatial(QStringLiteral("A0z"), tr("A0z"), QStringLiteral("Wb/m"), QStringLiteral("0[Wb/m]")), Spaces::ThreeD)},
         {}, {}, false, false, QStringLiteral("mp"), tr("A given: the flux between two boundaries is the difference of their A; in 3D n × A held.")});
    add({QStringLiteral("magnetic/pmc"), tr("Perfect Magnetic Conductor"), QStringLiteral("mf"), QStringLiteral("boundaryfeature"),
         Level::Boundary, {selectionProp(none)}, {}, {}, false, false, QStringLiteral("pmc"),
         tr("n × H = 0: the field meets it at right angles (a symmetry plane of the currents).")});
    add({QStringLiteral("magnetic/surfacecurrent"), tr("Surface Current Density"), QStringLiteral("mf"), QStringLiteral("boundaryfeature"),
         Level::Boundary,
         {selectionProp(none),
          inSpaces(spatial(QStringLiteral("Js"), tr("Surface current density Js"), QStringLiteral("A/m"), QStringLiteral("0[A/m]")), Spaces::TwoD),
          inSpaces(spatial(QStringLiteral("Jsx"), tr("Jsx"), QStringLiteral("A/m"), QStringLiteral("0[A/m]")), Spaces::ThreeD),
          inSpaces(spatial(QStringLiteral("Jsy"), tr("Jsy"), QStringLiteral("A/m"), QStringLiteral("0[A/m]")), Spaces::ThreeD),
          inSpaces(spatial(QStringLiteral("Jsz"), tr("Jsz"), QStringLiteral("A/m"), QStringLiteral("0[A/m]")), Spaces::ThreeD)},
         {}, {}, false, false, QStringLiteral("scd"), tr("A current sheet on the boundary, out of the plane.")});
    add({QStringLiteral("magnetic/force"), tr("Force Calculation"), QStringLiteral("mf"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(none), text(QStringLiteral("name"), tr("Name"), QStringLiteral("body"), tr("Its globals' suffix: mf.Fx_<name>, mf.T_<name>...")),
          expr(QStringLiteral("x0"), tr("Torque about x"), QStringLiteral("m"), QStringLiteral("0[m]")),
          expr(QStringLiteral("y0"), tr("Torque about y"), QStringLiteral("m"), QStringLiteral("0[m]")),
          expr(QStringLiteral("z0"), tr("Torque about z"), QStringLiteral("m"), QStringLiteral("0[m]")),
          expr(QStringLiteral("ax"), tr("Axis x"), QString(), QStringLiteral("0")), expr(QStringLiteral("ay"), tr("Axis y"), QString(), QStringLiteral("0")),
          expr(QStringLiteral("az"), tr("Axis z"), QString(), QStringLiteral("1"), tr("The torque along it: mf.T_<name>"))},
         {}, {}, false, false, QStringLiteral("fcal"),
         tr("The force and torque on its domains - iron, magnets, coils - by Maxwell's stress tensor over their faces with the "
            "domains round them, the field read there: mf.Fx_<name>, Fy_, Fz_, the torque about its point mf.Tx_<name>... and "
            "along its axis mf.T_<name>; a time average in the frequency domain.")});

    // Electromagnetic waves: a cross-section's modes, waves in the plane.
    auto waveEquation = [&add, &none, &source](const QString& physics, const QString& title) {
        const QString p = physics + QLatin1Char('/');
        const QString tag = physics == QLatin1String("modes") ? QStringLiteral("emw") : physics == QLatin1String("resonator") ? QStringLiteral("emr") : QStringLiteral("ewfd");
        add({p + QStringLiteral("wave"), title, tag,
             QStringLiteral("domainfeature"), Level::Domain,
             {selectionProp(),
              choice(QStringLiteral("constitutive"), tr("Electric displacement"), {QStringLiteral("n"), QStringLiteral("epsilonr")},
                     {tr("Refractive index (n - jκ)"), tr("Relative permittivity (loss tangent, conductivity)")}, QStringLiteral("n")),
              source,
              shownIf(choice(QStringLiteral("anisotropy"), tr("Anisotropy"), {QStringLiteral("isotropic"), QStringLiteral("diagonal"), QStringLiteral("tensor")},
                             {tr("Isotropic"), tr("Diagonal (x, y, z)"), tr("Tensor (εr symmetric: xx, yy, zz, xy, xz, yz)")},
                             QStringLiteral("isotropic"),
                             tr("In the model's axes. A tensor's xz and yz couple the transverse field to Ez: a crystal turned out of "
                                "the cross-section's plane - its modes found by β, not β² (forward ones)")),
                      QStringLiteral("source=user")),
              shownIf(spatial(QStringLiteral("n"), tr("Refractive index n"), QString(), QStringLiteral("1")),
                      QStringLiteral("source=user&constitutive=n&anisotropy=isotropic")),
              shownIf(spatial(QStringLiteral("nx"), tr("nx"), QString(), QStringLiteral("1")), QStringLiteral("source=user&constitutive=n&anisotropy=diagonal")),
              shownIf(spatial(QStringLiteral("ny"), tr("ny"), QString(), QStringLiteral("1")), QStringLiteral("source=user&constitutive=n&anisotropy=diagonal")),
              shownIf(spatial(QStringLiteral("nz"), tr("nz"), QString(), QStringLiteral("1")), QStringLiteral("source=user&constitutive=n&anisotropy=diagonal")),
              shownIf(spatial(QStringLiteral("kappa"), tr("Extinction coefficient κ"), QString(), QStringLiteral("0"),
                              tr("One, or three along x, y and z split by ';' (a sheet's absorption in its plane alone: κ; 0; κ for "
                                 "one along x and z)")),
                      QStringLiteral("source=user&constitutive=n")),
              shownIf(spatial(QStringLiteral("epsilonr"), tr("Relative permittivity εr"), QString(), QStringLiteral("1")),
                      QStringLiteral("source=user&constitutive=epsilonr&anisotropy=isotropic")),
              shownIf(spatial(QStringLiteral("epsxx"), tr("εxx"), QString(), QStringLiteral("1")),
                      QStringLiteral("source=user&constitutive=epsilonr&anisotropy=diagonal|source=user&constitutive=epsilonr&anisotropy=tensor")),
              shownIf(spatial(QStringLiteral("epsyy"), tr("εyy"), QString(), QStringLiteral("1")),
                      QStringLiteral("source=user&constitutive=epsilonr&anisotropy=diagonal|source=user&constitutive=epsilonr&anisotropy=tensor")),
              shownIf(spatial(QStringLiteral("epszz"), tr("εzz"), QString(), QStringLiteral("1")),
                      QStringLiteral("source=user&constitutive=epsilonr&anisotropy=diagonal|source=user&constitutive=epsilonr&anisotropy=tensor")),
              shownIf(spatial(QStringLiteral("epsxy"), tr("εxy"), QString(), QStringLiteral("0")),
                      QStringLiteral("source=user&constitutive=epsilonr&anisotropy=tensor")),
              shownIf(spatial(QStringLiteral("epsxz"), tr("εxz"), QString(), QStringLiteral("0")),
                      QStringLiteral("source=user&constitutive=epsilonr&anisotropy=tensor")),
              shownIf(spatial(QStringLiteral("epsyz"), tr("εyz"), QString(), QStringLiteral("0")),
                      QStringLiteral("source=user&constitutive=epsilonr&anisotropy=tensor")),
              shownIf(spatial(QStringLiteral("tand"), tr("Loss tangent tan δ"), QString(), QStringLiteral("0"),
                              tr("One, or three along x, y and z split by ';'")),
                      QStringLiteral("source=user&constitutive=epsilonr")),
              shownIf(spatial(QStringLiteral("sigma"), tr("Electrical conductivity σ"), QStringLiteral("S/m"), QStringLiteral("0[S/m]"),
                              tr("One, or three along x, y and z split by ';': a conducting sheet's in its plane alone (graphene, ITO "
                                 "as a thin layer: σ; 0; σ for one along x and z), no current across it")),
                      QStringLiteral("source=user&constitutive=epsilonr")),
              shownIf(spatial(QStringLiteral("mur"), tr("Relative permeability µr"), QString(), QStringLiteral("1")), QStringLiteral("source=user")),
              shownIf(spatial(QStringLiteral("tandm"), tr("Magnetic loss tangent tan δm"), QString(), QStringLiteral("0"),
                              tr("µ = µr (1 - j tan δm): a lossy permeability (a 2.5D solve's slab-TM plan of a lossy stack)")),
                      QStringLiteral("source=user")),
              flag(QStringLiteral("electrooptic"), tr("Electro-optic (Pockels)"), false,
                   tr("Δ(1/ε)_i = Σ r_ij E_j: its material's r (the crystal's axes, turned by its orientation) or as given, E a "
                      "static field - an electrostatics' (es.Ex, es.Ey) or as given: a lithium niobate modulator's index under its "
                      "electrodes, every r_ij - r33, r13, r22, r51 - and the field's every component")),
              shownIf(text(QStringLiteral("r"), tr("Electro-optic coefficients rij"), QStringLiteral("r33=30.9[pm/V]"),
                           tr("Voigt's, the model's axes: r13=9.6[pm/V]; r33=30.9[pm/V]; ... (the material's, turned, when it is "
                              "from the material)")),
                      QStringLiteral("electrooptic=true&source=user")),
              flag(QStringLiteral("kerr"), tr("Quadratic electro-optic (Kerr, QCSE)"), false,
                   tr("Δn = ½ n³ R (|E|² - E0²) along each axis, E the static field below: a quantum well stack's electrorefraction "
                      "below its edge (R about 1e-19 m²/V² TE in InGaAsP wells at 1550 nm), the simple alternative to its wells' "
                      "absorption computed (Quantum Wells' Absorption)")),
              shownIf(text(QStringLiteral("Rkerr"), tr("R along x, y, z"), QStringLiteral("1e-19[m^2/V^2]"),
                           tr("One value, or three \"a; b; c\" - a stack grown along y: TE's along x and z, TM's along y")),
                      QStringLiteral("kerr=true")),
              shownIf(expr(QStringLiteral("E0kerr"), tr("Field the index is given at E0"), QStringLiteral("V/m"), QStringLiteral("0[V/m]")),
                      QStringLiteral("kerr=true")),
              shownIf(spatial(QStringLiteral("Ex"), tr("Static field Ex"), QStringLiteral("V/m"), QStringLiteral("es.Ex")), QStringLiteral("electrooptic=true|kerr=true")),
              shownIf(spatial(QStringLiteral("Ey"), tr("Static field Ey"), QStringLiteral("V/m"), QStringLiteral("es.Ey")), QStringLiteral("electrooptic=true|kerr=true")),
              shownIf(spatial(QStringLiteral("Ez"), tr("Static field Ez"), QStringLiteral("V/m"), QStringLiteral("0[V/m]")), QStringLiteral("electrooptic=true|kerr=true")),
              flag(QStringLiteral("qwabsorption"), tr("Quantum wells' absorption (QCSE)"), false,
                   tr("A quantum wells physics' absorption and Kramers-Kronig index at the mode's photon energy, of the field at each "
                      "point: the wells solved again at fields from -Fmax to Fmax, their spectrum as the study's Spectrum step says (its "
                      "energies the Kramers-Kronig window, its broadening, excitons, absorption per), α in place of its material's κ (a "
                      "compound's bulk edge; a κ given here added to it), n(F) - n(F0) added to n - "
                      "TE along the wells' plane, TM along their axis. An MQW modulator's α(V) and Δn(V) from its semiconductor's field")),
              shownIf(text(QStringLiteral("qwtag"), tr("Quantum wells"), QStringLiteral("qw"), tr("The tag of the quantum wells physics")),
                      QStringLiteral("qwabsorption=true")),
              shownIf(text(QStringLiteral("spectrumstep"), tr("Spectrum step"), QString(),
                           tr("The tag of the Spectrum step whose options the wells' spectrum takes - one disabled too, its options "
                              "alone read (empty: the mode step's study's first)")),
                      QStringLiteral("qwabsorption=true")),
              shownIf(spatial(QStringLiteral("Fqw"), tr("Field along the wells' axis"), QStringLiteral("V/m"), QStringLiteral("semi.Ey"),
                              tr("At each point: a semiconductor's (semi.Ey for wells grown along y), as the wells' F")),
                      QStringLiteral("qwabsorption=true")),
              shownIf(expr(QStringLiteral("Fmax"), tr("Largest field"), QStringLiteral("V/m"), QStringLiteral("200[kV/cm]"),
                           tr("The table's: from -Fmax to Fmax, beyond it held")),
                      QStringLiteral("qwabsorption=true")),
              shownIf(integer(QStringLiteral("Fpoints"), tr("Fields solved"), 21, tr("Evenly from -Fmax to Fmax, interpolated between")),
                      QStringLiteral("qwabsorption=true")),
              shownIf(expr(QStringLiteral("F0qw"), tr("Field the index is given at F0"), QStringLiteral("V/m"), QStringLiteral("0[V/m]")),
                      QStringLiteral("qwabsorption=true")),
              flag(QStringLiteral("photoelastic"), tr("Photoelastic"), false,
                   tr("Δ(1/ε)_i = Σ p_ij S_j: its material's p (turned by its orientation) or as given, S a solid mechanics' strain "
                      "(solid.ex, solid.ey, solid.ez, solid.exy) - stress's birefringence, a heater's or a cladding's")),
              shownIf(text(QStringLiteral("p"), tr("Photoelastic coefficients pij"),
                           QStringLiteral("p11=-0.094; p22=-0.094; p33=-0.094; p12=0.017; p13=0.017; p23=0.017; p44=-0.051; p55=-0.051; p66=-0.051"),
                           tr("Voigt's, the model's axes (the material's, turned, when it is from the material)")),
                      QStringLiteral("photoelastic=true&source=user")),
              shownIf(text(QStringLiteral("strain"), tr("Solid mechanics"), QStringLiteral("solid"),
                           tr("The tag of the solid mechanics whose strain it is (its ex, ey, ez, exy)")),
                      QStringLiteral("photoelastic=true")),
              flag(QStringLiteral("magnetooptic"), tr("Magneto-optic"), false,
                   tr("A magnetized garnet's gyrotropy: ε_ij + j e_ijk g_k (e^{jωt}), g along its magnetization - its material's g or "
                      "as given. Along x (in the plane, across a waveguide), TM modes' β differs forward and back: an isolator's "
                      "non-reciprocal phase shift (the mode found is the forward one; g's sign turned, the backward)")),
              shownIf(choice(QStringLiteral("magnetization"), tr("Magnetization along"), {QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("z")},
                             {tr("x"), tr("y"), tr("z (along the waveguide: Faraday's)")}, QStringLiteral("x")),
                      QStringLiteral("magnetooptic=true")),
              shownIf(expr(QStringLiteral("g"), tr("Gyration g"), QString(), QStringLiteral("0.009"),
                           tr("Negative: magnetized the other way")),
                      QStringLiteral("magnetooptic=true&source=user")),
              flag(QStringLiteral("thermooptic"), tr("Thermo-optic"), false,
                   tr("n + dn/dT (T - Tref): T from a heat physics (as T) or as given")),
              shownIf(expr(QStringLiteral("dndT"), tr("Thermo-optic coefficient dn/dT"), QStringLiteral("1/K"), QStringLiteral("1.86e-4[1/K]")),
                      QStringLiteral("thermooptic=true&source=user")),
              shownIf(spatial(QStringLiteral("T"), tr("Temperature"), QStringLiteral("K"), QStringLiteral("T")), QStringLiteral("thermooptic=true")),
              shownIf(expr(QStringLiteral("Tref"), tr("Reference temperature"), QStringLiteral("K"), QStringLiteral("293.15[K]")),
                      QStringLiteral("thermooptic=true")),
              flag(QStringLiteral("plasma"), tr("Plasma dispersion (free carriers)"), false,
                   tr("The free carriers' index: silicon's fit (Soref and Bennett's), Drude's of the material's masses, or "
                      "coefficients given - N and P from a semiconductor physics, at the mode's wavelength")),
              shownIf(choice(QStringLiteral("plasmamodel"), tr("Model"), {QStringLiteral("soref"), QStringLiteral("drude"), QStringLiteral("user")},
                             {tr("Silicon's (Soref and Bennett)"), tr("Drude's (the material's masses)"), tr("Coefficients given")},
                             QStringLiteral("soref"),
                             tr("Silicon's: Δn = -(8.8e-22 N + 8.5e-18 P^0.8), Δα = 8.5e-18 N + 6.0e-18 P (cm⁻³, cm⁻¹; at 1550 nm, as λ²). "
                                "Drude's: Δn = -(q²λ²/8π²c²ε0 n)(N/me + P/mh) - a III-V's (InP's some five times silicon's per "
                                "electron); its absorption Free-carrier absorption's. Given: Δn = (∂n/∂N) N + (∂n/∂P) P")),
                      QStringLiteral("plasma=true")),
              shownIf(expr(QStringLiteral("mepl"), tr("Electron mass me (m0)"), QString(), QString(),
                           tr("Empty: its material's me (a III-V's, of its composition)")),
                      QStringLiteral("plasma=true&plasmamodel=drude")),
              shownIf(expr(QStringLiteral("mhpl"), tr("Hole mass mh (m0)"), QString(), QString(),
                           tr("Empty: its material's, of its Luttinger parameters - heavy and light holes' conductivity mass "
                              "(mhh^1.5 + mlh^1.5)/(mhh^0.5 + mlh^0.5), mhh = 1/(γ1 - 2γ2), mlh = 1/(γ1 + 2γ2)")),
                      QStringLiteral("plasma=true&plasmamodel=drude")),
              shownIf(expr(QStringLiteral("dndN"), tr("∂n/∂N"), QStringLiteral("m^3"), QStringLiteral("-4.3e-21[cm^3]")),
                      QStringLiteral("plasma=true&plasmamodel=user")),
              shownIf(expr(QStringLiteral("dndP"), tr("∂n/∂P"), QStringLiteral("m^3"), QStringLiteral("-1e-21[cm^3]")),
                      QStringLiteral("plasma=true&plasmamodel=user")),
              flag(QStringLiteral("fca"), tr("Free-carrier absorption"), false,
                   tr("Δα = σn N + σp P, each cross-section at 1550 nm and as λ² - the material's (sigmaFCn, sigmaFCp: InP's "
                      "family 1e-18 and 2e-17 cm²) or as given; of all the carriers there, a doped cladding's loss with them")),
              shownIf(choice(QStringLiteral("fcasource"), tr("Cross-sections"), {QStringLiteral("material"), QStringLiteral("user")},
                             {tr("From the material (sigmaFCn, sigmaFCp)"), tr("User defined")}, QStringLiteral("material")),
                      QStringLiteral("fca=true")),
              shownIf(expr(QStringLiteral("sigmaFCn"), tr("Electrons' σn (at 1550 nm)"), QStringLiteral("m^2"), QStringLiteral("1e-18[cm^2]")),
                      QStringLiteral("fca=true&fcasource=user")),
              shownIf(expr(QStringLiteral("sigmaFCp"), tr("Holes' σp (at 1550 nm)"), QStringLiteral("m^2"), QStringLiteral("2e-17[cm^2]")),
                      QStringLiteral("fca=true&fcasource=user")),
              flag(QStringLiteral("bandfilling"), tr("Band filling (Burstein-Moss)"), false,
                   tr("Free carriers filling the states a direct gap's absorption joins: that absorption bleached, the index "
                      "lowered below the gap (Kramers-Kronig's) - a depletion modulator's largest term. Computed of the "
                      "material's gap, masses and Ep (Bennett, Soref and del Alamo's), or Δn per carrier given")),
              shownIf(choice(QStringLiteral("bfmodel"), tr("Band filling"), {QStringLiteral("computed"), QStringLiteral("user")},
                             {tr("Computed (the material's Eg, me, γ1, γ2, Ep)"), tr("Δn per carrier given")}, QStringLiteral("computed")),
                      QStringLiteral("bandfilling=true")),
              shownIf(spatial(QStringLiteral("Pbfn"), tr("Δn per electron"), QStringLiteral("m^3"), QStringLiteral("-1e-21[cm^3]"),
                              tr("Of the wavelength too - an Interpolation of lambda0")),
                      QStringLiteral("bandfilling=true&bfmodel=user")),
              shownIf(spatial(QStringLiteral("Pbfp"), tr("Δn per hole"), QStringLiteral("m^3"), QStringLiteral("0[cm^3]")),
                      QStringLiteral("bandfilling=true&bfmodel=user")),
              shownIf(flag(QStringLiteral("bfholes"), tr("Holes' too"), true, tr("The holes' band filling besides the electrons'")),
                      QStringLiteral("bandfilling=true&bfmodel=computed")),
              shownIf(flag(QStringLiteral("bfexciton"), tr("Excitons' enhancement"), true,
                           tr("Of Kane's Ep: Sommerfeld's enhancement of the edge by the electron and hole's attraction (the "
                              "material's εr), as measured edges have - a material's Afk, a measured edge, is taken as it is")),
                      QStringLiteral("bandfilling=true&bfmodel=computed")),
              shownIf(expr(QStringLiteral("Tbf"), tr("Carriers' temperature"), QStringLiteral("K"), QStringLiteral("300[K]")),
                      QStringLiteral("bandfilling=true&bfmodel=computed")),
              shownIf(spatial(QStringLiteral("Ncarriers"), tr("Electron concentration"), QStringLiteral("1/m^3"), QStringLiteral("semi.n")),
                      QStringLiteral("plasma=true|fca=true|bandfilling=true")),
              shownIf(spatial(QStringLiteral("Pcarriers"), tr("Hole concentration"), QStringLiteral("1/m^3"), QStringLiteral("semi.p")),
                      QStringLiteral("plasma=true|fca=true|bandfilling=true")),
              flag(QStringLiteral("electroabsorption"), tr("Direct-gap absorption (Franz-Keldysh)"), false,
                   tr("αλ/4π in place of the material's κ (the same edge, measured - a κ given here is added), α a direct gap's: A "
                      "√((ħω - Eg)/1 eV) (1 eV/ħω) without a field, and under one the Franz-Keldysh "
                      "effect - A (ħθ/1 eV)^½ π (Ai'(β)² - β Ai(β)²) (1 eV/ħω), β = (Eg - ħω)/ħθ, ħθ = (q²ħ²F²/2µ)^⅓: a tail below "
                      "the gap, an electroabsorption modulator's; germanium's absorption at 1550 nm, a photodiode's")),
              shownIf(choice(QStringLiteral("easource"), tr("Gap, mass and strength"), {QStringLiteral("material"), QStringLiteral("user")},
                             {tr("From the material (Egd, mr, Afk)"), tr("User defined")}, QStringLiteral("material")),
                      QStringLiteral("electroabsorption=true")),
              shownIf(expr(QStringLiteral("Egd"), tr("Direct gap Eg"), QStringLiteral("eV"), QStringLiteral("0.80[eV]"),
                           tr("Germanium's 0.80 eV, 0.773 eV strained on silicon; each % of silicon in germanium about +33 meV")),
                      QStringLiteral("electroabsorption=true&easource=user")),
              shownIf(expr(QStringLiteral("mr"), tr("Reduced mass µ (m0)"), QString(), QStringLiteral("0.03"),
                           tr("The electron's and hole's at the direct gap: 1/µ = 1/me + 1/mh")),
                      QStringLiteral("electroabsorption=true&easource=user")),
              shownIf(expr(QStringLiteral("Afk"), tr("Edge's strength A"), QStringLiteral("1/m"), QStringLiteral("2e4[1/cm]"),
                           tr("α = A √((ħω - Eg)/1 eV) (1 eV/ħω) above the gap without a field")),
                      QStringLiteral("electroabsorption=true&easource=user")),
              shownIf(expr(QStringLiteral("Egdalpha"), tr("Gap's Varshni α"), QStringLiteral("eV/K"), QStringLiteral("5.82e-4[eV/K]"),
                           tr("The direct gap of a temperature T: Eg - α (T²/(T + β) - (300 K)²/(300 K + β)), Eg the 300 K one - "
                              "germanium's 5.82e-4 eV/K and 296 K (the Ioffe Institute's)")),
                      QStringLiteral("electroabsorption=true&easource=user")),
              shownIf(expr(QStringLiteral("Egdbeta"), tr("Gap's Varshni β"), QStringLiteral("K"), QStringLiteral("296[K]")),
                      QStringLiteral("electroabsorption=true&easource=user")),
              shownIf(spatial(QStringLiteral("Tea"), tr("Absorber's temperature"), QStringLiteral("K"), QString(),
                              tr("Where the direct gap is taken (Varshni's: germanium's some 0.44 meV less a kelvin, its edge at 1550 nm "
                                 "moving with it) - a heat physics' ht.T, say. Empty: its gap as given, at 300 K")),
                      QStringLiteral("electroabsorption=true")),
              shownIf(spatial(QStringLiteral("Fea"), tr("Electric field"), QStringLiteral("V/m"), QStringLiteral("semi.normE"),
                              tr("A semiconductor physics' (semi.normE), or as given")),
                      QStringLiteral("electroabsorption=true")),
              shownIf(expr(QStringLiteral("Ebroad"), tr("Broadening σ"), QStringLiteral("eV"), QStringLiteral("0[eV]"),
                           tr("The gap spread as a Gaussian's: a tail below the gap even without a field, as a real edge has "
                              "(germanium's some meV); the ripples above it smoothed")),
                      QStringLiteral("electroabsorption=true"))},
             {}, {}, false, false, QStringLiteral("wee"),
             tr("ε from a refractive index n - jκ (its square) or a permittivity εr (1 - j tan δ) - jσ/ωε0; µr; anisotropic along x, "
                "y and z, or a tensor (a crystal's, turned by its material's orientation), its losses along each axis; warmed: n + "
                "dn/dT (T - Tref); free carriers' plasma dispersion (silicon's, Drude's), absorption and band filling; a direct "
                "gap's absorption and the Franz-Keldysh effect on it; "
                "Pockels' electro-optic effect of a static field, the photoelastic effect of a strain, a magnetized garnet's "
                "gyrotropy. From their material or as given.")});
        add({p + QStringLiteral("pml"), tr("Perfectly Matched Layer"), tag,
             QStringLiteral("pml"), Level::Domain,
             {selectionProp(none), expr(QStringLiteral("reflection"), tr("Reflection at its outside (its strength)"), QString(), QStringLiteral("1e-6"))},
             {}, {}, false, false, QStringLiteral("pml"),
             tr("Domains beside, above or round the others that take the waves in without reflecting them: their coordinates "
                "stretched into the complex plane, more the deeper - as strongly as a wave at normal incidence is reflected "
                "from its outside by \"reflection\" (1e-6: e^-13.8; less, stronger - and more of its own modes).")});
        add({p + QStringLiteral("pec"), tr("Perfect Electric Conductor"), tag,
             QStringLiteral("ground"), Level::Boundary, {selectionProp()}, {}, {}, false, false, QStringLiteral("pec"),
             tr("n × E = 0. On the outside by default.")});
        add({p + QStringLiteral("pmc"), tr("Perfect Magnetic Conductor"), tag,
             QStringLiteral("boundaryfeature"), Level::Boundary, {selectionProp(none)}, {}, {}, false, false, QStringLiteral("pmc"),
             tr("n × H = 0: a plane of symmetry of the fields.")});
    };
    // A sheet of surface conductivity on boundaries (a mode analysis's).
    auto sheet = [&add, &none]() {
        add({QStringLiteral("modes/sheet"), tr("Conductive Sheet"), QStringLiteral("emw"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp(none),
              choice(QStringLiteral("model"), tr("Its conductivity"), {QStringLiteral("graphene"), QStringLiteral("user")},
                     {tr("Graphene (Kubo's)"), tr("User defined σs")}, QStringLiteral("graphene"),
                     tr("Graphene's of its chemical potential, scattering time and temperature at the mode's frequency - the "
                        "Drude part and the interband one (Falkovsky's, of Kubo's formula) - or as given")),
              shownIf(spatial(QStringLiteral("muc"), tr("Chemical potential µc"), QStringLiteral("eV"), QStringLiteral("0.4[eV]"),
                              tr("Its Fermi level from the Dirac point (|µc| = ħ vF √(π n)); of a gate's voltage - a field - too")),
                      QStringLiteral("model=graphene")),
              shownIf(spatial(QStringLiteral("tau"), tr("Scattering time τ"), QStringLiteral("s"), QStringLiteral("0.1[ps]"),
                              tr("Its carriers' momentum relaxation time: 2Γ = 1/τ (0.1 ps a typical CVD sheet's)")),
                      QStringLiteral("model=graphene")),
              shownIf(spatial(QStringLiteral("T"), tr("Temperature"), QStringLiteral("K"), QStringLiteral("300[K]")), QStringLiteral("model=graphene")),
              shownIf(spatial(QStringLiteral("sigmas"), tr("Surface conductivity σs, real part"), QStringLiteral("S"), QStringLiteral("6.08e-5[S]"),
                              tr("σs = σs' - j σs'' (e^{jωt}: a Drude sheet's σs'' > 0); graphene's universal e²/4ħ is 6.08e-5 S")),
                      QStringLiteral("model=user")),
              shownIf(spatial(QStringLiteral("sigmas_im"), tr("Surface conductivity σs, -imaginary part σs''"), QStringLiteral("S"), QStringLiteral("0[S]")),
                      QStringLiteral("model=user"))},
             {}, {}, false, false, QStringLiteral("sht"),
             tr("A sheet too thin to mesh - graphene, a 2D material, a thin TCO - on interior boundaries (or on the outside): the "
                "tangential H jumps by the current it carries, n × (H1 - H2) = σs Et, along the boundary and along z. Graphene's "
                "σs of µc, τ and T at the mode's frequency; emw.sheet: the power it absorbs per metre, the mode carrying 1 W.")});
    };
    add({QStringLiteral("modes"), tr("Electromagnetic Waves, Mode Analysis"), QStringLiteral("physics"), QStringLiteral("emw"), Level::Domain,
         {selectionProp(),
          choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")},
                 {tr("Linear (Whitney's edges)"), tr("Quadratic")}, QStringLiteral("2")),
          expr(QStringLiteral("bendradius"), tr("Bend radius"), QStringLiteral("length"), QString(),
               tr("A bend's cross-section: its modes e^-jβs along an arc of this radius (s = Rφ) - their effective index β/k0 that "
                  "arc's, their loss the bend's radiation (a PML beyond its outer side). The plane's x is across the bend; its axis "
                  "at Bend's axis x. Empty: straight")),
          shownIf(expr(QStringLiteral("bendcenter"), tr("Bend's axis x"), QStringLiteral("length"), QString(),
                       tr("Where the axis of the bend crosses the plane's x (the geometry's unit): its centre of curvature. Empty: -R, the "
                          "arc of radius R through x = 0")),
                  QStringLiteral("bendradius!="))},
         {QStringLiteral("modes/wave"), QStringLiteral("modes/pml"), QStringLiteral("modes/pec"), QStringLiteral("modes/pmc"),
          QStringLiteral("modes/sheet")},
         {QStringLiteral("modes/wave"), QStringLiteral("modes/pec")}, false, false, QStringLiteral("emw"),
         tr("The modes of a waveguide's cross-section - the fields E(x, y) e^-jβz along it, full-vector (Et on Nédélec's edge "
            "elements, Ez on Lagrange's) - their effective index β/k0 and loss, at a frequency or a wavelength.")});
    waveEquation(QStringLiteral("modes"), tr("Wave Equation, Electric"));
    sheet();
    add({QStringLiteral("waves"), tr("Electromagnetic Waves, Frequency Domain"), QStringLiteral("physics"), QStringLiteral("ewfd"), Level::Domain,
         {selectionProp(),
          choice(QStringLiteral("polarization"), tr("Field out of the plane"), {QStringLiteral("ez"), QStringLiteral("hz")},
                 {tr("Electric (Ez: E across the plane - TE of a parallel-plate guide)"), tr("Magnetic (Hz: E in the plane)")},
                 QStringLiteral("ez")),
          choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")}, {tr("Linear"), tr("Quadratic")},
                 QStringLiteral("2"))},
         {QStringLiteral("waves/wave"), QStringLiteral("waves/pml"), QStringLiteral("waves/pec"), QStringLiteral("waves/pmc"),
          QStringLiteral("waves/scattering"), QStringLiteral("waves/port"), QStringLiteral("waves/periodic"),
          QStringLiteral("waves/periodicport"), QStringLiteral("waves/dipole"), QStringLiteral("waves/linecurrent")},
         {QStringLiteral("waves/wave"), QStringLiteral("waves/pec")}, false, false, QStringLiteral("ewfd"),
         tr("Waves in the plane at each frequency, Ez or Hz: -∇·(P ∇u) - k0² q u = 0. Ports give the S-parameters "
            "(ewfd.S21, ewfd.S21dB) and the reflectance, transmittance and absorptance (ewfd.R, ewfd.T, ewfd.A); a unit "
            "cell's Periodic Condition and Periodic Ports a grating's or a film's, order by order (ewfd.R_0, ewfd.T_n1); "
            "scattering boundaries and PMLs let waves out. A Point Dipole or a Line Current radiates from inside: ewfd.Psource "
            "the power it gives, ewfd.Purcell that over the same source's in a homogeneous medium.")});
    waveEquation(QStringLiteral("waves"), tr("Wave Equation, Electric"));
    add({QStringLiteral("resonator"), tr("Electromagnetic Waves, Eigenfrequency"), QStringLiteral("physics"), QStringLiteral("emr"), Level::Domain,
         {selectionProp(),
          // (An expression, not a whole number of its own: so that a
          // study's sweep may run over the orders - a bend's or a
          // whispering gallery's loss per order took a script of its own.
          // Its step checks that it is a whole number.)
          expr(QStringLiteral("m"), tr("Azimuthal order m"), QString(), QStringLiteral("1"),
               tr("The fields E(r, z) e^-jmφ: 0 the TE0 and TM0 modes (E round the axis, or in its planes), 1 the HE11 and EH11 "
                  "(a VCSEL's fundamental), m the modes of m azimuthal periods - each order solved alone, both of a pair its "
                  "modes. A whole number, or a parameter of one (\"morder\"), which a sweep may run over: one solution per "
                  "order, with emr.m beside its frequency and Q")),
          choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")},
                 {tr("Linear (Whitney's edges)"), tr("Quadratic")}, QStringLiteral("2"))},
         {QStringLiteral("resonator/wave"), QStringLiteral("resonator/pml"), QStringLiteral("resonator/pec"), QStringLiteral("resonator/pmc")},
         {QStringLiteral("resonator/wave"), QStringLiteral("resonator/pec")}, false, false, QStringLiteral("emr"),
         tr("A body of revolution's resonant modes (its component axisymmetric: r along x from the axis, z along y), of one "
            "azimuthal order m - full-vector, E(r, z) e^-jmφ: (E_r, E_z) on Nédélec's edge elements, E_φ on Lagrange's (as r E_φ); "
            "their eigenfrequencies ω complex - perfectly matched layers (stretched as a cylinder's) or lossy media taking their "
            "energy: Q = Re ω / 2 Im ω. Solved by an Eigenfrequency step: emr.freq, emr.lambda0, emr.Q; emr.Er, emr.Ez, "
            "emr.Ephi, emr.normE, the H field and the power flow. A VCSEL's cavity, a microdisk's or a sphere's whispering "
            "gallery, a cylindrical cavity.")});
    waveEquation(QStringLiteral("resonator"), tr("Wave Equation, Electric"));
    add({QStringLiteral("waves/scattering"), tr("Scattering Boundary Condition"), QStringLiteral("ewfd"), QStringLiteral("boundaryfeature"),
         Level::Boundary,
         {selectionProp(none),
          choice(QStringLiteral("incident"), tr("Incident field"), {QStringLiteral("none"), QStringLiteral("plane")},
                 {tr("None: the waves leave"), tr("A plane wave, coming in")}, QStringLiteral("none")),
          shownIf(expr(QStringLiteral("E0"), tr("Its amplitude (Ez or Hz)"), QString(), QStringLiteral("1")), QStringLiteral("incident=plane")),
          shownIf(expr(QStringLiteral("angle"), tr("Its direction"), QStringLiteral("angle"), QStringLiteral("0"),
                       tr("Degrees from the x axis: where it goes")),
                  QStringLiteral("incident=plane"))},
         {}, {}, false, false, QStringLiteral("sctr"),
         tr("A boundary waves pass out of as into free space (first order: best at right angles), and a plane wave may come in by.")});
    add({QStringLiteral("waves/periodic"), tr("Periodic Condition"), QStringLiteral("ewfd"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none),
          choice(QStringLiteral("floquet"), tr("Periodicity"),
                 {QStringLiteral("port"), QStringLiteral("continuity"), QStringLiteral("given"), QStringLiteral("scan")},
                 {tr("Floquet, the fed periodic port's"), tr("Continuity"), tr("Floquet, kF given"),
                  tr("Array scan: one source, kF over the Brillouin zone")},
                 QStringLiteral("port"),
                 tr("u(r + d) = u(r) e^-jkF·d, d from one side to the other: kF the plane wave's along the cell, a fed Periodic "
                    "Port's (continuity without one), nought, or as given. Array scan: a point source's field in a periodic "
                    "structure from unit cells - the cell solved at kF across its Brillouin zone, the mean of their fields one "
                    "source's (not a periodic array's)")),
          shownIf(expr(QStringLiteral("kx"), tr("kF, its x"), QStringLiteral("1/m"), QStringLiteral("0[1/m]")), QStringLiteral("floquet=given")),
          shownIf(expr(QStringLiteral("ky"), tr("kF, its y"), QStringLiteral("1/m"), QStringLiteral("0[1/m]")), QStringLiteral("floquet=given")),
          shownIf(integer(QStringLiteral("points"), tr("kF points"), 32,
                          tr("About as many cells solved, across the Brillouin zone; the log says what half of them give. Guided "
                             "modes that lose little want many (their peaks in kF narrow); one that loses nothing is a pole: "
                             "give its layers a little loss")),
                  QStringLiteral("floquet=scan")),
          shownIf(choice(QStringLiteral("sampling"), tr("kF sampling"), {QStringLiteral("anomalies"), QStringLiteral("even")},
                         {tr("Clustered about Rayleigh's anomalies"), tr("Evenly (a supercell of N cells)")}, QStringLiteral("anomalies"),
                         tr("Where an order grazes a lossless outer medium (a periodic port's, a PML's) the cell's response is "
                            "singular in kF: tanh-sinh's rule between those kF converges fast. Evenly: the trapezoid rule, kF = "
                            "(2π/Λ)(i/N - ½) - the same as N cells side by side with one source, slow at an anomaly")),
                  QStringLiteral("floquet=scan"))},
         {}, {}, false, false, QStringLiteral("pc"),
         tr("A unit cell's two opposite sides, one the other moved by d - a grating's, a film's, a photonic crystal's walls, "
            "both in one selection ({\"of\": [...], \"side\": [\"left\", \"right\"]}): the field on one the other's, "
            "shifted in phase by kF·d (Floquet's), the two meshed alike. Array scan: a Point Dipole or Line Current in "
            "the cell, PMLs or periodic ports (not fed) above and below - ewfd.Psource and ewfd.Purcell one source's, "
            "ewfd.Pport_<name> what it sends out by each periodic port, the field shown its own.")});
    add({QStringLiteral("waves/periodicport"), tr("Periodic Port"), QStringLiteral("ewfd"), QStringLiteral("terminal"), Level::Boundary,
         {selectionProp(none), text(QStringLiteral("name"), tr("Port name"), QStringLiteral("1")),
          flag(QStringLiteral("excite"), tr("Fed"), true,
               tr("The plane wave comes in by it: one periodic port fed, the others take what goes out")),
          shownIf(expr(QStringLiteral("angle"), tr("Angle of incidence"), QStringLiteral("angle"), QStringLiteral("0"),
                       tr("Degrees from the port's normal, into the cell, toward +x (toward +y for a port along y); in the "
                          "port's medium")),
                  QStringLiteral("excite=true")),
          shownIf(expr(QStringLiteral("E0"), tr("Its amplitude (Ez or Hz)"), QString(), QStringLiteral("1")), QStringLiteral("excite=true"))},
         {}, {}, false, false, QStringLiteral("pport"),
         tr("A unit cell's top or bottom, one period long in one material: a plane wave fed at an angle, and what leaves in "
            "each diffraction order (m: kt = kF + 2πm/L) taken out without reflection, the near field's orders too. "
            "ewfd.R, ewfd.T, ewfd.A; each order that propagates, ewfd.R_m and ewfd.T_m (m written n1 for -1); the zeroth's "
            "fields, ewfd.r_0 and ewfd.t_0 (real and imaginary parts). Ez: TE (s), Hz: TM (p).")});
    // Point sources (a line along z in the plane's model): no selection - a
    // place of their own.
    add({QStringLiteral("waves/dipole"), tr("Point Dipole"), QStringLiteral("ewfd"), QStringLiteral("terminal"), Level::None,
         {pair(QStringLiteral("position"), tr("Position"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0"),
               tr("Where it is, in the geometry's unit (or with one: 330[nm]) - inside the physics' domains")),
          expr(QStringLiteral("px"), tr("Dipole moment, x"), QStringLiteral("C"), QStringLiteral("1e-20[C]"),
               tr("Per metre along z (C m/m): in the plane, it radiates Hz waves (Field out of the plane: Magnetic)")),
          expr(QStringLiteral("py"), tr("Dipole moment, y"), QStringLiteral("C"), QStringLiteral("0[C]")),
          expr(QStringLiteral("pz"), tr("Dipole moment, z"), QStringLiteral("C"), QStringLiteral("0[C]"),
               tr("Out of the plane, it radiates Ez waves (Field out of the plane: Electric) - as a line current jω pz")),
          expr(QStringLiteral("phase"), tr("Phase"), QStringLiteral("angle"), QStringLiteral("0"), tr("Degrees"))},
         {}, {}, false, false, QStringLiteral("dip"),
         tr("An oscillating dipole at a point of the plane - a line of them along z -, its current jω p: in the plane (px, py) "
            "for Hz, out of it (pz) for Ez; the other polarization's part left out, said. ewfd.Psource the power it gives "
            "(W per metre of z, -½ Re E·J*), ewfd.Psource0 the same dipole's in any homogeneous medium (in 2D the same in "
            "every one: µ0 ω³ |p|²/16 in the plane, /8 out of it), ewfd.Purcell their ratio; ports not fed take what reaches "
            "them (ewfd.Pport_<name>). In a lossless medium: in an absorbing one its near field's absorption grows as the mesh "
            "is refined, said. The mesh about it four times finer than its domain's.")});
    add({QStringLiteral("waves/linecurrent"), tr("Line Current"), QStringLiteral("ewfd"), QStringLiteral("terminal"), Level::None,
         {pair(QStringLiteral("position"), tr("Position"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0"),
               tr("Where it is, in the geometry's unit (or with one: 330[nm]) - inside the physics' domains")),
          expr(QStringLiteral("I"), tr("Current"), QStringLiteral("A"), QStringLiteral("1[A]"), tr("Along z: it radiates Ez waves")),
          expr(QStringLiteral("phase"), tr("Phase"), QStringLiteral("angle"), QStringLiteral("0"), tr("Degrees"))},
         {}, {}, false, false, QStringLiteral("lc"),
         tr("A filament of current along z through a point of the plane: Ez waves (Field out of the plane: Electric). "
            "ewfd.Psource the power it gives (W per metre of z), ewfd.Psource0 the same current's in a homogeneous medium "
            "(ω µ0 |I|²/8, the same in every one in 2D), ewfd.Purcell their ratio; ports not fed take what reaches them "
            "(ewfd.Pport_<name>). The mesh about it four times finer than its domain's.")});
    add({QStringLiteral("waves/port"), tr("Port"), QStringLiteral("ewfd"), QStringLiteral("terminal"), Level::Boundary,
         {selectionProp(none), text(QStringLiteral("name"), tr("Port name"), QStringLiteral("1")),
          flag(QStringLiteral("excite"), tr("Fed"), true, tr("Swept: each port fed in turn, the others matched - the S-matrix"))},
         {}, {}, false, false, QStringLiteral("port"),
         tr("A port across a waveguide: its first mode (found on the port's line) fed at 1 W, and taken out matched; the "
            "S-parameters ewfd.S<i><j> (real and imaginary parts), ewfd.S<i><j>dB; the first port fed's reflectance "
            "|Sii|², transmittance and absorptance, ewfd.R, ewfd.T, ewfd.A.")});
    // Light through a 3D model's waveguides: an eigenmode expansion along an
    // axis of its plan (fem3_eme.h) - its cuts' modes by the 2D mode solver,
    // joined by mode matching -, its ports' modes the S-parameters'. In a 2D
    // model, the plane's (fem_eme.h): each cut a line, its modes the 1D
    // solver's, Ez or Hz.
    {
        // (Metal, magnetic or absorbing walls: PMLs' modes, kept as a basis,
        // gave an MMI more power out than in - fem3_eme.h, EmeSettings.)
        const QStringList walls = {QStringLiteral("pec"), QStringLiteral("pmc"), QStringLiteral("absorbing")};
        const QStringList wallLabels = {tr("Perfect electric conductor"), tr("Perfect magnetic conductor"),
                                        tr("Absorbing: a lossy layer outside (what radiates dies out)")};
        P axis = choice(QStringLiteral("axis"), tr("Light along"), {QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("path")},
                        {tr("+x"), tr("+y"), tr("A path: straight pieces, their corners bends")}, QStringLiteral("x"),
                        tr("The device's axis: it is cut across it, each cut's modes carried along it, its ports at its start and end. A "
                           "path - a bend, an S-bend, a ring's arc - its corners rounded by arcs of the bend radius, cut across each arc "
                           "along its radius, its modes there the bend's, in the bend's own frame"));
        // (A plane's walls may be a PML too: its modes kept, a 1D cut's few.)
        P sidesProp = choice(QStringLiteral("sides"), tr("Its sides"), walls + QStringList{QStringLiteral("pml")},
                             wallLabels + QStringList{tr("A PML outside (a 2D model's): what radiates goes out")}, QStringLiteral("pec"),
                             tr("The cross-section's walls across the axis: far enough that the guided modes have died away there; a "
                                "magnetic wall a plane of symmetry of a TE mode's E. Metal or magnetic walls keep what a junction radiates, "
                                "which comes back off them (an MMI's light out, a bend's, by a percent or more); absorbing ones let it die out "
                                "in a layer beyond them; a 2D model's PML, its stretched layer's modes a basis of what radiates"));
        sidesProp.choiceSpaces = {Spaces::All, Spaces::All, Spaces::All, Spaces::Plane};
        add({QStringLiteral("eme"), tr("Electromagnetic Waves, Eigenmode Expansion"), QStringLiteral("physics"), QStringLiteral("eme"), Level::Domain,
             {selectionProp(),
              inSpaces(choice(QStringLiteral("polarization"), tr("Field out of the plane"), {QStringLiteral("ez"), QStringLiteral("hz")},
                              {tr("Electric (Ez: its modes TE0, TE1...)"), tr("Magnetic (Hz: E in the plane - its modes TM0, TM1...)")},
                              QStringLiteral("ez")),
                       Spaces::Plane),
              axis,
              shownIf(expr(QStringLiteral("from"), tr("Device from"), QStringLiteral("length"), QString(),
                           tr("Where it begins along its axis (x, or y); empty: where the geometry does")),
                      QStringLiteral("axis!=path")),
              shownIf(expr(QStringLiteral("to"), tr("Device to"), QStringLiteral("length"), QString(), tr("Where it ends; empty: where the geometry does")),
                      QStringLiteral("axis!=path")),
              [&] {
                  P points;
                  points.key = QStringLiteral("points");
                  points.label = tr("Path's points (x, y)");
                  points.kind = P::Points;
                  points.unit = QStringLiteral("length");
                  points.defaultValue = QJsonArray{QJsonArray{QStringLiteral("0"), QStringLiteral("0")}, QJsonArray{QStringLiteral("10"), QStringLiteral("0")},
                                                   QJsonArray{QStringLiteral("10"), QStringLiteral("10")}};
                  points.tooltip = tr("From its start to its end, through each corner; the light along it from the first");
                  points.showIf = QStringLiteral("axis=path");
                  return points;
              }(),
              shownIf(expr(QStringLiteral("radius"), tr("Bend radius"), QStringLiteral("length"), QStringLiteral("5"),
                           tr("Each corner of the path rounded by an arc of this radius, tangent to its two pieces: the bend's centre line")),
                      QStringLiteral("axis=path")),
              choice(QStringLiteral("window"), tr("Cross-section"), {QStringLiteral("auto"), QStringLiteral("box")},
                     {tr("The geometry's, whole"), tr("A box of it")}, QStringLiteral("auto"),
                     tr("What each cut takes across the axis and in z: the field is nought beyond it (its walls below). A path's: a box, "
                        "across it from its left")),
              shownIf(pair(QStringLiteral("across"), tr("Across, from and to"), QStringLiteral("length"), QStringLiteral("-2"), QStringLiteral("2"),
                           tr("y from and to for light along x; x for light along y; across a path, from its centre line, positive to its "
                              "left")),
                      QStringLiteral("window=box")),
              inSpaces(shownIf(pair(QStringLiteral("height"), tr("z, from and to"), QStringLiteral("length"), QStringLiteral("-2"), QStringLiteral("2")),
                               QStringLiteral("window=box")),
                       Spaces::ThreeD),
              sidesProp,
              inSpaces(choice(QStringLiteral("floors"), tr("Its bottom and top"), walls, wallLabels, QStringLiteral("pec")), Spaces::ThreeD),
              shownIf(expr(QStringLiteral("absorberthickness"), tr("Absorbing layer's thickness"), QStringLiteral("length"), QStringLiteral("1[um]"),
                           tr("Outside the cross-section, of the material at its edge, metal behind it")),
                      QStringLiteral("sides=absorbing|sides=pml|floors=absorbing")),
              shownIf(expr(QStringLiteral("absorberkappa"), tr("Its extinction κ at the back"), QString(), QStringLiteral("1"),
                           tr("Growing as the square of the depth to this, in its steps: the light that reaches its back and comes "
                              "again some e^-5 of it (1 µm at 1550 nm)")),
                      QStringLiteral("sides=absorbing|floors=absorbing")),
              shownIf(integer(QStringLiteral("absorbersteps"), tr("Its steps"), 4, tr("Of its extinction, from the window out (1: κ throughout)")),
                      QStringLiteral("sides=absorbing|floors=absorbing")),
              integer(QStringLiteral("modes"), tr("Modes of each cut"), 40,
                      tr("What the expansion carries: the guided modes and enough of the rest (the window's) that what a junction "
                         "scatters is caught - more for a wide section (an MMI's), and a check of the S-parameters with more")),
              choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")}, {tr("Linear"), tr("Quadratic")},
                     QStringLiteral("2")),
              expr(QStringLiteral("resolution"), tr("Elements per wavelength"), QString(), QStringLiteral("15"),
                   tr("Of each cut's mesh, in each material: λ0/n over this - and four across each layer at least")),
              expr(QStringLiteral("cell"), tr("Longest cell where the cut changes"), QStringLiteral("length"), QStringLiteral("0.5[um]"),
                   tr("A taper or a curve is cut in steps no longer than this, each its middle's cut (a staircase): shorter, nearer "
                      "the smooth device"))},
             {QStringLiteral("eme/port"), QStringLiteral("eme/periodic")}, {}, false, false, QStringLiteral("eme"),
             tr("Light through a device's waveguides - a straight guide, a taper, an MMI, a directional coupler, a bend, a grating "
                "(its period drawn once in a Periodic Section, or every tooth) - along an "
                "axis of its plan or a path whose corners are bends, by eigenmode expansion: the device cut across its axis wherever "
                "its cross-section changes (in steps where it changes all along), each cut's modes found by the full-vector mode "
                "solver (a bend's in the bend's own frame), the cuts joined by mode matching - forward and backward, so reflections "
                "too - and each section's modes carried along it as e^-jβs. "
                "Its Optical Ports' modes give the S-parameters (eme.S21, eme.S21dB, eme.S21_arg), at each wavelength of a "
                "Wavelength Domain step - the materials' dispersion in it. In a 2D model, the 2D problem as drawn: each cut a line "
                "across the axis, its modes Ez's (TE) or Hz's (TM) - a slab's, not a 3D guide's -, and its field in the plane "
                "(eme.Ez or eme.Hz, with its _im, and eme.normE or eme.normH) its first fed port mode's, fed as a Wave Equation, Electric's port "
                "feeds it, built from each cell's modes forward and back - none where a Periodic Section repeats, the geometry "
                "showing one period.")});
        add({QStringLiteral("eme/port"), tr("Optical Port"), QStringLiteral("eme"), QStringLiteral("terminal"), Level::None,
             {text(QStringLiteral("name"), tr("Port name"), QStringLiteral("1")),
              choice(QStringLiteral("end"), tr("At"), {QStringLiteral("start"), QStringLiteral("end")}, {tr("The start of the axis"), tr("Its end")},
                     QStringLiteral("start")),
              choice(QStringLiteral("window"), tr("Over"), {QStringLiteral("whole"), QStringLiteral("box")},
                     {tr("The whole cross-section"), tr("A box of it: its waveguide's")}, QStringLiteral("whole"),
                     tr("Two or more ports at an end each take a box round its own waveguide (an MMI's outputs, a coupler's arms)")),
              shownIf(pair(QStringLiteral("across"), tr("Across, from and to"), QStringLiteral("length"), QStringLiteral("-1"), QStringLiteral("1"),
                           tr("y from and to for light along x; x for light along y; across a path, from its centre line at that end, "
                              "positive to its left")),
                      QStringLiteral("window=box")),
              inSpaces(shownIf(pair(QStringLiteral("height"), tr("z, from and to"), QStringLiteral("length"), QStringLiteral("-1"), QStringLiteral("1")),
                               QStringLiteral("window=box")),
                       Spaces::ThreeD),
              text(QStringLiteral("modes"), tr("Its modes"), QStringLiteral("TE0"),
                   tr("The modes it takes, each an S-parameter's port: by polarization and order (TE0, TM0, TE1 - TE where most of its "
                      "transverse E lies across the axis in the plane), or by index (1, 2), split by commas")),
              flag(QStringLiteral("excite"), tr("Fed"), true, tr("Each of its modes fed in turn: their columns of the S-matrix"))},
             {}, {}, false, false, QStringLiteral("op"),
             tr("Where light comes in and goes out: the modes of the device's cross-section at the start or end of its axis (or of "
                "a box of it), each normalized to 1 W; the S-parameters between them.")});
        add({QStringLiteral("eme/periodic"), tr("Periodic Section"), QStringLiteral("eme"), QStringLiteral("periodic"), Level::None,
             {expr(QStringLiteral("from"), tr("Period from"), QStringLiteral("length"), QStringLiteral("0"),
                   tr("Where the period drawn begins along the axis: x, or y (along a path, from its start)")),
              expr(QStringLiteral("to"), tr("Period to"), QStringLiteral("length"), QStringLiteral("1"), tr("Where it ends: its length the period's")),
              expr(QStringLiteral("periods"), tr("Periods"), QString(), QStringLiteral("10"),
                   tr("How many times the period is taken in a row, in its place: a whole number, or a parameter of one - which a "
                      "Parametric Sweep may run over, the cuts solved once"))},
             {}, {}, false, false, QStringLiteral("per"),
             tr("A grating or a Bragg mirror drawn once: the device's cells from Period from to Period to - one period, as drawn - taken "
                "Periods times in a row in their place, the period's S-matrix and the junction back to its start raised to that power. "
                "The geometry shows the one period; the S-parameters are the whole grating's, all its periods long. (A grating drawn "
                "tooth by tooth is solved as it is: its two cuts and their two junctions once, however many teeth.) Its stopband sits "
                "where its cuts' indices put it: some 30 to 40 elements per wavelength. Where E crosses its steps - a silicon wire's TE "
                "sidewall grating - its reflection converges slowly with the modes and the mesh: a 2D one checked against the full-wave "
                "solver came 7 to 15 % short; check it with more of both.")});
    }

    // Light through a 3D model's devices by the finite element method
    // (fem3_wave.h): E on edge elements of its prism mesh, ports that absorb
    // their cut's modes, PMLs - the S-parameters at each wavelength.
    add({QStringLiteral("waves3"), tr("Electromagnetic Waves, Frequency Domain"), QStringLiteral("physics"), QStringLiteral("ewfd"), Level::None,
         {choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")},
                 {tr("Linear (Whitney's edges)"), tr("Quadratic")}, QStringLiteral("2"),
                 tr("Quadratic: a waveguide's phase right to some 1e-4 rad a micrometre at fifteen elements per wavelength, and a "
                    "junction's S to 0.1 % at five in each material; linear wants some three times finer")),
          expr(QStringLiteral("portresolution"), tr("Ports' elements per wavelength"), QString(), QStringLiteral("30"),
               tr("Of each port's cut, whose modes the port absorbs: λ0/n over this in each material")),
          flag(QStringLiteral("throughpml"), tr("Ports through the PMLs"), false,
               tr("Off: a port's faces on a PML left out, metal behind the PML there, its modes the window's inside. On: kept, its "
                  "modes those of the cross-section with the PMLs stretched as the 3D field's are - the PMLs' own modes then crowd "
                  "its cut's (some eight times the modes found for those it absorbs)")),
          choice(QStringLiteral("sweep"), tr("Sweep"), {QStringLiteral("fast"), QStringLiteral("exact")},
                 {tr("Fast: a few wavelengths solved, the rest on their solutions (a reduced basis), each checked"),
                  tr("Exact: every wavelength solved")},
                 QStringLiteral("fast"),
                 tr("A Wavelength Domain step of more than three wavelengths. Fast: its band's ends and middle solved exactly - each a "
                    "factorization - with their solutions' derivatives in frequency (each a solve of the same factors), every other "
                    "wavelength on the space they span (a reduced basis), its residual checked, and another solved exactly where the "
                    "largest is, until the residuals are under the tolerance or the last one solved moved no S by more: some three to "
                    "six factorizations however many the wavelengths (a Y-branch of 956,000 unknowns, 49 wavelengths: 4 factorizations, "
                    "383 s for some 40 minutes, |S|² within 2e-6). Exact: each one its own - the answer for a few wavelengths far apart")),
          shownIf(expr(QStringLiteral("sweeptolerance"), tr("Its tolerance"), QString(), QStringLiteral("1e-5"),
                       tr("Each wavelength's residual |K x - b| on the reduced basis, of |b|: |S|² then within some as much of each "
                          "wavelength's own solve (a Y-branch's: 4.6e-5 gave 3e-5, 5e-6 4e-6)")),
                  QStringLiteral("sweep=fast"))},
         {QStringLiteral("waves3/port"), QStringLiteral("waves3/pml")}, {}, false, false, QStringLiteral("ewfd"),
         tr("Light through a 3D device - a junction, a bend, a crossing, a Y-branch, an MMI, a grating - by the finite element method "
            "at each wavelength of a Wavelength Domain step: E on edge elements (Nédélec's) of the prism mesh, the curl-curl equation "
            "∇ × µr⁻¹ ∇ × E - k0² εr E = 0 over the whole geometry (εr = (n - jκ)², each material's at the wavelength), metal on its "
            "outside but where an Optical Port is - which absorbs every mode of its cross-section it takes (found by the full-vector "
            "mode solver, as many as asked) - and Perfectly Matched Layers let light out. Its ports' modes give the S-parameters "
            "(ewfd.S21, ewfd.S21dB, ewfd.S21_arg; ewfd.R, ewfd.T over the modes taken, ewfd.Rall, ewfd.Tall over every mode "
            "carrying power at the ports - taken or not, a window's own too), and the first port mode fed its field (ewfd.normE, ewfd.Ex, "
            "ewfd.Ey, ewfd.Ez: |E| and E's real parts, rms, of 1 W fed). The mesh must resolve the wavelength in each material - its "
            "longest edges a quarter of λ0/n at quadratic order (a size per domain), checked; its memory is said before it starts (some 20 kB an "
            "unknown) and the solve refused past the limit (Multiphysics 3D > Settings).")});
    add({QStringLiteral("waves3/port"), tr("Optical Port"), QStringLiteral("ewfd"), QStringLiteral("terminal"), Level::Boundary,
         {selectionProp(none), text(QStringLiteral("name"), tr("Port name"), QStringLiteral("1")),
          text(QStringLiteral("modes"), tr("Its modes"), QStringLiteral("TE0"),
               tr("The modes it takes, each an S-parameter's port: by polarization and order (TE0, TM0, TE1 - TE where most of its "
                  "transverse E lies across the guide in the plane), or by index (1, 2), split by commas")),
          integer(QStringLiteral("absorbed"), tr("Modes it absorbs"), 20,
                  tr("Its cross-section's modes it lets out - those it takes and the rest, guided or not, so that what reaches it "
                     "leaves as down a waveguide going on: more where light reaches it scattered (near a junction)")),
          flag(QStringLiteral("excite"), tr("Fed"), true, tr("Each of its modes fed in turn: their columns of the S-matrix"))},
         {}, {}, false, false, QStringLiteral("op"),
         tr("Where light comes in and goes out: the end of a waveguide - its faces in one vertical plane on the geometry's outside. "
            "Its modes, each normalized to 1 W, are the S-parameters' ports; it absorbs as many of its cross-section's modes as "
            "asked. Or inside, its waveguide going on into a Perfectly Matched Layer behind it: the PML takes everything that "
            "reaches the port, radiation and modes past those absorbed alike, where a port on the outside reflects what is not "
            "among its modes - the more accurate where scattered light reaches the port's plane (a Y-branch's T 0.3 % apart). "
            "All of a solve's ports one kind or the other.")});
    add({QStringLiteral("waves3/pml"), tr("Perfectly Matched Layer"), QStringLiteral("ewfd"), QStringLiteral("pml"), Level::Domain,
         {selectionProp(none),
          expr(QStringLiteral("reflection"), tr("Its reflection"), QString(), QStringLiteral("1e-6"),
               tr("Of a wave at normal incidence, from its outside and back: its stretching's strength"))},
         {}, {}, false, false, QStringLiteral("pml"),
         tr("Domains that absorb what reaches them: stretched outward from the box of the rest (s = 1 - jσ0 ξ², σ0 = 1.5 ln(1/R)/(k d)) - "
            "boxes round the device, in the material at its edge, half a micrometre or more thick.")});

    // Light through a 3D model's devices in the time domain (fem3_wavetd.cpp):
    // the frequency domain's equation stepped by the trapezoidal rule, one
    // pulse - the S-parameters at every wavelength of the step.
    add({QStringLiteral("waves3t"), tr("Electromagnetic Waves, Time Domain"), QStringLiteral("physics"), QStringLiteral("ewtd"), Level::None,
         {choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")},
                 {tr("Linear (Whitney's edges)"), tr("Quadratic")}, QStringLiteral("2"),
                 tr("As the frequency domain's: its steps' transforms are its solutions")),
          expr(QStringLiteral("portresolution"), tr("Ports' elements per wavelength"), QString(), QStringLiteral("30"),
               tr("Of each port's cut, whose modes its source sends and its monitor splits the field into: λ0/n over this in each "
                  "material")),
          expr(QStringLiteral("stepsperperiod"), tr("Steps a period"), QString(), QStringLiteral("6"),
               tr("At the band's middle. The steps' error is not an inaccuracy but a shift of frequency, known and undone (ω' = "
                  "(2/Δt) tan(ωΔt/2)): fewer steps a run, as long as four or more")),
          expr(QStringLiteral("decay"), tr("Settled at"), QString(), QStringLiteral("1e-5"),
               tr("The run stops once the ports' fields, after the pulse, have fallen to this of their peak: the transforms' "
                  "truncation")),
          integer(QStringLiteral("maxsteps"), tr("Most steps"), 200000, tr("Unsettled by then: said, as a warning")),
          choice(QStringLiteral("fieldsat"), tr("Field kept at"), {QStringLiteral("few"), QStringLiteral("middle"), QStringLiteral("all"), QStringLiteral("none")},
                 {tr("Five wavelengths, evenly over the band"), tr("The wavelength nearest the band's middle"), tr("Every wavelength"),
                  tr("None: the S-parameters only")},
                 QStringLiteral("few"),
                 tr("The wavelengths whose field (ewtd.normE...) is kept - each transformed at every step, a complex vector of the "
                    "unknowns: fifty of them as long as the rest of a step, and their memory. The S-parameters at every wavelength "
                    "whatever this is; the field elsewhere nought"))},
         {QStringLiteral("waves3t/port"), QStringLiteral("waves3t/pml")}, {}, false, false, QStringLiteral("ewtd"),
         tr("Light through a 3D device in the time domain by the finite element method: one pulse for every wavelength of a "
            "Wavelength Domain step. The frequency domain's curl-curl equation (Electromagnetic Waves, Frequency Domain) stepped by "
            "the trapezoidal rule - each step a solve of one real, positive definite matrix, factorized once (Cholesky), the PMLs' "
            "and the materials' terms recursions of their own -, so that the steps' Fourier transforms are the frequency domain's "
            "solutions exactly, at frequencies shifted as the steps say and undone. Each port needs a PML behind it: its waveguide "
            "going on into a Perfectly Matched Layer, the port on the face between - a source there (a sheet of current, its mode "
            "with a Gaussian pulse in time) and a monitor (the field on the device's side split into its modes' waves). The "
            "S-parameters (ewtd.S21, ewtd.S21dB; ewtd.R and ewtd.T over the modes taken, ewtd.Rall and ewtd.Tall over every "
            "mode carrying power at the ports, taken or not) at each wavelength, the first fed port mode's field (ewtd.normE, ewtd.Ex...) at those asked. Each material's ε fitted "
            "over the band - ε∞, a conductivity and a Lorentz pole -, its error in the log. Its memory: a real factorization (half "
            "the frequency domain's complex one) and, for each fed port mode, the steps' history and the PMLs' states - so less "
            "than the frequency domain's only with few fed: feed the mode whose column you want, and let Rall and Tall count the rest. "
            "Its time: the steps (much the same for one wavelength or fifty), then each wavelength's ports' modes, side by side "
            "- so it gains on the frequency domain with many wavelengths.")});
    add({QStringLiteral("waves3t/port"), tr("Optical Port"), QStringLiteral("ewtd"), QStringLiteral("terminal"), Level::Boundary,
         {selectionProp(none), text(QStringLiteral("name"), tr("Port name"), QStringLiteral("1")),
          text(QStringLiteral("modes"), tr("Its modes"), QStringLiteral("TE0"),
               tr("The modes it takes, each an S-parameter's port: by polarization and order (TE0, TM0, TE1), or by index (1, 2), "
                  "split by commas")),
          integer(QStringLiteral("absorbed"), tr("Modes it counts"), 10,
                  tr("Its cross-section's modes found at each wavelength - those carrying power counted in what leaves (the "
                     "balance, Rall and Tall), taken or not")),
          flag(QStringLiteral("excite"), tr("Fed"), true,
               tr("Its modes fed - all at once, a pulse each: their columns of the S-matrix. Each fed mode is a column of every "
                  "step's solve, history and PML states - twenty fed some five times the steps' time and more memory than the "
                  "frequency domain's: take only the modes whose S-parameters you want (Rall and Tall count every mode carrying power)"))},
         {}, {}, false, false, QStringLiteral("op"),
         tr("Where light comes in and goes out: the faces in one vertical plane between the device and a PML its waveguide goes on "
            "into. Its modes, each normalized to 1 W, are the S-parameters' ports.")});
    add({QStringLiteral("waves3t/pml"), tr("Perfectly Matched Layer"), QStringLiteral("ewtd"), QStringLiteral("pml"), Level::Domain,
         {selectionProp(none),
          expr(QStringLiteral("reflection"), tr("Its reflection"), QString(), QStringLiteral("1e-6"),
               tr("Of a wave at normal incidence, from its outside and back: its stretching's strength"))},
         {}, {}, false, false, QStringLiteral("pml"),
         tr("Domains that absorb what reaches them, as the frequency domain's (s = 1 + σ/(jk0), σ the same at every frequency): boxes "
            "round the device and behind each port.")});

    // Light through a layered 3D device in 2.5D (fem3_var.h): each column of
    // its plan weighed by the reference column's slab mode into a 2D problem
    // in the plan - the variational effective-index method -, solved at each
    // wavelength by the plane's frequency-domain wave solver.
    add({QStringLiteral("waves25"), tr("Electromagnetic Waves, 2.5D (variational)"), QStringLiteral("physics"), QStringLiteral("ewv"), Level::None,
         {choice(QStringLiteral("polarization"), tr("Polarization"), {QStringLiteral("te"), QStringLiteral("tm")},
                 {tr("Slab-TE: E along the layers (the plan's Hz)"), tr("Slab-TM: E across the layers (the plan's Ez)")}, QStringLiteral("te"),
                 tr("Of the reference column's slab mode - a silicon wire's TE0 is slab-TE")),
          choice(QStringLiteral("method"), tr("Effective index"), {QStringLiteral("variational"), QStringLiteral("plain")},
                 {tr("Variational: each column weighed by the reference column's mode"), tr("Plain: each column's own slab index")},
                 QStringLiteral("variational"),
                 tr("Variational (Hammer and Ivanova 2009): defined for every column. Plain: kept for comparison with the literature; a "
                    "column that guides no slab mode of its own (a wire's oxide) has no plain index. A 500 by 220 nm silicon wire's TE0 at "
                    "1550 nm: 2.39 by the one (its cladding variational; 2.49 bulk), some 2.49 by the other, 2.44 in 3D")),
          shownIf(choice(QStringLiteral("cladding"), tr("Cladding"), {QStringLiteral("bulk"), QStringLiteral("variational")},
                         {tr("Bulk: its own ε weighed by the reference column's mode"), tr("Variational: as every other column")},
                         QStringLiteral("bulk"),
                         tr("A column that guides no slab mode, of its own or as the reduction weighs it (its slabs of no solid taken as the "
                            "reference column's) - a wire's oxide, not a core with nothing over it. Variational, a silicon wire's "
                            "oxide takes N² near nought - 0.036 at 1500 nm, below it past some 1570 nm: the plan's cladding nearly ε = 0, its spectrum "
                            "resonating where the device does not and its PMLs giving out power. Bulk: its N² its own ε weighed by the "
                            "reference's mode, the variational form without its X'² term (slab-TM: µ 1) - the oxide's own 2.085; the "
                            "variational kept for low-contrast stacks, where it holds")),
                  QStringLiteral("method=variational")),
          flag(QStringLiteral("force"), tr("Solve near ε = 0"), false,
               tr("A plan whose N² comes near nought - under 1 % of the reference column's n_r² - is refused: its medium there nearly "
                  "ε = 0, resonating where the device does not. On: solved all the same, said")),
          choice(QStringLiteral("reference"), tr("Reference column"), {QStringLiteral("auto"), QStringLiteral("point")},
                 {tr("The fed port's core"), tr("At a point of the plan")}, QStringLiteral("auto"),
                 tr("The column whose slab mode X(z) the others are weighed by: the fed port's most guiding column, or the one at a point")),
          shownIf(expr(QStringLiteral("refx"), tr("Its x"), QStringLiteral("length"), QStringLiteral("0")), QStringLiteral("reference=point")),
          shownIf(expr(QStringLiteral("refy"), tr("Its y"), QStringLiteral("length"), QStringLiteral("0")), QStringLiteral("reference=point")),
          choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")}, {tr("Linear"), tr("Quadratic")},
                 QStringLiteral("2"), tr("Of the plan's elements: the 2D problem small enough for quadratic")),
          expr(QStringLiteral("resolution"), tr("Elements per wavelength"), QString(), QStringLiteral("10"),
               tr("Of the plan: λ0/N over this in each plan domain (N one at least), at the shortest wavelength - the plan meshed once "
                  "for the whole sweep, of its own sizes, not the 3D mesh's")),
          expr(QStringLiteral("zmesh"), tr("Slab's elements"), QStringLiteral("length"), QString(),
               tr("The reference column's slab mode's elements along z (quadratic); empty: λ0/(40 n) in the largest index"))},
         {QStringLiteral("waves25/port"), QStringLiteral("waves25/pml"), QStringLiteral("waves25/pec"), QStringLiteral("waves25/pmc")}, {}, false, false,
         QStringLiteral("ewv"),
         tr("Light through a layered 3D device in 2.5D at each wavelength of a Wavelength Domain step - an MMI, a crossing, a Y-junction, "
            "a directional coupler, a ring in the plane - in seconds a wavelength, not the full wave's minutes. The variational "
            "effective-index method (Hammer and Ivanova, Opt. Quantum Electron. 41, 267 (2009); what varFDTD solves): the reference "
            "column's fundamental slab mode X(z) found along z, each column of the plan weighed by it into the permittivity N² of a 2D "
            "problem in the plan (slab-TM: its permeability too), which the plane's frequency-domain wave solver solves - Hz for "
            "slab-TE, Ez for slab-TM; each wavelength's N² its own (the slab's dispersion); a column that guides no slab mode, of its own "
            "or as the reduction weighs it (a wire's oxide, not a core with nothing over it), its own ε weighed by the reference's "
            "mode, as its Cladding says - its variational N² near nought for silicon. Its ports, PMLs and walls take the full "
            "wave's selections, so one model holds both, a study's Physics choosing; its globals the full wave's names with its own tag: "
            "ewv.S21, ewv.S21dB, ewv.R, ewv.T, ewv.L; its field (ewv.normE...) the method's - slab-TE E = X(z) E(x, y); slab-TM H = X(z) "
            "H(x, y), its E across the layers jumping as the device's ε does; a lossy stack's loss each column's own. What it does not capture: radiation "
            "out of the plane - into the substrate and the cladding, most of a well-made crossing's insertion loss -, so its loss is "
            "too low, and must not be quoted as the device's; stacks that change gradually in z (vertical tapers, grating couplers); "
            "coupling between slab polarizations (TE to TM, slanted sidewalls); several guiding layers (SiN over silicon) - its one "
            "reference mode cannot hold them. Check a design it finds by a 3D solve.")});
    add({QStringLiteral("waves25/port"), tr("Optical Port"), QStringLiteral("ewv"), QStringLiteral("terminal"), Level::Boundary,
         {selectionProp(none), text(QStringLiteral("name"), tr("Port name"), QStringLiteral("1")),
          flag(QStringLiteral("excite"), tr("Fed"), true, tr("Its mode fed: its column of the S-matrix"))},
         {}, {}, false, false, QStringLiteral("op"),
         tr("The end of a waveguide: its faces in one vertical plane on the geometry's outside - their line in the plan the 2D port, "
            "its first mode (TE0 of the plan's guide, or TM0) fed at 1 W and taken out matched. Its β/k0 in the log, beside a full "
            "wave's port's neff on the same plane: how near the reduction is for that guide.")});
    add({QStringLiteral("waves25/pml"), tr("Perfectly Matched Layer"), QStringLiteral("ewv"), QStringLiteral("pml"), Level::Domain,
         {selectionProp(none),
          expr(QStringLiteral("reflection"), tr("Its reflection"), QString(), QStringLiteral("1e-6"),
               tr("Of a wave at normal incidence, from its outside and back: its stretching's strength"))},
         {}, {}, false, false, QStringLiteral("pml"),
         tr("Domains that absorb what reaches them - the plan domains whose whole column is a PML's. One above or below the device "
            "alone (a floor's) is no region of the plan: its cells taken as their material, said once.")});
    add({QStringLiteral("waves25/pec"), tr("Perfect Electric Conductor"), QStringLiteral("ewv"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none)}, {}, {}, false, false, QStringLiteral("pec"),
         tr("Walls (vertical faces) whose line in the plan is metal - the geometry's outside's by default: a half model's symmetry "
            "plane where E is normal to it (a slab-TE wire's TE0 cut along its middle).")});
    add({QStringLiteral("waves25/pmc"), tr("Perfect Magnetic Conductor"), QStringLiteral("ewv"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none)}, {}, {}, false, false, QStringLiteral("pmc"),
         tr("Walls whose line in the plan is a magnetic wall: a half model's symmetry plane where E lies in it (a slab-TM wire's "
            "TM0 cut along its middle).")});

    // A 3D model's RF structure by the finite element method in full
    // (fem3_rf.h): E on edge elements of its prism mesh at each frequency of
    // a Frequency Domain step - lumped and waveguide ports, perfect and lossy
    // metal, lumped elements, absorbing boundaries, PMLs; the S-parameters.
    {
        const QStringList dirs{QStringLiteral("auto"), QStringLiteral("+z"), QStringLiteral("-z"), QStringLiteral("+x"),
                               QStringLiteral("-x"), QStringLiteral("+y"), QStringLiteral("-y")};
        const QStringList dirLabels{tr("Up (+z) - its faces walls"), tr("+z"), tr("-z"), tr("+x"), tr("-x"), tr("+y"), tr("-y")};
        auto direction = [&](const QString& tip) { return choice(QStringLiteral("direction"), tr("Direction"), dirs, dirLabels, QStringLiteral("auto"), tip); };
        add({QStringLiteral("rf3"), tr("Electromagnetic Waves, RF"), QStringLiteral("physics"), QStringLiteral("rf"), Level::None,
             {choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")},
                     {tr("Linear (Whitney's edges)"), tr("Quadratic")}, QStringLiteral("1"),
                     tr("Linear: some ten elements a wavelength in each material, few unknowns (a 3D model's physics' default). "
                        "Quadratic: a line's S to some 1e-5 at a twelfth of a wavelength an element - some eight times the unknowns of "
                        "the same mesh, for a coarser one")),
              choice(QStringLiteral("sweep"), tr("Sweep"), {QStringLiteral("fast"), QStringLiteral("exact")},
                     {tr("Fast: a few frequencies solved, the rest on their solutions (a reduced basis), each checked"),
                      tr("Exact: every frequency solved")},
                     QStringLiteral("fast"),
                     tr("A Frequency Domain step of more than three frequencies. Fast: the band's ends and middle solved exactly - "
                        "each a factorization, and its solution's moments (two more solves of the same factors) -, every other "
                        "frequency on the space they span, its residual checked, and another solved exactly where the largest is, "
                        "until every residual is under the tolerance: a few factorizations however many the frequencies. Exact: "
                        "each its own")),
              shownIf(expr(QStringLiteral("sweeptolerance"), tr("Its tolerance"), QString(), QStringLiteral("1e-4"),
                           tr("Each frequency's residual |K x - b| on the reduced basis, of |b|: the S-parameters within some as much "
                              "of an exact solve's")),
                      QStringLiteral("sweep=fast")),
              expr(QStringLiteral("portresolution"), tr("Waveguide ports' elements per wavelength"), QString(), QStringLiteral("20"),
                   tr("Of each waveguide port's cut, whose modes the 2D mode solver finds: λ/n over this in each material")),
              integer(QStringLiteral("portacross"), tr("Waveguide ports' elements across"), 12,
                      tr("And at least so many across each rectangle of the cut - a coax's inner conductor's corners want them "
                         "(a TEM mode's |S11| 0.0105 at four, 0.0018 at eight, 0.0014 at sixteen)"))},
             {QStringLiteral("rf3/lumpedport"), QStringLiteral("rf3/port"), QStringLiteral("rf3/pec"), QStringLiteral("rf3/metal"),
              QStringLiteral("rf3/pmc"), QStringLiteral("rf3/impedance"), QStringLiteral("rf3/scattering"), QStringLiteral("rf3/lumpedelement"),
              QStringLiteral("rf3/pml")},
             {}, false, false, QStringLiteral("rf"),
             tr("An RF structure in 3D - a microstrip line, a filter, a transition, a connector, an antenna's feed - by the finite "
                "element method at each frequency of a Frequency Domain step: E on edge elements (Nédélec's) of the prism mesh, "
                "∇ × µr⁻¹ ∇ × E - k0² εc E = 0, εc = εr (1 - j tan δ) - jσ/(ωε0) of each material. The geometry's outside is a "
                "perfect conductor but where a feature says otherwise; a Metal Domain is one inside (a trace, a ground, a coax's "
                "inner conductor), a Perfect Electric Conductor a sheet. Lumped Ports bridge a gap between conductors (E taken as "
                "uniform across it, a reference impedance of 50 Ω); waveguide Ports absorb their cross-section's modes. The "
                "S-parameters between the ports (rf.S11, rf.S21dB, rf.S21_arg; rf.Zin_1, rf.VSWR_1 at each fed lumped port; "
                "rf.Z11 where every port is lumped; rf.L, the share of the first fed port's power lost - radiated or absorbed), "
                "and the first fed port's field (rf.normE, rf.Ex, rf.Ey, rf.Ez: |E| and E's real parts, rms, of 1 W fed). The "
                "mesh must resolve the wavelength in each material - its longest edges a quarter of λ/n at quadratic order -, "
                "checked; its memory is said before it starts and the solve refused past the limit (Multiphysics 3D > Settings). "
                "A Touchstone export writes the S-matrix (# Hz S RI R z0).")});
        add({QStringLiteral("rf3/lumpedport"), tr("Lumped Port"), QStringLiteral("rf"), QStringLiteral("terminal"), Level::Boundary,
             {selectionProp(none), text(QStringLiteral("name"), tr("Port name"), QStringLiteral("1")),
              direction(tr("Along which E is taken across the gap - from the conductor it starts on to the one it ends on (the "
                           "port's voltage the field's integral that way): up from a ground for a microstrip's. Its faces must lie "
                           "along it")),
              expr(QStringLiteral("z0"), tr("Reference impedance"), QStringLiteral("Ohm"), QStringLiteral("50[Ohm]"),
                   tr("The S-parameters' at this port, and the load it is while another is fed")),
              flag(QStringLiteral("excite"), tr("Fed"), true, tr("Its field kept when it is the first fed (each port's S column is made in any case)"))},
             {}, {}, false, false, QStringLiteral("lport"),
             tr("A port across a gap between two conductors - a rectangle from a trace's end down to its ground, or across a slot: "
                "E taken as uniform along its direction there, its voltage V = (L/A) ∫ E·ê dS, its current spread evenly across "
                "its width. Loaded by its reference impedance while another is fed. Small against the wavelength (a tenth or "
                "less), as a lumped port is.")});
        add({QStringLiteral("rf3/port"), tr("Port"), QStringLiteral("rf"), QStringLiteral("terminal"), Level::Boundary,
             {selectionProp(none), text(QStringLiteral("name"), tr("Port name"), QStringLiteral("1")),
              text(QStringLiteral("modes"), tr("Its modes"), QStringLiteral("1"),
                   tr("The modes it takes, each an S-parameter's port: by index from 1 (the fastest first: a rectangular guide's "
                      "TE10, a coax's TEM), split by commas")),
              integer(QStringLiteral("absorbed"), tr("Modes it absorbs"), 5,
                      tr("Its cross-section's modes it lets out - those it takes and the next, evanescent ones a discontinuity near it "
                         "stirs")),
              flag(QStringLiteral("excite"), tr("Fed"), true, tr("Its field kept when it is the first fed"))},
             {}, {}, false, false, QStringLiteral("wport"),
             tr("A waveguide port: faces in one vertical plane on the geometry's outside - a guide's end, a coax's or a "
                "microstrip's cross-section with the box round it. Its cross-section's modes are the 2D mode solver's (its metal "
                "domains holes in the cut, its outline metal), each normalized to 1 W; it absorbs as many as asked, so what "
                "reaches it leaves as down its guide going on.")});
        add({QStringLiteral("rf3/pec"), tr("Perfect Electric Conductor"), QStringLiteral("rf"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp(none)}, {}, {}, false, false, QStringLiteral("pec"),
             tr("Tangential E nought: a perfect conductor's surface - the geometry's outside's by default, a sheet inside it (a trace "
                "on a substrate's top as a face of no thickness).")});
        add({QStringLiteral("rf3/metal"), tr("Metal Domain"), QStringLiteral("rf"), QStringLiteral("domainfeature"), Level::Domain,
             {selectionProp(none)}, {}, {}, false, false, QStringLiteral("metal"),
             tr("Domains of a perfect conductor: E nought inside - a trace, a ground, a via, a coax's conductors drawn with their "
                "thickness. No material needed. Its loss, where it matters, by an Impedance Boundary on its faces (their tangential E then "
                "Zs n × H, the rest of it nought).")});
        add({QStringLiteral("rf3/pmc"), tr("Perfect Magnetic Conductor"), QStringLiteral("rf"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp(none)}, {}, {}, false, false, QStringLiteral("pmc"),
             tr("Tangential H nought on the geometry's outside: a plane of symmetry the field's E is normal to (half a "
                "microstrip, cut along its trace's middle, where its E has no component across).")});
        add({QStringLiteral("rf3/impedance"), tr("Impedance Boundary Condition"), QStringLiteral("rf"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp(none),
              expr(QStringLiteral("sigma"), tr("Electrical conductivity"), QStringLiteral("S/m"), QStringLiteral("5.8e7[S/m]"),
                   tr("The metal's: copper's 5.8e7 S/m")),
              expr(QStringLiteral("mur"), tr("Relative permeability"), QString(), QStringLiteral("1"))},
             {}, {}, false, false, QStringLiteral("imp"),
             tr("A good conductor's surface: E_t = Zs n × H, Zs = √(jωµ0µr/(σ + jωε0)) - its skin's loss and inner inductance, "
                "the metal thicker than its skin depth. On the outside one side; on a face inside both (a thin lossy sheet).")});
        add({QStringLiteral("rf3/scattering"), tr("Scattering Boundary Condition"), QStringLiteral("rf"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp(none)}, {}, {}, false, false, QStringLiteral("sbc"),
             tr("An open boundary on the geometry's outside: a plane wave reaching it at normal incidence leaves (n × ∇ × E = "
                "-jk n × (n × E)); obliquely a little comes back. Some λ/4 from what radiates; a PML takes more.")});
        add({QStringLiteral("rf3/lumpedelement"), tr("Lumped Element"), QStringLiteral("rf"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp(none),
              direction(tr("Along which its current flows across the gap; its faces must lie along it")),
              choice(QStringLiteral("kind"), tr("Its R, L and C"), {QStringLiteral("series"), QStringLiteral("parallel")},
                     {tr("In series"), tr("In parallel")}, QStringLiteral("series")),
              expr(QStringLiteral("R"), tr("Resistance"), QStringLiteral("Ohm"), QStringLiteral("50[Ohm]"), tr("0: none (in parallel: no resistor)")),
              expr(QStringLiteral("L"), tr("Inductance"), QStringLiteral("H"), QStringLiteral("0[H]"), tr("0: none")),
              expr(QStringLiteral("C"), tr("Capacitance"), QStringLiteral("F"), QStringLiteral("0[F]"), tr("0: none (in series: no capacitor - a short)"))},
             {}, {}, false, false, QStringLiteral("le"),
             tr("A resistor, inductor or capacitor - or a series or parallel RLC - across a gap between conductors, as a Lumped "
                "Port's: a chip component on a board, a termination.")});
        add({QStringLiteral("rf3/pml"), tr("Perfectly Matched Layer"), QStringLiteral("rf"), QStringLiteral("pml"), Level::Domain,
             {selectionProp(none),
              expr(QStringLiteral("reflection"), tr("Its reflection"), QString(), QStringLiteral("1e-6"),
                   tr("Of a wave at normal incidence, from its outside and back: its stretching's strength"))},
             {}, {}, false, false, QStringLiteral("pml"),
             tr("Domains that absorb what reaches them: stretched outward from the box of the rest (s = 1 - jσ/k0, σ = 1.5 ln(1/R) "
                "ξ²/(n d)) - boxes round a radiating structure, a quarter of a wavelength or more thick.")});
    }

    // Semiconductors.
    add({QStringLiteral("semiconductor"), tr("Semiconductor"), QStringLiteral("physics"), QStringLiteral("semi"), Level::Domain,
         {selectionProp(),
          choice(QStringLiteral("space"), tr("Solved"), {QStringLiteral("2d"), QStringLiteral("1d")},
                 {tr("2D: over the cross-section"), tr("1D: along a line across the layers, its solution of that coordinate alone")},
                 QStringLiteral("2d"),
                 tr("1D: a stack's vertically depleted junction under a mesa - solved along a line through \"at\" (a strip of its "
                    "own, its sides insulating: no lateral current), each node of its domains then taking the line's values at its "
                    "coordinate, as other physics read them; its contacts where the line ends (or meets an interface), their "
                    "currents the line's density through the narrowest of its domains across it (a mesa's). At rest alone "
                    "(stationary steps)")),
          shownIf(choice(QStringLiteral("axis"), tr("Line along"), {QStringLiteral("y"), QStringLiteral("x")}, {tr("y"), tr("x")}, QStringLiteral("y")),
                  QStringLiteral("space=1d")),
          shownIf(expr(QStringLiteral("at"), tr("Line through"), QStringLiteral("length"), QString(),
                       tr("x (y, the line along x) where it runs; empty: the middle of the physics' domains")),
                  QStringLiteral("space=1d")),
          shownIf(expr(QStringLiteral("h1d"), tr("Element size along the line"), QStringLiteral("m"), QStringLiteral("1[nm]"),
                       tr("A depletion region's edge wants a few Debye lengths' worth: 1 nm is 4 at 1e18 per cm³. A plain number is metres")),
                  QStringLiteral("space=1d")),
          expr(QStringLiteral("T"), tr("Temperature"), QStringLiteral("K"), QStringLiteral("300[K]"), tr("The lattice's, the same everywhere")),
          choice(QStringLiteral("heterojunctions"), tr("Heterojunctions"),
                 {QStringLiteral("abrupt"), QStringLiteral("thermionic"), QStringLiteral("tunnelling"), QStringLiteral("element")},
                 {tr("Abrupt: the bands' step at the interface"), tr("Abrupt, its carriers emitted over the step (thermionic)"),
                  tr("Abrupt, emitted over the step and tunnelling through its spike"),
                  tr("Graded over an element: the step along the wider gap's first")},
                 QStringLiteral("abrupt"),
                 tr("Abrupt: each side's carriers on its own bands up to the interface, their quasi-Fermi levels continuous across "
                    "it - drift-diffusion's heterojunction, the same with the mesh refined; a step's depletion and accumulation want "
                    "elements of a few Debye lengths there (1 nm at 1e19 per cm³). Graded over an element: the step spread along "
                    "the wider gap's first edges, a node on the interface the narrower gap's carriers over its whole box - an "
                    "intermixed interface the mesh's width, the current through it the mesh's (a laser's at 1.7 V from 2.2 mA to "
                    "77 µA as its rows were refined); a valence band's step a hole current crosses at high density (germanium's "
                    "holes into p⁺ silicon, its 0.5 eV) graded away, as tunnelling and intermixing make a real one's. "
                    "Thermionic: abrupt, its carriers crossing the step no faster than they arrive at it thermally, q v_R n "
                    "e^(-ΔE/kT) - v_R = √(kT/2π m*), m* the barrier's density of states' mass (Crowell and Sze's emission in series "
                    "with diffusion, the quasi-Fermi levels apart across it as the current asks): carriers piling up at an InP/InGaAs "
                    "step, a photodiode's under strong light. Tunnelling: and those beneath its top through its spike, (1 + δ) "
                    "times, a triangle's WKB transmission at the field beside it")),
          flag(QStringLiteral("noise"), tr("Noise"), false,
               tr("In each frequency step its noise too, by the impedance field: every edge's carriers' hops (diffusion's noise, "
                  "4kT/R at equilibrium), every node's pairs made and recombined (the light's shot noise), every ionization "
                  "(an APD's excess) - each carried to the contacts by its own Green's function: semi.Sn_<contact> (A²/Hz), "
                  "semi.in_, semi.Fshot_ (over 2q|I|), semi.SnL_ through a circuit's load, semi.NEP_ lit. A frequency step's "
                  "cost twice")),
          spatial(QStringLiteral("TL"), tr("Lattice temperature"), QStringLiteral("K"), QString(),
                  tr("Where it varies - a heat physics' ht.T, its source semi.H: self-heating. There the mobilities (TL/T)^-ζ (each "
                     "material model's ζ), the intrinsic density its material's at TL (its gap shown so), the saturation velocities "
                     "Quay's and impact ionization's coefficients van Overstraeten and de Man's γ; the carriers' kT T's. Empty: none")),
          expr(QStringLiteral("Bz"), tr("Magnetic flux density Bz"), QStringLiteral("T"), QStringLiteral("0[T]"),
               tr("Out of the plane: its Lorentz force turns each carrier's current, J = (J0 ∓ µH Bz ẑ×J0)/(1 + (µH Bz)²) - "
                  "electrons' minus, holes' plus -, µH = r µ the Hall mobility (the material model's Hall factors r): a Hall bar's "
                  "voltage across r I Bz/(q n t), its sign its carriers'. (In the plane a field turns the current out of it: "
                  "nothing in 2D.)")),
          inSpaces(expr(QStringLiteral("Bx"), tr("Magnetic flux density Bx"), QStringLiteral("T"), QStringLiteral("0[T]"),
                        tr("A 3D model's field along x: each carrier's current turned, J = (J0 + J0×β + (J0·β) β)/(1 + β²), β = ∓ r µ B "
                           "(electrons' minus)")),
                   Spaces::ThreeD),
          inSpaces(expr(QStringLiteral("By"), tr("Magnetic flux density By"), QStringLiteral("T"), QStringLiteral("0[T]"), tr("A 3D model's field along y")),
                   Spaces::ThreeD) },
         {QStringLiteral("semiconductor/model"), QStringLiteral("semiconductor/doping"), QStringLiteral("semiconductor/srh"),
          QStringLiteral("semiconductor/auger"), QStringLiteral("semiconductor/radiative"), QStringLiteral("semiconductor/generation"),
          QStringLiteral("semiconductor/optical"), QStringLiteral("semiconductor/impact"), QStringLiteral("semiconductor/btbt"),
          QStringLiteral("semiconductor/quantum"), QStringLiteral("semiconductor/densitygradient"),
          QStringLiteral("semiconductor/insulation"),
          QStringLiteral("semiconductor/ohmic"),
          QStringLiteral("semiconductor/schottky"), QStringLiteral("semiconductor/gate"), QStringLiteral("semiconductor/charge"),
          QStringLiteral("semiconductor/polarization"), QStringLiteral("semiconductor/traps"), QStringLiteral("semiconductor/surfacerec"),
          QStringLiteral("semiconductor/fn"), QStringLiteral("semiconductor/stimulated"), QStringLiteral("semiconductor/laser")},
         {QStringLiteral("semiconductor/model"), QStringLiteral("semiconductor/insulation")}, false, false, QStringLiteral("semi"),
         tr("Drift and diffusion of electrons and holes: Poisson's equation for the potential V, continuity for the carriers n and "
            "p (Boltzmann's statistics, or Fermi-Dirac's; band gap narrowing, dopants ionized in part, if the material model asks), "
            "their currents Scharfetter and Gummel's along each edge of linear triangles - across heterojunctions too, the bands' "
            "offsets by Anderson's rule (χ, Eg), abrupt at the interface (or graded over an element). Mobilities by doping, at an insulator's surface (Lombardi) and saturated, warmed "
            "by a lattice temperature TL; recombination, impact ionization, band-to-band tunnelling, interface traps, light's "
            "pairs; the carriers' heat semi.H for a heat physics; a quantum wells physics' states for its carriers "
            "(Schrödinger-Poisson). Domains whose material has no band gap are insulators: the potential alone. Solved by "
            "Newton's method from equilibrium, the contacts' voltages raised in steps, each started on the line of the last two "
            "solutions, longer after easy ones, halved where one fails (a sweep's next point from the last, on its last step's "
            "line), each told as it goes; at "
            "rest, in time, or small-signal in a frequency step (the contacts' conductance and capacitance matrices; lit, a "
            "photodiode's response).")});
    add({QStringLiteral("semiconductor/model"), tr("Semiconductor Material Model"), QStringLiteral("semi"), QStringLiteral("domainfeature"),
         Level::Domain,
         {selectionProp(), source,
          shownIf(expr(QStringLiteral("epsilonr"), tr("Relative permittivity εr"), QString(), QStringLiteral("11.7")), QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("Eg"), tr("Band gap Eg"), QStringLiteral("eV"), QStringLiteral("1.12[eV]")), QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("chi"), tr("Electron affinity χ"), QStringLiteral("eV"), QStringLiteral("4.05[eV]")), QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("Nc"), tr("Conduction band's effective density of states Nc"), QStringLiteral("1/m^3"),
                       QStringLiteral("2.8e19[1/cm^3]")),
                  QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("Nv"), tr("Valence band's effective density of states Nv"), QStringLiteral("1/m^3"),
                       QStringLiteral("1.04e19[1/cm^3]")),
                  QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("mun"), tr("Electron mobility µn"), QStringLiteral("m^2/(V*s)"), QStringLiteral("1400[cm^2/(V*s)]")),
                  QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("mup"), tr("Hole mobility µp"), QStringLiteral("m^2/(V*s)"), QStringLiteral("450[cm^2/(V*s)]")),
                  QStringLiteral("source=user")),
          choice(QStringLiteral("mobility"), tr("Mobility"),
                 {QStringLiteral("constant"), QStringLiteral("doping"), QStringLiteral("masetti"), QStringLiteral("arora"), QStringLiteral("dorkel"),
                  QStringLiteral("klaassen"), QStringLiteral("yamaguchi"), QStringLiteral("expression")},
                 {tr("Constant (the lattice's)"), tr("By doping (Caughey and Thomas)"), tr("By doping (Masetti)"),
                  tr("By doping and temperature (Arora)"), tr("With carrier-carrier scattering (Dorkel and Leturcq)"),
                  tr("Unified (Klaassen)"), tr("Inversion layers (Yamaguchi)"), tr("An expression")},
                 QStringLiteral("constant"),
                 tr("By doping: µmin + (µ - µmin)/(1 + (N/Nref)^α), N the donors and acceptors together; Masetti's µmin1 e^(-Pc/N) + "
                    "(µmax - µmin2)/(1 + (N/Cr)^α) - µ1/(1 + (Cs/N)^β) - silicon's arsenic and boron (Masetti, Severi and Solmi "
                    "1983) by default, µmax its own or the lattice's µ; the Lumerical Masetti model is this with µmax the lattice's, "
                    "µmin1 = µmin2 and Pc 0. Arora's: µmin Tn^a + µd "
                    "Tn^b/(1 + (N/(Nref Tn^c))^(α Tn^d)), Tn = TL/300 K, each element at its lattice's temperature (Arora, Hauser "
                    "and Roulston 1982). Dorkel and Leturcq's: the lattice's, the dopants' and the carriers' own scattering of "
                    "each other - µ falls where both carriers are many (Dorkel and Leturcq 1981). Klaassen's: lattice, dopants "
                    "(screened, clustered at high doping) and carriers together - a majority's and a minority's mobility each "
                    "its own (Klaassen 1992). Yamaguchi's: a doping's low-field mobility, the field across the nearest "
                    "interface and the field along the current - on its own, without saturation's or a surface's. An "
                    "expression: of N, Nd, Na (1/m³), T (the lattice's, K), n, p (1/m³), Epar (the force along each carrier's "
                    "current, V/m) and Eperp (the field across the nearest interface, V/m)")),
          shownIf(expr(QStringLiteral("munmin"), tr("Electrons' µmin"), QStringLiteral("m^2/(V*s)"), QStringLiteral("68.5[cm^2/(V*s)]")),
                  QStringLiteral("mobility=doping")),
          shownIf(expr(QStringLiteral("nrefn"), tr("Electrons' Nref"), QStringLiteral("1/m^3"), QStringLiteral("9.2e16[1/cm^3]")), QStringLiteral("mobility=doping")),
          shownIf(expr(QStringLiteral("alphan"), tr("Electrons' α"), QString(), QStringLiteral("0.711")), QStringLiteral("mobility=doping")),
          shownIf(expr(QStringLiteral("mupmin"), tr("Holes' µmin"), QStringLiteral("m^2/(V*s)"), QStringLiteral("44.9[cm^2/(V*s)]")),
                  QStringLiteral("mobility=doping")),
          shownIf(expr(QStringLiteral("nrefp"), tr("Holes' Nref"), QStringLiteral("1/m^3"), QStringLiteral("2.23e17[1/cm^3]")), QStringLiteral("mobility=doping")),
          shownIf(expr(QStringLiteral("alphap"), tr("Holes' α"), QString(), QStringLiteral("0.719")), QStringLiteral("mobility=doping")),
          shownIf(expr(QStringLiteral("mmaxn"), tr("Electrons' µmax"), QStringLiteral("m^2/(V*s)"), QString(),
                       tr("Empty: the material's lattice mobility µn (the Lumerical Masetti model's); silicon's 1417 cm²/(V s) (T/300 K)^-2.5 "
                          "on the library's Silicon, Masetti's fit")),
                  QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("m1n"), tr("Electrons' µmin1"), QStringLiteral("m^2/(V*s)"), QStringLiteral("52.2[cm^2/(V*s)]")),
                  QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("m2n"), tr("Electrons' µmin2"), QStringLiteral("m^2/(V*s)"), QStringLiteral("52.2[cm^2/(V*s)]")),
                  QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("mu1n"), tr("Electrons' µ1"), QStringLiteral("m^2/(V*s)"), QStringLiteral("43.4[cm^2/(V*s)]")),
                  QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("pcn"), tr("Electrons' Pc"), QStringLiteral("1/m^3"), QStringLiteral("0[1/cm^3]")), QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("crn"), tr("Electrons' Cr"), QStringLiteral("1/m^3"), QStringLiteral("9.68e16[1/cm^3]")), QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("csn"), tr("Electrons' Cs"), QStringLiteral("1/m^3"), QStringLiteral("3.43e20[1/cm^3]")), QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("man"), tr("Electrons' α"), QString(), QStringLiteral("0.68")), QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("mbn"), tr("Electrons' β"), QString(), QStringLiteral("2")), QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("mmaxp"), tr("Holes' µmax"), QStringLiteral("m^2/(V*s)"), QString(),
                       tr("Empty: the material's lattice mobility µp (the Lumerical Masetti model's); silicon's 470.5 cm²/(V s) (T/300 K)^-2.2 "
                          "on the library's Silicon, Masetti's fit")),
                  QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("m1p"), tr("Holes' µmin1"), QStringLiteral("m^2/(V*s)"), QStringLiteral("44.9[cm^2/(V*s)]")),
                  QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("m2p"), tr("Holes' µmin2"), QStringLiteral("m^2/(V*s)"), QStringLiteral("0[cm^2/(V*s)]")),
                  QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("mu1p"), tr("Holes' µ1"), QStringLiteral("m^2/(V*s)"), QStringLiteral("29.0[cm^2/(V*s)]")),
                  QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("pcp"), tr("Holes' Pc"), QStringLiteral("1/m^3"), QStringLiteral("9.23e16[1/cm^3]")), QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("crp"), tr("Holes' Cr"), QStringLiteral("1/m^3"), QStringLiteral("2.23e17[1/cm^3]")), QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("csp"), tr("Holes' Cs"), QStringLiteral("1/m^3"), QStringLiteral("6.1e20[1/cm^3]")), QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("map"), tr("Holes' α"), QString(), QStringLiteral("0.719")), QStringLiteral("mobility=masetti")),
          shownIf(expr(QStringLiteral("mbp"), tr("Holes' β"), QString(), QStringLiteral("2")), QStringLiteral("mobility=masetti")),
          // Arora's (Arora, Hauser and Roulston 1982, silicon's).
          shownIf(expr(QStringLiteral("arminn"), tr("Electrons' µmin"), QStringLiteral("m^2/(V*s)"), QStringLiteral("88[cm^2/(V*s)]"),
                       tr("µmin Tn^a + µd Tn^b/(1 + (N/(Nref Tn^c))^(α Tn^d)), Tn = TL/300 K")),
                  QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("aran"), tr("Electrons' µmin exponent a"), QString(), QStringLiteral("-0.57")), QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("ardn"), tr("Electrons' µd"), QStringLiteral("m^2/(V*s)"), QStringLiteral("1252[cm^2/(V*s)]")),
                  QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("arbn"), tr("Electrons' µd exponent b"), QString(), QStringLiteral("-2.33")), QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("arnrefn"), tr("Electrons' Nref"), QStringLiteral("1/m^3"), QStringLiteral("1.26e17[1/cm^3]")),
                  QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("arcn"), tr("Electrons' Nref exponent c"), QString(), QStringLiteral("2.4")), QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("aralphan"), tr("Electrons' α"), QString(), QStringLiteral("0.88")), QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("ardexpn"), tr("Electrons' α exponent d"), QString(), QStringLiteral("-0.146")), QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("arminp"), tr("Holes' µmin"), QStringLiteral("m^2/(V*s)"), QStringLiteral("54.3[cm^2/(V*s)]")),
                  QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("arap"), tr("Holes' µmin exponent a"), QString(), QStringLiteral("-0.57")), QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("ardp"), tr("Holes' µd"), QStringLiteral("m^2/(V*s)"), QStringLiteral("407[cm^2/(V*s)]")),
                  QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("arbp"), tr("Holes' µd exponent b"), QString(), QStringLiteral("-2.23")), QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("arnrefp"), tr("Holes' Nref"), QStringLiteral("1/m^3"), QStringLiteral("2.35e17[1/cm^3]")),
                  QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("arcp"), tr("Holes' Nref exponent c"), QString(), QStringLiteral("2.4")), QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("aralphap"), tr("Holes' α"), QString(), QStringLiteral("0.88")), QStringLiteral("mobility=arora")),
          shownIf(expr(QStringLiteral("ardexpp"), tr("Holes' α exponent d"), QString(), QStringLiteral("-0.146")), QStringLiteral("mobility=arora")),
          // Dorkel and Leturcq's (1981, silicon's).
          shownIf(expr(QStringLiteral("dlmun"), tr("Electrons' lattice mobility µL"), QStringLiteral("m^2/(V*s)"), QStringLiteral("1430[cm^2/(V*s)]"),
                       tr("µL (TL/300 K)^-γ; the dopants' µI = A T^1.5/N (ln(1 + B T²/N) - B T²/(N + B T²))⁻¹; the carriers' µcc = 2e17 "
                          "T^1.5/√(np) / ln(1 + 8.28e8 T² (np)^-⅓) (cm, V, s, K); µ = µL (1.025/(1 + (X/1.68)^1.43) - 0.025), X = "
                          "√(6 µL (µI + µcc)/(µI µcc))")),
                  QStringLiteral("mobility=dorkel")),
          shownIf(expr(QStringLiteral("dlgamman"), tr("Electrons' lattice exponent γ"), QString(), QStringLiteral("2.2")), QStringLiteral("mobility=dorkel")),
          shownIf(expr(QStringLiteral("dlan"), tr("Electrons' A (cm, V, s, K)"), QString(), QStringLiteral("4.61e17")), QStringLiteral("mobility=dorkel")),
          shownIf(expr(QStringLiteral("dlbn"), tr("Electrons' B (cm, K)"), QString(), QStringLiteral("1.52e15")), QStringLiteral("mobility=dorkel")),
          shownIf(expr(QStringLiteral("dlmup"), tr("Holes' lattice mobility µL"), QStringLiteral("m^2/(V*s)"), QStringLiteral("495[cm^2/(V*s)]")),
                  QStringLiteral("mobility=dorkel")),
          shownIf(expr(QStringLiteral("dlgammap"), tr("Holes' lattice exponent γ"), QString(), QStringLiteral("2.2")), QStringLiteral("mobility=dorkel")),
          shownIf(expr(QStringLiteral("dlap"), tr("Holes' A (cm, V, s, K)"), QString(), QStringLiteral("1e17")), QStringLiteral("mobility=dorkel")),
          shownIf(expr(QStringLiteral("dlbp"), tr("Holes' B (cm, K)"), QString(), QStringLiteral("6.25e14")), QStringLiteral("mobility=dorkel")),
          // Klaassen's (1992, silicon's: arsenic's electrons, boron's holes).
          shownIf(expr(QStringLiteral("klmaxn"), tr("Electrons' µmax"), QStringLiteral("m^2/(V*s)"), QStringLiteral("1417[cm^2/(V*s)]"),
                       tr("1/µ = 1/µL + 1/µDA: the lattice's µmax Tn^-θ; the dopants' and carriers' µN (Nsc/Nsc,eff) (Nref/Nsc)^α + "
                          "µc (n + p)/Nsc,eff, Nsc the dopants (clustered) and the other carriers, Nsc,eff those screened")),
                  QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klminn"), tr("Electrons' µmin"), QStringLiteral("m^2/(V*s)"), QStringLiteral("52.2[cm^2/(V*s)]")),
                  QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klthetan"), tr("Electrons' θ"), QString(), QStringLiteral("2.285")), QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klnrefn"), tr("Electrons' Nref"), QStringLiteral("1/m^3"), QStringLiteral("9.68e16[1/cm^3]")),
                  QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klalphan"), tr("Electrons' α"), QString(), QStringLiteral("0.68")), QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klmaxp"), tr("Holes' µmax"), QStringLiteral("m^2/(V*s)"), QStringLiteral("470.5[cm^2/(V*s)]")),
                  QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klminp"), tr("Holes' µmin"), QStringLiteral("m^2/(V*s)"), QStringLiteral("44.9[cm^2/(V*s)]")),
                  QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klthetap"), tr("Holes' θ"), QString(), QStringLiteral("2.247")), QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klnrefp"), tr("Holes' Nref"), QStringLiteral("1/m^3"), QStringLiteral("2.23e17[1/cm^3]")),
                  QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klalphap"), tr("Holes' α"), QString(), QStringLiteral("0.719")), QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klnrefd"), tr("Donors' clustering Nref,D"), QStringLiteral("1/m^3"), QStringLiteral("4e20[1/cm^3]"),
                       tr("Nd* = Nd (1 + 1/(cD + (Nref,D/Nd)²)): their clustering at high doping")),
                  QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klnrefa"), tr("Acceptors' clustering Nref,A"), QStringLiteral("1/m^3"), QStringLiteral("7.2e20[1/cm^3]")),
                  QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klcd"), tr("Donors' clustering cD"), QString(), QStringLiteral("0.21")), QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klca"), tr("Acceptors' clustering cA"), QString(), QStringLiteral("0.5")), QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klme"), tr("Electrons' mass me/m0"), QString(), QStringLiteral("1")), QStringLiteral("mobility=klaassen")),
          shownIf(expr(QStringLiteral("klmh"), tr("Holes' mass mh/m0"), QString(), QStringLiteral("1.258")), QStringLiteral("mobility=klaassen")),
          // Yamaguchi's (1979, 1983; silicon's).
          shownIf(expr(QStringLiteral("ymuln"), tr("Electrons' µL"), QStringLiteral("m^2/(V*s)"), QStringLiteral("1400[cm^2/(V*s)]"),
                       tr("µ0 = µL (1 + N/(N/S + Nref))^-½; µs = µ0 (1 + as E⊥)^-½, E⊥ the field across the nearest interface (faded "
                          "e^(-d/lcrit) from it); µ = µs (1 + x²/(x + G) + (µs E∥/vs)²)^-½, x = µs E∥/uL, E∥ the force along the "
                          "current")),
                  QStringLiteral("mobility=yamaguchi")),
          shownIf(expr(QStringLiteral("ysn"), tr("Electrons' S"), QString(), QStringLiteral("350")), QStringLiteral("mobility=yamaguchi")),
          shownIf(expr(QStringLiteral("ynrefn"), tr("Electrons' Nref"), QStringLiteral("1/m^3"), QStringLiteral("3e16[1/cm^3]")),
                  QStringLiteral("mobility=yamaguchi")),
          shownIf(expr(QStringLiteral("yasn"), tr("Electrons' as"), QStringLiteral("m/V"), QStringLiteral("1.54e-5[cm/V]")), QStringLiteral("mobility=yamaguchi")),
          shownIf(expr(QStringLiteral("yuln"), tr("Electrons' uL"), QStringLiteral("m/s"), QStringLiteral("4.9e6[cm/s]")), QStringLiteral("mobility=yamaguchi")),
          shownIf(expr(QStringLiteral("yvsn"), tr("Electrons' vs"), QStringLiteral("m/s"), QStringLiteral("1.036e7[cm/s]")), QStringLiteral("mobility=yamaguchi")),
          shownIf(expr(QStringLiteral("ygn"), tr("Electrons' G"), QString(), QStringLiteral("8.8")), QStringLiteral("mobility=yamaguchi")),
          shownIf(expr(QStringLiteral("ymulp"), tr("Holes' µL"), QStringLiteral("m^2/(V*s)"), QStringLiteral("480[cm^2/(V*s)]")),
                  QStringLiteral("mobility=yamaguchi")),
          shownIf(expr(QStringLiteral("ysp"), tr("Holes' S"), QString(), QStringLiteral("81")), QStringLiteral("mobility=yamaguchi")),
          shownIf(expr(QStringLiteral("ynrefp"), tr("Holes' Nref"), QStringLiteral("1/m^3"), QStringLiteral("4e16[1/cm^3]")),
                  QStringLiteral("mobility=yamaguchi")),
          shownIf(expr(QStringLiteral("yasp"), tr("Holes' as"), QStringLiteral("m/V"), QStringLiteral("5.35e-5[cm/V]")), QStringLiteral("mobility=yamaguchi")),
          shownIf(expr(QStringLiteral("yulp"), tr("Holes' uL"), QStringLiteral("m/s"), QStringLiteral("2.928e6[cm/s]")), QStringLiteral("mobility=yamaguchi")),
          shownIf(expr(QStringLiteral("yvsp"), tr("Holes' vs"), QStringLiteral("m/s"), QStringLiteral("1.2e7[cm/s]")), QStringLiteral("mobility=yamaguchi")),
          shownIf(expr(QStringLiteral("ygp"), tr("Holes' G"), QString(), QStringLiteral("1.6")), QStringLiteral("mobility=yamaguchi")),
          shownIf(expr(QStringLiteral("ylcrit"), tr("Depth lcrit"), QStringLiteral("m"), QStringLiteral("10[nm]"),
                       tr("How far from the interface its field across it reaches: e^(-d/lcrit)")),
                  QStringLiteral("mobility=yamaguchi")),
          // An expression of the state.
          shownIf(expr(QStringLiteral("muexpn"), tr("Electrons' mobility"), QStringLiteral("m^2/(V*s)"), QStringLiteral("1400[cm^2/(V*s)]"),
                       tr("Of N, Nd, Na (1/m³), T (the lattice's, K), n, p (1/m³), Epar (the force along the electrons' current, "
                          "V/m), Eperp (the field across the nearest interface, V/m) and the parameters: each element's at its "
                          "state, held a Newton step as saturated mobilities are")),
                  QStringLiteral("mobility=expression")),
          shownIf(expr(QStringLiteral("muexpp"), tr("Holes' mobility"), QStringLiteral("m^2/(V*s)"), QStringLiteral("450[cm^2/(V*s)]")),
                  QStringLiteral("mobility=expression")),
          expr(QStringLiteral("zetan"), tr("Electrons' mobility's temperature exponent ζ"), QString(), QStringLiteral("2.5"),
               tr("µ(TL) = µ(300 K) (TL/300 K)^-ζ where the physics' lattice temperature TL is given")),
          expr(QStringLiteral("zetap"), tr("Holes' mobility's temperature exponent ζ"), QString(), QStringLiteral("2.2")),
          flag(QStringLiteral("saturation"), tr("High-field velocity saturation"), false,
               tr("µ / (1 + (µF/vsat)^β)^(1/β), β 2 for electrons and 1 for holes; F the force along each carrier's current or "
                  "the whole field, each triangle's")),
          shownIf(expr(QStringLiteral("vsatn"), tr("Electrons' saturation velocity"), QStringLiteral("m/s"), QStringLiteral("1e7[cm/s]")),
                  QStringLiteral("saturation=true")),
          shownIf(expr(QStringLiteral("vsatp"), tr("Holes' saturation velocity"), QStringLiteral("m/s"), QStringLiteral("8e6[cm/s]")),
                  QStringLiteral("saturation=true")),
          shownIf(expr(QStringLiteral("betan"), tr("Electrons' saturation exponent β"), QString(), QStringLiteral("2"),
                       tr("µ0 / (1 + (µ0 F/vsat)^β)^(1/β): 2 for silicon's electrons, 1 for its holes (Caughey and Thomas)")),
                  QStringLiteral("saturation=true")),
          shownIf(expr(QStringLiteral("betap"), tr("Holes' saturation exponent β"), QString(), QStringLiteral("1")), QStringLiteral("saturation=true")),
          shownIf(choice(QStringLiteral("vsatmodel"), tr("Saturation velocities' temperature"), {QStringLiteral("quay"), QStringLiteral("exponential")},
                         {tr("Quay's (vsat at 300 K and A)"), tr("2.4e7/(1 + 0.8 e^(TL/600 K)) cm/s")}, QStringLiteral("quay"),
                         tr("Quay's: the velocities given at 300 K, each scaled by its A. The exponential: both carriers' "
                            "2.4e7/(1 + 0.8 e^(TL/600 K)) cm/s (1.035e7 at 300 K), the velocities given not used - the mobility "
                            "overview's eq. 15, a device simulator's default. Either at the physics' T and each element's lattice "
                            "temperature TL")),
                  QStringLiteral("saturation=true")),
          shownIf(expr(QStringLiteral("Avn"), tr("Electrons' vsat temperature coefficient A"), QString(), QStringLiteral("0.26"),
                       tr("Quay's: vsat(T) = vsat/((1 - A) + A T/300 K), vsat the 300 K one - at the physics' T and at a lattice "
                          "temperature TL. The library's: silicon's 0.26 and 0.63, germanium's 0.55 and 0.61, GaAs's 0.56 and 0.41 "
                          "(Quay et al. 2000); 0 where none is known. 0: the same at any temperature")),
                  QStringLiteral("saturation=true&vsatmodel=quay")),
          shownIf(expr(QStringLiteral("Avp"), tr("Holes' vsat temperature coefficient A"), QString(), QStringLiteral("0.63")),
                  QStringLiteral("saturation=true&vsatmodel=quay")),
          shownIf(choice(QStringLiteral("driving"), tr("Driving force"), {QStringLiteral("current"), QStringLiteral("field"), QStringLiteral("energy")},
                         {tr("Along the current"), tr("The whole field |E|"), tr("The carriers' temperature (energy balance)")},
                         QStringLiteral("current"),
                         tr("Along the current: each carrier's quasi-Fermi potential's gradient, J/(q n µ) - the field along its "
                            "current where it drifts (E·J/|J|), nought at equilibrium, no more than |E| - so a MOSFET's gate field "
                            "across its channel heats nothing. The whole field: as it was, right where field and current lie along "
                            "each other (a diode, a bar). The carriers' temperature: hot carriers - each carrier's temperature "
                            "from its energy balance (what the field gives it, carried with its current and conducted, relaxing "
                            "to the lattice in τw), its mobility the one at the field that heats it so where all is uniform: the "
                            "same there, but carriers entering a high field still cool run faster than saturated - velocity "
                            "overshoot, a short transit layer's; semi.Tn, semi.Tp")),
                  QStringLiteral("saturation=true")),
          shownIf(expr(QStringLiteral("tauwn"), tr("Electrons' energy relaxation time τw"), QStringLiteral("s"), QStringLiteral("0.3[ps]"),
                       tr("How fast hot electrons give their energy to the lattice: their overshoot's length about vsat τw (silicon's "
                          "0.3 ps, 30 nm)")),
                  QStringLiteral("saturation=true&driving=energy")),
          shownIf(expr(QStringLiteral("tauwp"), tr("Holes' energy relaxation time τw"), QStringLiteral("s"), QStringLiteral("0.25[ps]")),
                  QStringLiteral("saturation=true&driving=energy")),
          shownIf(choice(QStringLiteral("velocity"), tr("Electrons' velocity"), {QStringLiteral("ct"), QStringLiteral("transferred")},
                         {tr("Saturating (Caughey and Thomas)"), tr("Transferred electrons (negative differential mobility)")},
                         QStringLiteral("ct"),
                         tr("Transferred electrons: (µ0 + (vsat/F)(F/E0)⁴)/(1 + (F/E0)⁴) - past its peak near E0 the velocity "
                            "falls as the electrons move to the heavier valleys (GaAs, InP: Gunn's effect), to vsat")),
                  QStringLiteral("saturation=true")),
          shownIf(expr(QStringLiteral("E0n"), tr("Transferred electrons' field E0"), QStringLiteral("V/m"), QStringLiteral("4e3[V/cm]"),
                       tr("GaAs's 4 kV/cm")),
                  QStringLiteral("saturation=true&velocity=transferred")),
          flag(QStringLiteral("surface"), tr("Surface scattering"), false,
               tr("At an insulator's surface - a MOSFET's channel - acoustic phonons and the surface's roughness scatter the "
                  "carriers by the field across it, E⊥ the field across the nearest interface, D = e^(-d/lcrit) its "
                  "distance's. Lombardi's: 1/µ = 1/µbulk + D/µac + D/µsr, µac = B/E⊥ + C (N/1 cm⁻³)^λ / (TL E⊥^⅓), µsr = δ/E⊥² "
                  "(Lombardi et al. 1988). Shirahata's: 1/µ = 1/µbulk + D (1/µE - 1/µE(0)), µE = µ0 (TL/300 K)^-θ / ((1 + "
                  "E⊥/E1)^P1 + (E⊥/E2)^P2) (Shirahata et al. 1992). Silicon's by default")),
          shownIf(choice(QStringLiteral("surfmodel"), tr("Surface model"), {QStringLiteral("lombardi"), QStringLiteral("shirahata")},
                         {tr("Lombardi (CVT)"), tr("Shirahata")}, QStringLiteral("lombardi")),
                  QStringLiteral("surface=true")),
          shownIf(expr(QStringLiteral("shmu0n"), tr("Electrons' µ0"), QStringLiteral("m^2/(V*s)"), QStringLiteral("1430[cm^2/(V*s)]")),
                  QStringLiteral("surface=true&surfmodel=shirahata")),
          shownIf(expr(QStringLiteral("shthetan"), tr("Electrons' θ"), QString(), QStringLiteral("2.285")), QStringLiteral("surface=true&surfmodel=shirahata")),
          shownIf(expr(QStringLiteral("she1n"), tr("Electrons' E1"), QStringLiteral("V/m"), QStringLiteral("6.3e3[V/cm]")),
                  QStringLiteral("surface=true&surfmodel=shirahata")),
          shownIf(expr(QStringLiteral("she2n"), tr("Electrons' E2"), QStringLiteral("V/m"), QStringLiteral("7.7e5[V/cm]")),
                  QStringLiteral("surface=true&surfmodel=shirahata")),
          shownIf(expr(QStringLiteral("shp1n"), tr("Electrons' P1"), QString(), QStringLiteral("0.28")), QStringLiteral("surface=true&surfmodel=shirahata")),
          shownIf(expr(QStringLiteral("shp2n"), tr("Electrons' P2"), QString(), QStringLiteral("2.9")), QStringLiteral("surface=true&surfmodel=shirahata")),
          shownIf(expr(QStringLiteral("shmu0p"), tr("Holes' µ0"), QStringLiteral("m^2/(V*s)"), QStringLiteral("500[cm^2/(V*s)]")),
                  QStringLiteral("surface=true&surfmodel=shirahata")),
          shownIf(expr(QStringLiteral("shthetap"), tr("Holes' θ"), QString(), QStringLiteral("2.247")), QStringLiteral("surface=true&surfmodel=shirahata")),
          shownIf(expr(QStringLiteral("she1p"), tr("Holes' E1"), QStringLiteral("V/m"), QStringLiteral("8e3[V/cm]")),
                  QStringLiteral("surface=true&surfmodel=shirahata")),
          shownIf(expr(QStringLiteral("she2p"), tr("Holes' E2"), QStringLiteral("V/m"), QStringLiteral("3.9e5[V/cm]")),
                  QStringLiteral("surface=true&surfmodel=shirahata")),
          shownIf(expr(QStringLiteral("shp1p"), tr("Holes' P1"), QString(), QStringLiteral("0.3")), QStringLiteral("surface=true&surfmodel=shirahata")),
          shownIf(expr(QStringLiteral("shp2p"), tr("Holes' P2"), QString(), QStringLiteral("1")), QStringLiteral("surface=true&surfmodel=shirahata")),
          shownIf(expr(QStringLiteral("Bn"), tr("Electrons' B"), QStringLiteral("m/s"), QStringLiteral("4.75e7[cm/s]")), QStringLiteral("surface=true&surfmodel=lombardi")),
          shownIf(expr(QStringLiteral("Cn"), tr("Electrons' C (cm, V, s, K)"), QString(), QStringLiteral("1.74e5"),
                       tr("In cm²/(V s) K (V/cm)^⅓: C/T 580 at 300 K")),
                  QStringLiteral("surface=true&surfmodel=lombardi")),
          shownIf(expr(QStringLiteral("lambdan"), tr("Electrons' λ"), QString(), QStringLiteral("0.125")), QStringLiteral("surface=true&surfmodel=lombardi")),
          shownIf(expr(QStringLiteral("deltan"), tr("Electrons' δ"), QStringLiteral("V/s"), QStringLiteral("5.82e14[V/s]")), QStringLiteral("surface=true&surfmodel=lombardi")),
          shownIf(expr(QStringLiteral("Bp"), tr("Holes' B"), QStringLiteral("m/s"), QStringLiteral("9.925e6[cm/s]")), QStringLiteral("surface=true&surfmodel=lombardi")),
          shownIf(expr(QStringLiteral("Cp"), tr("Holes' C (cm, V, s, K)"), QString(), QStringLiteral("8.842e5")), QStringLiteral("surface=true&surfmodel=lombardi")),
          shownIf(expr(QStringLiteral("lambdap"), tr("Holes' λ"), QString(), QStringLiteral("0.0317")), QStringLiteral("surface=true&surfmodel=lombardi")),
          shownIf(expr(QStringLiteral("deltap"), tr("Holes' δ"), QStringLiteral("V/s"), QStringLiteral("2.0546e14[V/s]")), QStringLiteral("surface=true&surfmodel=lombardi")),
          shownIf(expr(QStringLiteral("lcrit"), tr("Depth lcrit"), QStringLiteral("m"), QStringLiteral("10[nm]"),
                       tr("How far from the interface the surface's scattering reaches: e^(-d/lcrit)")),
                  QStringLiteral("surface=true")),
          expr(QStringLiteral("rhalln"), tr("Electrons' Hall factor r"), QString(), QStringLiteral("1"),
               tr("µH = r µ, ⟨τ²⟩/⟨τ⟩² of the carriers' scattering times (the mobility overview's eq. 3): about 1.1 to 1.2 for "
                  "silicon's electrons and 0.7 to 0.8 for its holes at 300 K. With the physics' Bz alone")),
          expr(QStringLiteral("rhallp"), tr("Holes' Hall factor r"), QString(), QStringLiteral("1")),
          flag(QStringLiteral("fermi"), tr("Fermi-Dirac statistics"), false,
               tr("The carriers as Fermi-Dirac's, n = Nc ℱ1/2((Efn - Ec)/kT), not Boltzmann's Nc e^((Efn - Ec)/kT): fewer "
                  "where the Fermi level nears or enters a band (silicon's 1e20 cm⁻³ 0.30 of Boltzmann's np), their diffusion "
                  "the generalized Einstein relation's - degenerate contacts, emitters, a HEMT's channel")),
          flag(QStringLiteral("bgn"), tr("Band gap narrowing (Slotboom)"), false,
               tr("Heavy doping closes the gap: ΔEg = E (ln(N/Nref) + √(ln²(N/Nref) + C)), N the donors and acceptors - ni "
                  "e^(ΔEg/2kT), the bands' edges each ΔEg/2 nearer the intrinsic level (a doping's gradient a field of its own "
                  "on the minority carriers). Silicon's (Slotboom and de Graaff, Klaassen's values) by default")),
          shownIf(expr(QStringLiteral("Ebgn"), tr("Narrowing's energy E"), QStringLiteral("eV"), QStringLiteral("6.92[meV]")),
                  QStringLiteral("bgn=true")),
          shownIf(expr(QStringLiteral("Nbgn"), tr("Narrowing's Nref"), QStringLiteral("1/m^3"), QStringLiteral("1.3e17[1/cm^3]")),
                  QStringLiteral("bgn=true")),
          shownIf(expr(QStringLiteral("Cbgn"), tr("Narrowing's C"), QString(), QStringLiteral("0.5")), QStringLiteral("bgn=true")),
          flag(QStringLiteral("incomplete"), tr("Incomplete ionization"), false,
               tr("The dopants ionized in part: Nd⁺ = Nd/(1 + gd n/n1), n1 = Nc e^(-ΔEd/kT), Na⁻ = Na/(1 + ga p/p1), p1 = Nv "
                  "e^(-ΔEa/kT), in Poisson's equation at once (no capture in time). Silicon's phosphorus and boron by default")),
          shownIf(expr(QStringLiteral("Ed"), tr("Donors' level below Ec, ΔEd"), QStringLiteral("eV"), QStringLiteral("45[meV]")),
                  QStringLiteral("incomplete=true")),
          shownIf(expr(QStringLiteral("gd"), tr("Donors' degeneracy gd"), QString(), QStringLiteral("2")), QStringLiteral("incomplete=true")),
          shownIf(expr(QStringLiteral("Ea"), tr("Acceptors' level above Ev, ΔEa"), QStringLiteral("eV"), QStringLiteral("45[meV]")),
                  QStringLiteral("incomplete=true")),
          shownIf(expr(QStringLiteral("ga"), tr("Acceptors' degeneracy ga"), QString(), QStringLiteral("4")), QStringLiteral("incomplete=true"))},
         {}, {}, false, false, QStringLiteral("smm"),
         tr("A semiconductor's band gap, electron affinity, effective densities of states and mobilities, from its material or as "
            "given; ni = √(Nc Nv) exp(-Eg/2kT). Its models' parameters (Caughey and Thomas's, Masetti's, ζ, saturation, "
            "narrowing) each as set here, else its material's - the library's semiconductors each carry their own (GaAs's, InP's: "
            "from a vendor's material database) -, else the default shown, silicon's: said in the log where the material is no silicon. Its "
            "material's texts read T, the physics' temperature (the library's gap Varshni's, Nc and Nv (T/300 K)^1.5, mobilities "
            "(T/300 K)^-ζ).")});
    add({QStringLiteral("semiconductor/doping"), tr("Analytic Doping Model"), QStringLiteral("semi"), QStringLiteral("domainfeature"),
         Level::Domain,
         {selectionProp(none),
          choice(QStringLiteral("dopant"), tr("Impurity"), {QStringLiteral("acceptor"), QStringLiteral("donor")},
                 {tr("Acceptors (p-type)"), tr("Donors (n-type)")}, QStringLiteral("acceptor")),
          choice(QStringLiteral("profile"), tr("Profile"),
                 {QStringLiteral("uniform"), QStringLiteral("box"), QStringLiteral("implant"), QStringLiteral("expression"), QStringLiteral("process")},
                 {tr("Uniform"), tr("A box, Gaussian outside it"), tr("An implant, annealed"), tr("User defined"), tr("From the process flow")},
                 QStringLiteral("uniform"),
                 tr("From the process flow: its dopants as the flow leaves them, each active one a donor or an acceptor as it is in "
                    "its domain's material (boron an acceptor in silicon, zinc in InP) - the Impurity above not used")),
          shownIf(text(QStringLiteral("species"), tr("Its dopants"), QString(), tr("Those of the flow's, split by ','; empty: all")),
                  QStringLiteral("profile=process")),
          shownIf(expr(QStringLiteral("dose"), tr("Dose"), QStringLiteral("1/m^2"), QStringLiteral("1e14[1/cm^2]")), QStringLiteral("profile=implant")),
          shownIf(expr(QStringLiteral("Rp"), tr("Projected range Rp"), QStringLiteral("m"), QStringLiteral("0.1[um]"),
                       tr("A range table's (SRIM's) for the ion, its energy and the target")),
                  QStringLiteral("profile=implant")),
          shownIf(expr(QStringLiteral("dRp"), tr("Straggle ΔRp"), QStringLiteral("m"), QStringLiteral("0.03[um]")), QStringLiteral("profile=implant")),
          shownIf(expr(QStringLiteral("dRl"), tr("Lateral straggle"), QStringLiteral("m"), QStringLiteral("0.03[um]")), QStringLiteral("profile=implant")),
          shownIf(expr(QStringLiteral("surface"), tr("Surface at y"), QStringLiteral("length"), QStringLiteral("0"),
                       tr("The ions enter here, downward (-y)")),
                  QStringLiteral("profile=implant")),
          shownIf(expr(QStringLiteral("x1"), tr("Mask's window from x"), QStringLiteral("length"), QString(), tr("Empty: no mask")),
                  QStringLiteral("profile=implant")),
          shownIf(expr(QStringLiteral("x2"), tr("Mask's window to x"), QStringLiteral("length"), QString()), QStringLiteral("profile=implant")),
          shownIf(expr(QStringLiteral("D0"), tr("Diffusivity's D0"), QStringLiteral("m^2/s"), QStringLiteral("0.76[cm^2/s]"),
                       tr("D = D0 e^(-Ea/kT), the dopant's intrinsic diffusivity: boron's (Fair) by default")),
                  QStringLiteral("profile=implant")),
          shownIf(expr(QStringLiteral("Ea"), tr("Diffusivity's Ea"), QStringLiteral("eV"), QStringLiteral("3.46[eV]")), QStringLiteral("profile=implant")),
          shownIf(expr(QStringLiteral("Ta"), tr("Anneal temperature"), QStringLiteral("K"), QStringLiteral("1273.15[K]")), QStringLiteral("profile=implant")),
          shownIf(expr(QStringLiteral("ta"), tr("Anneal time"), QStringLiteral("s"), QStringLiteral("0[s]"), tr("Nought: as implanted")),
                  QStringLiteral("profile=implant")),
          shownIf(expr(QStringLiteral("N0"), tr("Concentration N0"), QStringLiteral("1/m^3"), QStringLiteral("1e16[1/cm^3]"),
                       tr("A box's inside")),
                  QStringLiteral("profile=uniform|profile=box")),
          shownIf(pair(QStringLiteral("position"), tr("Box's corner"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0")),
                  QStringLiteral("profile=box")),
          shownIf(pair(QStringLiteral("size"), tr("Box's width, height"), QStringLiteral("length"), QStringLiteral("1"), QStringLiteral("1")),
                  QStringLiteral("profile=box")),
          shownIf(expr(QStringLiteral("dj"), tr("Junction depth"), QStringLiteral("m"), QStringLiteral("0.5[um]"),
                       tr("How far outside the box it falls to the background")),
                  QStringLiteral("profile=box")),
          shownIf(expr(QStringLiteral("Nb"), tr("Background concentration"), QStringLiteral("1/m^3"), QStringLiteral("1e15[1/cm^3]")),
                  QStringLiteral("profile=box")),
          inSpaces(shownIf(expr(QStringLiteral("zmin"), tr("Box's bottom z"), QStringLiteral("m"), QString(), tr("Empty: no bottom")),
                           QStringLiteral("profile=box")),
                   Spaces::ThreeD),
          inSpaces(shownIf(expr(QStringLiteral("zmax"), tr("Box's top z"), QStringLiteral("m"), QString(), tr("Empty: no top")),
                           QStringLiteral("profile=box")),
                   Spaces::ThreeD),
          shownIf(spatial(QStringLiteral("N"), tr("Concentration N"), QStringLiteral("1/m^3"), QStringLiteral("1e16[1/cm^3]"),
                          tr("Of x and y")),
                  QStringLiteral("profile=expression"))},
         {}, {}, false, false, QStringLiteral("dop"),
         tr("Donors or acceptors on its domains: uniform, a box with a Gaussian fall outside it (N0 exp(-(d/σ)²), the "
            "background reached at the junction depth), an implant - a Gaussian of its dose about its range below the surface, "
            "its mask's window's edges spread by its lateral straggle, annealed as diffusion widens it: σ² = ΔRp² + 2 D t, the "
            "surface reflecting (its image), the dose kept; exact while D is the intrinsic one, not a high concentration's -, or "
            "an expression of x and y (another physics' field: a diffusion solved in time, a PDE's u). Dopings add.")});
    add({QStringLiteral("semiconductor/srh"), tr("Trap-Assisted Recombination"), QStringLiteral("semi"), QStringLiteral("domainfeature"),
         Level::Domain,
         {selectionProp(), source,
          shownIf(spatial(QStringLiteral("taun"), tr("Electron lifetime τn"), QStringLiteral("s"), QStringLiteral("10[us]"),
                          tr("Of x and y too (a lifetime map); τ0 when it depends on the doping")),
                  QStringLiteral("source=user")),
          shownIf(spatial(QStringLiteral("taup"), tr("Hole lifetime τp"), QStringLiteral("s"), QStringLiteral("10[us]")), QStringLiteral("source=user")),
          expr(QStringLiteral("Et"), tr("Trap level above the intrinsic level"), QStringLiteral("eV"), QStringLiteral("0[eV]")),
          choice(QStringLiteral("dependence"), tr("Lifetimes' doping dependence"), {QStringLiteral("none"), QStringLiteral("doping")},
                 {tr("None"), tr("By doping (Fossum)")}, QStringLiteral("none"),
                 tr("τ0 / (A + B (N/N0) + C (N/N0)^E), N the donors and acceptors together - Fossum and Lee's silicon τ0/(1 + "
                    "N/7.1e15 cm⁻³) by default: A 1, B 0, C 1, E 1 (the Lumerical α, β, γ, σ)")),
          shownIf(expr(QStringLiteral("N0n"), tr("Electrons' N0"), QStringLiteral("1/m^3"), QStringLiteral("7.1e15[1/cm^3]")),
                  QStringLiteral("dependence=doping")),
          shownIf(expr(QStringLiteral("N0p"), tr("Holes' N0"), QStringLiteral("1/m^3"), QStringLiteral("7.1e15[1/cm^3]")),
                  QStringLiteral("dependence=doping")),
          shownIf(expr(QStringLiteral("fA"), tr("A"), QString(), QStringLiteral("1")), QStringLiteral("dependence=doping")),
          shownIf(expr(QStringLiteral("fB"), tr("B"), QString(), QStringLiteral("0")), QStringLiteral("dependence=doping")),
          shownIf(expr(QStringLiteral("fC"), tr("C"), QString(), QStringLiteral("1")), QStringLiteral("dependence=doping")),
          shownIf(expr(QStringLiteral("fE"), tr("E"), QString(), QStringLiteral("1")), QStringLiteral("dependence=doping")),
          flag(QStringLiteral("tat"), tr("Trap-assisted tunnelling (Hurkx)"), false,
               tr("A strong field lets the carriers tunnel to the trap: each lifetime τ/(1 + Γ), Γ = 2√(3π) (F/FΓ) e^((F/FΓ)²), "
                  "FΓ = √(24 m* (kT)³)/(q ħ), F the field at the node (Hurkx, Klaassen and Knuvers 1992) - a reverse-biased "
                  "junction's leakage, an APD's dark current")),
          shownIf(expr(QStringLiteral("mtn"), tr("Electrons' tunnelling mass (m0)"), QString(), QStringLiteral("0.25")), QStringLiteral("tat=true")),
          shownIf(expr(QStringLiteral("mtp"), tr("Holes' tunnelling mass (m0)"), QString(), QStringLiteral("0.25")), QStringLiteral("tat=true"))},
         {}, {}, false, false, QStringLiteral("srh"),
         tr("Shockley-Read-Hall: R = (np - ni²) / (τp (n + n1) + τn (p + p1)); the lifetimes of x and y, by doping (Fossum), and "
            "the field's trap-assisted tunnelling (Hurkx) if asked. Fossum's and the tunnelling masses as set here, else the "
            "material's, else silicon's defaults.")});
    add({QStringLiteral("semiconductor/auger"), tr("Auger Recombination"), QStringLiteral("semi"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(none), expr(QStringLiteral("Cn"), tr("Electrons' coefficient Cn"), QStringLiteral("m^6/s"), QStringLiteral("2.8e-31[cm^6/s]")),
          expr(QStringLiteral("Cp"), tr("Holes' coefficient Cp"), QStringLiteral("m^6/s"), QStringLiteral("9.9e-32[cm^6/s]"))},
         {}, {}, false, false, QStringLiteral("aug"),
         tr("R = (Cn n + Cp p)(np - ni²): heavy doping, high injection. Cn and Cp as set here, else the material's (caun, caup: "
            "GaAs 1e-31 and 2.28e-31 cm⁶/s, germanium 1e-30), else silicon's.")});
    add({QStringLiteral("semiconductor/radiative"), tr("Direct Recombination"), QStringLiteral("semi"), QStringLiteral("domainfeature"),
         Level::Domain,
         {selectionProp(none), expr(QStringLiteral("B"), tr("Coefficient B"), QStringLiteral("m^3/s"), QStringLiteral("1.1e-14[cm^3/s]"))},
         {}, {}, false, false, QStringLiteral("rad"),
         tr("Band to band: R = B (np - ni²) (GaAs about 7e-10 cm³/s). B as set here, else the material's (copt), else silicon's.")});
    {
        const QString user = QStringLiteral("model=user");
        const QString perCm = QStringLiteral("1/m"), fieldUnit = QStringLiteral("V/m");
        add({QStringLiteral("semiconductor/impact"), tr("Impact Ionization"), QStringLiteral("semi"), QStringLiteral("domainfeature"),
             Level::Domain,
             {selectionProp(none),
              choice(QStringLiteral("model"), tr("Model"), {QStringLiteral("material"), QStringLiteral("silicon"), QStringLiteral("user")},
                     {tr("The material's"), tr("Silicon (van Overstraeten and de Man)"), tr("User-defined (Chynoweth's)")},
                     QStringLiteral("material"),
                     tr("The material's: its coefficients (iian, iibn, iiap, iibp, iibetan, iibetap - the library's: the Lumerical "
                        "Selberherr ones; silicon's van Overstraeten and de Man's two ranges), else silicon's")),
              flag(QStringLiteral("currents"), tr("In the carriers' continuity"), true,
                   tr("Its pairs in the equations - avalanche multiplication, an APD's gain, up to breakdown; off: the ionization "
                      "integrals alone (a breakdown voltage swept to, the currents as they are without it)")),
              choice(QStringLiteral("driving"), tr("Driving field"), {QStringLiteral("field"), QStringLiteral("fermi"), QStringLiteral("current")},
                     {tr("The electric field |E|"), tr("Each carrier's quasi-Fermi gradient |∇φn|, |∇φp|"), tr("The field along each current, E·J/|J|")},
                     QStringLiteral("field"),
                     tr("What α is of: the field; each carrier's quasi-Fermi gradient - the force that drives its current, as the "
                        "field where it drifts, nought where drift and diffusion balance (a steep doping's own field at rest: a "
                        "heavily doped contact layer's, a graded absorber's; the Lumerical grad phi); or the field along each "
                        "carrier's current, nought against it (the Lumerical E dot J). semi.In and semi.Ip, along the field's "
                        "lines, are α of |E| whatever this is: their breakdown at 1 is the field's - with the others, as "
                        "semi.Mion and the currents say")),
              shownIf(expr(QStringLiteral("an"), tr("Electrons' a"), perCm, QStringLiteral("7.03e5[1/cm]")), user),
              shownIf(expr(QStringLiteral("bn"), tr("Electrons' b"), fieldUnit, QStringLiteral("1.231e6[V/cm]")), user),
              shownIf(expr(QStringLiteral("ap"), tr("Holes' a"), perCm, QStringLiteral("1.582e6[1/cm]")), user),
              shownIf(expr(QStringLiteral("bp"), tr("Holes' b"), fieldUnit, QStringLiteral("2.036e6[V/cm]")), user),
              shownIf(expr(QStringLiteral("an2"), tr("Electrons' a above E0"), perCm, QStringLiteral("7.03e5[1/cm]")), user),
              shownIf(expr(QStringLiteral("bn2"), tr("Electrons' b above E0"), fieldUnit, QStringLiteral("1.231e6[V/cm]")), user),
              shownIf(expr(QStringLiteral("ap2"), tr("Holes' a above E0"), perCm, QStringLiteral("6.71e5[1/cm]")), user),
              shownIf(expr(QStringLiteral("bp2"), tr("Holes' b above E0"), fieldUnit, QStringLiteral("1.693e6[V/cm]")), user),
              shownIf(expr(QStringLiteral("E0"), tr("The ranges' field E0"), fieldUnit, QStringLiteral("4e5[V/cm]")), user),
              shownIf(expr(QStringLiteral("betan"), tr("Electrons' exponent β"), QString(), QStringLiteral("1")), user),
              shownIf(expr(QStringLiteral("betap"), tr("Holes' exponent β"), QString(), QStringLiteral("1")), user),
              shownIf(expr(QStringLiteral("Eph"), tr("Optical phonon energy ħω"), QStringLiteral("eV"), QStringLiteral("0.063[eV]"),
                           tr("The coefficients' temperature: a and b, given at 300 K, times γ = tanh(ħω/2k 300 K)/tanh(ħω/2kT) at "
                              "the physics' T and at a lattice temperature TL (van Overstraeten and de Man's; the carriers' mean "
                              "free path between phonons, shorter as the lattice warms). The material's: its LO phonon - "
                              "silicon's 63 meV, germanium's 37, GaAs's 36, InP's 43. 0: the same at any temperature")),
                      user)},
             {}, {}, false, false, QStringLiteral("ii"),
             tr("Carriers a field accelerates make pairs: G = (αn |Jn| + αp |Jp|)/q, α = a e^(-(b/F)^β) (Chynoweth's; silicon's "
                "van Overstraeten and de Man's, its holes' two ranges about 400 kV/cm), F each triangle's driving field - the "
                "field, each carrier's quasi-Fermi gradient or the field along its current -, Jn and Jp its currents: avalanche "
                "multiplication, an APD's gain; where they are made, semi.Gion. The ionization integrals, the most of the field "
                "lines' through where it ionizes, semi.In and semi.Ip (electrons', holes': breakdown where they reach 1 - by the "
                "field, a field at rest ionizing off their lines can break down first), where, semi.xion and semi.yion, their "
                "multiplications semi.Mn, semi.Mp, the field semi.Emax; from the equations themselves, its pairs' current "
                "semi.Iion against those made otherwise, semi.Igen, and the multiplication of all of them, semi.Mion = 1 + "
                "Iion/Igen: a breakdown voltage found by sweeping toward it, its currents in or not.")});
    }
    add({QStringLiteral("semiconductor/btbt"), tr("Band-to-Band Tunnelling"), QStringLiteral("semi"), QStringLiteral("domainfeature"),
         Level::Domain,
         {selectionProp(none),
          choice(QStringLiteral("kind"), tr("Sign and size"), {QStringLiteral("hurkx"), QStringLiteral("generation")},
                 {tr("Hurkx's (n p - ni²)/((n + ni)(p + ni))"), tr("Generation alone")}, QStringLiteral("hurkx"),
                 tr("Hurkx's: nought at equilibrium, recombination forward - but small wherever either carrier is above ni, a "
                    "junction's carriers spilling into its field (an i layer's edges some 10 nm at 0.6 MV/cm). Generation alone: "
                    "A E^γ e^(-B/E) wherever the field is, a reversed tunnel junction's - not at equilibrium nought")),
          expr(QStringLiteral("A"), tr("A (cm^-1/2 V^-5/2 s^-1 for γ 2.5)"), QString(), QStringLiteral("4e14"),
               tr("In 1/(cm³ s) per (V/cm)^γ: silicon's 4e14 (Hurkx and Klaassen)")),
          expr(QStringLiteral("B"), tr("B"), QStringLiteral("V/m"), QStringLiteral("1.9e7[V/cm]")),
          expr(QStringLiteral("gamma"), tr("Exponent γ"), QString(), QStringLiteral("2.5"), tr("2.5 phonon-assisted (an indirect gap), 2 direct"))},
         {}, {}, false, false, QStringLiteral("bbt"),
         tr("Electrons tunnelling from the valence band to the conduction band where the field is strong - a Zener diode's "
            "breakdown, a MOSFET's gate-induced drain leakage, a tunnel FET: Hurkx's R = A E^γ e^(-B/E) (n p - ni²)/((n + ni)(p "
            "+ ni)), generation where the carriers are fewer than at equilibrium, each triangle's field. Local: the field at a "
            "point stands for the tunnelling path's. A, B, γ as set here, else the material's (bbtA, bbtB, bbtgamma: germanium "
            "9.1e16, 4.9e6 V/cm), else silicon's.")});
    add({QStringLiteral("semiconductor/quantum"), tr("Schrödinger-Poisson"), QStringLiteral("semi"), QStringLiteral("domainfeature"),
         Level::Domain,
         {selectionProp(none), flag(QStringLiteral("electrons"), tr("Electrons"), true), flag(QStringLiteral("holes"), tr("Holes"), false),
          shownIf(spatial(QStringLiteral("nq"), tr("Electrons in the states"), QStringLiteral("1/m^3"), QStringLiteral("qw.n"),
                          tr("A quantum wells physics' electrons in its states (qw.n, its Fermi level semi.Efn - semi.Ec)")),
                  QStringLiteral("electrons=true")),
          shownIf(spatial(QStringLiteral("pq"), tr("Holes in the states"), QStringLiteral("1/m^3"), QStringLiteral("qw.p"),
                          tr("Its holes (qw.p, their Fermi level semi.Ev - semi.Efp)")),
                  QStringLiteral("holes=true"))},
         {}, {}, false, false, QStringLiteral("sp"),
         tr("The carriers here as quantum states have them - an inversion layer's, a 2DEG's, a well's: a Quantum States step "
            "with Self-consistent solves the semiconductor and the states in turn, each node's carriers moved to the states' by a "
            "quantum potential in its band, Vt ln(n_states/n), until it rests - Poisson's equation, the currents and the contacts "
            "with it.")});
    add({QStringLiteral("semiconductor/densitygradient"), tr("Density Gradient"), QStringLiteral("semi"), QStringLiteral("domainfeature"),
         Level::Domain,
         {selectionProp(none), flag(QStringLiteral("electrons"), tr("Electrons"), true), flag(QStringLiteral("holes"), tr("Holes"), true),
          shownIf(expr(QStringLiteral("gamman"), tr("Electrons' γ"), QString(), QStringLiteral("5"),
                       tr("Its scale of ħ²/12m: 1 Wigner's (a hot, dilute gas); fitted to quantum states, larger. 5 with the density of "
                          "states' mass: silicon's (100) inversion layer at 1e17 cm⁻³ and 2 V its electrons per area and their centroid "
                          "Schrödinger-Poisson's (its two sets of valleys) within 1 % and 3 %")),
                  QStringLiteral("electrons=true")),
          shownIf(expr(QStringLiteral("mn"), tr("Electrons' mass (m0)"), QString(), QString(),
                       tr("Empty: the density of states' mass of the material's Nc (silicon's 1.06)")),
                  QStringLiteral("electrons=true")),
          shownIf(expr(QStringLiteral("gammap"), tr("Holes' γ"), QString(), QStringLiteral("2.6"),
                       tr("2.6 with the density of states' mass: silicon's inverted under -2.5 V at 1e17 cm⁻³ as Schrödinger-Poisson's "
                          "heavy and light holes (0.49 and 0.16 m0) within 1 % and 3 %")),
                  QStringLiteral("holes=true")),
          shownIf(expr(QStringLiteral("mp"), tr("Holes' mass (m0)"), QString(), QString(),
                       tr("Empty: the density of states' mass of the material's Nv (silicon's 0.56)")),
                  QStringLiteral("holes=true")),
          choice(QStringLiteral("insulators"), tr("At an insulator"), {QStringLiteral("wall"), QStringLiteral("barrier"), QStringLiteral("free")},
                 {tr("A wall: no carriers at it"), tr("A barrier: its carriers decaying into it over δ"), tr("Free: not confined")},
                 QStringLiteral("wall"),
                 tr("Where its domains meet an insulator of the physics (an oxide): a wall - √n nought at the interface, an infinite "
                    "barrier's (as Schrödinger-Poisson's states have it); a barrier - ∂√n/∂n = -√n/δ, the carriers' wave decaying into "
                    "it, δ = ħ/√(2 m_ins ΔE) (silicon's electrons into SiO2, 3.1 eV and 0.5 m0: 0.16 nm); free - ∂√n/∂n = 0. "
                    "Elsewhere its edges are free, its contacts - ohmic and Schottky - classical (Λ = 0)")),
          shownIf(expr(QStringLiteral("deltan"), tr("Electrons' decay length δ"), QStringLiteral("m"), QStringLiteral("0.16[nm]")),
                  QStringLiteral("insulators=barrier&electrons=true")),
          shownIf(expr(QStringLiteral("deltap"), tr("Holes' decay length δ"), QStringLiteral("m"), QStringLiteral("0.12[nm]")),
                  QStringLiteral("insulators=barrier&holes=true")),
          expr(QStringLiteral("dgtolerance"), tr("Tolerance (Vt)"), QString(), QStringLiteral("1e-4"),
               tr("Solved in turn with drift and diffusion until its quantum potentials move less than this, in kT/q")),
          integer(QStringLiteral("dgiterations"), tr("Most turns"), 60)},
         {}, {}, false, false, QStringLiteral("dg"),
         tr("Quantum confinement without states: each carrier's band moved by a quantum potential Λ = -2b ∇²√n/√n, b = γ ħ²/(12 q m) "
            "(Ancona and Iafrate's density gradient) - an inversion layer's electrons held off the oxide by about a nanometre, a "
            "thin film's or a nanowire's carriers fewer, their threshold higher. Solved in turn with drift and diffusion, Λ at "
            "the carriers' quasi-Fermi levels as solved (an equation of √n of its own), until it rests; in time each step's, in "
            "frequency held as the operating point's. Of one material's domains (no heterojunction among them), not with "
            "Schrödinger-Poisson; in the plane (and the 1D line).")});
    add({QStringLiteral("semiconductor/generation"), tr("User-Defined Generation"), QStringLiteral("semi"), QStringLiteral("domainfeature"),
         Level::Domain,
         {selectionProp(none), spatial(QStringLiteral("G"), tr("Generation rate G"), QStringLiteral("1/(m^3*s)"), QStringLiteral("0"),
                                       tr("Pairs made per volume and time: of x, y, t, other physics' fields (light absorbed)")),
          expr(QStringLiteral("Eph"), tr("Photon energy"), QStringLiteral("eV"), QString(),
               tr("The energy each pair is made with, for the light's heat in semi.H (its excess over what the pair carries "
                  "heat at once): light's photon energy, hc/λ. Empty: the gap's, the pairs made at the band edges"))},
         {}, {}, false, false, QStringLiteral("gen"),
         tr("Electron-hole pairs made: optical generation, say - an imported map as an interpolation of x and y (Definitions). In "
            "a frequency step after a stationary one it is the light modulated: its pairs' small-signal response, semi.Hop_<contact> "
            "(and HopRL_ through 50 Ω), each contact's current relative to semi.Iop = q semi.Gop, the pairs made per second - a "
            "photodiode's bandwidth.")});
    add({QStringLiteral("semiconductor/optical"), tr("Optical Generation"), QStringLiteral("semi"), QStringLiteral("domainfeature"),
         Level::Domain,
         {selectionProp(none), text(QStringLiteral("mode"), tr("Mode analysis"), QStringLiteral("emw"),
                                    tr("The Electromagnetic Waves, Mode Analysis whose mode is fed. In 3D the Electromagnetic Waves, Frequency Domain "
                                       "(waves3) whose light it is - a Wavelength Domain step solving it before this physics' step: its |E| of 1 W "
                                       "fed, P0 of it, each photon absorbed by the media's κ a pair at η")),
          integer(QStringLiteral("number"), tr("Mode number"), 1,
                  tr("Which of the mode step's modes is fed: 1 the highest effective index, as emw.mode numbers them (the step "
                     "leaves it selected; it must find that many)")),
          expr(QStringLiteral("P0"), tr("Power fed"), QStringLiteral("W"), QStringLiteral("1[mW]"), tr("The mode's at the device's start; of t in time (a pulse)")),
          expr(QStringLiteral("eta"), tr("Internal quantum efficiency η"), QString(), QStringLiteral("1"), tr("Pairs made per photon absorbed across the gap")),
          expr(QStringLiteral("RL"), tr("Load resistance"), QStringLiteral("Ohm"), QStringLiteral("50[Ohm]"),
               tr("A frequency step's response through it: semi.HopRL_<contact>, the device's capacitance charged through it")),
          integer(QStringLiteral("slices"), tr("Slices along the length"), 1,
                  tr("1: each cross-section the length's mean light. More: the device cut along its length into cross-sections, "
                     "each absorbing an equal share of the light - the finer where it is the stronger, at the start - solved "
                     "together, their contacts one metal: under strong light the start saturates first. The fields shown the "
                     "first slice's; each slice's current semi.Is<k>_<contact>, its start semi.zs<k>"))},
         {}, {}, false, false, QStringLiteral("opg"),
         tr("A waveguide photodiode's light: a mode fed P0, solved before (a Mode Analysis step) - each photon it loses across the gap "
            "(emw.Qgap: the media's κ and a direct gap's, not the free carriers') a pair, its power falling along the device as "
            "e^(-2αz), the mean over its length (the thickness). semi.Gop pairs per second - never more than the photons the mode "
            "loses -, semi.Iop = q Gop, semi.Pin; in a frequency step semi.Hop_<contact> - each contact's photocurrent per pair, the "
            "light modulated - and semi.HopRL_<contact> through the load. The cross-section's one mode is taken to carry all of P0: "
            "how a waveguide's light divides among a section's modes (germanium butt-coupled to silicon) is a question for a 3D "
            "or mode-expansion model, and responsivity can differ by several percent from one mode to another - the mode number "
            "is an assumption to state.")});
    add({QStringLiteral("semiconductor/insulation"), tr("Insulation"), QStringLiteral("semi"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp()}, {}, {}, false, false, QStringLiteral("ins"),
         tr("No current and no charge through the boundary. Where no other condition is.")});
    // A contact's circuit: held at V0, or V0 through resistances - a load in
    // series, or a bias tee's - a capacitance across the device.
    const P circuit = choice(QStringLiteral("circuit"), tr("Circuit"), {QStringLiteral("none"), QStringLiteral("series"), QStringLiteral("biastee")},
                             {tr("None: held at V0"), tr("V0 through Rs and the load RL in series"),
                              tr("A bias tee: V0 through Rs at rest, the signal into RL")},
                             QStringLiteral("none"),
                             tr("Behind a circuit the contact's own voltage is solved with the carriers: its source's less the drop the "
                                "current makes - a photodiode's bias falling under strong light. In series RL carries the current at rest "
                                "and in time alike; through a bias tee only Rs at rest, and in time RL carries the current's change "
                                "from rest (the tee ideal: its rest current the stationary solution's before the step). Small-signal "
                                "the contact sees Rs + RL with Cp across, either way."));
    const P circuitRs = shownIf(expr(QStringLiteral("Rs"), tr("Series resistance Rs"), QStringLiteral("Ohm"), QStringLiteral("0[Ohm]"),
                                     tr("The contact's and its access's, in the current's path at rest and in time")),
                                QStringLiteral("circuit=series|circuit=biastee"));
    const P circuitRL = shownIf(expr(QStringLiteral("RL"), tr("Load resistance RL"), QStringLiteral("Ohm"), QStringLiteral("50[Ohm]"),
                                     tr("What the signal is delivered to: semi.IL_<name>, semi.VL_<name>, semi.PL_<name>")),
                                QStringLiteral("circuit=series|circuit=biastee"));
    const P circuitCp = shownIf(expr(QStringLiteral("Cp"), tr("Capacitance across Cp"), QStringLiteral("F"), QStringLiteral("0[F]"),
                                     tr("A pad's or a package's, from the contact to ground beside the device")),
                                QStringLiteral("circuit=series|circuit=biastee"));
    add({QStringLiteral("semiconductor/ohmic"), tr("Metal Contact"), QStringLiteral("semi"), QStringLiteral("terminal"), Level::Boundary,
         {selectionProp(none), text(QStringLiteral("name"), tr("Contact name"), QStringLiteral("1")),
          expr(QStringLiteral("V0"), tr("Voltage"), QStringLiteral("V"), QStringLiteral("0[V]"), tr("A parameter to sweep it; of t in time")),
          circuit, circuitRs, circuitRL, circuitCp},
         {}, {}, false, false, QStringLiteral("mc"),
         tr("An ohmic contact: the carriers at equilibrium and charge neutrality, the quasi-Fermi levels at -q V0 - or behind a "
            "circuit at its own voltage, solved: semi.Vc_<name>, its load's semi.IL_<name>, semi.VL_<name>, semi.PL_<name>, and "
            "small-signal the light's response through the load, semi.Hc_<name>. Its current semi.I_<name> (into the device), its "
            "charge semi.Q_<name>.")});
    add({QStringLiteral("semiconductor/schottky"), tr("Schottky Contact"), QStringLiteral("semi"), QStringLiteral("terminal"), Level::Boundary,
         {selectionProp(none), text(QStringLiteral("name"), tr("Contact name"), QStringLiteral("1")),
          expr(QStringLiteral("V0"), tr("Voltage"), QStringLiteral("V"), QStringLiteral("0[V]")),
          expr(QStringLiteral("phiB"), tr("Barrier height"), QStringLiteral("eV"), QStringLiteral("0.8[eV]"),
               tr("The metal's work function less χ: unset, the metal domain's beside it (its material's φ: gold 5.1 eV, aluminium "
                  "4.28 eV) less the semiconductor's χ, else 0.8 eV")),
          expr(QStringLiteral("vn"), tr("Electrons' recombination velocity"), QStringLiteral("m/s"), QStringLiteral("1e7[cm/s]"),
               tr("A* T² / (q Nc): Richardson's")),
          expr(QStringLiteral("vp"), tr("Holes' recombination velocity"), QStringLiteral("m/s"), QStringLiteral("1e7[cm/s]")),
          circuit, circuitRs, circuitRL, circuitCp},
         {}, {}, false, false, QStringLiteral("sc"),
         tr("A metal on the semiconductor with a barrier: thermionic emission over it. Behind a circuit as a Metal Contact.")});
    add({QStringLiteral("semiconductor/gate"), tr("Gate Contact"), QStringLiteral("semi"), QStringLiteral("terminal"), Level::Boundary,
         {selectionProp(none), text(QStringLiteral("name"), tr("Contact name"), QStringLiteral("g")),
          expr(QStringLiteral("V0"), tr("Voltage"), QStringLiteral("V"), QStringLiteral("0[V]")),
          expr(QStringLiteral("phim"), tr("Metal work function"), QStringLiteral("eV"), QStringLiteral("4.05[eV]"),
               tr("n⁺ polysilicon 4.05 eV, aluminium 4.28 eV, p⁺ polysilicon 5.17 eV. Unset: the metal domain's beside it (its "
                  "material's φ), else 4.05 eV"))},
         {}, {}, false, false, QStringLiteral("gc"),
         tr("A metal on an insulator (the gate oxide drawn as a domain): its potential V0 less the work function's difference. "
            "Its charge semi.Q_<name>; small-signal, its capacitance.")});
    add({QStringLiteral("semiconductor/charge"), tr("Surface Charge Density"), QStringLiteral("semi"), QStringLiteral("boundaryfeature"),
         Level::Boundary,
         {selectionProp(none), spatial(QStringLiteral("rhos"), tr("Surface charge density"), QStringLiteral("C/m^2"), QStringLiteral("0"),
                                       tr("Fixed charge at an interface: an oxide's, q times 1e10 to 1e11 per cm²"))},
         {}, {}, false, false, QStringLiteral("scd"), tr("Charge fixed on a boundary.")});
    add({QStringLiteral("semiconductor/polarization"), tr("Polarization Charge (wurtzite)"), QStringLiteral("semi"), QStringLiteral("boundaryfeature"),
         Level::Boundary,
         {selectionProp(none),
          choice(QStringLiteral("axis"), tr("c axis along"), {QStringLiteral("y"), QStringLiteral("x"), QStringLiteral("z")}, {tr("y"), tr("x"), tr("z (3D)")},
                 QStringLiteral("y")),
          choice(QStringLiteral("polarity"), tr("Growth face"), {QStringLiteral("metal"), QStringLiteral("nitrogen")},
                 {tr("Metal (Ga) face: c along the axis"), tr("Nitrogen face: c against it")}, QStringLiteral("metal")),
          text(QStringLiteral("substrate"), tr("Substrate (strain)"), QString(),
               tr("The layers' lattice in the c-plane: a nitride material or compound (GaN, AlGaN...: x its material's) or a "
                  "lattice constant (0.3189[nm]); empty: relaxed"))},
         {}, {}, false, false, QStringLiteral("pol"),
         tr("Wurtzite's bound charge at the interfaces between nitrides (their materials' compounds): -ΔP·n, each side's P = Psp + "
            "e31 (εxx + εyy) + e33 εzz (Vurgaftman and Meyer's, Bernardini and Fiorentini's) - an AlGaN barrier on GaN's 2DEG, an "
            "LED's or laser's wells' field. The interfaces straight.")});
    add({QStringLiteral("semiconductor/surfacerec"), tr("Surface Recombination"), QStringLiteral("semi"), QStringLiteral("boundaryfeature"),
         Level::Boundary,
         {selectionProp(none),
          expr(QStringLiteral("Sn"), tr("Electrons' recombination velocity Sn"), QStringLiteral("m/s"), QStringLiteral("100[cm/s]")),
          expr(QStringLiteral("Sp"), tr("Holes' recombination velocity Sp"), QStringLiteral("m/s"), QStringLiteral("100[cm/s]")),
          expr(QStringLiteral("Et"), tr("Trap level above the intrinsic level"), QStringLiteral("eV"), QStringLiteral("0[eV]")),
          flag(QStringLiteral("majority"), tr("Apply to majority carriers"), true,
               tr("On: both carriers recombine (an insulator's or another semiconductor's interface). Off: an ohmic contact's "
                  "minority carriers alone, its majority held at equilibrium - a contact of a finite recombination velocity (as "
                  "Lumerical sets a new one)"))},
         {}, {}, false, false, QStringLiteral("srec"),
         tr("Pairs recombined at an interface - a semiconductor's with an insulator or another semiconductor: U = (n p - ni²) / ((n + "
            "n1)/Sp + (p + p1)/Sn) per area, its traps' charge none (Interface Traps for a charged one). Silicon's surface under "
            "oxide 1-1e4 cm/s. A velocity is a constant of the parameters: of the temperature through the one the physics' T names, "
            "S0*(Tk/300[K])^η, say. At an ohmic contact the carriers are held at "
            "equilibrium - unless Apply to majority carriers is off: then its minority carriers recombine at it by U, the majority "
            "held (a contact's finite surface recombination velocity, the minority current into it q U).")});
    add({QStringLiteral("semiconductor/stimulated"), tr("Stimulated Recombination"), QStringLiteral("semi"), QStringLiteral("domainfeature"),
         Level::Domain,
         {selectionProp(none),
          expr(QStringLiteral("c"), tr("Share above threshold c"), QString(), QStringLiteral("0.5"),
               tr("Of the recombination current above threshold, what is stimulated (0 to 1): an L-I curve's slope")),
          expr(QStringLiteral("Jth"), tr("Threshold current density"), QStringLiteral("A/m^2"), QStringLiteral("1e7[A/m^2]"),
               tr("The domains' recombination current per area at threshold - a laser model's (MQW gain, its cavity's losses)")),
          expr(QStringLiteral("t"), tr("Gain region's thickness"), QStringLiteral("m"), QStringLiteral("10[nm]"),
               tr("Its domains' (their volume over their area: per area the current is q t ⟨R⟩)"))},
         {}, {}, false, false, QStringLiteral("stim"),
         tr("A laser's light in a carrier model, as the Lumerical solvers have it: above threshold a share c of the recombination current is "
            "stimulated, R_stim = c (J_rec - J_th)/(q t) on its domains, J_rec = q t ⟨R⟩ the domains' recombination (SRH, Auger, "
            "radiative) per area - the carriers clamped, the rest light: semi.Istim, the stimulated current (A, by the norm "
            "length), its photons' rate semi.Istim/q. The domains' mean taken from the last iterate (Newton's otherwise). c, "
            "J_th, t as set here, else the material's (cstim, jthreshold, tgain).")});
    add({QStringLiteral("semiconductor/laser"), tr("Lasing (Cavity Mode)"), QStringLiteral("semi"), QStringLiteral("domainfeature"),
         Level::Domain,
         {selectionProp(none),
          text(QStringLiteral("mode"), tr("Resonator"), QStringLiteral("emr"),
               tr("The Electromagnetic Waves, Eigenfrequency whose mode lases - the one its step kept (solved before)")),
          choice(QStringLiteral("gain"), tr("Gain"), {QStringLiteral("logarithmic"), QStringLiteral("linear"), QStringLiteral("quantum")},
                 {tr("Logarithmic: g0 ln((N + Ns)/(Ntr + Ns)), held at -10 g0 far below transparency"), tr("Linear: a (N - Ntr)"),
                  tr("Its quantum wells' (a Laser L-I step's table; held at its ends beyond Nmin and Nmax, said)")},
                 QStringLiteral("logarithmic"),
                 tr("The material gain at the mode's wavelength of the carriers N there. The logarithm's held at -10 g0 where N + Ns is "
                    "below e^-10 (Ntr + Ns): an absorption without end otherwise")),
          shownIf(text(QStringLiteral("wells"), tr("Quantum wells"), QStringLiteral("qw"), tr("The Quantum Wells physics whose spectrum's gain it is")),
                  QStringLiteral("gain=quantum")),
          shownIf(text(QStringLiteral("spectrum"), tr("Spectrum step"), QString(),
                       tr("Whose options the wells' spectrum is solved with: its states, broadening (empty: its study's first)")),
                  QStringLiteral("gain=quantum")),
          shownIf(choice(QStringLiteral("polarization"), tr("Polarization"), {QStringLiteral("te"), QStringLiteral("tm")},
                         {tr("TE: the field in the wells' plane (a VCSEL's)"), tr("TM: along their axis")}, QStringLiteral("te")),
                  QStringLiteral("gain=quantum")),
          shownIf(expr(QStringLiteral("Nmin"), tr("Densities from"), QStringLiteral("1/m^3"), QStringLiteral("1e17[1/cm^3]")), QStringLiteral("gain=quantum")),
          shownIf(expr(QStringLiteral("Nmax"), tr("Densities to"), QStringLiteral("1/m^3"), QStringLiteral("2e19[1/cm^3]")), QStringLiteral("gain=quantum")),
          shownIf(integer(QStringLiteral("points"), tr("Densities"), 25, tr("Of the table, by their logarithm")), QStringLiteral("gain=quantum")),
          shownIf(expr(QStringLiteral("g0"), tr("Gain coefficient g0"), QStringLiteral("1/m"), QStringLiteral("2000[1/cm]")),
                  QStringLiteral("gain=logarithmic")),
          shownIf(expr(QStringLiteral("Ns"), tr("Shift Ns"), QStringLiteral("1/m^3"), QStringLiteral("0[1/cm^3]")), QStringLiteral("gain=logarithmic")),
          shownIf(expr(QStringLiteral("a"), tr("Differential gain a"), QStringLiteral("m^2"), QStringLiteral("5e-16[cm^2]")), QStringLiteral("gain=linear")),
          shownIf(expr(QStringLiteral("Ntr"), tr("Transparency density Ntr"), QStringLiteral("1/m^3"), QStringLiteral("2e18[1/cm^3]")),
                  QStringLiteral("gain!=quantum")),
          choice(QStringLiteral("carrier"), tr("Carriers N"), {QStringLiteral("mean"), QStringLiteral("electrons"), QStringLiteral("holes")},
                 {tr("√(n p)"), tr("Electrons n"), tr("Holes p")}, QStringLiteral("mean")),
          expr(QStringLiteral("beta"), tr("Spontaneous emission factor β"), QString(), QStringLiteral("1e-4"),
               tr("Of the radiative recombination on its domains, the share into the mode")),
          expr(QStringLiteral("ng"), tr("Group index"), QString(), QString(),
               tr("Of the gain region: the photons' velocity c/ng there (empty: the resonator's index there, √Re ε)")),
          expr(QStringLiteral("eta"), tr("Output share η"), QString(), QStringLiteral("1"),
               tr("Of the mode's loss rate ω/Q, the share that is light out (the rest absorbed, or out the other way)"))},
         {}, {}, false, false, QStringLiteral("las"),
         tr("A laser: the photons S of a resonator's mode (the one its Eigenfrequency step kept) solved with the carriers - "
            "their balance (G - 1/τp) S + β Rsp = 0, τp = Q/ω the cold cavity's photon lifetime, G = Σ v g(N) Π the modal "
            "gain rate (g the material gain of the carriers N at each node of its domains, v = c/ng, Π each node's share of the "
            "mode's energy), Rsp the radiative recombination on its domains (its material's B: a Radiative Recombination "
            "there) - and the stimulated recombination v g(N) S Π at each node taken from its carriers: below threshold S "
            "spontaneous, above it the carriers clamped and the current light. semi.S, semi.Pout (η ħω S/τp, W), semi.G and "
            "semi.Gnet = G - 1/τp (1/s), semi.Gamma (Σ Π), semi.gth (the material gain at threshold, 1/(τp v Γ)), semi.Istim "
            "(q, the stimulated recombination), semi.Isp (q, the spontaneous emission's on its domains), semi.Nact (the "
            "carriers' mean on its domains), semi.gmean (the gain's mean by the mode's energy), semi.tauph (τp, the photon "
            "lifetime; semi.taup is the holes' SRH lifetime); at each point "
            "semi.gain and semi.Rst. Stationary steps, and a Laser L-I step's bias points.")});
    add({QStringLiteral("semiconductor/fn"), tr("Fowler-Nordheim Tunnelling"), QStringLiteral("semi"), QStringLiteral("boundaryfeature"),
         Level::Boundary,
         {selectionProp(none),
          expr(QStringLiteral("phiB"), tr("Barrier φB"), QStringLiteral("eV"), QStringLiteral("3.1[eV]"), tr("Silicon's conduction band to silicon dioxide's")),
          expr(QStringLiteral("mox"), tr("Mass in the insulator (m0)"), QString(), QStringLiteral("0.42"))},
         {}, {}, false, false, QStringLiteral("fn"),
         tr("Electrons tunnelling through an insulator in a strong field - a gate oxide's leakage, a flash cell's writing: J = A "
            "E² e^(-B/E), A = q³ m0/(8π h φB m_ox), B = 8π √(2 m_ox) φB^(3/2)/(3 q h) (Lenzlinger and Snow; SiO₂ on silicon about "
            "1.2e-6 A/V² and 240 MV/cm), E the barrier's mean field - φB over the depth into the insulator at which the potential has "
            "moved by φB/q, along each boundary edge's normal (or its change over a thinner insulator: tunnelling direct): semi.Ifn, "
            "its current after the solve - not taken from the carriers (a leakage far below the device's own currents).")});
    {
        const QString level = QStringLiteral("distribution=level"), spread = QStringLiteral("distribution=uniform");
        add({QStringLiteral("semiconductor/traps"), tr("Interface Traps"), QStringLiteral("semi"), QStringLiteral("boundaryfeature"),
             Level::Boundary,
             {selectionProp(none),
              choice(QStringLiteral("kind"), tr("Kind"), {QStringLiteral("acceptor"), QStringLiteral("donor")},
                     {tr("Acceptor-like (negative when filled)"), tr("Donor-like (positive when empty)")}, QStringLiteral("acceptor")),
              choice(QStringLiteral("distribution"), tr("In energy"), {QStringLiteral("level"), QStringLiteral("uniform")},
                     {tr("A single level"), tr("Uniform over a range (Dit)")}, QStringLiteral("uniform")),
              shownIf(expr(QStringLiteral("Nit"), tr("Density Nit"), QStringLiteral("1/m^2"), QStringLiteral("1e11[1/cm^2]")), level),
              shownIf(expr(QStringLiteral("Et"), tr("Level above the intrinsic one, Et - Ei"), QStringLiteral("eV"), QStringLiteral("0[eV]")), level),
              shownIf(expr(QStringLiteral("Dit"), tr("Density per energy Dit"), QStringLiteral("1/(m^2*J)"), QStringLiteral("1e11[1/(cm^2*eV)]")), spread),
              shownIf(expr(QStringLiteral("Elow"), tr("From, above the intrinsic level"), QStringLiteral("eV"), QStringLiteral("-0.5[eV]")), spread),
              shownIf(expr(QStringLiteral("Ehigh"), tr("To, above the intrinsic level"), QStringLiteral("eV"), QStringLiteral("0.5[eV]")), spread),
              shownIf(integer(QStringLiteral("levels"), tr("Levels"), 64, tr("The range in this many levels, each Dit ΔE")), spread),
              expr(QStringLiteral("sigman"), tr("Electrons' capture cross section σn"), QStringLiteral("m^2"), QStringLiteral("1e-16[cm^2]")),
              expr(QStringLiteral("sigmap"), tr("Holes' capture cross section σp"), QStringLiteral("m^2"), QStringLiteral("1e-16[cm^2]")),
              expr(QStringLiteral("vth"), tr("Thermal velocity"), QStringLiteral("m/s"), QStringLiteral("1e7[cm/s]"))},
             {}, {}, false, false, QStringLiteral("trp"),
             tr("Traps at an interface - an oxide's: each level filled as Shockley, Read and Hall have it, f = (cn n + cp p1)/(cn "
                "(n + n1) + cp (p + p1)), cn = σn vth, n1 = ni e^((Et - Ei)/kT); its charge -q Nit f (acceptor-like) or q Nit (1 - f) "
                "(donor-like), and the pairs it recombines, Nit cn cp (n p - ni²)/(cn (n + n1) + cp (p + p1)). At rest the C-V curve "
                "stretched out; small-signal each level follows with its time, 1/(cn (n + n1) + cp (p + p1)) - the conductance "
                "method's peak. In time the occupancy follows at once (a slow trap's own state not kept).")});
    }

    // Geometrical optics.
    add({QStringLiteral("rays"), tr("Geometrical Optics"), QStringLiteral("physics"), QStringLiteral("gop"), Level::Domain,
         {selectionProp(),
          integer(QStringLiteral("maxinteractions"), tr("Most boundaries a ray meets"), 100,
                  tr("The boundaries a ray is reflected or refracted at before it is stopped. In 3D a level or a wall with the same "
                     "index each side - a ray going up beside many layers - is not counted")),
          expr(QStringLiteral("threshold"), tr("Power threshold"), QString(), QStringLiteral("1e-4"),
               tr("A ray ends below this part of its release's power")),
          flag(QStringLiteral("reflections"), tr("Release reflected rays"), true,
               tr("At each refracting boundary a reflected ray too, Fresnel's part of the power")),
          integer(QStringLiteral("maxrays"), tr("Most rays traced from a release"), 20000)},
         {QStringLiteral("rays/medium"), QStringLiteral("rays/point"), QStringLiteral("rays/beam"), QStringLiteral("rays/boundary"),
          QStringLiteral("rays/mirror"), QStringLiteral("rays/absorber"), QStringLiteral("rays/coating"), QStringLiteral("rays/detector")},
         {QStringLiteral("rays/medium")}, false, false, QStringLiteral("gop"),
         tr("Rays traced through the domains, a Stationary step tracing them: straight where the refractive index is uniform, "
            "bent by the ray equation where it varies; refracted by Snell's law and split by Fresnel's coefficients at each "
            "boundary between media, wholly reflected past the critical angle; absorbed as they go where n - jκ has a κ, that "
            "power gop.Q per volume (a heat source). They stop on the physics' outside. In 3D they are traced through the "
            "layered geometry exactly - its floors planes, its walls the plan's lines and arcs (a lens's or a fibre's round wall a "
            "true cylinder) -, each ray's polarization carried as a coherency matrix and split in its own plane of incidence "
            "(total internal reflection's phase kept: linear light turned elliptical, as in a Fresnel rhomb); a material's index at each "
            "wavelength from its dispersion, a Medium Properties' n of x, y, z, lambda0 or another field (ht.T: a thermal lens).")});
    add({QStringLiteral("rays/medium"), tr("Medium Properties"), QStringLiteral("gop"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(), source,
          shownIf(spatial(QStringLiteral("n"), tr("Refractive index n"), QString(), QStringLiteral("1.5"),
                          tr("Of x and y - and z in 3D - (a graded index), of lambda0 (dispersion), of another physics' field (T: a "
                             "thermal lens)")),
                  QStringLiteral("source=user")),
          shownIf(spatial(QStringLiteral("kappa"), tr("Extinction coefficient κ"), QString(), QStringLiteral("0"),
                          tr("Its absorption: α = 4πκ/λ")),
                  QStringLiteral("source=user"))},
         {}, {}, false, false, QStringLiteral("mp"), tr("The refractive index the rays see: from the material, or as given.")});
    const P wavelengths = text(QStringLiteral("lambda0"), tr("Wavelengths"), QStringLiteral("550[nm]"),
                               tr("In vacuum; several split by commas, each released"));
    const P raysCount = integer(QStringLiteral("count"), tr("Rays"), 21);
    const P raysPower = expr(QStringLiteral("P0"), tr("Power"), QStringLiteral("W"), QStringLiteral("1[W]"),
                             tr("Of all its rays, each wavelength's"));
    P polarization = choice(QStringLiteral("polarization"), tr("Polarization"),
                            {QStringLiteral("unpolarized"), QStringLiteral("s"), QStringLiteral("p"), QStringLiteral("linear")},
                            {tr("Unpolarized"), tr("s (E out of the plane)"), tr("p (E in the plane)"), tr("Linear (E as given)")},
                            QStringLiteral("unpolarized"));
    // (s and p a plane's; in 3D linear light's E given.)
    polarization.choiceSpaces = {Spaces::All, Spaces::TwoD, Spaces::TwoD, Spaces::ThreeD};
    const P eVector = inSpaces(shownIf(text(QStringLiteral("evector"), tr("E along"), QStringLiteral("0, 0, 1"),
                                            tr("x, y, z: its part across each ray its electric field's direction")),
                                       QStringLiteral("polarization=linear")),
                               Spaces::ThreeD);
    const P origin3 = inSpaces(text(QStringLiteral("origin"), tr("At"), QStringLiteral("0, 0, 0"), tr("x, y, z in the geometry's unit")),
                               Spaces::ThreeD);
    const P direction3 = inSpaces(text(QStringLiteral("direction"), tr("Direction"), QStringLiteral("1, 0, 0"), tr("x, y, z: its axis")),
                                  Spaces::ThreeD);
    add({QStringLiteral("rays/point"), tr("Release from Point"), QStringLiteral("gop"), QStringLiteral("point"), Level::None,
         {inSpaces(pair(QStringLiteral("position"), tr("Position"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0")),
                   Spaces::TwoD),
          inSpaces(expr(QStringLiteral("angle"), tr("Direction"), QStringLiteral("angle"), QStringLiteral("0"), tr("Degrees from the x axis")),
                   Spaces::TwoD),
          origin3, direction3,
          expr(QStringLiteral("spread"), tr("Half-angle"), QStringLiteral("angle"), QStringLiteral("10"),
               tr("Degrees each side of the direction (180: all round) - in 3D a cone's")),
          raysCount, raysPower, wavelengths, polarization, eVector},
         {}, {}, false, false, QStringLiteral("relp"),
         tr("A fan of rays from a point, evenly in angle; in 3D a cone of them, evenly in solid angle (each the same power: a "
            "point that shines alike every way).")});
    add({QStringLiteral("rays/beam"), tr("Release Beam"), QStringLiteral("gop"), QStringLiteral("beam"), Level::None,
         {inSpaces(pair(QStringLiteral("start"), tr("From"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("-1")), Spaces::TwoD),
          inSpaces(pair(QStringLiteral("end"), tr("To"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("1")), Spaces::TwoD),
          inSpaces(expr(QStringLiteral("angle"), tr("Direction"), QStringLiteral("angle"), QStringLiteral("0"), tr("Degrees from the x axis")),
                   Spaces::TwoD),
          origin3, direction3,
          inSpaces(expr(QStringLiteral("radius"), tr("Radius"), QStringLiteral("m"), QStringLiteral("1[mm]"),
                        tr("Of the disc across the direction the rays start on")),
                   Spaces::ThreeD),
          choice(QStringLiteral("profile"), tr("Intensity"), {QStringLiteral("uniform"), QStringLiteral("gaussian")},
                 {tr("Uniform"), tr("Gaussian")}, QStringLiteral("uniform")),
          shownIf(expr(QStringLiteral("waist"), tr("Beam radius w"), QStringLiteral("m"), QStringLiteral("1[mm]"),
                       tr("Its intensity exp(-2r²/w²) about the line's middle (in 3D the disc's centre)")),
                  QStringLiteral("profile=gaussian")),
          raysCount, raysPower, wavelengths, polarization, eVector},
         {}, {}, false, false, QStringLiteral("relb"),
         tr("Parallel rays released along a line: a collimated beam. In 3D over a disc across its direction, evenly by area.")});
    add({QStringLiteral("rays/boundary"), tr("Release from Boundary"), QStringLiteral("gop"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none), raysCount, raysPower, wavelengths, polarization, eVector},
         {}, {}, false, false, QStringLiteral("relbd"),
         tr("Rays released evenly along boundaries, normal to them, into the physics - in 3D over faces, evenly by area.")});
    add({QStringLiteral("rays/mirror"), tr("Mirror"), QStringLiteral("gop"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none), expr(QStringLiteral("R"), tr("Reflectance"), QString(), QStringLiteral("1"), tr("The rest absorbed"))},
         {}, {}, false, false, QStringLiteral("mir"), tr("Specular reflection.")});
    add({QStringLiteral("rays/absorber"), tr("Absorber"), QStringLiteral("gop"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none)}, {}, {}, false, false, QStringLiteral("abs"), tr("A wall that stops the rays.")});
    add({QStringLiteral("rays/coating"), tr("Anti-Reflection Coating"), QStringLiteral("gop"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none)}, {}, {}, false, false, QStringLiteral("arc"),
         tr("Refraction without reflection (but past the critical angle).")});
    add({QStringLiteral("rays/detector"), tr("Detector"), QStringLiteral("gop"), QStringLiteral("terminal"), Level::Boundary,
         {selectionProp(none), text(QStringLiteral("name"), tr("Detector name"), QStringLiteral("1")),
          flag(QStringLiteral("stop"), tr("Stops the rays"), false)},
         {}, {}, false, false, QStringLiteral("det"),
         tr("Counts the rays that cross it: gop.N_<name>, their power gop.P_<name>, centroid gop.x_<name>, gop.y_<name> (and "
            "gop.z_<name> in 3D), rms spot gop.rms_<name>, mean optical path gop.opl_<name>; in 3D their degree of linear "
            "polarization gop.dop_<name>.")});

    // Quantum wells.
    add({QStringLiteral("quantum"), tr("Quantum Wells (Schrödinger)"), QStringLiteral("physics"), QStringLiteral("qw"), Level::Domain,
         {selectionProp(),
          choice(QStringLiteral("space"), tr("Solved"), {QStringLiteral("1d"), QStringLiteral("2d")},
                 {tr("1D: along the growth axis, through the layers"), tr("2D: over the cross-section (wires; dots about an axis)")},
                 QStringLiteral("1d"),
                 tr("1D: a line across the layers, quadratic elements of its own, the states free in the plane of the layers; 2D: "
                    "the mesh's, the states free along z")),
          choice(QStringLiteral("axis"), tr("Growth axis"), {QStringLiteral("y"), QStringLiteral("x")}, {tr("y"), tr("x")}, QStringLiteral("y"),
                 tr("The layers stack along it: the holes' masses along it and across it differ, the field F is along it")),
          shownIf(expr(QStringLiteral("at"), tr("Line across the layers at"), QStringLiteral("length"), QString(),
                       tr("x (y, the axis x) where the line runs; empty: the middle of the physics' domains")),
                  QStringLiteral("space=1d")),
          shownIf(expr(QStringLiteral("h1d"), tr("Element size along the line"), QStringLiteral("m"), QStringLiteral("0.1[nm]"),
                       tr("Quadratic elements, their energies' error as h⁴: 0.1 nm finds a 10 nm well's first states to 1 µeV, 0.5 nm "
                          "to some 0.2 meV - fine for stacks hundreds of nm thick. A plain number is metres (0.1[nm])")),
                  QStringLiteral("space=1d")),
          shownIf(choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")}, {tr("Linear"), tr("Quadratic")},
                         QStringLiteral("2")),
                  QStringLiteral("space=2d")),
          shownIf(choice(QStringLiteral("ends"), tr("The line's ends"), {QStringLiteral("walls"), QStringLiteral("periodic")},
                         {tr("Hard walls (ψ 0 there)"), tr("Periodic: one period of a superlattice")}, QStringLiteral("walls"),
                         tr("Periodic: the line's two ends one point - its states a superlattice's at the centre of its mini-zone (kz 0): one "
                            "period drawn stands for the whole stack; M periods drawn, M points of the mini-zone (kz 2πj/ML), the "
                            "transitions between them none - their minibands' widths. Its potential must repeat: its ends in one material, "
                            "no field along the axis")),
                  QStringLiteral("space=1d")),
          flag(QStringLiteral("electrons"), tr("Electrons"), true), flag(QStringLiteral("heavy"), tr("Heavy holes"), true),
          flag(QStringLiteral("light"), tr("Light holes"), true),
          expr(QStringLiteral("T"), tr("Temperature"), QStringLiteral("K"), QStringLiteral("300[K]"),
               tr("Of the band gaps (Varshni's) and of the carriers in a spectrum")),
          text(QStringLiteral("substrate"), tr("Substrate (strain)"), QString(),
               tr("The layers take its lattice in their plane (pseudomorphic): a material (Gallium arsenide, Indium phosphide), a "
                  "compound (GaAs) or a lattice constant (0.58697[nm]); empty: no strain")),
          expr(QStringLiteral("F"), tr("Electric field along the axis"), QStringLiteral("V/m"), QStringLiteral("0[V/m]"),
               tr("Uniform: the quantum-confined Stark effect (100 kV/cm is 1e7 V/m); its potential 0 at the physics' middle")),
          choice(QStringLiteral("polarization"), tr("Polarization (wurtzite)"), {QStringLiteral("none"), QStringLiteral("periodic"), QStringLiteral("ends")},
                 {tr("None"), tr("Periodic (no drop across the stack)"), tr("No field at its ends")}, QStringLiteral("none"),
                 tr("A wurtzite stack's spontaneous and piezoelectric polarization (Psp + e31 (εxx + εyy) + e33 εzz, c along the axis): "
                    "its interfaces' bound charges -ΔP make each layer's field F = (D - P)/ε0εr, D such that the potential drops nothing "
                    "across the physics (an MQW's period: a well's Fw = (Pb - Pw) Lb/(εw Lb + εb Lw)) or that its first layer has no field "
                    "(thick barriers). A spectrum's carriers screen it: solved with the states in turn (1D)")),
          choice(QStringLiteral("polarity"), tr("Growth face"), {QStringLiteral("metal"), QStringLiteral("nitrogen")},
                 {tr("Metal (Ga) face: c along the axis"), tr("Nitrogen face: c against it")}, QStringLiteral("metal")),
          spatial(QStringLiteral("V"), tr("Electric potential"), QStringLiteral("V"), QStringLiteral("0"),
                  tr("Another physics' (semi.V, es.V): the bands move by -q V")),
          spatial(QStringLiteral("etan"), tr("Electrons' Fermi level above the band, Efn - Ec"), QStringLiteral("J"), QString(),
                  tr("Where the electrons' quasi-Fermi level is: a semiconductor's semi.Efn - semi.Ec. The states found filled to it give "
                     "qw.n - a Schrödinger-Poisson loop's. Empty: none counted")),
          spatial(QStringLiteral("etap"), tr("Holes' Fermi level below the band, Ev - Efp"), QStringLiteral("J"), QString(),
                  tr("A semiconductor's semi.Ev - semi.Efp: qw.p, the holes in the states found. Empty: none counted")),
          choice(QStringLiteral("valence"), tr("Valence bands"),
                 {QStringLiteral("parabolic"), QStringLiteral("kp4"), QStringLiteral("kp6"), QStringLiteral("kp8")},
                 {tr("Parabolic heavy and light holes"), tr("k·p 4x4 (Luttinger-Kohn)"), tr("k·p 6x6 (and the split-off band)"),
                  tr("k·p 8x8 (Kane's: the conduction band too)")},
                 QStringLiteral("parabolic"),
                 tr("A spectrum's holes (1D wells): each parabolic in the plane, or the k·p bands - heavy and light holes mixed as "
                    "the in-plane k grows (γ1, γ2, γ3; the 6x6 the split-off band too, Δ), solved at each k: the gain's width and "
                    "peak, the TE/TM ratio of strained wells. The 8x8 the electrons too, coupled to them by Kane's P (Ep): "
                    "their non-parabolic bands and masses - narrow gaps (InAs, InSb) -, the remote bands' γ and the conduction "
                    "band's term what is left (Foreman's), Ep lowered where that term would be below a free electron's (spurious states). A "
                    "Valence Bands step gives their dispersion (the 8x8's conduction states' too, qw.Ec1...)")),
          choice(QStringLiteral("inplane"), tr("In-plane k"), {QStringLiteral("axial"), QStringLiteral("100"), QStringLiteral("110"), QStringLiteral("average")},
                 {tr("Axial approximation"), tr("Along [100]"), tr("Along [110]"), tr("Averaged over directions")}, QStringLiteral("axial"),
                 tr("The k·p bands' in-plane k: the axial approximation (the plane isotropic, R's γ2 and γ3 their mean - Chuang's, "
                    "the Lumerical one), along [100] or [110] taken for every direction, or the warped bands averaged over the plane's "
                    "directions (four, 0 to 45°: four times the work)")),
          expr(QStringLiteral("drawn"), tr("Waves drawn"), QStringLiteral("eV"), QStringLiteral("50[meV]"),
               tr("qw.wave_e and the others: a state's energy with its |ψ|² on it, its largest this - a band diagram's picture"))},
         {QStringLiteral("quantum/material"), QStringLiteral("quantum/zero"), QStringLiteral("quantum/flux")},
         {QStringLiteral("quantum/material"), QStringLiteral("quantum/zero")}, false, false, QStringLiteral("qw"),
         tr("The effective-mass Schrödinger equation of electrons, heavy holes and light holes, BenDaniel and Duke's at each "
            "heterojunction; the bands from the materials' compounds (their alloys' at their composition), strained on a "
            "substrate, tilted by a field or another physics' potential. A Quantum States step finds each carrier's lowest "
            "states, an Optical Spectrum step their absorption, or gain with carriers in the wells.")});
    add({QStringLiteral("quantum/material"), tr("Quantum Well Material"), QStringLiteral("qw"), QStringLiteral("domainfeature"), Level::Domain,
         {selectionProp(), source,
          shownIf(spatial(QStringLiteral("Ec"), tr("Conduction band edge Ec"), QStringLiteral("eV"), QStringLiteral("0[eV]"), tr("Of x and y")),
                  QStringLiteral("source=user")),
          shownIf(spatial(QStringLiteral("Ev"), tr("Valence band edge Ev"), QStringLiteral("eV"), QStringLiteral("-1.5[eV]"),
                          tr("The heavy and light holes' both")),
                  QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("me"), tr("Electron mass (m0)"), QString(), QStringLiteral("0.067")), QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("mhh"), tr("Heavy hole mass along the axis (m0)"), QString(), QStringLiteral("0.35")), QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("mlh"), tr("Light hole mass along the axis (m0)"), QString(), QStringLiteral("0.09")), QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("mhhp"), tr("Heavy hole mass across the axis (m0)"), QString(), QString(), tr("Empty: as along it")),
                  QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("mlhp"), tr("Light hole mass across the axis (m0)"), QString(), QString(), tr("Empty: as along it")),
                  QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("Ep"), tr("Kane energy Ep"), QStringLiteral("eV"), QStringLiteral("25[eV]")), QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("nr"), tr("Refractive index"), QString(), QStringLiteral("3.5")), QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("epsilonr"), tr("Static permittivity εr"), QString(), QString(),
                       tr("For the excitons' binding. Empty: nr²")),
                  QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("gamma3"), tr("Luttinger's γ3"), QString(), QString(),
                       tr("For the k·p valence bands (γ1 and γ2 those the masses along the axis make). Empty: γ2")),
                  QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("Delta"), tr("Split-off energy Δ"), QStringLiteral("eV"), QString(), tr("For the 6x6 k·p bands")),
                  QStringLiteral("source=user")),
          shownIf(choice(QStringLiteral("crystal"), tr("Crystal"), {QStringLiteral("zincblende"), QStringLiteral("wurtzite")},
                         {tr("Zinc blende"), tr("Wurtzite (c along the axis)")}, QStringLiteral("zincblende"),
                         tr("Wurtzite: Chuang and Chang's 6x6 (the physics' Valence bands k·p 6x6), its holes' masses those of A1-A6; Ev the "
                            "k·p's reference - the heavy holes' top Ev + Δcr + Δso/3 unstrained")),
                  QStringLiteral("source=user")),
          shownIf(text(QStringLiteral("A"), tr("A1-A6 (ħ²/2m0)"), QString(), tr("Six numbers: GaN's -7.21, -0.44, 6.68, -3.46, -3.40, -4.90")),
                  QStringLiteral("source=user&crystal=wurtzite")),
          shownIf(expr(QStringLiteral("Dcr"), tr("Crystal field Δcr"), QStringLiteral("eV"), QStringLiteral("0.010[eV]")),
                  QStringLiteral("source=user&crystal=wurtzite")),
          shownIf(expr(QStringLiteral("Dso"), tr("Spin-orbit Δso"), QStringLiteral("eV"), QStringLiteral("0.017[eV]")),
                  QStringLiteral("source=user&crystal=wurtzite")),
          shownIf(expr(QStringLiteral("mep"), tr("Electron mass across the axis (m0)"), QString(), QString(), tr("Empty: as along it")),
                  QStringLiteral("source=user&crystal=wurtzite")),
          shownIf(expr(QStringLiteral("Epz"), tr("Kane energy along the axis"), QStringLiteral("eV"), QString(),
                       tr("Ep∥: TM's (the Z orbital's); Ep TE's. Empty: Ep")),
                  QStringLiteral("source=user&crystal=wurtzite")),
          shownIf(expr(QStringLiteral("exx"), tr("Strain in the plane εxx"), QString(), QString(),
                       tr("Given (the layer's on its substrate's lattice, (a_s - a)/a). Empty: none")),
                  QStringLiteral("source=user")),
          shownIf(expr(QStringLiteral("ac"), tr("Conduction band's deformation potential ac"), QStringLiteral("eV"), QStringLiteral("-7.17[eV]"),
                       tr("With εxx: Bir and Pikus's, as a compound's on a substrate (GaAs's)")),
                  QStringLiteral("source=user&crystal=zincblende")),
          shownIf(expr(QStringLiteral("av"), tr("Valence band's av"), QStringLiteral("eV"), QStringLiteral("1.16[eV]")),
                  QStringLiteral("source=user&crystal=zincblende")),
          shownIf(expr(QStringLiteral("b"), tr("Shear deformation potential b"), QStringLiteral("eV"), QStringLiteral("-2.0[eV]")),
                  QStringLiteral("source=user&crystal=zincblende")),
          shownIf(expr(QStringLiteral("C11"), tr("Stiffness C11"), QStringLiteral("Pa"), QStringLiteral("122.1[GPa]")),
                  QStringLiteral("source=user&crystal=zincblende")),
          shownIf(expr(QStringLiteral("C12"), tr("Stiffness C12"), QStringLiteral("Pa"), QStringLiteral("56.6[GPa]")),
                  QStringLiteral("source=user&crystal=zincblende")),
          shownIf(expr(QStringLiteral("ezz"), tr("Strain along the axis εzz"), QString(), QString(), tr("Empty: -2 C13/C33 εxx")),
                  QStringLiteral("source=user&crystal=wurtzite")),
          shownIf(expr(QStringLiteral("C13"), tr("Stiffness C13"), QStringLiteral("Pa"), QStringLiteral("106[GPa]")),
                  QStringLiteral("source=user&crystal=wurtzite")),
          shownIf(expr(QStringLiteral("C33"), tr("Stiffness C33"), QStringLiteral("Pa"), QStringLiteral("398[GPa]")),
                  QStringLiteral("source=user&crystal=wurtzite")),
          shownIf(text(QStringLiteral("D"), tr("D1-D6 (eV)"), QString(),
                       tr("The valence bands' deformation potentials: six numbers (GaN's -3.7, 4.5, 8.2, -4.1, -4.0, -5.5). Empty: strain moves "
                          "them not")),
                  QStringLiteral("source=user&crystal=wurtzite")),
          shownIf(expr(QStringLiteral("a1"), tr("Conduction band's a1 (along c)"), QStringLiteral("eV"), QString(),
                       tr("Ec moves by a1 εzz + a2 (εxx + εyy). Empty: 0")),
                  QStringLiteral("source=user&crystal=wurtzite")),
          shownIf(expr(QStringLiteral("a2"), tr("Conduction band's a2 (across c)"), QStringLiteral("eV"), QString(), tr("Empty: 0")),
                  QStringLiteral("source=user&crystal=wurtzite")),
          shownIf(expr(QStringLiteral("Psp"), tr("Spontaneous polarization Psp"), QStringLiteral("C/m^2"), QString(),
                       tr("Along c (the metal face's: GaN -0.034). Empty: 0")),
                  QStringLiteral("source=user&crystal=wurtzite")),
          shownIf(expr(QStringLiteral("e31"), tr("Piezoelectric e31"), QStringLiteral("C/m^2"), QString(), tr("Empty: 0")),
                  QStringLiteral("source=user&crystal=wurtzite")),
          shownIf(expr(QStringLiteral("e33"), tr("Piezoelectric e33"), QStringLiteral("C/m^2"), QString(), tr("Empty: 0")),
                  QStringLiteral("source=user&crystal=wurtzite")),
          text(QStringLiteral("valleys"), tr("Electron valleys"), QString(),
               tr("Si(100), Si(110), Si(111) (Δ valleys, ml 0.916, mt 0.190), Ge(100), Ge(110), Ge(111) (L valleys, ml 1.59, mt 0.0815) - "
                  "each followed by ml mt for other masses -, or sets of your own: g mz md [dE eV]; ... Each set a ladder of states "
                  "of its own (mz along the axis, md its density of states in the plane, g its valleys), their carriers summed. "
                  "Empty: one valley, me (a direct gap's)"))},
         {}, {}, false, false, QStringLiteral("qwm"),
         tr("The bands and masses: from the material - its compound (GaAs, InGaAs at x...), or its Eg, VBO (or χ), me, γ1 and γ2 - "
            "or as given.")});
    add({QStringLiteral("quantum/zero"), tr("Zero Wavefunction"), QStringLiteral("qw"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp()}, {}, {}, false, false, QStringLiteral("zw"),
         tr("ψ = 0 where the physics ends: hard walls - its outer layers barriers thick enough. In 1D, at both ends of the line. "
            "A state within a few meV of the barriers' top reaches the wall and is raised by it (a 5 nm well's e2, 2 meV below "
            "the top, by 0.1 meV with 30 nm barriers): thicker barriers for those")});
    add({QStringLiteral("quantum/flux"), tr("Zero Flux"), QStringLiteral("qw"), QStringLiteral("boundaryfeature"), Level::Boundary,
         {selectionProp(none)}, {}, {}, false, false, QStringLiteral("zf"),
         tr("∂ψ/∂n = 0 on the boundaries chosen (2D): a wide layer's sides, the states free across them.")});

    // Charged species: Nernst and Planck's.
    {
        const QString each = tr("Several species: one for each, split by ';' (one alone: all alike)");
        add({QStringLiteral("nernstplanck"), tr("Nernst-Planck (Transport of Charged Species)"), QStringLiteral("physics"), QStringLiteral("np"),
             Level::Domain,
             {selectionProp(),
              text(QStringLiteral("species"), tr("Species"), QStringLiteral("cp, cn"),
                   tr("Their names, split by commas: each a concentration np.<name> (mol/m³), its flux np.Jx_<name>, np.Jy_<name>")),
              choice(QStringLiteral("potential"), tr("Potential"), {QStringLiteral("solved"), QStringLiteral("given")},
                     {tr("Solved: Poisson's equation of their charge"), tr("Given: an expression (another physics' es.V)")}, QStringLiteral("solved"),
                     tr("Solved with them (Poisson-Nernst-Planck: double layers, a Debye length's resolution needed), or a field "
                        "they migrate in")),
              shownIf(spatial(QStringLiteral("Vgiven"), tr("Electric potential V"), QStringLiteral("V"), QStringLiteral("0[V]")),
                      QStringLiteral("potential=given")),
              expr(QStringLiteral("T"), tr("Temperature"), QStringLiteral("K"), QStringLiteral("293.15[K]"), tr("Its thermal voltage RT/F's"))},
             {QStringLiteral("nernstplanck/electrolyte"), QStringLiteral("nernstplanck/init"), QStringLiteral("nernstplanck/reaction"), QStringLiteral("nernstplanck/charge"),
              QStringLiteral("nernstplanck/noflux"), QStringLiteral("nernstplanck/concentration"), QStringLiteral("nernstplanck/flux"), QStringLiteral("nernstplanck/potential"),
              QStringLiteral("nernstplanck/ground"), QStringLiteral("nernstplanck/surfacecharge"), QStringLiteral("nernstplanck/electrode")},
             {QStringLiteral("nernstplanck/electrolyte"), QStringLiteral("nernstplanck/noflux"), QStringLiteral("nernstplanck/init")}, false, false, QStringLiteral("np"),
             tr("Diluted charged species - ions in an electrolyte, a membrane's: each diffuses, migrates in the electric field and "
                "is carried by a velocity, J = -D (∇c + z c ∇V/VT) + u c, VT = RT/F, and reacts, ∂c/∂t + ∇·J = R; the potential "
                "by Poisson's equation of their charge, -∇·(ε ∇V) = F Σ z c + ρf, or given. On linear triangles, each edge's flux "
                "Scharfetter and Gummel's (concentrations kept positive on a Delaunay mesh), all solved together by Newton's "
                "method; at rest and in time. Its globals np.N_<name> (mol), np.Q (C); an Electrode's np.I_<name> (A), "
                "np.phis_<name> (V).")});
        add({QStringLiteral("nernstplanck/electrolyte"), tr("Electrolyte"), QStringLiteral("np"), QStringLiteral("domainfeature"), Level::Domain,
             {selectionProp(),
              text(QStringLiteral("z"), tr("Charge numbers z"), QStringLiteral("1; -1"), each),
              spatial(QStringLiteral("D"), tr("Diffusion coefficients D"), QStringLiteral("m^2/s"), QStringLiteral("1e-9[m^2/s]"), each),
              spatial(QStringLiteral("epsr"), tr("Relative permittivity εr"), QString(), QStringLiteral("80"), tr("Water's 80")),
              spatial(QStringLiteral("ux"), tr("Velocity ux"), QStringLiteral("m/s"), QStringLiteral("0[m/s]"), tr("A laminar flow's flow.u, or any")),
              spatial(QStringLiteral("uy"), tr("Velocity uy"), QStringLiteral("m/s"), QStringLiteral("0[m/s]"))},
             {}, {}, false, false, QStringLiteral("el"), tr("Each species' charge number and diffusivity, the medium's permittivity, the velocity carrying them.")});
        add({QStringLiteral("nernstplanck/init"), tr("Initial Values"), QStringLiteral("np"), QStringLiteral("domainfeature"), Level::Domain,
             {selectionProp(), spatial(QStringLiteral("c0"), tr("Concentrations c"), QStringLiteral("mol/m^3"), QStringLiteral("1[mol/m^3]"), each),
              spatial(QStringLiteral("V0"), tr("Potential V"), QStringLiteral("V"), QStringLiteral("0[V]"))},
             {}, {}, false, false, QStringLiteral("init"), tr("Where a study in time starts, and Newton's method's first guess.")});
        add({QStringLiteral("nernstplanck/reaction"), tr("Reactions"), QStringLiteral("np"), QStringLiteral("domainfeature"), Level::Domain,
             {selectionProp(none),
              spatial(QStringLiteral("R"), tr("Rates R"), QStringLiteral("mol/(m^3*s)"), QStringLiteral("0[mol/(m^3*s)]"),
                      tr("Of the concentrations (np.cp...), x, y, t, other physics' fields; %1").arg(each))},
             {}, {}, false, false, QStringLiteral("reac"), tr("Each species made (consumed below 0); reactions on a domain add.")});
        add({QStringLiteral("nernstplanck/charge"), tr("Space Charge Density"), QStringLiteral("np"), QStringLiteral("domainfeature"), Level::Domain,
             {selectionProp(none), spatial(QStringLiteral("rho"), tr("Fixed charge density ρf"), QStringLiteral("C/m^3"), QStringLiteral("0[C/m^3]"),
                                           tr("A membrane's fixed charge, a gel's"))},
             {}, {}, false, false, QStringLiteral("scd"), tr("A charge that does not move, in Poisson's equation with the species'.")});
        add({QStringLiteral("nernstplanck/noflux"), tr("No Flux"), QStringLiteral("np"), QStringLiteral("boundaryfeature"), Level::Boundary, {selectionProp()},
             {}, {}, false, false, QStringLiteral("nflx"), tr("No species through the boundary: -n·J = 0. Where no other condition is; the "
                                                              "potential's zero charge, ∂V/∂n = 0, alike.")});
        add({QStringLiteral("nernstplanck/concentration"), tr("Concentration"), QStringLiteral("np"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp(none), spatial(QStringLiteral("c0"), tr("Concentrations c0"), QStringLiteral("mol/m^3"), QStringLiteral("1[mol/m^3]"),
                                           tr("%1; an item left empty: that species free").arg(each)),
              text(QStringLiteral("which"), tr("Species held"), QString(), tr("Their names (empty: each that has a c0)"))},
             {}, {}, false, false, QStringLiteral("conc"), tr("The concentrations held: a reservoir's, a bulk electrolyte's.")});
        add({QStringLiteral("nernstplanck/flux"), tr("Flux"), QStringLiteral("np"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp(none), spatial(QStringLiteral("N0"), tr("Inward fluxes N0"), QStringLiteral("mol/(m^2*s)"), QStringLiteral("0[mol/(m^2*s)]"),
                                           tr("-n·J; of the concentrations and potential too (an electrode's reaction): %1").arg(each))},
             {}, {}, false, false, QStringLiteral("flux"), tr("Each species' inward flux.")});
        add({QStringLiteral("nernstplanck/potential"), tr("Electric Potential"), QStringLiteral("np"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp(none), spatial(QStringLiteral("V0"), tr("Electric potential V0"), QStringLiteral("V"), QStringLiteral("0[V]"))},
             {}, {}, false, false, QStringLiteral("pot"), tr("The potential held: an electrode's.")});
        add({QStringLiteral("nernstplanck/ground"), tr("Ground"), QStringLiteral("np"), QStringLiteral("boundaryfeature"), Level::Boundary, {selectionProp(none)},
             {}, {}, false, false, QStringLiteral("gnd"), tr("V = 0.")});
        add({QStringLiteral("nernstplanck/surfacecharge"), tr("Surface Charge Density"), QStringLiteral("np"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp(none), spatial(QStringLiteral("sigma"), tr("Surface charge density σ"), QStringLiteral("C/m^2"), QStringLiteral("0[C/m^2]"),
                                           tr("A wall's charge: -n·ε∇V = σ"))},
             {}, {}, false, false, QStringLiteral("sc"), tr("A charged wall's (the potential's flux), its species held back by No Flux.")});
        add({QStringLiteral("nernstplanck/electrode"), tr("Electrode Surface"), QStringLiteral("np"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp(none), text(QStringLiteral("name"), tr("Name"), QStringLiteral("e1"), tr("Its globals': np.I_<name>, np.phis_<name>")),
              choice(QStringLiteral("drive"), tr("Driven by"), {QStringLiteral("potential"), QStringLiteral("current")},
                     {tr("Its potential φs"), tr("Its total current I0 (its potential found)")}, QStringLiteral("potential")),
              shownIf(spatial(QStringLiteral("phis"), tr("Electrode potential φs"), QStringLiteral("V"), QStringLiteral("0[V]"), tr("Of t too")),
                      QStringLiteral("drive=potential")),
              shownIf(expr(QStringLiteral("I0"), tr("Total current I0"), QStringLiteral("A"), QStringLiteral("0[A]"),
                           tr("Anodic positive: out of the electrode into the electrolyte (over the thickness; all round the axis)")),
                      QStringLiteral("drive=current")),
              spatial(QStringLiteral("Eeq"), tr("Equilibrium potential Eeq"), QStringLiteral("V"), QStringLiteral("0[V]"), tr("η = φs - V - Eeq")),
              spatial(QStringLiteral("i0"), tr("Exchange current density i0"), QStringLiteral("A/m^2"), QStringLiteral("1[A/m^2]")),
              expr(QStringLiteral("alphaa"), tr("Anodic transfer coefficient αa"), QString(), QStringLiteral("0.5")),
              expr(QStringLiteral("alphac"), tr("Cathodic transfer coefficient αc"), QString(), QStringLiteral("0.5")),
              expr(QStringLiteral("n"), tr("Electrons n"), QString(), QStringLiteral("1")),
              text(QStringLiteral("nu"), tr("Coefficients ν"), QStringLiteral("0"),
                   tr("Of the reaction Red -> Ox + n e- (oxidation): a product's positive, a reactant's negative, 0 not in it - %1").arg(each)),
              choice(QStringLiteral("kinetics"), tr("Kinetics"), {QStringLiteral("bv"), QStringLiteral("concentration")},
                     {tr("Butler-Volmer, of η alone"), tr("Butler-Volmer, of the concentrations too: (c/cref)^|ν| of its reactants and products")},
                     QStringLiteral("bv")),
              shownIf(text(QStringLiteral("cref"), tr("Reference concentrations cref"), QStringLiteral("1[mol/m^3]"), each),
                      QStringLiteral("kinetics=concentration"))},
             {}, {}, false, false, QStringLiteral("el"),
             tr("An electrode's reaction at its surface, Butler and Volmer's i = i0 (C_R e^(αa η/VT) - C_O e^(-αc η/VT)): each "
                "species' inward flux ν i/(n F); its potential held, or found to pass a total current.")});
    }

    // A PDE of the user's own.
    {
        auto spatialPair = [](const QString& key, const QString& label, const QString& tip) {
            P p = pair(key, label, QString(), QStringLiteral("0"), QStringLiteral("0"), tip);
            p.spatial = true;
            return p;
        };
        const QString each = tr("Several variables: one for each, split by ';' (one alone: all alike)");
        add({QStringLiteral("pde"), tr("PDE (Coefficient and General Form)"), QStringLiteral("physics"), QStringLiteral("pde"), Level::Domain,
             {selectionProp(),
              text(QStringLiteral("variables"), tr("Dependent variables"), QStringLiteral("u"),
                   tr("Their names, split by commas (u, v): each with its gradient ux, uy (and the physics' tag before them, c.u, "
                      "c.ux), along a line us")),
              text(QStringLiteral("unit"), tr("Their unit"), QString(), tr("K, V, m... (empty: none)")),
              choice(QStringLiteral("space"), tr("Solved"), {QStringLiteral("2d"), QStringLiteral("1d")},
                     {tr("2D: on the mesh's domains"), tr("1D: along a line across them (an ODE)")}, QStringLiteral("2d"),
                     tr("1D: a line along x (or y) through the domains, quadratic elements of its own; the conditions where it meets "
                        "the boundaries chosen")),
              shownIf(choice(QStringLiteral("axis"), tr("Line along"), {QStringLiteral("x"), QStringLiteral("y")}, {tr("x"), tr("y")}, QStringLiteral("x")),
                      QStringLiteral("space=1d")),
              shownIf(expr(QStringLiteral("at"), tr("Line through"), QStringLiteral("length"), QString(),
                           tr("y (x for a line along y) where it runs; empty: the middle of the physics' domains")),
                      QStringLiteral("space=1d")),
              shownIf(integer(QStringLiteral("elements"), tr("Elements along the line"), 200, tr("Quadratic; each domain it crosses at least one")),
                      QStringLiteral("space=1d")),
              shownIf(choice(QStringLiteral("order"), tr("Element order"), {QStringLiteral("1"), QStringLiteral("2")}, {tr("Linear"), tr("Quadratic")},
                             QStringLiteral("2")),
                      QStringLiteral("space=2d"))},
             {QStringLiteral("pde/coefficient"), QStringLiteral("pde/general"), QStringLiteral("pde/init"), QStringLiteral("pde/dirichlet"),
              QStringLiteral("pde/flux"), QStringLiteral("pde/zeroflux")},
             {QStringLiteral("pde/coefficient"), QStringLiteral("pde/zeroflux"), QStringLiteral("pde/init")}, false, false, QStringLiteral("c"),
             tr("An equation of your own, ea ∂²u/∂t² + da ∂u/∂t + ∇·Γ = F, for one or several variables: in the coefficient form "
                "(Γ = -c ∇u - α u + γ, F = f - β·∇u - a u) or the general one (Γ and F as you write them); its coefficients any "
                "expressions of x, y, t, the variables and their gradients, other physics' fields - nonlinear, by Newton's "
                "method; linear in its unknowns (what multiplies them free of them: a wave's, diffusion's), solved at once, "
                "its matrix factored once while a time step stays (each step one solve; again each step where what "
                "multiplies them varies in time). On the mesh (2D, about an axis too) or along a line (1D: an ODE). Dirichlet, "
                "flux (Robin; g and q of the variables and their rates too - an absorbing boundary's g = -ut/c) and zero flux "
                "conditions; at rest, in time or its eigenvalues.")});
        add({QStringLiteral("pde/coefficient"), tr("Coefficient Form PDE"), QStringLiteral("pde"), QStringLiteral("domainfeature"), Level::Domain,
             {selectionProp(),
              spatial(QStringLiteral("c"), tr("Diffusion coefficient c"), QString(), QStringLiteral("1"), each),
              choice(QStringLiteral("diffusion"), tr("Diffusion"), {QStringLiteral("isotropic"), QStringLiteral("anisotropic")},
                     {tr("Isotropic"), tr("Anisotropic (a matrix)")}, QStringLiteral("isotropic")),
              shownIf(spatial(QStringLiteral("cxx"), tr("c, xx"), QString(), QStringLiteral("1")), QStringLiteral("diffusion=anisotropic")),
              shownIf(spatial(QStringLiteral("cxy"), tr("c, xy"), QString(), QStringLiteral("0")), QStringLiteral("diffusion=anisotropic")),
              shownIf(spatial(QStringLiteral("cyx"), tr("c, yx"), QString(), QStringLiteral("0")), QStringLiteral("diffusion=anisotropic")),
              shownIf(spatial(QStringLiteral("cyy"), tr("c, yy"), QString(), QStringLiteral("1")), QStringLiteral("diffusion=anisotropic")),
              spatial(QStringLiteral("a"), tr("Absorption coefficient a"), QString(), QStringLiteral("0"), each),
              spatial(QStringLiteral("f"), tr("Source term f"), QString(), QStringLiteral("1"), each),
              spatial(QStringLiteral("ea"), tr("Mass coefficient ea"), QString(), QStringLiteral("0"), tr("Of ∂²u/∂t²: a wave equation")),
              spatial(QStringLiteral("da"), tr("Damping or mass coefficient da"), QString(), QStringLiteral("1"),
                      tr("Of ∂u/∂t: a diffusion's; an eigenproblem's mass")),
              spatialPair(QStringLiteral("alpha"), tr("Conservative flux convection α"), each),
              spatialPair(QStringLiteral("beta"), tr("Convection coefficient β"), each),
              spatialPair(QStringLiteral("gamma"), tr("Conservative flux source γ"), each)},
             {}, {}, false, false, QStringLiteral("cfeq"),
             tr("ea ∂²u/∂t² + da ∂u/∂t + ∇·(-c ∇u - α u + γ) + β·∇u + a u = f. Each coefficient may read x, y, t, the variables "
                "and their gradients: nonlinear.")});
        add({QStringLiteral("pde/general"), tr("General Form PDE"), QStringLiteral("pde"), QStringLiteral("domainfeature"), Level::Domain,
             {selectionProp(),
              spatial(QStringLiteral("Gx"), tr("Conservative flux Γ, x"), QString(), QStringLiteral("-ux"), each),
              spatial(QStringLiteral("Gy"), tr("Conservative flux Γ, y"), QString(), QStringLiteral("-uy"), each),
              spatial(QStringLiteral("F"), tr("Source term F"), QString(), QStringLiteral("1"), each),
              spatial(QStringLiteral("ea"), tr("Mass coefficient ea"), QString(), QStringLiteral("0")),
              spatial(QStringLiteral("da"), tr("Damping or mass coefficient da"), QString(), QStringLiteral("1"))},
             {}, {}, false, false, QStringLiteral("gfeq"),
             tr("ea ∂²u/∂t² + da ∂u/∂t + ∇·Γ = F, Γ and F as you write them (along a line, Γ's component along it).")});
        add({QStringLiteral("pde/init"), tr("Initial Values"), QStringLiteral("pde"), QStringLiteral("domainfeature"), Level::Domain,
             {selectionProp(), spatial(QStringLiteral("u0"), tr("Initial value"), QString(), QStringLiteral("0"), each),
              spatial(QStringLiteral("ut0"), tr("Initial time derivative"), QString(), QStringLiteral("0"), each)},
             {}, {}, false, false, QStringLiteral("init"), tr("Where a step in time starts, and Newton's method's first guess.")});
        add({QStringLiteral("pde/dirichlet"), tr("Dirichlet Boundary Condition"), QStringLiteral("pde"), QStringLiteral("boundaryfeature"),
             Level::Boundary,
             {selectionProp(none), spatial(QStringLiteral("r"), tr("Prescribed value r"), QString(), QStringLiteral("0"),
                                           tr("u = r; several variables: one for each split by ';', an item left empty that variable free")),
              text(QStringLiteral("which"), tr("Variables constrained"), QString(), tr("Their names (empty: each that has an r)"))},
             {}, {}, false, false, QStringLiteral("dir"), tr("u = r on its boundaries (along a line: where the line meets them).")});
        add({QStringLiteral("pde/flux"), tr("Flux/Source"), QStringLiteral("pde"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp(none), spatial(QStringLiteral("g"), tr("Boundary flux or source g"), QString(), QStringLiteral("0"), each),
              spatial(QStringLiteral("q"), tr("Boundary absorption q"), QString(), QStringLiteral("0"), each)},
             {}, {}, false, false, QStringLiteral("flux"),
             tr("-n·Γ = g - q u: a flux in, or (q) a Robin condition; g and q may read the variables.")});
        add({QStringLiteral("pde/zeroflux"), tr("Zero Flux"), QStringLiteral("pde"), QStringLiteral("boundaryfeature"), Level::Boundary,
             {selectionProp()}, {}, {}, false, false, QStringLiteral("zfl"), tr("-n·Γ = 0: where no other condition is.")});
    }

    // Mesh.
    const QStringList presets = {QStringLiteral("extremely fine"), QStringLiteral("extra fine"), QStringLiteral("finer"),
                                 QStringLiteral("fine"), QStringLiteral("normal"), QStringLiteral("coarse"),
                                 QStringLiteral("coarser"), QStringLiteral("extra coarse"), QStringLiteral("extremely coarse")};
    const QStringList presetLabels = {tr("Extremely fine"), tr("Extra fine"), tr("Finer"), tr("Fine"), tr("Normal"),
                                      tr("Coarse"), tr("Coarser"), tr("Extra coarse"), tr("Extremely coarse")};
    add({QStringLiteral("mesh"), tr("Mesh"), QString(), QStringLiteral("mesh"), Level::None,
         {choice(QStringLiteral("size"), tr("Element size"), presets, presetLabels, QStringLiteral("normal")),
          inSpaces(choice(QStringLiteral("plan"), tr("Plan"), {QStringLiteral("one"), QStringLiteral("band")},
                          {tr("One for every layer"), tr("By band of layers")}, QStringLiteral("one"),
                          tr("By band: each band of layers its own plan, coarse away from the fine objects' heights - their "
                             "footprints left out where they are not")),
                   Spaces::ThreeD),
          flag(QStringLiteral("custom"), tr("Customize"), false),
          shownIf(expr(QStringLiteral("hmax"), tr("Maximum element size"), QStringLiteral("length"), QString(),
                       tr("Empty: the preset's")), QStringLiteral("custom=true")),
          shownIf(expr(QStringLiteral("hmin"), tr("Minimum element size"), QStringLiteral("length"), QString()), QStringLiteral("custom=true")),
          shownIf(expr(QStringLiteral("growth"), tr("Maximum element growth rate"), QString(), QString()), QStringLiteral("custom=true")),
          shownIf(expr(QStringLiteral("curvature"), tr("Curvature factor"), QString(), QString(),
                       tr("An element on a curve at most this times its radius")), QStringLiteral("custom=true")),
          shownIf(expr(QStringLiteral("narrow"), tr("Resolution of narrow regions"), QString(), QString(),
                       tr("Elements across a gap between boundaries, at least")), QStringLiteral("custom=true"))},
         {QStringLiteral("mesh/size"), QStringLiteral("mesh/distribution"), QStringLiteral("mesh/layered"), QStringLiteral("mesh/zdistribution"), QStringLiteral("mesh/adapted")},
         {}, true, true, QString(),
         tr("Triangles, Delaunay, refined till their angles are good and their sizes as asked.")});
    add({QStringLiteral("mesh/size"), tr("Size"), QStringLiteral("mesh"), QStringLiteral("meshsize"), Level::Domain,
         {choice(QStringLiteral("level"), tr("Level"), {QStringLiteral("domain"), QStringLiteral("boundary"), QStringLiteral("point")},
                 {tr("Domains"), tr("Boundaries"), tr("Points")}, QStringLiteral("domain")),
          selectionProp(none), expr(QStringLiteral("hmax"), tr("Maximum element size"), QStringLiteral("length"), QStringLiteral("0.1"))},
         {}, {}, false, false, QStringLiteral("size"), tr("Smaller elements where it says.")});
    {
        P points;
        points.key = QStringLiteral("points");
        points.label = tr("Sizes at points");
        points.kind = P::Text;
        points.defaultValue = QJsonArray();
        points.showIf = QStringLiteral("points=shown");
        add({QStringLiteral("mesh/adapted"), tr("Adapted Sizes"), QStringLiteral("mesh"), QStringLiteral("meshsize"), Level::None,
             {expr(QStringLiteral("hmin"), tr("Minimum element size"), QStringLiteral("length"), QString(), tr("In place of the mesh's, where it is smaller")), points},
             {}, {}, false, false, QStringLiteral("adapt"),
             tr("The element sizes a mesh convergence check found, kept by its Keep Refined Mesh: where it refined, a size at each point. Delete it for the mesh as it was.")});
    }
    add({QStringLiteral("mesh/distribution"), tr("Distribution"), QStringLiteral("mesh"), QStringLiteral("meshdistribution"),
         Level::Boundary, {selectionProp(none), integer(QStringLiteral("count"), tr("Number of elements"), 10)},
         {}, {}, false, false, QStringLiteral("dis"), tr("A number of elements along boundaries.")});
    add({QStringLiteral("mesh/layered"), tr("Layered Region"), QStringLiteral("mesh"), QStringLiteral("meshlayered"), Level::Domain,
         {selectionProp(none),
          choice(QStringLiteral("axis"), tr("Layers stacked along"), {QStringLiteral("y"), QStringLiteral("x")}, {tr("y"), tr("x")}, QStringLiteral("y")),
          expr(QStringLiteral("hlateral"), tr("Lateral element size"), QStringLiteral("length"), QString(),
               tr("Along the layers (empty: the maximum element size)")),
          expr(QStringLiteral("hwall"), tr("Lateral element size at its side walls"), QStringLiteral("length"), QString(),
               tr("At a material's side across the layers, between two of a semiconductor's domains of different materials (a "
                  "buried active region's side wall, an oxide aperture's edge): the columns from this size, each the next twice the "
                  "last, to the lateral size (empty: a thirty-second of it; the lateral size: even columns). With even columns a "
                  "buried GaAs ring passed current as if it were half a column wider at each wall, and the VCSEL example 2.5 % "
                  "more at 1.9 V on 100 nm columns")),
          integer(QStringLiteral("count"), tr("Elements across each layer"), 2)},
         {}, {}, false, false, QStringLiteral("lay"),
         tr("A stack of thin layers - an MQW's wells and barriers, each a rectangle - as a grid of stretched triangles: so many "
            "across each layer, the lateral size along them; not refined, its sides never split. Forty 6 nm layers under a 2 µm "
            "mesa some 6400 triangles, not the 200 000 isotropic ones they force.")});
    add({QStringLiteral("mesh/zdistribution"), tr("Distribution in z"), QStringLiteral("mesh"), QStringLiteral("meshdistribution"),
         Level::Domain,
         {selectionProp(none), integer(QStringLiteral("count"), tr("Elements across"), 4,
                                       tr("Prisms across each domain's height, shared among the slabs it spans by their thickness"))},
         {}, {}, false, false, QStringLiteral("zd"),
         tr("A 3D model's swept mesh: so many prisms across its domains' height. Elsewhere the element size says, graded from thin "
            "layers at the growth rate.")});

    // Studies.
    add({QStringLiteral("study"), tr("Study"), QStringLiteral("study"), QStringLiteral("study"), Level::None, {},
         {QStringLiteral("stationary"), QStringLiteral("transient"), QStringLiteral("frequency"), QStringLiteral("wavelength"), QStringLiteral("mode"),
          QStringLiteral("states"), QStringLiteral("spectrum"), QStringLiteral("bands"), QStringLiteral("eigenvalue"), QStringLiteral("eigenfrequency"),
          QStringLiteral("laser"), QStringLiteral("sweep")},
         {QStringLiteral("stationary")}, false, false,
         QStringLiteral("std"), tr("What is solved, and how: its steps in order (for each point of its sweep).")});
    {
        P physics;
        physics.key = QStringLiteral("physics");
        physics.label = tr("Physics solved");
        physics.kind = P::Physics;
        physics.defaultValue = QJsonArray();
        physics.tooltip = tr("None chosen: all of them");
        const P solver = choice(QStringLiteral("solver"), tr("Linear solver"), {QStringLiteral("auto"), QStringLiteral("direct"), QStringLiteral("iterative")},
                                {tr("Automatic"), tr("Direct (sparse Cholesky, LU)"), tr("Iterative (conjugate gradients; eddy currents GMRES)")}, QStringLiteral("auto"));
        const P nonlinear = choice(QStringLiteral("nonlinear"), tr("Nonlinear method"),
                                   {QStringLiteral("auto"), QStringLiteral("newton"), QStringLiteral("picard")},
                                   {tr("Automatic (Newton within a physics, in turn between them)"), tr("Newton"),
                                    tr("Picard: each physics in turn, again and again")},
                                   QStringLiteral("auto"),
                                   tr("A physics that reads its own field (k(T), radiation): Newton's method converges in a few "
                                      "steps; physics that read each other's are solved in turn till they agree"));
        // Adaptive mesh refinement: at rest, or by the last frequency.
        auto adaptive = [&](const QString& tooltip) { return flag(QStringLiteral("adaptive"), tr("Adaptive mesh refinement"), false, tooltip); };
        const P adaptSteps = shownIf(integer(QStringLiteral("adaptsteps"), tr("Refinements"), 3), QStringLiteral("adaptive=true"));
        P adaptPhysics;
        adaptPhysics.key = QStringLiteral("adaptphysics");
        adaptPhysics.label = tr("Refined by the error of");
        adaptPhysics.kind = P::Physics;
        adaptPhysics.defaultValue = QJsonArray();
        adaptPhysics.tooltip = tr("None chosen: the first physics solved");
        adaptPhysics.showIf = QStringLiteral("adaptive=true");
        // What a step solves before its modes, states or eigenvalues: its
        // physics at rest, by Newton's method.
        const P before = integer(QStringLiteral("maxiter"), tr("Maximum iterations"), 50,
                                 tr("Of the physics at rest it solves first (Newton's method, and in turn between them)"));
        add({QStringLiteral("stationary"), tr("Stationary"), QStringLiteral("step"), QStringLiteral("stationary"), Level::None,
             {physics, solver, nonlinear,
              flag(QStringLiteral("sweep"), tr("Terminal and coil sweep (capacitance, conductance, inductance matrices)"), true),
              expr(QStringLiteral("tolerance"), tr("Relative tolerance"), QString(), QStringLiteral("1e-6"),
                   tr("Of the nonlinear iterations, and of an iterative solver")),
              integer(QStringLiteral("maxiter"), tr("Maximum iterations"), 50,
                      tr("Of the nonlinear iterations: a material that depends on a field")),
              adaptive(tr("Solved, the mesh made finer where the error is largest, solved again: the study's last solution on the finest")),
              adaptSteps, adaptPhysics,
              flag(QStringLiteral("lightloop"), tr("Light and carriers in turn"), false,
                   tr("After a Mode Analysis whose light a semiconductor absorbs (its Optical Generation): that mode step and "
                      "this one solved again, in turn, until the pairs made, semi.Gop, change by less than the tolerance - the "
                      "mode absorbed in the lit device's own field (Franz-Keldysh's, Fea semi.normE), its carriers (free "
                      "carriers, band filling) and its temperature (an absorber's, ht.T), as strong light leaves them. Sliced, "
                      "the field and carriers the mode sees are the first slice's")),
              shownIf(expr(QStringLiteral("lighttol"), tr("Light tolerance"), QString(), QStringLiteral("1e-4"),
                           tr("Of the pairs made from one pass to the next, relative")),
                      QStringLiteral("lightloop=true")),
              shownIf(integer(QStringLiteral("lightmax"), tr("Most passes"), 20, tr("Unsettled after them: said, as a warning")),
                      QStringLiteral("lightloop=true"))},
             {}, {}, false, false, QStringLiteral("stat"), tr("The fields at rest: the steady state.")});
        add({QStringLiteral("transient"), tr("Time Dependent"), QStringLiteral("step"), QStringLiteral("transient"), Level::None,
             {physics,
              text(QStringLiteral("times"), tr("Output times"), QStringLiteral("range(0, 0.1, 1)"),
                   tr("In seconds, or with a unit: range(start, step, stop), linspace(start, stop, count), or values split by "
                      "commas - range(0[s], 10[ms], 1[s])")),
              choice(QStringLiteral("method"), tr("Method"), {QStringLiteral("bdf2"), QStringLiteral("euler"), QStringLiteral("midpoint")},
                     {tr("BDF of order 2"), tr("Backward Euler (order 1)"), tr("Implicit midpoint (order 2, no damping; fixed steps)")},
                     QStringLiteral("bdf2"),
                     tr("BDF damps what the steps resolve poorly - a wave loses some of its amplitude each period; the implicit "
                        "midpoint rule keeps a wave's energy (an undamped one exactly) but does not damp a stiff start either: for "
                        "waves, with fixed steps")),
              choice(QStringLiteral("stepping"), tr("Steps"), {QStringLiteral("adaptive"), QStringLiteral("fixed")},
                     {tr("Adaptive: as the tolerance asks"), tr("Fixed")}, QStringLiteral("adaptive")),
              expr(QStringLiteral("rtol"), tr("Relative tolerance"), QString(), QStringLiteral("0.001"),
                   tr("Of each step's error, against how much the fields have changed")),
              expr(QStringLiteral("dt"), tr("Time step"), QStringLiteral("s"), QString(),
                   tr("Fixed: the step; adaptive: the first one (empty: a thousandth of the first output interval)")),
              solver, nonlinear,
              expr(QStringLiteral("tolerance"), tr("Nonlinear tolerance"), QString(), QStringLiteral("1e-6"),
                   tr("Of a step's nonlinear iterations")),
              integer(QStringLiteral("maxiter"), tr("Maximum iterations"), 25, tr("Of a step's nonlinear iterations"))},
             {}, {}, false, false, QStringLiteral("time"),
             tr("The fields in time, from the initial values (a study's step before: its solution): heat with its ρ Cp ∂T/∂t, "
                "semiconductors' carriers with ∂n/∂t and ∂p/∂t - a contact's current with its displacement current, contacts' "
                "voltages and Optical Generation's power of t (switching, a diode's reverse recovery, a photodiode's pulse "
                "response) -, PDEs with their mass, magnetic fields' eddy currents σ ∂A/∂t and coils' dΦ/dt (a B-H curve by "
                "Newton's method), a solid's motion where its In time is Dynamic; the other physics at rest at each step. Kept at "
                "the output times.")});
        add({QStringLiteral("frequency"), tr("Frequency Domain"), QStringLiteral("step"), QStringLiteral("frequency"), Level::None,
             {physics,
              text(QStringLiteral("frequencies"), tr("Frequencies"), QStringLiteral("logspace(1[kHz], 1[GHz], 31)"),
                   tr("In Hz, or with a unit: logspace(start, stop, count) - evenly in the logarithm -, range(start, step, stop), "
                      "linspace(start, stop, count) or values split by commas")),
              flag(QStringLiteral("sweep"), tr("Coil and terminal sweep (impedance, admittance matrices)"), true),
              inSpaces(choice(QStringLiteral("fastsweep"), tr("Frequency sweep"), {QStringLiteral("fast"), QStringLiteral("exact")},
                              {tr("Fast: a few frequencies solved, the rest on their solutions (a reduced basis), each checked"),
                               tr("Exact: every frequency solved")},
                              QStringLiteral("fast"),
                              tr("A 3D magnetic field at more than three frequencies, each above 0: its band's ends and middle solved "
                                 "exactly - each a factorization -, every other frequency on the space their solutions span, its "
                                 "residual checked, and another solved exactly where the largest is, until every residual is under the "
                                 "tolerance. Not where the field reads what reads it (σ of a heat physics' T): each solved then")),
                       Spaces::ThreeD),
              inSpaces(shownIf(expr(QStringLiteral("sweeptolerance"), tr("Its tolerance"), QString(), QStringLiteral("1e-4"),
                                    tr("Each frequency's residual on the reduced basis, |K x - b| of |b|, each row weighed by its "
                                       "diagonal's root")),
                               QStringLiteral("fastsweep=fast")),
                       Spaces::ThreeD),
              solver, nonlinear,
              expr(QStringLiteral("tolerance"), tr("Relative tolerance"), QString(), QStringLiteral("1e-6"),
                   tr("Of the physics solved in turn at each frequency")),
              integer(QStringLiteral("maxiter"), tr("Maximum iterations"), 50),
              adaptive(tr("Solved at each frequency, the mesh made finer where the last frequency's error is largest, all solved "
                          "again")),
              adaptSteps, adaptPhysics},
             {}, {}, false, false, QStringLiteral("freq"),
             tr("The fields at each frequency: magnetic fields with their eddy currents, waves in the plane, a solid's harmonic "
                "response (complex: their real and imaginary parts) - a piezoelectric solid's with its electrostatics, the two "
                "solved as one -, the other physics at rest at each; kept at each frequency.")});
        add({QStringLiteral("wavelength"), tr("Wavelength Domain"), QStringLiteral("step"), QStringLiteral("wavelength"), Level::None,
             {physics,
              text(QStringLiteral("wavelengths"), tr("Wavelengths"), QStringLiteral("1550[nm]"),
                   tr("Free-space wavelengths: 1550[nm], or linspace(1500[nm], 1600[nm], 101), range(...), values split by commas "
                      "- or frequencies in Hz")),
              integer(QStringLiteral("parallel"), tr("Wavelengths at once"), 0,
                      tr("Solved side by side, each on threads of its own (0: as the machine's cores allow)"))},
             {}, {}, false, false, QStringLiteral("wl"),
             tr("An eigenmode expansion at each wavelength: its ports' modes and the S-parameters between them, the "
                "materials' indices at each wavelength (their dispersion); each wavelength a solution, as an output time is. "
                "In a 2D model, as a Frequency Domain step is, at c over each wavelength.")});
        add({QStringLiteral("mode"), tr("Mode Analysis"), QStringLiteral("step"), QStringLiteral("mode"), Level::None,
             {physics,
              text(QStringLiteral("frequency"), tr("Frequency or wavelength"), QStringLiteral("1550[nm]"),
                   tr("In Hz, or a free-space wavelength in m (1550[nm]); several as range(...), linspace(...), logspace(...) or "
                      "values split by commas - a dispersion")),
              integer(QStringLiteral("modes"), tr("Modes"), 4, tr("How many, nearest the effective index below")),
              expr(QStringLiteral("neff"), tr("Search about the effective index"), QString(), QString(),
                   tr("Empty: the largest refractive index of the model")),
              flag(QStringLiteral("follow"), tr("Follow the mode"), true,
                   tr("One mode asked for: each frequency after the first, and each point of a sweep, searches about the mode "
                      "found before, not the index above - a wavelength sweep stays on its branch rather than taking whichever "
                      "mode is nearest the index. (Several: the set nearest the index at each, or those most in the domains kept.)")),
              [&] {
                  P track = selectionProp(QJsonObject{{QStringLiteral("numbers"), QJsonArray()}}, Level::Domain);
                  track.key = QStringLiteral("track");
                  track.label = tr("Keep the modes most in");
                  track.tooltip = tr("Domains: of the modes found about the index (more than asked), those with most of their |E|² "
                                     "there - the core's, not a contact's or a substrate's; their share emw.Gamma. None: the nearest the index");
                  return track;
              }(),
              choice(QStringLiteral("polarization"), tr("Polarization"), {QStringLiteral("any"), QStringLiteral("te"), QStringLiteral("tm")},
                     {tr("Any"), tr("TE (E along x)"), tr("TM (E along y)")}, QStringLiteral("any"),
                     tr("Those of one polarization alone - by emw.TEfraction, of the transverse |E|² the part along x: TE at the "
                        "fraction below or more, TM at 1 less it or less. A metal or magnetic wall's lateral modes (a 2 µm strip's "
                        "TE01 above a slab's TM0) left out")),
              shownIf(expr(QStringLiteral("tefraction"), tr("TE fraction at least"), QString(), QStringLiteral("0.5"),
                           tr("TE: emw.TEfraction this or more; TM: 1 less this or less (0.9: a hybrid mode near a slab's left out)")),
                      QStringLiteral("polarization=te|polarization=tm")),
              expr(QStringLiteral("minneff"), tr("Effective index above"), QString(), QString(),
                   tr("Guided: those above it alone - a substrate's or cladding's index, their modes left out (empty: any)")),
              expr(QStringLiteral("maxloss"), tr("Loss below (dB/cm)"), QString(), QString(),
                   tr("Guided: those losing less alone - an absorbing layer's or a leaky mode left out (empty: any)")),
              flag(QStringLiteral("keeplayers"), tr("Keep the PMLs' own modes"), false,
                   tr("The perfectly matched layers' own modes (most of their field in a layer) kept with the others rather than left "
                      "out - a radiation field's basis, as an eigenmode expansion wants")),
              choice(QStringLiteral("choose"), tr("Mode chosen"), {QStringLiteral("first"), QStringLiteral("share"), QStringLiteral("te"), QStringLiteral("tm")},
                     {tr("The first (highest effective index)"), tr("The most in the domains tracked"), tr("The most TE"), tr("The most TM")},
                     QStringLiteral("first"),
                     tr("Of those kept, at each frequency and sweep point: the one a plot group shows (its mode 0), a derived value "
                        "evaluates (its solutions: chosen) and the steps after are lit by")),
              expr(QStringLiteral("tolerance"), tr("Relative tolerance"), QString(), QStringLiteral("1e-6"),
                   tr("Of the physics solved before at each frequency")),
              before, nonlinear},
             {}, {}, false, false, QStringLiteral("mode"),
             tr("A cross-section's modes at each frequency: each a solution, as an output time is - its effective index, "
                "loss, fields. Physics at rest in it (heat for a thermo-optic index) are solved first.")});
        add({QStringLiteral("eigenvalue"), tr("Eigenvalue"), QStringLiteral("step"), QStringLiteral("eigenvalue"), Level::None,
             {physics, integer(QStringLiteral("count"), tr("Eigenvalues"), 6, tr("Those nearest the shift")),
              expr(QStringLiteral("shift"), tr("Search about"), QString(), QStringLiteral("0")),
              expr(QStringLiteral("tolerance"), tr("Relative tolerance"), QString(), QStringLiteral("1e-6"),
                   tr("Of the physics solved before")),
              before, nonlinear},
             {}, {}, false, false, QStringLiteral("eig"),
             tr("A PDE's eigenvalues λ - -λ da u + ∇·Γ = F linearized about where it is, its Dirichlet conditions 0 - and their "
                "eigenfunctions: each a solution, as a mode is.")});
        add({QStringLiteral("eigenfrequency"), tr("Eigenfrequency"), QStringLiteral("step"), QStringLiteral("eigenfrequency"), Level::None,
             {physics, integer(QStringLiteral("count"), tr("Eigenfrequencies"), 6, tr("Those nearest what it searches about")),
              inSpaces(expr(QStringLiteral("around"), tr("Search about (light)"), QString(), QStringLiteral("1[um]"),
                            tr("A resonator's: a free-space wavelength (980[nm]) or a frequency (306[THz]); its media taken there")),
                       Spaces::TwoD),
              expr(QStringLiteral("fshift"), tr("Search about (solid)"), QStringLiteral("Hz"), QStringLiteral("0[Hz]"),
                   tr("A solid's: a frequency, the modes nearest it (0: the lowest)")),
              flag(QStringLiteral("prestress"), tr("Prestressed"), false,
                   tr("A solid's: solved at rest first, its loads' stress stiffening it - K + Kσ, a string's tension: "
                      "a tension raises its frequencies, a compression lowers them (to nought where it buckles)")),
              inSpaces(integer(QStringLiteral("keep"), tr("Mode kept for the steps after"), 0,
                               tr("The mode a laser's step after it lases in: its number of those found (0: the one of highest Q)")),
                       Spaces::TwoD),
              expr(QStringLiteral("tolerance"), tr("Relative tolerance"), QString(), QStringLiteral("1e-6"),
                   tr("Of the physics solved before")),
              before, nonlinear},
             {}, {}, false, false, QStringLiteral("eig"),
             tr("A resonator's (Electromagnetic Waves, Eigenfrequency) modes nearest a frequency or wavelength: each a solution, "
                "by frequency - its eigenfrequency, Q and fields. Physics at rest are solved first; the steps after see the mode "
                "kept. Without a resonator (and in 3D) a solid's natural frequencies, K x = ω² M x, its density ρ its mass: each "
                "mode a solution, solid.freq its frequency.")});
        add({QStringLiteral("laser"), tr("Laser L-I"), QStringLiteral("step"), QStringLiteral("laser"), Level::None,
             {physics,
              text(QStringLiteral("contact"), tr("Contact swept"), QStringLiteral("anode"), tr("A semiconductor's metal contact, by name")),
              text(QStringLiteral("voltages"), tr("Its voltages"), QStringLiteral("range(0, 0.05, 2)"),
                   tr("In volts, or with a unit: range(start, step, stop), linspace(start, stop, count), or values split by commas")),
              expr(QStringLiteral("tolerance"), tr("Relative tolerance"), QString(), QStringLiteral("1e-6"), tr("Of coupled physics at each point")),
              nonlinear},
             {}, {}, false, false, QStringLiteral("lis"),
             tr("A laser's light against its current: the contact held at each voltage, the physics at rest solved there - a "
                "semiconductor's Lasing in the mode an Eigenfrequency step before it kept - each point a solution (by voltage, "
                "from the last): semi.Pout, semi.S against semi.I_<contact>, its threshold where semi.Gnet reaches nought.")});
        add({QStringLiteral("states"), tr("Quantum States"), QStringLiteral("step"), QStringLiteral("states"), Level::None,
             {physics, integer(QStringLiteral("states"), tr("States of each carrier"), 4, tr("The lowest: electrons upward, holes downward")),
              expr(QStringLiteral("tolerance"), tr("Relative tolerance"), QString(), QStringLiteral("1e-6"),
                   tr("Of the physics solved before (a semiconductor's potential)")),
              flag(QStringLiteral("consistent"), tr("Self-consistent (Schrödinger-Poisson)"), false,
                   tr("The semiconductor and the states in turn until its Schrödinger-Poisson regions' carriers are the states'")),
              shownIf(integer(QStringLiteral("iterations"), tr("Most turns"), 60), QStringLiteral("consistent=true")),
              shownIf(expr(QStringLiteral("sptolerance"), tr("Its quantum potential's last change (Vt)"), QString(), QStringLiteral("1e-4")),
                      QStringLiteral("consistent=true")),
              before, nonlinear},
             {}, {}, false, false, QStringLiteral("qs"),
             tr("A quantum wells physics' states: each a solution, as a mode is - each carrier's energy and wavefunction; the "
                "transitions' energies and overlaps. Physics at rest in it (a semiconductor's potential) are solved first.")});
        add({QStringLiteral("bands"), tr("Valence Bands"), QStringLiteral("step"), QStringLiteral("spectrum"), Level::None,
             {physics,
              expr(QStringLiteral("kmax"), tr("Largest in-plane k"), QStringLiteral("1/m"), QStringLiteral("1[1/nm]"),
                   tr("The wave vector in the wells' plane, from 0 (along x: the in-plane warping left out)")),
              integer(QStringLiteral("points"), tr("Values of k"), 41),
              integer(QStringLiteral("states"), tr("States"), 4, tr("The highest valence states (Kramers' pairs both: twice as many)")),
              flag(QStringLiteral("bound"), tr("Every bound state too"), false,
                   tr("Those bound in the wells as well, where they are more than States: above the valence band edge at both "
                      "ends of the stack, at k = 0 (the log says how many)")),
              expr(QStringLiteral("tolerance"), tr("Relative tolerance"), QString(), QStringLiteral("1e-6")), before, nonlinear},
             {}, {}, false, false, QStringLiteral("bnd"),
             tr("A quantum wells physics' k·p valence bands (its Valence bands 4x4, 6x6 or 8x8) along the wave vector in the "
                "wells' plane: each value of k a solution, qw.k, the states' energies qw.Ev1, qw.Ev2... (a graph of qw.Ev* "
                "draws each) - the subbands' dispersion, the heavy and light holes mixed away from k = 0.")});
        add({QStringLiteral("spectrum"), tr("Optical Spectrum"), QStringLiteral("step"), QStringLiteral("spectrum"), Level::None,
             {physics,
              text(QStringLiteral("energies"), tr("Photon energies or wavelengths"), QStringLiteral("linspace(1.4[eV], 1.8[eV], 201)"),
                   tr("In eV, or free-space wavelengths in m (range(1.5[um], 1[nm], 1.6[um])), or Hz: linspace, range or values split "
                      "by commas")),
              integer(QStringLiteral("states"), tr("States of each carrier"), 6,
                      tr("How many states of each carrier are solved and enter the spectrum (with k·p valence bands, twice as many "
                         "of those: Kramers' pairs). With a Lorentzian line each higher state's tail reaches under the gain's peak, "
                         "which then depends on it - a 10 nm GaAs well's TE peak 394 /cm with 2, 304 with 4 (the Lumerical MQW solver keeps 2 "
                         "conduction and 4 valence subbands: 2 here); the log warns when transitions more than 5 half widths above the "
                         "peak take more than 10 % off it. A Gaussian or a sech line hardly depends on it")),
              integer(QStringLiteral("cstates"), tr("Conduction subbands"), 0,
                      tr("How many electron states enter the spectrum, the lowest (0: States). In the Lumerical MQW solver: max num cb subbands")),
              integer(QStringLiteral("vstates"), tr("Valence subbands"), 0,
                      tr("How many valence states enter, the highest by energy across heavy and light holes together - with k·p "
                         "bands, each a Kramers pair, after their mixing (0: States of each kind). In the Lumerical MQW solver: max num vb subbands: "
                         "2 keeps hh1 and lh1 where hh2 lies below lh1")),
              expr(QStringLiteral("cutoff_c"), tr("Conduction states' wall cutoff"), QString(), QString(),
                   tr("An electron state whose wavefunction's slope at the line's ends (its hard walls) is more than this share of "
                      "its largest is left out - one held against a wall by a field, not a well's. In the Lumerical MQW solver: cutoff cb with hard "
                      "walls. Empty: none")),
              expr(QStringLiteral("cutoff_v"), tr("Valence states' wall cutoff"), QString(), QString(), tr("The same of the valence states")),
              choice(QStringLiteral("select"), tr("States by"), {QStringLiteral("energy"), QStringLiteral("localized")},
                     {tr("Energy alone"), tr("Energy, of those in the wells")}, QStringLiteral("energy"),
                     tr("Localized: the subbands counted are the lowest (highest) of the states with at least a share of their |ψ|² in "
                        "the wells and the barriers between them - not a high field's triangle against the line's end")),
              // (Read under the continuum "bound" too, for the states a field
              // holds in their wells: shown there.)
              shownIf(expr(QStringLiteral("pmin"), tr("Least share in the wells"), QString(), QStringLiteral("0.6"),
                           tr("The share of a state's |ψ|² in the wells that makes it localized (select: localized) and, under the "
                              "continuum bound, makes a state a field tilts past its lower barrier bound - held in its well")),
                      QStringLiteral("select=localized|continuum=bound")),
              integer(QStringLiteral("kpoints"), tr("k points (k·p)"), 121,
                      tr("The k·p valence bands' in-plane k from 0 past the highest photon and the holes' reach, at this many values: "
                         "fewer, quicker - each interval's occupations and the line's tail are integrated within it")),
              expr(QStringLiteral("linewidth"), tr("Broadening"), QStringLiteral("eV"), QStringLiteral("6.6[meV]"),
                   tr("The line's half width at half maximum: a Lorentzian's ħ/τ, 6.6 meV for 0.1 ps")),
              // (Its SI unit, which is what a bare number here is read as:
              // "1[meV]/(1e7[V/m])" is the readable way to write one.)
              expr(QStringLiteral("dlinewidth"), tr("Broadening's growth with the field"), QStringLiteral("C*m"), QString(),
                   tr("Added to the broadening per field across the wells (qw.Fw, their band edge's slope): 1[meV]/(1e7[V/m]) - "
                      "an electroabsorption edge broadens as the field pulls the states apart. Empty: none")),
              expr(QStringLiteral("linewidthslope"), tr("Broadening's growth with the photon's energy"), QString(), QString(),
                   tr("The lines' width at a photon's energy ħω: the broadening plus this times ħω above the lowest edge (meV per "
                      "meV; 0.05: 5 meV wider 0.1 eV above it) - the higher subbands' lines wider, as measured (Miller's n = 2 and 3 "
                      "wider than n = 1). A line near ħω the width there, each line its own. A step broadened so has its "
                      "maximum the higher the wider it is: Miller's n = 3 at 0.05 some 14 meV above its edge. Empty: one width")),
              choice(QStringLiteral("continuum"), tr("Continuum"), {QStringLiteral("states"), QStringLiteral("bound")},
                     {tr("The states found (a box's)"), tr("Bound states', and the bulk absorption")}, QStringLiteral("states"),
                     tr("The states found above the barriers are a box's - the line's ends hard walls -, moving with a field: a "
                        "Kramers-Kronig index from them moves too. Bound: the transitions of states confined by their own well's "
                        "barriers (in a field too: below its barriers' edges, not the line's far ends' - or held in its well, the "
                        "Least share in the wells of its |ψ|² there, 0.6 unless given): a bound electron's with every hole, an unbound "
                        "one's the barriers' bulk's - each electron's strength counted once, kept whole in a field -, their 2D steps fading "
                        "above the barriers' gap into the wells' own 3D absorption, the barriers' 3D absorption over their thickness "
                        "(per the wells' thickness, as the states' was): far enough above, the absorption the bulk's, the same in any "
                        "field - Δn between fields converges as the window widens")),
              shownIf(expr(QStringLiteral("fade"), tr("Fade above the barriers' gap"), QStringLiteral("eV"), QStringLiteral("0.1[eV]"),
                           tr("Over this above the barriers' gap the bound states' 2D steps give way to the wells' 3D absorption (cos²)")),
                      QStringLiteral("continuum=bound")),
              flag(QStringLiteral("bulkexcitons"), tr("The bulk's excitons (Elliott's)"), false,
                   tr("The barriers' (and the wells' own) 3D absorption with its excitons: Elliott's - its 1s, 2s ... lines "
                      "below its gap (each its material's Rydberg, its reduced mass's in its permittivity, heavy and light holes "
                      "apart) and Sommerfeld's factor above it, 2π√(R/ε)/(1 - e^(-2π√(R/ε))) - the barriers' own edge, not a "
                      "bare √ε. Off: the free carriers' √ε. With the continuum \"states\" the barriers' excitons alone are added - "
                      "Elliott's less the free carriers', which the box's states give: a superlattice's minibands above its barriers "
                      "(its n = 3) and the barriers' excitonic edge in one run")),
              expr(QStringLiteral("urbach"), tr("The bulk's Urbach width"), QStringLiteral("eV"), QString(),
                   tr("The 3D absorption's lines broadened as Urbach's edge, e^(-|x|/E_U)/2E_U: the exponential tail below "
                      "the gap of a material at room temperature (GaAs some 6-7 meV); with the continuum \"states\", the barriers' "
                      "excitons' lines (Bulk's excitons). Empty: the spectrum's line")),
              pair(QStringLiteral("dnwindow"), tr("Local index's window"), QStringLiteral("eV"), QString(), QString(),
                   tr("In a sweep (a field's): the index between each point and the first by Kramers and Kronig of their "
                      "absorptions' difference over this window alone - around the excitons, as the electrorefraction literature "
                      "takes it (qw.dnTEloc, qw.dnTMloc), what lies above it (a box's states moving with the field, the barriers) "
                      "left out. Empty: none")),
              flag(QStringLiteral("conservearea"), tr("The local window's area kept"), false,
                   tr("Each point's absorption over the local index's window scaled to the first point's area there before their "
                      "difference is taken - Weiner, Miller and Chemla's: what strength the window gains or loses in a field not "
                      "counted")),
              choice(QStringLiteral("lineshape"), tr("Line shape"), {QStringLiteral("lorentzian"), QStringLiteral("gaussian"), QStringLiteral("sech")},
                     {tr("Lorentzian"), tr("Gaussian"), tr("Hyperbolic secant")}, QStringLiteral("lorentzian"),
                     tr("Each transition's broadening. With carriers a Lorentzian's slow tails move the gain's zero below the "
                        "quasi-Fermi levels' separation (some 10 meV at 6.6 meV) and part the emission from the gain, and the gain's peak "
                        "depends on how many states the step takes: for gain spectra a Gaussian or a sech. A Lorentzian's tails absorb far below the edge (an electroabsorption "
                        "modulator's loss at 0 V); a Gaussian's (inhomogeneous: the wells' widths and alloy) and a sech's do not")),
              flag(QStringLiteral("excitons"), tr("Excitons"), false,
                   tr("Each transition's 1s exciton - its binding energy variational over the states' own envelopes (a field "
                      "pulling them apart weakens it: the quantum-confined Stark effect's), its line 2 |F(0)|² strong (both spin "
                      "pairs) - and the continuum above it raised by the 2D Sommerfeld factor (2 at the edge). Absorption only: with "
                      "carriers they are screened, left out")),
              shownIf(choice(QStringLiteral("excitonmodel"), tr("Exciton"), {QStringLiteral("two"), QStringLiteral("bastard"), QStringLiteral("coupled")},
                             {tr("Two parameters (λ, γ)"), tr("Bastard's (λ)"), tr("Coupled subbands (k space)")}, QStringLiteral("two"),
                             tr("Each transition's 1s alone, variational - its trial function e^(-√(ρ² + γ²(ze - zh)²)/λ), the electron "
                                "and hole drawn together along the axis too (Gerlach et al.'s; the Lumerical variational one): within 2 % "
                                "of the exact binding and its line near the exact's in wells 2 to 20 nm wide; or Bastard's e^(-ρ/λ) (γ 0: "
                                "a narrow well's; |F(0)|² = 2/(πλ²)), its line weaker in wide wells. Or the subbands coupled: the "
                                "electron and hole subbands' pairs on one in-plane k grid, the Coulomb attraction within and between them "
                                "(their envelopes' form factors), one Hamiltonian's bound states and continuum, each state's line of its "
                                "pairs' amplitudes together - Chuang, Schmitt-Rink, Miller and Chemla's momentum-space exciton, its "
                                "subbands coupled as Winkler's: the 2s and higher, the continuum's Sommerfeld factor itself, a dark "
                                "pair's exciton (indirect, across a barrier) mixing with a bright one's, a Fano line where a bound "
                                "state meets another pair's continuum. The lowest 12 pairs of each kind of hole, dark ones too. "
                                "k·p bands (4x4, 6x6): the 16 lowest pairs, the heavy and light holes' mixing along k in the "
                                "attraction as well as the bands - each hole spinor's J_z components in their own angular "
                                "channels of the exciton's J_z, the light's J 3/2 and 1/2 apart - in the axial approximation (along "
                                "[100], [110] or averaged the spinors that direction's), the energies and weights averaged over the "
                                "plane's directions; not 8x8's")),
                      QStringLiteral("excitons=true")),
              shownIf(flag(QStringLiteral("excitondrawn"), tr("Drawn together along the axis"), true,
                           tr("The coupled excitons' electron and hole drawn together along the growth axis as well as in the plane: "
                              "each of the lowest four pairs a second function, itself times e^(-|ze - zh|/σ) (σ the lowest pair's "
                              "spread of ze - zh) - the attraction pulls the two to one z where they meet, which subbands' products "
                              "reach only through many more subbands. A 9.4 nm GaAs well's 1s line: 0.70 of a real-space solve's "
                              "drawn together with its one pair alone, 0.95 drawn together so; off: the products alone")),
                      QStringLiteral("excitons=true&excitonmodel=coupled")),
              shownIf(integer(QStringLiteral("excitonpairs"), tr("Coupled excitons' pairs"), 0,
                              tr("The lowest pairs by their edges coupled, the others free steps: 0 the default, 12 of each kind of "
                                 "hole (k·p 16); up to 64 - a superlattice's minibands above its barriers (Miller's n = 3) above "
                                 "the default's. More pairs on the same size, fewer k points each (excitonsize)")),
                      QStringLiteral("excitons=true&excitonmodel=coupled")),
              shownIf(integer(QStringLiteral("excitonsize"), tr("Coupled excitons' size"), 1200,
                              tr("The unknowns of the coupled excitons' Hamiltonian at most - its pairs times its k points (each J's "
                                 "of k·p bands) -, the continuum's states half the line's width apart within it, else further, said. "
                                 "Each state is spread over its pairs' cells, smooth however far apart; where pairs' continua mix a "
                                 "narrow line still ripples about its trend - at its peaks some ±11 % at 0.5 meV, ±4 % at 1, ±1.5 % "
                                 "at 2 (a 10 nm GaAs well's 4x4 bands), its rms under half that -, a larger size little help. Its "
                                 "dense solve some 1 s at 1200, 8 s at 2400")),
                      QStringLiteral("excitons=true&excitonmodel=coupled")),
              shownIf(expr(QStringLiteral("epsr"), tr("Excitons' permittivity εr"), QString(), QString(),
                           tr("Static. Empty: the wells' material's (its epsilonr, else its compound's; a Quantum Well Material's "
                              "own, else nr²)")),
                      QStringLiteral("excitons=true")),
              choice(QStringLiteral("broaden"), tr("Transitions broadened"), {QStringLiteral("all"), QStringLiteral("window")},
                     {tr("All"), tr("Those within the photons' window")}, QStringLiteral("all"),
                     tr("All: every transition of the states kept, its line's tail reaching every photon. The window: only the "
                        "transitions whose energy lies within the photons' energies (to the extension above), as the Lumerical MQW solver - "
                        "below the edge a single line's tail, not the sum over the 2D continuum")),
              shownIf(expr(QStringLiteral("window_ext"), tr("Window's extension above"), QStringLiteral("eV"), QStringLiteral("0[eV]")),
                      QStringLiteral("broaden=window")),
              orValue(choice(QStringLiteral("normalize"), tr("Absorption per"), {QStringLiteral("wells"), QStringLiteral("stack"), QStringLiteral("length")},
                             {tr("The wells' thickness"), tr("The stack's (the line's)"), tr("A length")}, QStringLiteral("wells"),
                             tr("The wells': the material's absorption, to multiply by the wells' confinement factor. The stack's: the "
                                "whole line, its padding too - as the Lumerical MQW solver reports it (qw.Lstack)"))),
              shownIf(expr(QStringLiteral("normlength"), tr("Its length"), QStringLiteral("m"), QStringLiteral("100[nm]")),
                      QStringLiteral("normalize=length")),
              expr(QStringLiteral("density"), tr("Carriers in the wells"), QStringLiteral("1/m^3"), QStringLiteral("0[1/cm^3]"),
                   tr("Electrons and holes alike, per volume of the wells (the domains of the smallest gap): gain where their "
                      "quasi-Fermi levels are far enough apart; 0, the wells' absorption")),
              expr(QStringLiteral("nr"), tr("Refractive index"), QString(), QString(), tr("Empty: the wells' material's")),
              expr(QStringLiteral("tolerance"), tr("Relative tolerance"), QString(), QStringLiteral("1e-6")), before, nonlinear},
             {}, {}, false, false, QStringLiteral("spec"),
             tr("A quantum wells physics' absorption coefficient - TE (in the layers' plane) and TM - or gain over photon "
                "energies: its states' transitions, k conserved, each broadened; each point a solution, as a frequency is. Each "
                "transition's reduced mass is of its two states' own masses in the plane - each the inverse mass averaged over "
                "its |ψ|² across the layers, not the well's alone (a state reaching into the barriers is heavier there).")});
        P rows;
        rows.key = QStringLiteral("parameters");
        rows.label = tr("Parameters swept");
        rows.kind = P::Rows;
        rows.choiceLabels = {tr("Parameter"), tr("Values"), tr("Unit")};
        rows.defaultValue = QJsonArray();
        rows.tooltip = tr("Each a parameter's values: 1, 2, 5 or range(start, step, stop) or linspace(start, stop, count); "
                          "plain numbers in the unit given");
        add({QStringLiteral("sweep"), tr("Parametric Sweep"), QStringLiteral("step"), QStringLiteral("sweep"), Level::None,
             {rows,
              choice(QStringLiteral("combination"), tr("Sweep type"), {QStringLiteral("all"), QStringLiteral("specified")},
                     {tr("All combinations"), tr("Specified combinations (the n-th values together)")}, QStringLiteral("all")),
              integer(QStringLiteral("parallel"), tr("Points at once"), 1,
                      tr("Points of the sweep solved at the same time, each with its own threads - for a sweep of points "
                         "independent of each other (wavelengths, angles, sources); each holds its own matrices, its memory "
                         "too. 1: one after another. A sweep whose points start from the one before (a semiconductor's, a "
                         "mode followed or tracked) is solved one after another, said."))},
             {}, {}, false, true, QStringLiteral("param"),
             tr("The study's steps solved again for each value of its parameters - the geometry and the mesh made again "
                "where they change. Results show one point of it, or all of them along a 1D plot.")});
    }

    // An optimization: a study solved again and again.
    {
        P study;
        study.key = QStringLiteral("study");
        study.label = tr("Study");
        study.kind = P::Study;
        study.defaultValue = QString();
        study.tooltip = tr("What each candidate solves; empty: the first");
        P variables;
        variables.key = QStringLiteral("variables");
        variables.label = tr("Parameters to vary");
        variables.kind = P::Rows;
        variables.defaultValue = QJsonArray();
        variables.choiceLabels = {tr("Parameter"), tr("Start"), tr("Min"), tr("Max"), tr("Type"), tr("Active")};
        variables.columnChoices = {QStringList{QStringLiteral("@parameters")}, {}, {}, {},
                                   QStringList{QStringLiteral("LIN_DOUBLE"), QStringLiteral("LOG_DOUBLE"), QStringLiteral("LIN_INT"), QStringLiteral("LOG_INT"),
                                               QStringLiteral("E3"), QStringLiteral("E6"), QStringLiteral("E12"), QStringLiteral("E24"), QStringLiteral("E48"),
                                               QStringLiteral("E96"), QStringLiteral("E192")},
                                   QStringList{QStringLiteral("yes"), QStringLiteral("no")}};
        variables.tooltip = tr("Each a parameter of the model and its range, with its unit: 1[mm], 10[mm]; Start empty: its value now. LOG_DOUBLE searches a range "
                               "over decades on a logarithmic scale; LIN_INT and LOG_INT whole numbers; E3 to E192 preferred values. Active no: held at its start.");
        P objectives;
        objectives.key = QStringLiteral("objectives");
        objectives.label = tr("Objectives");
        objectives.kind = P::Rows;
        objectives.defaultValue = QJsonArray();
        objectives.choiceLabels = {tr("Expression"), tr("Kind"), tr("Value"), tr("Weight"), tr("Over"), tr("Study"), tr("Mode")};
        objectives.columnChoices = {{}, QStringList{QStringLiteral("MIN"), QStringLiteral("MAX"), QStringLiteral("TARGET"), QStringLiteral("LE"), QStringLiteral("GE"),
                                                    QStringLiteral("EQ"), QStringLiteral("MON")},
                                    {}, {}, QStringList{QStringLiteral("worst"), QStringLiteral("last")}, QStringList{QStringLiteral("@studies")}, {}};
        objectives.tooltip = tr("Each an expression of the results - a global value (es.C11, ht.Tmax), a Derived Values node's (lp1.Z0), the parameters - and what is "
                                "asked of it: MIN as small and MAX as large as it can be; TARGET at Value, the square of its miss relative to Value counted (least "
                                "squares); LE, GE and EQ limits at Value; MON only shown. Weight: how much it counts among the others (1). Over: of a sweep, of "
                                "output times or frequencies, its worst value (as an optimization component's goals) or its last (as ngspice's optimize). Study: "
                                "read from another study, solved for each candidate too; empty: this one. Mode: of a mode analysis, the mode read - 1, "
                                "2...; empty: the one its step chose, else the first, as a solve's globals; all: every mode, by its worst.");
        P variation;
        variation.key = QStringLiteral("variation");
        variation.label = tr("Spreads");
        variation.kind = P::Rows;
        variation.defaultValue = QJsonArray();
        variation.choiceLabels = {tr("Parameter"), tr("Distribution"), tr("Spread")};
        variation.columnChoices = {QStringList{QStringLiteral("@parameters")}, QStringList{QStringLiteral("gauss"), QStringLiteral("uniform")}, {}};
        variation.tooltip = tr("Each parameter's spread about its value in design centering: a Gaussian's sigma or half a uniform's width, with its unit (0.1[mm]) or as a share (5 %).");
        variation.showIf = QStringLiteral("mode=center");
        // What the last run found: written by the run, not a setting (shown
        // in the model tab's Optimization page).
        P result;
        result.key = QStringLiteral("result");
        result.label = tr("The last run's result, written by it");
        result.kind = P::Text;
        result.defaultValue = QJsonValue(QJsonValue::Undefined);
        result.showIf = QStringLiteral("result=shown");
        QStringList methods{QStringLiteral("auto")}, methodLabels{tr("Automatic (Levenberg-Marquardt for targets, else Nelder-Mead)")};
        for (const optimization::SearchMethod& m : optimization::searchMethods()) {
            methods << QString::fromLatin1(m.id);
            methodLabels << QCoreApplication::translate("NgOpt", m.name);
        }
        QStringList strategies;
        for (int i = 1; i <= 10; ++i) {
            optimization::Settings s;
            s.method = i;
            strategies << s.methodName();
        }
        // A mesh convergence check: its tree's node, as the optimizations'.
        {
            P watched;
            watched.key = QStringLiteral("values");
            watched.label = tr("Values to watch");
            watched.kind = P::Rows;
            watched.defaultValue = QJsonArray();
            watched.choiceLabels = {tr("Expression"), tr("Tolerance"), tr("Settled below")};
            watched.columnChoices = {{}, {}, {}};
            watched.tooltip = tr("Each an expression of the results - a global value (es.C11, ec.R, emw.neff), a Derived Values node's (lp1.Z0) - read on each mesh, at the study's "
                                 "last time or frequency, of the mode its step chose. Tolerance: its own relative error asked, in place of the check's. Settled below: an absolute "
                                 "error that is enough however small it is, for a value near nought: 1e-3[K], the value's unit.");
            P kept;
            kept.key = QStringLiteral("result");
            kept.label = tr("The last run's result, written by it");
            kept.kind = P::Text;
            kept.defaultValue = QJsonValue(QJsonValue::Undefined);
            kept.showIf = QStringLiteral("result=shown");
            P physicsTags;
            physicsTags.key = QStringLiteral("physics");
            physicsTags.label = tr("Refine by the physics");
            physicsTags.kind = P::Physics;
            physicsTags.defaultValue = QJsonArray();
            physicsTags.tooltip = tr("Whose error the mesh is refined by. None chosen: every physics solved, each weighing the same.");
            add({QStringLiteral("convergences"), tr("Mesh Convergence"), QString(), QStringLiteral("convergence"), Level::None, {},
                 {QStringLiteral("convergence")}, {}, true, true, QString(),
                 tr("Each check under it refines the mesh until the values it watches have settled, and says what stands behind that.")});
            add({QStringLiteral("convergence"), tr("Mesh Convergence"), QStringLiteral("convergence"), QStringLiteral("convergence"), Level::None,
                 {study,
                  expr(QStringLiteral("tolerance"), tr("Tolerance"), QString(), QStringLiteral("0.01"), tr("The relative error asked of each value: 0.01 is 1 %")),
                  choice(QStringLiteral("refine"), tr("Refine by"), {QStringLiteral("auto"), QStringLiteral("goal"), QStringLiteral("uniform")},
                         {tr("The error of the fields (fall back on every element where a field gives none)"), tr("The values watched, where an adjoint can be solved"), tr("Every element")},
                         QStringLiteral("auto"), tr("Goal-oriented refinement reads how much each element's error reaches the value watched, with a second solve on each mesh: "
                                                    "a linear physics' integral or point value. Others fall back on the fields' error, and it says so.")),
                  physicsTags,
                  expr(QStringLiteral("maxunknowns"), tr("Unknowns at most"), QString(), QStringLiteral("2e6"), tr("No mesh past this is solved; it stops and says so")),
                  integer(QStringLiteral("maxmeshes"), tr("Meshes at most"), 25, tr("Solves of each point checked, from 2 to 40")),
                  flag(QStringLiteral("check"), tr("End with a refinement the error indicator did not choose"), true,
                       tr("Once the values have settled, every element is cut once and they are read again. Values that agree on meshes refined somewhere else do not survive it. "
                          "It costs about twice the last mesh; off, the agreement of those meshes is all there is, and the result says so.")),
                  choice(QStringLiteral("sweep"), tr("Of a Parametric Sweep"),
                         {QStringLiteral("ends"), QStringLiteral("first"), QStringLiteral("last"), QStringLiteral("all"), QStringLiteral("own")},
                         {tr("Its first and last points"), tr("Its first point"), tr("Its last point"), tr("Every point"), tr("None: the model's own values")}, QStringLiteral("ends"),
                         tr("Each point checked has its own meshes and its own verdict; the check's is the worst of them.")),
                  watched, kept},
                 {}, {}, false, false, QStringLiteral("conv"),
                 tr("Refines the mesh locally, where the error is, until the values it watches have settled or a limit is reached - each value's estimated limit and error from the rate it "
                    "converges at, and a last refinement no indicator chose - the mesh of the model not touched. The table and the graph in the model tab's Mesh Convergence page, kept "
                    "with the model; Keep Refined Mesh writes that mesh's sizes into the mesh node.")});
        }
        // The tree's node they all go under; the file has them in a list of its own.
        add({QStringLiteral("optimizations"), tr("Optimization"), QString(), QStringLiteral("optimization"), Level::None, {},
             {QStringLiteral("optimization")}, {}, true, true, QString(),
             tr("Each optimization under it varies the model's parameters to reach what it asks of the results.")});
        add({QStringLiteral("optimization"), tr("Optimization"), QStringLiteral("optimization"), QStringLiteral("optimization"), Level::None,
             {study,
              choice(QStringLiteral("mode"), tr("Asks for"), {QStringLiteral("optimize"), QStringLiteral("center")},
                     {tr("The best values"), tr("Design centering: the most yield under a spread")}, QStringLiteral("optimize")),
              choice(QStringLiteral("method"), tr("Method"), methods, methodLabels, QStringLiteral("auto")),
              integer(QStringLiteral("maxiter"), tr("Maximum iterations"), 100,
                      tr("Iterations; generations of de, pso, cmaes and nsga2; sa's cooling levels; bayes's and tune's budget of solves")),
              expr(QStringLiteral("tol"), tr("Tolerance"), QString(), QStringLiteral("1e-6"), tr("What it converges to, on the cost's relative change or the step in the scaled range")),
              shownIf(integer(QStringLiteral("population"), tr("Population"), 0, tr("Of de, pso, cmaes and nsga2; 0: automatic (10 + 4 a parameter; cmaes 4 + 3 ln(parameters); nsga2 20 + 4 a parameter)")),
                      QStringLiteral("method=de|method=pso|method=cmaes|method=nsga2")),
              integer(QStringLiteral("seed"), tr("Seed"), 1, tr("The stream of random numbers: a run repeats with the same; another searches differently")),
              flag(QStringLiteral("polish"), tr("Polish the best point with a local method"), false),
              integer(QStringLiteral("starts"), tr("More starts"), 0, tr("Also from so many Latin-hypercube points of the ranges, each with a share of the iterations; the best is polished")),
              choice(QStringLiteral("constraints"), tr("Limits held by"), {QStringLiteral("lagrangian"), QStringLiteral("penalty")},
                     {tr("An augmented Lagrangian (ngspice's optimize)"), tr("Weighted penalties (an optimization component's)")}, QStringLiteral("lagrangian")),
              expr(QStringLiteral("ctol"), tr("Limits met within"), QString(), QStringLiteral("1e-4"), tr("How near its bound a limit counts as met, relative to the bound (at least 1)")),
              shownIf(expr(QStringLiteral("objectiveweight"), tr("Cost of objectives"), QString(), QStringLiteral("10")), QStringLiteral("constraints=penalty")),
              shownIf(expr(QStringLiteral("constraintweight"), tr("Cost of limits"), QString(), QStringLiteral("100")), QStringLiteral("constraints=penalty")),
              shownIf(choice(QStringLiteral("strategy"), tr("Variant"), strategies, strategies, QStringLiteral("DE/rand/1/bin")), QStringLiteral("method=de")),
              shownIf(expr(QStringLiteral("F"), tr("Constant F"), QString(), QStringLiteral("0.8"), tr("The weight of a difference vector")), QStringLiteral("method=de")),
              shownIf(expr(QStringLiteral("CR"), tr("Crossing over factor"), QString(), QStringLiteral("0"), tr("0: 0.9, or 15/parameters past 16 of them")), QStringLiteral("method=de")),
              shownIf(expr(QStringLiteral("mincostvariance"), tr("Minimum cost variance"), QString(), QStringLiteral("0"), tr("Converged when the population's costs differ by less; 0: not this way")), QStringLiteral("method=de")),
              shownIf(expr(QStringLiteral("fdstep"), tr("Finite difference"), QString(), QStringLiteral("1e-3"), tr("Levenberg-Marquardt's step, a share of each range: larger than a mesh's noise where a parameter shapes the geometry")),
                      QStringLiteral("method=lm|method=auto")),
              integer(QStringLiteral("parallel"), tr("Solves at once"), 1,
                      tr("Candidates of a generation solved at the same time, each with its own threads and matrices, its memory too. The search is the same on any number.")),
              integer(QStringLiteral("refresh"), tr("A line every"), 0, tr("A line in the messages every so many iterations; 0: none")),
              shownIf(integer(QStringLiteral("samples"), tr("Samples"), 100, tr("Solves of each candidate, every one with the same draws")), QStringLiteral("mode=center")),
              shownIf(flag(QStringLiteral("lhs"), tr("Latin hypercube samples"), false), QStringLiteral("mode=center")),
              variables, objectives, variation, result},
             {}, {}, false, false, QStringLiteral("opt"),
             tr("Varies parameters of the model within their ranges and solves a study for each candidate - any of the methods ngspice's optimize has, and each of them "
                "a whole solve - to reach its objectives, targets and limits: the best values and the history in the model tab's Optimization page, kept with the model; "
                "Apply Optimum writes them into the parameters.")});
    }

    // Results.
    add({QStringLiteral("results"), tr("Results"), QString(), QStringLiteral("results"), Level::None, {},
         {QStringLiteral("plotgroup"), QStringLiteral("plotgroup1d"), QStringLiteral("cutline"), QStringLiteral("cutpoint"),
          QStringLiteral("plotgroup3d")},
         {QStringLiteral("derived"), QStringLiteral("exports")}, true, true, QString(), QString()});
    {
        P study;
        study.key = QStringLiteral("study");
        study.label = tr("Study");
        study.kind = P::Study;
        study.defaultValue = QString();
        study.tooltip = tr("Empty: the first");
        P point;
        point.key = QStringLiteral("point");
        point.label = tr("Parameter value");
        point.kind = P::SweepPoint;
        point.defaultValue = 0;
        point.tooltip = tr("Of a study with a sweep: which of its solutions (0: the last)");
        P time;
        time.key = QStringLiteral("time");
        time.label = tr("Time");
        time.kind = P::Instant;
        time.defaultValue = QString();
        time.tooltip = tr("Of a study in time: the output time shown (empty: the last)");
        P frequency;
        frequency.key = QStringLiteral("frequency");
        frequency.label = tr("Frequency");
        frequency.kind = P::Instant;
        frequency.unit = QStringLiteral("Hz");
        frequency.defaultValue = QString();
        frequency.tooltip = tr("Of a study in the frequency domain: the frequency shown, or its wavelength (empty: the last)");
        add({QStringLiteral("plotgroup"), tr("2D Plot Group"), QStringLiteral("results"), QStringLiteral("plotgroup"), Level::None,
             {study, point, time, frequency,
              integer(QStringLiteral("mode"), tr("Mode"), 0,
                      tr("Of a mode analysis: which mode, from 1 (by effective index); 0 the one its step chose (the first unless it says)")),
              text(QStringLiteral("title"), tr("Title"), QString())},
             {QStringLiteral("surface"), QStringLiteral("contour"), QStringLiteral("arrow"), QStringLiteral("meshplot"), QStringLiteral("deformation"),
              QStringLiteral("rayplot")},
             {}, false, false, QStringLiteral("pg"), tr("Plots shown together in the Graphics view.")});
        add({QStringLiteral("deformation"), tr("Deformation"), QStringLiteral("plot"), QStringLiteral("deformation"), Level::None,
             {spatial(QStringLiteral("x"), tr("x component"), QStringLiteral("m"), QStringLiteral("solid.u")),
              spatial(QStringLiteral("y"), tr("y component"), QStringLiteral("m"), QStringLiteral("solid.v")),
              inSpaces(spatial(QStringLiteral("z"), tr("z component"), QStringLiteral("m"), QStringLiteral("solid.w")), Spaces::ThreeD),
              choice(QStringLiteral("scaling"), tr("Scale"), {QStringLiteral("auto"), QStringLiteral("manual")},
                     {tr("Automatic: the largest a tenth of the model"), tr("Manual")}, QStringLiteral("auto")),
              shownIf(expr(QStringLiteral("scale"), tr("Scale factor"), QString(), QStringLiteral("1"),
                           tr("The displacement times this: 0 at rest, less than 0 the other way")),
                      QStringLiteral("scaling=manual"))},
             {}, {}, false, true, QStringLiteral("def"),
             tr("The plot group's plots drawn where the solid has moved, its displacement scaled to be seen.")});
        P dataset;
        dataset.key = QStringLiteral("data");
        dataset.label = tr("Dataset");
        dataset.kind = P::Dataset;
        dataset.defaultValue = QString();
        dataset.tooltip = tr("A cut line (a line graph) or cut point (a point graph) of the results");
        const P solutions = choice(QStringLiteral("solutions"), tr("Solutions"),
                                   {QStringLiteral("auto"), QStringLiteral("all"), QStringLiteral("selected"), QStringLiteral("chosen")},
                                   {tr("Automatic: all, but of a mode analysis whose step chose a mode that one alone"),
                                    tr("All: each output time, each parameter value, each mode"), tr("The plot group's time and parameter value"),
                                    tr("Each parameter value, the mode its step chose (a mode analysis)")},
                                   QStringLiteral("auto"));
        add({QStringLiteral("cutline"), tr("Cut Line 2D"), QStringLiteral("dataset"), QStringLiteral("cutline"), Level::None,
             {pair(QStringLiteral("start"), tr("Start"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0")),
              pair(QStringLiteral("end"), tr("End"), QStringLiteral("length"), QStringLiteral("1"), QStringLiteral("0")),
              integer(QStringLiteral("points"), tr("Points"), 200, tr("Where it is evaluated, evenly along it"))},
             {}, {}, false, false, QStringLiteral("cln"), tr("A line across the model: what a Line Graph shows its values along.")});
        P coordinates0;
        coordinates0.key = QStringLiteral("coordinates");
        coordinates0.label = tr("Coordinates (x, y)");
        coordinates0.kind = P::Points;
        coordinates0.unit = QStringLiteral("length");
        QJsonArray origin0;
        origin0.append(QJsonArray{QStringLiteral("0"), QStringLiteral("0")});
        coordinates0.defaultValue = origin0;
        add({QStringLiteral("cutpoint"), tr("Cut Point 2D"), QStringLiteral("dataset"), QStringLiteral("cutpoint"), Level::None, {coordinates0},
             {}, {}, false, false, QStringLiteral("cpt"), tr("Points of the model: what a Point Graph shows values at, in time or along a sweep.")});
        add({QStringLiteral("plotgroup1d"), tr("1D Plot Group"), QStringLiteral("results"), QStringLiteral("plotgroup1d"), Level::None,
             {study, point, time, frequency, text(QStringLiteral("title"), tr("Title"), QString()),
              choice(QStringLiteral("diagram"), tr("Diagram"), {QStringLiteral("rect"), QStringLiteral("tab")},
                     {tr("Cartesian"), tr("Table")}, QStringLiteral("rect")),
              flag(QStringLiteral("ylog"), tr("Logarithmic y axis"), false, tr("A Cartesian diagram's y axis logarithmic (a doping's profile, SIMS's form)")),
              // (A global's or a point's graph: what is along x - automatic: a
              // sweep's parameter (of two of several values the last listed, a
              // curve per the other's) before a frequency step's frequencies, the
              // modes last; a transient's times, a spectrum before the sweep.)
              choice(QStringLiteral("against"), tr("Plot against"), {QStringLiteral("auto"), QStringLiteral("sweep"), QStringLiteral("steps")},
                     {tr("Automatic"), tr("The sweep's parameters"), tr("The times, frequencies or modes")}, QStringLiteral("auto")),
              text(QStringLiteral("x"), tr("Against a global"), QString(),
                   tr("An expression of the globals along x, each solution's value of it, in place of its one axis (semi.I_anode: a "
                      "laser's light against its current); empty: the axis itself")),
              text(QStringLiteral("xunit"), tr("Its unit"), QString(),
                   tr("The unit its global is shown in along x (mA for semi.I_anode); empty: its own (A)")),
              choice(QStringLiteral("modes"), tr("Modes"), {QStringLiteral("auto"), QStringLiteral("all"), QStringLiteral("chosen")},
                     {tr("Automatic: the mode its step chose where it chose one, else each"), tr("Each (an axis of them)"),
                      tr("The one its step chose, at each frequency and parameter value")},
                     QStringLiteral("auto"),
                     tr("Of a mode analysis: each mode a curve, or the one its step chose (a guided TE0 against the bias, one curve)"))},
             {QStringLiteral("linegraph"), QStringLiteral("globalgraph"), QStringLiteral("pointgraph")}, {}, false, false,
             QStringLiteral("pg1d"),
             tr("Graphs of the solution - along a cut line, at points or of global values over time or a sweep - written as a "
                "Qucs dataset (model_tag.dat beside the model) and shown in a data display, with its markers and exports.")});
        const P unit1 = text(QStringLiteral("unit"), tr("Unit"), QString(),
                             tr("Shown in this unit: mV, degC, kV/mm, dB/cm for emw.loss... (empty: SI, or a global's own: dB/m)"));
        add({QStringLiteral("linegraph"), tr("Line Graph"), QStringLiteral("graph"), QStringLiteral("linegraph"), Level::None,
             {dataset, spatial(QStringLiteral("expression"), tr("Expression"), QString(), QStringLiteral("V")), unit1,
              choice(QStringLiteral("xaxis"), tr("x-axis"), {QStringLiteral("arc"), QStringLiteral("x"), QStringLiteral("y")},
                     {tr("The distance along the line"), tr("x"), tr("y")}, QStringLiteral("arc")),
              solutions},
             {}, {}, false, false, QStringLiteral("lngr"), tr("An expression along a cut line: a curve for each solution.")});
        add({QStringLiteral("globalgraph"), tr("Global"), QStringLiteral("graph"), QStringLiteral("globalgraph"), Level::None,
             {text(QStringLiteral("expression"), tr("Expressions"), QStringLiteral("ht.Tmax"),
                   tr("Split by ';': ht.Tmax; ec.P... - or a Derived Values node's tag: lp1 (each of its values), lp1.Z0 (one); each named "
                      "if wanted: loss_dBcm = emw.loss/100")),
              unit1},
             {}, {}, false, false, QStringLiteral("glbg"),
             tr("Global values - or a Derived Values node's - over the output times, or the sweep's parameters.")});
        add({QStringLiteral("pointgraph"), tr("Point Graph"), QStringLiteral("graph"), QStringLiteral("pointgraph"), Level::None,
             {dataset, spatial(QStringLiteral("expression"), tr("Expression"), QString(), QStringLiteral("T")), unit1},
             {}, {}, false, false, QStringLiteral("ptgr"), tr("An expression at a cut point's points over the output times, or the sweep's parameters.")});
        const QStringList tables = {QStringLiteral("rainbow"), QStringLiteral("viridis"), QStringLiteral("thermal"),
                                    QStringLiteral("coolwarm"), QStringLiteral("gray")};
        const QStringList tableLabels = {tr("Rainbow"), tr("Viridis"), tr("Thermal"), tr("Cool to warm"), tr("Gray")};
        const P unit = text(QStringLiteral("unit"), tr("Unit"), QString(), tr("Shown in this unit: mV, degC, kV/mm... (empty: SI)"));
        add({QStringLiteral("surface"), tr("Surface"), QStringLiteral("plot"), QStringLiteral("surface"), Level::None,
             {spatial(QStringLiteral("expression"), tr("Expression"), QString(), QStringLiteral("V")), unit,
              choice(QStringLiteral("colors"), tr("Color table"), tables, tableLabels, QStringLiteral("rainbow")),
              choice(QStringLiteral("range"), tr("Range"), {QStringLiteral("auto"), QStringLiteral("manual")}, {tr("Automatic"), tr("Manual")},
                     QStringLiteral("auto")),
              shownIf(expr(QStringLiteral("min"), tr("Minimum"), QString(), QStringLiteral("0")), QStringLiteral("range=manual")),
              shownIf(expr(QStringLiteral("max"), tr("Maximum"), QString(), QStringLiteral("1")), QStringLiteral("range=manual")),
              inSpaces(choice(QStringLiteral("smoothing"), tr("Smoothing"), {QStringLiteral("domains"), QStringLiteral("none"), QStringLiteral("everywhere")},
                              {tr("Inside each domain"), tr("None: each triangle its own"), tr("Everywhere")}, QStringLiteral("domains"),
                              tr("Each node's value the mean of its triangles' there - inside each domain, a jump between materials kept -: "
                                 "a gradient (a field, a current, a flux) blended across its triangles, not a mosaic of them")),
                       Spaces::TwoD),
              expr(QStringLiteral("opacity"), tr("Opacity"), QString(), QStringLiteral("1"),
                   tr("1 opaque, less see-through: the geometry (in 3D, what is behind) seen through its colours"))},
             {}, {}, false, false, QStringLiteral("surf"), tr("An expression in colour over the domains.")});
        add({QStringLiteral("contour"), tr("Contour"), QStringLiteral("plot"), QStringLiteral("contour"), Level::None,
             {spatial(QStringLiteral("expression"), tr("Expression"), QString(), QStringLiteral("V")), unit,
              integer(QStringLiteral("levels"), tr("Levels"), 20),
              choice(QStringLiteral("colors"), tr("Color"), QStringList{QStringLiteral("single")} + tables,
                     QStringList{tr("One color")} + tableLabels, QStringLiteral("single")),
              shownIf(text(QStringLiteral("color"), tr("Line color"), QStringLiteral("black")), QStringLiteral("colors=single"))},
             {}, {}, false, false, QStringLiteral("con"), tr("Lines where an expression has each of a number of values.")});
        add({QStringLiteral("arrow"), tr("Arrow Surface"), QStringLiteral("plot"), QStringLiteral("arrow"), Level::None,
             {spatial(QStringLiteral("x"), tr("x component"), QString(), QStringLiteral("es.Ex")),
              spatial(QStringLiteral("y"), tr("y component"), QString(), QStringLiteral("es.Ey")),
              pair(QStringLiteral("points"), tr("Arrows (x, y)"), QString(), QStringLiteral("20"), QStringLiteral("20")),
              choice(QStringLiteral("scaling"), tr("Length"), {QStringLiteral("proportional"), QStringLiteral("normalized")},
                     {tr("Proportional"), tr("Normalized")}, QStringLiteral("proportional")),
              text(QStringLiteral("color"), tr("Color"), QStringLiteral("black"))},
             {}, {}, false, false, QStringLiteral("arw"), tr("A vector field as arrows on a grid.")});
        add({QStringLiteral("meshplot"), tr("Mesh"), QStringLiteral("plot"), QStringLiteral("meshplot"), Level::None,
             {flag(QStringLiteral("quality"), tr("Colored by quality"), false)}, {}, {}, false, false, QStringLiteral("mp"),
             tr("The mesh's triangles.")});
        add({QStringLiteral("rayplot"), tr("Ray Trajectories"), QStringLiteral("plot"), QStringLiteral("rayplot"), Level::None,
             {text(QStringLiteral("physics"), tr("Of the physics"), QString(), tr("Its tag (empty: the first geometrical optics)")),
              choice(QStringLiteral("by"), tr("Color by"),
                     {QStringLiteral("wavelength"), QStringLiteral("power"), QStringLiteral("release"), QStringLiteral("single")},
                     {tr("Wavelength (its color)"), tr("Power"), tr("Release"), tr("One color")}, QStringLiteral("wavelength")),
              shownIf(choice(QStringLiteral("colors"), tr("Color table"), tables, tableLabels, QStringLiteral("rainbow")),
                      QStringLiteral("by=power|by=release")),
              shownIf(text(QStringLiteral("color"), tr("Color"), QStringLiteral("red")), QStringLiteral("by=single"))},
             {}, {}, false, false, QStringLiteral("ray"), tr("The rays' paths, as traced.")});
        // A 3D model's view of its solution: surfaces, slices, isosurfaces,
        // arrows and its mesh, a half-space clipped away.
        const P colors = choice(QStringLiteral("colors"), tr("Color table"), tables, tableLabels, QStringLiteral("rainbow"));
        const P range = choice(QStringLiteral("range"), tr("Range"), {QStringLiteral("auto"), QStringLiteral("manual")},
                               {tr("Automatic"), tr("Manual")}, QStringLiteral("auto"));
        const P least = shownIf(expr(QStringLiteral("min"), tr("Minimum"), QString(), QStringLiteral("0")), QStringLiteral("range=manual"));
        const P most = shownIf(expr(QStringLiteral("max"), tr("Maximum"), QString(), QStringLiteral("1")), QStringLiteral("range=manual"));
        add({QStringLiteral("plotgroup3d"), tr("3D Plot Group"), QStringLiteral("results"), QStringLiteral("plotgroup3d"), Level::None,
             {study, point, time, text(QStringLiteral("title"), tr("Title"), QString()),
              choice(QStringLiteral("clip"), tr("Clip"), {QStringLiteral("none"), QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("z")},
                     {tr("None"), tr("Across x"), tr("Across y"), tr("Across z")}, QStringLiteral("none"),
                     tr("What lies beyond a plane cut away - its cut face drawn as the group's first surface or slice is coloured")),
              shownIf(expr(QStringLiteral("clipat"), tr("Clip at"), QStringLiteral("length"), QStringLiteral("0"), tr("In the geometry's unit")),
                      QStringLiteral("clip!=none")),
              choice(QStringLiteral("phasemode"), tr("Phase"), {QStringLiteral("fixed"), QStringLiteral("largest")},
                     {tr("As given"), tr("Where the solid moves most (each frequency's own)")}, QStringLiteral("fixed"),
                     tr("Of a frequency domain's solid: each part drawn as Re(û e^{jφ}) - its displacement, strain, stress and "
                        "Deformation at one moment of the cycle; its amplitude solid.disp and the peak of its von Mises "
                        "solid.misespeak at any")),
              shownIf(expr(QStringLiteral("phase"), tr("Phase φ"), QString(), QStringLiteral("0"), tr("In degrees")), QStringLiteral("phasemode=fixed"))},
             {QStringLiteral("surface"), QStringLiteral("slice"), QStringLiteral("isosurface"), QStringLiteral("arrowvolume"),
              QStringLiteral("streamline"), QStringLiteral("meshplot"), QStringLiteral("deformation"), QStringLiteral("rayplot")},
             {}, false, false, QStringLiteral("pg3d"),
             tr("Plots of a 3D solution shown together in its tab's view: its boundaries coloured, slices, isosurfaces, arrows, "
                "streamlines, the mesh - at the tab's time and point, or the group's own.")});
        add({QStringLiteral("slice"), tr("Slice"), QStringLiteral("plot"), QStringLiteral("slice"), Level::None,
             {spatial(QStringLiteral("expression"), tr("Expression"), QString(), QStringLiteral("V")), unit, colors, range, least, most,
              choice(QStringLiteral("plane"), tr("Plane"), {QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("z"), QStringLiteral("normal")},
                     {tr("Across x (y-z planes)"), tr("Across y (x-z planes)"), tr("Across z (x-y planes)"), tr("A point and a normal")},
                     QStringLiteral("z")),
              shownIf(choice(QStringLiteral("entry"), tr("Planes"), {QStringLiteral("count"), QStringLiteral("values")},
                             {tr("A number of them, evenly across"), tr("At coordinates")}, QStringLiteral("count")),
                      QStringLiteral("plane!=normal")),
              shownIf(integer(QStringLiteral("count"), tr("Number of planes"), 1, tr("Evenly across the model: 1 through its middle")),
                      QStringLiteral("plane!=normal&entry=count")),
              shownIf(text(QStringLiteral("at"), tr("Coordinates"), QStringLiteral("0"),
                           tr("In the geometry's unit: 0.5, 1.5 or range(0, 0.5, 2)")),
                      QStringLiteral("plane!=normal&entry=values")),
              shownIf(text(QStringLiteral("origin"), tr("Through"), QStringLiteral("0, 0, 0"), tr("A point of the plane: x, y, z in the geometry's unit")),
                      QStringLiteral("plane=normal")),
              shownIf(text(QStringLiteral("normal"), tr("Normal"), QStringLiteral("0, 0, 1"), tr("Its normal: x, y, z")),
                      QStringLiteral("plane=normal"))},
             {}, {}, false, false, QStringLiteral("slc"), tr("An expression in colour on planes through the model.")});
        add({QStringLiteral("isosurface"), tr("Isosurface"), QStringLiteral("plot"), QStringLiteral("isosurface"), Level::None,
             {spatial(QStringLiteral("expression"), tr("Expression"), QString(), QStringLiteral("V")), unit, colors,
              choice(QStringLiteral("entry"), tr("Levels"), {QStringLiteral("count"), QStringLiteral("values")},
                     {tr("A number of them, evenly between the least and greatest"), tr("At values")}, QStringLiteral("count")),
              shownIf(integer(QStringLiteral("levels"), tr("Number of levels"), 5), QStringLiteral("entry=count")),
              shownIf(text(QStringLiteral("values"), tr("Values"), QString(), tr("In the unit shown: 300, 310 or range(300, 5, 340)")),
                      QStringLiteral("entry=values"))},
             {}, {}, false, false, QStringLiteral("iso"), tr("The surfaces where an expression has each of its levels' values.")});
        add({QStringLiteral("arrowvolume"), tr("Arrow Volume"), QStringLiteral("plot"), QStringLiteral("arrowvolume"), Level::None,
             {spatial(QStringLiteral("x"), tr("x component"), QString(), QStringLiteral("es.Ex")),
              spatial(QStringLiteral("y"), tr("y component"), QString(), QStringLiteral("es.Ey")),
              spatial(QStringLiteral("z"), tr("z component"), QString(), QStringLiteral("es.Ez")),
              integer(QStringLiteral("nx"), tr("Arrows along x"), 8), integer(QStringLiteral("ny"), tr("Arrows along y"), 8),
              integer(QStringLiteral("nz"), tr("Arrows along z"), 8),
              choice(QStringLiteral("scaling"), tr("Length"), {QStringLiteral("proportional"), QStringLiteral("normalized")},
                     {tr("Proportional"), tr("Normalized")}, QStringLiteral("proportional")),
              text(QStringLiteral("color"), tr("Color"), QStringLiteral("black"))},
             {}, {}, false, false, QStringLiteral("arwv"), tr("A vector field as arrows on a grid through the model.")});
        add({QStringLiteral("streamline"), tr("Streamline"), QStringLiteral("plot"), QStringLiteral("streamline"), Level::Boundary,
             {spatial(QStringLiteral("x"), tr("x component"), QString(), QStringLiteral("es.Ex")),
              spatial(QStringLiteral("y"), tr("y component"), QString(), QStringLiteral("es.Ey")),
              spatial(QStringLiteral("z"), tr("z component"), QString(), QStringLiteral("es.Ez")),
              choice(QStringLiteral("positioning"), tr("Starting points"), {QStringLiteral("boundary"), QStringLiteral("line")},
                     {tr("Spread over boundaries"), tr("Along a line")}, QStringLiteral("boundary")),
              shownIf(selectionProp(QJsonObject{{QStringLiteral("all"), true}}, Level::Boundary), QStringLiteral("positioning=boundary")),
              shownIf(text(QStringLiteral("start"), tr("Line from"), QStringLiteral("0, 0, 0"), tr("x, y, z in the geometry's unit")),
                      QStringLiteral("positioning=line")),
              shownIf(text(QStringLiteral("end"), tr("Line to"), QStringLiteral("1, 0, 0"), tr("x, y, z in the geometry's unit")),
                      QStringLiteral("positioning=line")),
              integer(QStringLiteral("count"), tr("Number of streamlines"), 20, tr("Their starting points, evenly spread: 1 to 500")),
              choice(QStringLiteral("direction"), tr("Traced"), {QStringLiteral("both"), QStringLiteral("forward"), QStringLiteral("backward")},
                     {tr("Both ways"), tr("Along the field"), tr("Against the field")}, QStringLiteral("both")),
              choice(QStringLiteral("by"), tr("Color by"), {QStringLiteral("magnitude"), QStringLiteral("expression"), QStringLiteral("single")},
                     {tr("The field's magnitude"), tr("An expression"), tr("One color")}, QStringLiteral("magnitude")),
              shownIf(spatial(QStringLiteral("expression"), tr("Expression"), QString(), QStringLiteral("V")), QStringLiteral("by=expression")),
              shownIf(unit, QStringLiteral("by=expression")), shownIf(colors, QStringLiteral("by!=single")),
              shownIf(range, QStringLiteral("by!=single")), least, most,
              shownIf(text(QStringLiteral("color"), tr("Color"), QStringLiteral("black")), QStringLiteral("by=single")),
              integer(QStringLiteral("width"), tr("Line width"), 2, tr("In pixels: 1 to 8"))},
             {}, {}, false, false, QStringLiteral("str"),
             tr("A vector field's streamlines: curves everywhere along it, traced through the model from starting points spread "
                "over boundaries or along a line, until they leave where it is defined, stop or close on themselves.")});
        add({QStringLiteral("derived"), tr("Derived Values"), QString(), QStringLiteral("derived"), Level::None, {},
             {QStringLiteral("global"), QStringLiteral("integral"), QStringLiteral("average"), QStringLiteral("maximum"),
              QStringLiteral("minimum"), QStringLiteral("pointeval"), QStringLiteral("lineparams"), QStringLiteral("confinement"),
              QStringLiteral("perturbation"), QStringLiteral("overlap"), QStringLiteral("harmonics")},
             {}, true, true, QString(), tr("Numbers of the solution: integrals, averages, a capacitance, a resistance.")});
        add({QStringLiteral("global"), tr("Global Evaluation"), QStringLiteral("derived"), QStringLiteral("global"), Level::None,
             {study, text(QStringLiteral("expression"), tr("Expressions"), QStringLiteral("es.C11"),
                          tr("Split by ';': es.C11; ec.R; ht.Rth... - each named if wanted: C_pF = es.C11/1[pF]")),
              unit, solutions},
             {}, {}, false, false, QStringLiteral("gev"), tr("Values of the whole model: a capacitance matrix, a resistance.")});
        add({QStringLiteral("harmonics"), tr("Harmonics"), QStringLiteral("derived"), QStringLiteral("harmonics"), Level::None,
             {study, text(QStringLiteral("expression"), tr("Expression"), QStringLiteral("semi.IL_1"),
                          tr("A global in time: a photodiode's current through its load (semi.IL_<contact>), its contact's (semi.I_)...")),
              expr(QStringLiteral("f0"), tr("Fundamental f0"), QStringLiteral("Hz"), QStringLiteral("1[GHz]"),
                   tr("The light's or the source's modulation")),
              integer(QStringLiteral("count"), tr("Harmonics"), 5, tr("H1 to Hn and HD2 to HDn: from 1 to 50")),
              integer(QStringLiteral("periods"), tr("Periods"), 1,
                      tr("The last whole periods of the solution's times analysed - after its start's transient: output times evenly "
                         "spaced over them, a few tens a period, exact")),
              unit},
             {}, {}, false, false, QStringLiteral("harm"),
             tr("A global's distortion in time: over its last whole periods its mean, each harmonic's amplitude H1 ... Hn, HDn = "
                "20 log10(Hn/H1) in dBc and THD = √(ΣHn²)/H1 - a photodiode's harmonics under strong modulated light. Once a "
                "point of a sweep, of all its times. Its compression is not computed: along a sweep of the light's power, plot H1 "
                "against the power - 1 dB where H1 falls 1 dB below the low power's H1 times the power's ratio.")});
        // (A 3D model's edges too.)
        P level = choice(QStringLiteral("level"), tr("Over"), {QStringLiteral("domain"), QStringLiteral("boundary"), QStringLiteral("edge")},
                         {tr("Domains"), tr("Boundaries"), tr("Edges")}, QStringLiteral("domain"));
        level.choiceSpaces = {Spaces::All, Spaces::All, Spaces::ThreeD};
        const QStringList over = {QStringLiteral("integral"), QStringLiteral("average"), QStringLiteral("maximum"), QStringLiteral("minimum")};
        const QStringList overTitles = {tr("Integration"), tr("Average"), tr("Maximum"), tr("Minimum")};
        const QStringList overPrefix = {QStringLiteral("int"), QStringLiteral("av"), QStringLiteral("max"), QStringLiteral("min")};
        for (int i = 0; i < over.size(); ++i)
            add({over[i], overTitles[i], QStringLiteral("derived"), over[i], Level::Domain,
                 {study, level, selectionProp(), spatial(QStringLiteral("expression"), tr("Expression"), QString(), QStringLiteral("1")), unit,
                  flag(QStringLiteral("revolved"), tr("Round the axis (2πr), about one"), true,
                       tr("An axisymmetric model's integral: of the volume (surface) it sweeps round the axis, not of the plane's area (length)")),
                  solutions},
                 {}, {}, false, false, overPrefix[i], QString()});
        P coordinates;
        coordinates.key = QStringLiteral("coordinates");
        coordinates.label = tr("Coordinates (x, y)");
        coordinates.kind = P::Points;
        coordinates.unit = QStringLiteral("length");
        QJsonArray origin;   // (appended: a braced list of one list is a copy to some compilers)
        origin.append(QJsonArray{QStringLiteral("0"), QStringLiteral("0")});
        coordinates.defaultValue = origin;
        coordinates.showIf = QStringLiteral("where=coordinates");
        coordinates.spaces = Spaces::TwoD;
        // (A 3D model's: x, y and z - its editor's columns its choices.)
        P coordinates3 = coordinates;
        coordinates3.key = QStringLiteral("coordinates3");
        coordinates3.label = tr("Coordinates (x, y, z)");
        QJsonArray origin3;
        origin3.append(QJsonArray{QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("0")});
        coordinates3.defaultValue = origin3;
        coordinates3.choices = {QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("z")};
        coordinates3.spaces = Spaces::ThreeD;
        {
            P modes;
            modes.key = QStringLiteral("physics");
            modes.label = tr("Mode analysis");
            modes.kind = P::Physics;
            modes.defaultValue = QJsonArray{QStringLiteral("emw")};
            add({QStringLiteral("confinement"), tr("Confinement Factor"), QStringLiteral("derived"), QStringLiteral("confinement"), Level::Domain,
                 {study, selectionProp(), modes,
                  choice(QStringLiteral("kind"), tr("Of"), {QStringLiteral("e2"), QStringLiteral("power"), QStringLiteral("index")},
                         {tr("|E|²: its share in the domains"), tr("Power: Sz's share"), tr("Index: ∂neff/∂n there (modal gain's)")},
                         QStringLiteral("e2"),
                         tr("|E|²: ∫ |E|² there over ∫ |E|² - the usual Γ. Power: ∫ Sz there over ∫ Sz. Index: (c ε0/2) ∫ n |E|² "
                            "there over ∫ Sz - how much neff moves for n moved there, a modal gain's Γ (above 1 in high contrast: "
                            "Visser et al.); a Δn there moves neff by Γ Δn, to the first order")),
                  solutions},
                 {}, {}, false, false, QStringLiteral("conf"),
                 tr("A mode's share of the domains chosen, for each mode solved: Γ without integrating cut lines (a TM mode's "
                    "normal E jumps at an index step: a line samples one side of it).")});
            add({QStringLiteral("perturbation"), tr("Perturbation"), QStringLiteral("derived"), QStringLiteral("perturbation"), Level::Domain,
                 {study, selectionProp(), modes,
                  spatial(QStringLiteral("dn"), tr("Δn"), QString(), QStringLiteral("emw.dncarriers"),
                          tr("The index's change: the free carriers' (emw.dncarriers), a field's, any expression - empty: none")),
                  spatial(QStringLiteral("dalpha"), tr("Δα (the power's)"), QStringLiteral("1/m"), QStringLiteral("emw.alphacarriers"),
                          tr("The absorption's change, 4πΔκ/λ: the free carriers' (emw.alphacarriers), any expression - empty: none")),
                  expr(QStringLiteral("length"), tr("Length"), QStringLiteral("m"), QString(), tr("A phase shifter's: Δφ = k0 Δneff L (empty: none)")),
                  text(QStringLiteral("bias"), tr("Bias"), QString(),
                       tr("The swept parameter (Va): each point's Δφ and VπL from the sweep's first, λ|V - V0|/2|Δneff - Δneff0|")),
                  solutions},
                 {}, {}, false, false, QStringLiteral("pert"),
                 tr("A mode's change to the first order, for each mode solved: Δneff = (c ε0/2) ∫ n Δn |E|² over ∫ Sz, and the "
                    "power's Δα = (c ε0/2) ∫ n Δα |E|² over ∫ Sz, in the domains chosen - without solving it again; along a bias "
                    "sweep its phase and VπL.")});
            P profile;
            profile.key = QStringLiteral("file");
            profile.label = tr("Mode profile file");
            profile.kind = P::File;
            profile.defaultValue = QString();
            profile.tooltip = tr("A .mat a Mode Profile export wrote (another model's mode: a fibre's for a waveguide), or any MATLAB 5 "
                                 ".mat of x, y (m) and Ex, Ey (Hx, Hy: else a plane wave's, (neff/η0) z × E) - uncompressed (MATLAB: save "
                                 "-v6; savemat of SciPy); relative to the model's folder");
            profile.showIf = QStringLiteral("with=file");
            add({QStringLiteral("overlap"), tr("Mode Overlap"), QStringLiteral("derived"), QStringLiteral("overlap"), Level::None,
                 {study, modes,
                  choice(QStringLiteral("with"), tr("With"), {QStringLiteral("mode"), QStringLiteral("gaussian"), QStringLiteral("file")},
                         {tr("Another mode of the study (at its frequency and point)"), tr("A Gaussian beam"),
                          tr("A mode profile file (.mat): another model's mode")},
                         QStringLiteral("gaussian")),
                  shownIf(integer(QStringLiteral("other"), tr("Its mode"), 2, tr("From 1: the study's mode at the same frequency and point")),
                          QStringLiteral("with=mode")),
                  shownIf(expr(QStringLiteral("waist"), tr("Waist w0"), QStringLiteral("m"), QStringLiteral("2[um]"),
                               tr("Its radius where the field falls to 1/e (the intensity to 1/e²): E = exp(-r²/w0²), flat - at its waist")),
                          QStringLiteral("with=gaussian")),
                  shownIf(pair(QStringLiteral("centre"), tr("Centre (x, y)"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0"),
                               tr("In the geometry's unit")),
                          QStringLiteral("with=gaussian")),
                  shownIf(choice(QStringLiteral("polarization"), tr("E along"), {QStringLiteral("x"), QStringLiteral("y")}, {tr("x"), tr("y")},
                                 QStringLiteral("x")),
                          QStringLiteral("with=gaussian")),
                  shownIf(expr(QStringLiteral("index"), tr("Its medium's index"), QString(), QString(),
                               tr("Its H: (n/η0) z × E, a plane wave's in it; empty: the mode's neff")),
                          QStringLiteral("with=gaussian")),
                  profile,
                  shownIf(integer(QStringLiteral("filemode"), tr("Its mode in the file"), 1, tr("Of a file holding several: from 1")),
                          QStringLiteral("with=file")),
                  pair(QStringLiteral("offset"), tr("Offset (dx, dy)"), QStringLiteral("length"), QStringLiteral("0"), QStringLiteral("0"),
                       tr("The other field moved by it, in the geometry's unit: a butt joint's misalignment")),
                  solutions},
                 {}, {}, false, false, QStringLiteral("ovl"),
                 tr("Each mode solved overlapped with another field - a mode of the study, a Gaussian beam or another model's mode from "
                    "a file, moved by an offset: the power coupled from it into the mode at a butt joint (reflections aside), "
                    "Re[(∫E1×H2*)(∫E2×H1*)/∫E1×H1*]/Re ∫E2×H2* (Snyder and Love's, the overlap of Lumerical™ MODE), its loss in dB, and |E| "
                    "alone's |∫E1·E2*|²/(∫|E1|² ∫|E2|²). Over the mode's domains, its perfectly matched layers left out; the other "
                    "field's own power its own: what falls outside the mode's cross-section is lost.")});
        }
        add({QStringLiteral("pointeval"), tr("Point Evaluation"), QStringLiteral("derived"), QStringLiteral("pointeval"), Level::Point,
             {study,
              choice(QStringLiteral("where"), tr("At"), {QStringLiteral("points"), QStringLiteral("coordinates")},
                     {tr("Points of the geometry"), tr("Coordinates")}, QStringLiteral("coordinates")),
              shownIf(selectionProp(none), QStringLiteral("where=points")), coordinates, coordinates3,
              spatial(QStringLiteral("expression"), tr("Expression"), QString(), QStringLiteral("V")), unit, solutions},
             {}, {}, false, false, QStringLiteral("pev"), QString()});
        P terminal;
        terminal.key = QStringLiteral("terminal");
        terminal.label = tr("Signal terminal");
        terminal.kind = P::Terminal;
        terminal.defaultValue = QStringLiteral("1");
        terminal.tooltip = tr("The electrostatics' terminal of the line; coupled lines' several, split by commas (\"1, 2\")");
        P physics;
        physics.key = QStringLiteral("physics");
        physics.label = tr("Physics");
        physics.kind = P::Physics;
        physics.defaultValue = QJsonArray{QStringLiteral("es")};
        P magnetic;
        magnetic.key = QStringLiteral("magnetic");
        magnetic.label = tr("Magnetic fields");
        magnetic.kind = P::Physics;
        magnetic.defaultValue = QJsonArray{QStringLiteral("mf")};
        magnetic.showIf = QStringLiteral("method=rlgc");
        add({QStringLiteral("lineparams"), tr("Line Parameters"), QStringLiteral("derived"), QStringLiteral("lineparams"),
             Level::None,
             {study,
              choice(QStringLiteral("method"), tr("Method"), {QStringLiteral("quasitem"), QStringLiteral("rlgc")},
                     {tr("Quasi-TEM, from electrostatics alone"), tr("R, L, G, C over frequency: electrostatics and magnetic fields")},
                     QStringLiteral("quasitem")),
              physics, terminal, magnetic,
              shownIf(text(QStringLiteral("conductor"), tr("Signal conductor (coil)"), QStringLiteral("1"),
                           tr("The magnetic fields' coil that carries the line's current; coupled lines' one for each terminal, in "
                              "their order, split by commas")),
                      QStringLiteral("method=rlgc")),
              shownIf(text(QStringLiteral("return"), tr("Return conductor (coil)"), QString(),
                           tr("The coil the current comes back in, a coil fed a current (empty: the boundaries at A = 0 and the "
                              "conductors with no coil or grounded - an odd mode's half-model's ground: grounded, not fed -1 A)")),
                      QStringLiteral("method=rlgc")),
              solutions},
             {}, {}, false, false, QStringLiteral("lp"),
             tr("A transmission line's cross-section, per metre. Quasi-TEM: its capacitance C and, with every εr 1, C0 - so "
                "εeff = C/C0, Z0 = 1/(c0 √(C C0)) and L = 1/(c0² C0). R, L, G, C: C from electrostatics, G = ω C tan δ "
                "(+ σ) from its dielectrics' losses, R and L from the magnetic fields' coils in the frequency domain (the "
                "skin effect, internal inductance) - Z0, the attenuation α and β, n_eff = β/k0 (epsilon_eff its square) and "
                "the quasi-static epsilon_eff_qs = C/C0 at each frequency. Coupled lines (two or more terminals): the C, C0, "
                "L, R, G matrices and their modes - a symmetric pair's even and odd (Z0, n_eff, α, εeff; Zdiff = 2 Z0_odd, "
                "Zcm = Z0_even/2), others' of (R + jωL)(G + jωC) with their voltages and currents and Zc.")});

        // Exports.
        add({QStringLiteral("exports"), tr("Export"), QString(), QStringLiteral("exports"), Level::None, {},
             {QStringLiteral("touchstone"), QStringLiteral("spice"), QStringLiteral("qucspart"), QStringLiteral("fieldexport"),
              QStringLiteral("modeprofile"), QStringLiteral("lumericalmode"), QStringLiteral("lumericalcharge"), QStringLiteral("lumericalmqw"),
              QStringLiteral("vtu")},
             {}, true, true, QString(),
             tr("Results as files and parts of circuits: a line's S-parameters (Touchstone), SPICE subcircuits, a Qucs "
                "subcircuit, fields on a grid (CSV, NumPy), a mode's profile (MATLAB, NumPy, CSV) - each written beside the model "
                "(model_tag.s2p, .cir, .sch, .csv, .mat); and the model as Lumerical scripts (MODE, CHARGE, MQW: model_tag.lsf) "
                "that build it there.")});
        P line;
        line.key = QStringLiteral("line");
        line.label = tr("Line");
        line.kind = P::Reference;
        line.choices = {QStringLiteral("lineparams")};
        line.defaultValue = QStringLiteral("lp1");
        line.tooltip = tr("A Line Parameters node of method \"R, L, G, C over frequency\" (two or more terminals: coupled lines)");
        const P length = expr(QStringLiteral("length"), tr("Line length"), QStringLiteral("m"), QStringLiteral("10[mm]"));
        P file;
        file.key = QStringLiteral("file");
        file.label = tr("File");
        file.kind = P::File;
        file.defaultValue = QString();
        file.tooltip = tr("Where it is written, relative to the model's folder (empty: model_tag beside it)");
        const P name = text(QStringLiteral("name"), tr("Subcircuit name"), QString(), tr("Empty: the node's tag"));
        P portsPhysics;
        portsPhysics.key = QStringLiteral("physics");
        portsPhysics.label = tr("Physics");
        portsPhysics.kind = P::Physics;
        portsPhysics.defaultValue = QJsonArray{QStringLiteral("ewfd")};
        portsPhysics.showIf = QStringLiteral("of=ports");
        add({QStringLiteral("touchstone"), tr("Touchstone File"), QStringLiteral("export"), QStringLiteral("touchstone"), Level::None,
             {study, point,
              choice(QStringLiteral("of"), tr("Of"), {QStringLiteral("line"), QStringLiteral("ports")},
                     {tr("A transmission line of a length"), tr("Waves' ports (their S-matrix)")}, QStringLiteral("line")),
              shownIf(line, QStringLiteral("of=line")), shownIf(length, QStringLiteral("of=line")),
              shownIf(expr(QStringLiteral("zref"), tr("Reference impedance"), QStringLiteral("ohm"), QStringLiteral("50[ohm]")), QStringLiteral("of=line")),
              shownIf(flag(QStringLiteral("mixed"), tr("Mixed-mode"), false,
                           tr("A pair's: its differential and common modes at each end, ports d1, d2, c1, c2 (Sdd, Sdc, Scd, Scc)")),
                      QStringLiteral("of=line")),
              portsPhysics,
              [&] {
                  // (A 3D model's: an eigenmode expansion's S-matrix.)
                  P optics;
                  optics.key = QStringLiteral("optics");
                  optics.label = tr("Eigenmode expansion, full-wave solve or magnetic fields");
                  optics.kind = P::Physics;
                  optics.defaultValue = QJsonArray();
                  optics.tooltip = tr("Its S-matrix between its Optical Ports' modes at each wavelength (none chosen: the first) - an "
                                      "Electromagnetic Waves, Eigenmode Expansion's or Frequency Domain's; or a Magnetic Fields' coils' "
                                      "impedance matrix at each frequency of a Frequency Domain step (Z in ohms, # Hz Z RI R 1; none "
                                      "chosen and no light solved: the first)");
                  optics.spaces = Spaces::ThreeD;
                  return optics;
              }(),
              file},
             {}, {}, false, false, QStringLiteral("ts"),
             tr("A line of its length as a two-port: its S-parameters at each frequency of the study, a Touchstone file (.s2p) "
                "for a schematic's S-parameter file part. Coupled lines: a 2N-port (ports 1 to N their near ends, N+1 to 2N "
                "their far ends), a pair's also mixed-mode.")});
        P physicsMatrix;
        physicsMatrix.key = QStringLiteral("physics");
        physicsMatrix.label = tr("Physics");
        physicsMatrix.kind = P::Physics;
        physicsMatrix.defaultValue = QJsonArray{QStringLiteral("es")};
        physicsMatrix.showIf = QStringLiteral("what=matrix");
        add({QStringLiteral("spice"), tr("SPICE Subcircuit"), QStringLiteral("export"), QStringLiteral("spice"), Level::None,
             {study, point, frequency,
              choice(QStringLiteral("what"), tr("Of"), {QStringLiteral("line"), QStringLiteral("matrix")},
                     {tr("A transmission line"), tr("Terminals' matrix: capacitances, conductances, inductances")}, QStringLiteral("line")),
              shownIf(line, QStringLiteral("what=line")), shownIf(length, QStringLiteral("what=line")),
              shownIf(choice(QStringLiteral("model"), tr("Line model"), {QStringLiteral("ladder"), QStringLiteral("ltra")},
                             {tr("Sections of R, L, G, C"), tr("A lossy line (LTRA; one line)")}, QStringLiteral("ladder")),
                      QStringLiteral("what=line")),
              shownIf(integer(QStringLiteral("sections"), tr("Sections"), 20, tr("Enough that each is short against a wavelength")),
                      QStringLiteral("what=line&model=ladder")),
              physicsMatrix, name, file},
             {}, {}, false, false, QStringLiteral("sp"),
             tr("A SPICE subcircuit (.cir): a line as sections of R, L, G, C or an LTRA line at a frequency - coupled lines as "
                "sections, their mutual L, C, G and R too -, or a physics' terminals as capacitors (es), resistors (ec) or "
                "coupled inductors (mf).")});
        add({QStringLiteral("qucspart"), tr("Qucs Subcircuit (RLCG)"), QStringLiteral("export"), QStringLiteral("qucspart"), Level::None,
             {study, point, frequency, line, length, name, file},
             {}, {}, false, false, QStringLiteral("qp"),
             tr("A Qucs subcircuit (.sch): an RLCG part of the line's values at a frequency and its length between ports 1 "
                "and 2 - a part for a schematic (Subcircuit), or copied to paste. A symmetric pair: a coupled line part "
                "(CTLIN) of its even and odd modes, ports 1, 2 the near ends, 3, 4 the far ends.")});
        {
            P which = solutions;
            which.defaultValue = QStringLiteral("selected");
            which.choiceLabels = {tr("Automatic: all, but of a mode analysis whose step chose a mode that one alone"),
                                  tr("All: each output time, each parameter value, each mode"), tr("One: its point, time or frequency, mode"),
                                  tr("Each parameter value, the mode its step chose (a mode analysis)")};
            const QString one = QStringLiteral("solutions=selected");
            add({QStringLiteral("fieldexport"), tr("Field on a Grid"), QStringLiteral("export"), QStringLiteral("fieldexport"), Level::None,
                 {study, which, shownIf(point, one), shownIf(time, one), shownIf(frequency, one),
                  shownIf(integer(QStringLiteral("mode"), tr("Mode"), 0, tr("Of a mode analysis: from 1; 0 the one its step chose")), one),
                  text(QStringLiteral("expressions"), tr("Expressions"), QStringLiteral("emw.normE"),
                       tr("Split by ';', each named if wanted: E = emw.normE; semi.n; emw.Sz - in SI")),
                  choice(QStringLiteral("where"), tr("At"), {QStringLiteral("grid"), QStringLiteral("nodes")},
                         {tr("A regular x-y grid"), tr("The mesh's nodes")}, QStringLiteral("grid")),
                  shownIf(pair(QStringLiteral("from"), tr("Lower left corner"), QStringLiteral("length"), QString(), QString(),
                               tr("In the geometry's unit; empty, both corners: the model's extent")),
                          QStringLiteral("where=grid")),
                  shownIf(pair(QStringLiteral("to"), tr("Upper right corner"), QStringLiteral("length"), QString(), QString()), QStringLiteral("where=grid")),
                  shownIf(integer(QStringLiteral("nx"), tr("Points along x"), 101), QStringLiteral("where=grid")),
                  shownIf(integer(QStringLiteral("ny"), tr("Points along y"), 101), QStringLiteral("where=grid")),
                  // (A 3D model's grid: its z too.)
                  [&] {
                      P z = shownIf(pair(QStringLiteral("zrange"), tr("From z to z"), QStringLiteral("length"), QString(), QString(),
                                         tr("In the geometry's unit; empty: the model's extent")),
                                    QStringLiteral("where=grid"));
                      z.spaces = Spaces::ThreeD;
                      return z;
                  }(),
                  [&] {
                      P nz = shownIf(integer(QStringLiteral("nz"), tr("Points along z"), 21), QStringLiteral("where=grid"));
                      nz.spaces = Spaces::ThreeD;
                      return nz;
                  }(),
                  choice(QStringLiteral("format"), tr("Format"), {QStringLiteral("csv"), QStringLiteral("npy"), QStringLiteral("dat")},
                         {tr("CSV (a row per point: x, y, values)"), tr("NumPy .npy (a grid: [solution,] expression, y, x)"),
                          tr("Columns, # comments, a blank line after each grid row (gnuplot)")},
                         QStringLiteral("csv")),
                  file},
                 {}, {}, false, false, QStringLiteral("fx"),
                 tr("Expressions of the solution on a regular grid or at the mesh's nodes, for a contour outside Qucs-S: "
                    "CSV, NumPy or columns - x and y in the geometry's unit, the values in SI, NaN outside the domains; one "
                    "solution (a point, time, frequency or mode), each, or each point's chosen mode.")});
            add({QStringLiteral("vtu"), tr("VTU (ParaView)"), QStringLiteral("export"), QStringLiteral("vtu"), Level::None,
                 {study, which, shownIf(point, one), shownIf(time, one),
                  text(QStringLiteral("expressions"), tr("Expressions"), QStringLiteral("ht.T"),
                       tr("Split by ';', each named if wanted: T = ht.T; es.normE - in SI")),
                  choice(QStringLiteral("order"), tr("Cells"), {QStringLiteral("auto"), QStringLiteral("linear"), QStringLiteral("quadratic")},
                         {tr("Automatic: quadratic where a field is of order 2"), tr("Wedges (6 points)"),
                          tr("Quadratic wedges (15 points: the edges' middles read too)")},
                         QStringLiteral("auto")),
                  file},
                 {}, {}, false, false, QStringLiteral("vtu"),
                 tr("The solution for ParaView: a VTK unstructured grid (.vtu) of the mesh's prisms, each expression at their points, each "
                    "prism's domain (dom); its points in the geometry's unit. Of each output time and point: a .pvd collection of them, a "
                    ".vtu each beside it.")});
            P modes;
            modes.key = QStringLiteral("physics");
            modes.label = tr("Mode analysis");
            modes.kind = P::Physics;
            modes.defaultValue = QJsonArray{QStringLiteral("emw")};
            add({QStringLiteral("modeprofile"), tr("Mode Profile"), QStringLiteral("export"), QStringLiteral("modeprofile"), Level::None,
                 {study, modes, which, shownIf(point, one), shownIf(frequency, one),
                  shownIf(integer(QStringLiteral("mode"), tr("Mode"), 0, tr("From 1; 0 the one its step chose")), one),
                  pair(QStringLiteral("from"), tr("Lower left corner"), QStringLiteral("length"), QString(), QString(),
                       tr("In the geometry's unit; empty, both corners: the mode's domains (its perfectly matched layers left out)")),
                  pair(QStringLiteral("to"), tr("Upper right corner"), QStringLiteral("length"), QString(), QString()),
                  integer(QStringLiteral("nx"), tr("Points along x"), 201), integer(QStringLiteral("ny"), tr("Points along y"), 201),
                  choice(QStringLiteral("format"), tr("Format"), {QStringLiteral("mat"), QStringLiteral("npz"), QStringLiteral("csv")},
                         {tr("MATLAB .mat (MATLAB, Octave, SciPy, Lumerical™)"), tr("NumPy .npz"), tr("CSV (a row per point)")}, QStringLiteral("mat")),
                  file},
                 {}, {}, false, false, QStringLiteral("mpr"),
                 tr("A mode's fields on a regular grid, all six complex - Ex, Ey, Ez (V/m), Hx, Hy, Hz (A/m), the mode at 1 W - with "
                    "x, y (m), neff (complex), λ0, its number and power: one mode, each, or each point's chosen. A MATLAB .mat (x the "
                    "first index: Ex(ix, iy), modes the third), a NumPy .npz (Ex[iy, ix], modes the first) or CSV. A Mode Overlap "
                    "reads the .mat back: another model's mode against this one's.")});
        }
        // The model as Lumerical scripts (no study need be computed).
        auto physicsOfType = [&](const QString& tag) {
            P p;
            p.key = QStringLiteral("physics");
            p.label = tr("Physics");
            p.kind = P::Physics;
            p.defaultValue = QJsonArray{tag};
            return p;
        };
        P lumStudy = study;
        lumStudy.tooltip = tr("Whose steps give the settings. Empty: the first with one; it need not be computed");
        const P run = flag(QStringLiteral("run"), tr("Run it there"), true, tr("The script runs the solver after it saves the project"));
        add({QStringLiteral("lumericalmode"), tr("Lumerical™ MODE (FDE)"), QStringLiteral("export"), QStringLiteral("lumericalmode"), Level::None,
             {physicsOfType(QStringLiteral("emw")), lumStudy,
              choice(QStringLiteral("materials"), tr("Materials"), {QStringLiteral("indices"), QStringLiteral("library")},
                     {tr("Their indices as the model has them, at the wavelength ((n,k) materials)"),
                      tr("Lumerical materials by name (Si (Silicon) - Palik...), else their indices")},
                     QStringLiteral("indices")),
              expr(QStringLiteral("step"), tr("FDE mesh step"), QStringLiteral("m"), QString(), tr("Empty: λ/(20 n) of the largest index")),
              integer(QStringLiteral("modes"), tr("Trial modes"), 0, tr("0: the mode step's")), run, file},
             {}, {}, false, false, QStringLiteral("lm"),
             tr("A Lumerical MODE script (.lsf): the cross-section a structure for each domain, each its index at the mode step's "
                "wavelength as the model has it (or the Lumerical material of that name), an FDE region over the physics' domains "
                "(2D Z normal; PML where the model has PML domains, Metal or PMC on the other sides), the wavelength, trial modes "
                "and the index searched about. Run in MODE it builds the project and saves it (model_tag.lms), then finds the "
                "modes.")});
        add({QStringLiteral("lumericalcharge"), tr("Lumerical™ CHARGE"), QStringLiteral("export"), QStringLiteral("lumericalcharge"), Level::None,
             {physicsOfType(QStringLiteral("semi")), lumStudy,
              expr(QStringLiteral("strip"), tr("Contacts' metal"), QStringLiteral("m"), QString(),
                   tr("The thickness of the metal strip each contact is put on, outside its boundary. Empty: 1 % of the device")),
              [&] {
                  P r = flag(QStringLiteral("run"), tr("Run it there"), false, tr("The script runs CHARGE after it saves the project"));
                  return r;
              }(),
              file},
             {}, {}, false, false, QStringLiteral("lc"),
             tr("A Lumerical CHARGE script (.lsf, the Finite Element IDE): the Lumerical electrical materials by name (alloys at "
                "their composition), the cross-section in its x-z plane (2D y-normal: the model's y its z), the doping - uniform "
                "and box profiles as constant and diffusion objects, an implant or an expression sampled into an import doping "
                "object -, each contact a thin metal strip outside its boundary at its voltage (a study's sweep a value table), "
                "the norm length the model's thickness. Run in the Finite Element IDE it builds and saves the project "
                "(model_tag.ldev).")});
        add({QStringLiteral("lumericalmqw"), tr("Lumerical™ MQW"), QStringLiteral("export"), QStringLiteral("lumericalmqw"), Level::None,
             {physicsOfType(QStringLiteral("qw")), lumStudy,
              choice(QStringLiteral("materials"), tr("Materials"), {QStringLiteral("model"), QStringLiteral("database")},
                     {tr("Each layer's parameters as the model has them"),
                      tr("The program's own database by compound and composition (its offsets), else the model's")},
                     QStringLiteral("model")),
              run, file},
             {}, {}, false, false, QStringLiteral("lq"),
             tr("A Lumerical MQW script (.lsf): the wells' stack for mqwindex (the Lumerical 4x4 k·p, zinc blende) - each layer's "
                "parameters as the model has them (its gap, Ep, me, γ1-γ3, deformation potentials, stiffness, valence band on one "
                "scale) and its strain -, the temperature and field, the spectrum step's photon frequencies, carrier density "
                "(over the stack) and broadening (a full width), the bands step's k. Run in any Lumerical product (an MQW license) it computes the stack's band structure, "
                "gain and index and saves them (model_tag_mqw.ldf; a study's fields swept, model_tag_mqw_1.ldf... each). A study's sweep of the "
                "carrier density is mqwindex's densities.")});
    }
    // The kinds a 3D model shares with 2D ones (a union of solids, of a
    // sketch's objects; a material, a mesh's size), and its own.
    const QSet<QString> shared = {
        QStringLiteral("model"), QStringLiteral("definitions"), QStringLiteral("parameters"), QStringLiteral("analytic"),
        QStringLiteral("interpolation"), QStringLiteral("component"), QStringLiteral("selections"), QStringLiteral("selection"),
        QStringLiteral("geometry"), QStringLiteral("union"), QStringLiteral("difference"), QStringLiteral("intersection"),
        QStringLiteral("form union"), QStringLiteral("materials"), QStringLiteral("material"), QStringLiteral("mesh"),
        QStringLiteral("mesh/size"), QStringLiteral("results"), QStringLiteral("derived"), QStringLiteral("exports")};
    const QSet<QString> threeD = {QStringLiteral("box"), QStringLiteral("cylinder"), QStringLiteral("extrude"), QStringLiteral("stack"), QStringLiteral("solidimport"),
                                  QStringLiteral("mesh/zdistribution"), QStringLiteral("eme/periodic"),
                                  QStringLiteral("waves3"), QStringLiteral("waves3/port"), QStringLiteral("waves3/pml"), QStringLiteral("waves3t"),
                                  QStringLiteral("waves3t/port"), QStringLiteral("waves3t/pml"),
                                  QStringLiteral("waves25"), QStringLiteral("waves25/port"), QStringLiteral("waves25/pml"),
                                  QStringLiteral("waves25/pec"), QStringLiteral("waves25/pmc"),
                                  QStringLiteral("rf3"), QStringLiteral("rf3/lumpedport"), QStringLiteral("rf3/port"), QStringLiteral("rf3/pec"),
                                  QStringLiteral("rf3/metal"), QStringLiteral("rf3/pmc"), QStringLiteral("rf3/impedance"),
                                  QStringLiteral("rf3/scattering"), QStringLiteral("rf3/lumpedelement"), QStringLiteral("rf3/pml")};
    // Solved in 3D too: heat, electrostatics, currents, solid mechanics and
    // pressure acoustics with their features, and a study's Stationary and Time Dependent steps and its
    // Parametric Sweep - the first's adaptive refinement and light loop the
    // plane's, a field that reads itself by Newton's method (or Picard's),
    // physics in turn, the sweep's points one after another.
    // A semiconductor's in 3D: its features the 3D solver takes, each its
    // properties taken there (the rest the plane's: the 1D line, the process
    // flow's doping, Schrödinger-Poisson and lasing - a quantum wells
    // physics' states and a resonator's mode, neither a 3D model's - and the
    // optical generation's slices and mode number).
    static const std::map<QString, QStringList> semi3 = {
        {QStringLiteral("semiconductor"), {QStringLiteral("T"), QStringLiteral("TL"), QStringLiteral("heterojunctions"), QStringLiteral("Bx"), QStringLiteral("By"), QStringLiteral("Bz"), QStringLiteral("noise")}},
        {QStringLiteral("semiconductor/model"), {QStringLiteral("source"), QStringLiteral("epsilonr"), QStringLiteral("Eg"), QStringLiteral("chi"), QStringLiteral("Nc"), QStringLiteral("Nv"), QStringLiteral("mun"), QStringLiteral("mup"), QStringLiteral("mobility"), QStringLiteral("munmin"), QStringLiteral("nrefn"), QStringLiteral("alphan"), QStringLiteral("mupmin"), QStringLiteral("nrefp"), QStringLiteral("alphap"), QStringLiteral("mmaxn"), QStringLiteral("m1n"), QStringLiteral("m2n"), QStringLiteral("mu1n"), QStringLiteral("pcn"), QStringLiteral("crn"), QStringLiteral("csn"), QStringLiteral("man"), QStringLiteral("mbn"), QStringLiteral("mmaxp"), QStringLiteral("m1p"), QStringLiteral("m2p"), QStringLiteral("mu1p"), QStringLiteral("pcp"), QStringLiteral("crp"), QStringLiteral("csp"), QStringLiteral("map"), QStringLiteral("mbp"), QStringLiteral("arminn"), QStringLiteral("aran"), QStringLiteral("ardn"), QStringLiteral("arbn"), QStringLiteral("arnrefn"), QStringLiteral("arcn"), QStringLiteral("aralphan"), QStringLiteral("ardexpn"), QStringLiteral("arminp"), QStringLiteral("arap"), QStringLiteral("ardp"), QStringLiteral("arbp"), QStringLiteral("arnrefp"), QStringLiteral("arcp"), QStringLiteral("aralphap"), QStringLiteral("ardexpp"), QStringLiteral("dlmun"), QStringLiteral("dlgamman"), QStringLiteral("dlan"), QStringLiteral("dlbn"), QStringLiteral("dlmup"), QStringLiteral("dlgammap"), QStringLiteral("dlap"), QStringLiteral("dlbp"), QStringLiteral("klmaxn"), QStringLiteral("klminn"), QStringLiteral("klthetan"), QStringLiteral("klnrefn"), QStringLiteral("klalphan"), QStringLiteral("klmaxp"), QStringLiteral("klminp"), QStringLiteral("klthetap"), QStringLiteral("klnrefp"), QStringLiteral("klalphap"), QStringLiteral("klnrefd"), QStringLiteral("klnrefa"), QStringLiteral("klcd"), QStringLiteral("klca"), QStringLiteral("klme"), QStringLiteral("klmh"), QStringLiteral("muexpn"), QStringLiteral("muexpp"), QStringLiteral("zetan"), QStringLiteral("zetap"), QStringLiteral("saturation"), QStringLiteral("vsatn"), QStringLiteral("vsatp"), QStringLiteral("betan"), QStringLiteral("betap"), QStringLiteral("vsatmodel"), QStringLiteral("Avn"), QStringLiteral("Avp"), QStringLiteral("fermi"), QStringLiteral("bgn"), QStringLiteral("Ebgn"), QStringLiteral("Nbgn"), QStringLiteral("Cbgn"), QStringLiteral("incomplete"), QStringLiteral("Ed"), QStringLiteral("gd"), QStringLiteral("Ea"), QStringLiteral("ga"), QStringLiteral("rhalln"), QStringLiteral("rhallp"), QStringLiteral("driving"), QStringLiteral("tauwn"), QStringLiteral("tauwp"), QStringLiteral("velocity"), QStringLiteral("E0n"), QStringLiteral("surface"), QStringLiteral("surfmodel"), QStringLiteral("Bn"), QStringLiteral("Cn"), QStringLiteral("lambdan"), QStringLiteral("deltan"), QStringLiteral("Bp"), QStringLiteral("Cp"), QStringLiteral("lambdap"), QStringLiteral("deltap"), QStringLiteral("lcrit"), QStringLiteral("shmu0n"), QStringLiteral("shthetan"), QStringLiteral("she1n"), QStringLiteral("she2n"), QStringLiteral("shp1n"), QStringLiteral("shp2n"), QStringLiteral("shmu0p"), QStringLiteral("shthetap"), QStringLiteral("she1p"), QStringLiteral("she2p"), QStringLiteral("shp1p"), QStringLiteral("shp2p"), QStringLiteral("ymuln"), QStringLiteral("ysn"), QStringLiteral("ynrefn"), QStringLiteral("yasn"), QStringLiteral("yuln"), QStringLiteral("yvsn"), QStringLiteral("ygn"), QStringLiteral("ymulp"), QStringLiteral("ysp"), QStringLiteral("ynrefp"), QStringLiteral("yasp"), QStringLiteral("yulp"), QStringLiteral("yvsp"), QStringLiteral("ygp"), QStringLiteral("ylcrit")}},
        {QStringLiteral("semiconductor/doping"), {QStringLiteral("dopant"), QStringLiteral("profile"), QStringLiteral("N0"), QStringLiteral("N"), QStringLiteral("position"), QStringLiteral("size"), QStringLiteral("dj"), QStringLiteral("Nb"), QStringLiteral("zmin"), QStringLiteral("zmax"), QStringLiteral("dose"), QStringLiteral("Rp"), QStringLiteral("dRp"), QStringLiteral("dRl"), QStringLiteral("surface"), QStringLiteral("x1"), QStringLiteral("x2"), QStringLiteral("D0"), QStringLiteral("Ea"), QStringLiteral("Ta"), QStringLiteral("ta")}},
        {QStringLiteral("semiconductor/srh"), {QStringLiteral("taun"), QStringLiteral("taup"), QStringLiteral("Et"), QStringLiteral("dependence"), QStringLiteral("N0n"), QStringLiteral("N0p"), QStringLiteral("fA"), QStringLiteral("fB"), QStringLiteral("fC"), QStringLiteral("fE"), QStringLiteral("tat"), QStringLiteral("mtn"), QStringLiteral("mtp")}},
        {QStringLiteral("semiconductor/auger"), {QStringLiteral("Cn"), QStringLiteral("Cp")}},
        {QStringLiteral("semiconductor/radiative"), {QStringLiteral("B")}},
        {QStringLiteral("semiconductor/generation"), {QStringLiteral("G"), QStringLiteral("Eph")}},
        {QStringLiteral("semiconductor/insulation"), {}},
        {QStringLiteral("semiconductor/ohmic"), {QStringLiteral("name"), QStringLiteral("V0"), QStringLiteral("circuit"), QStringLiteral("Rs"), QStringLiteral("RL"), QStringLiteral("Cp")}},
        {QStringLiteral("semiconductor/schottky"), {QStringLiteral("name"), QStringLiteral("V0"), QStringLiteral("phiB"), QStringLiteral("vn"), QStringLiteral("vp"), QStringLiteral("circuit"), QStringLiteral("Rs"), QStringLiteral("RL"), QStringLiteral("Cp")}},
        {QStringLiteral("semiconductor/gate"), {QStringLiteral("name"), QStringLiteral("V0"), QStringLiteral("phim")}},
        {QStringLiteral("semiconductor/charge"), {QStringLiteral("rhos")}},
        {QStringLiteral("semiconductor/surfacerec"), {QStringLiteral("Sn"), QStringLiteral("Sp"), QStringLiteral("Et"), QStringLiteral("majority")}},
        {QStringLiteral("semiconductor/polarization"), {QStringLiteral("axis"), QStringLiteral("polarity"), QStringLiteral("substrate")}},
        {QStringLiteral("semiconductor/fn"), {QStringLiteral("phiB"), QStringLiteral("mox")}},
        {QStringLiteral("semiconductor/traps"), {QStringLiteral("kind"), QStringLiteral("distribution"), QStringLiteral("Nit"), QStringLiteral("Et"), QStringLiteral("Dit"), QStringLiteral("Elow"), QStringLiteral("Ehigh"), QStringLiteral("levels"), QStringLiteral("sigman"), QStringLiteral("sigmap"), QStringLiteral("vth")}},
        {QStringLiteral("semiconductor/btbt"), {QStringLiteral("kind"), QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("gamma")}},
        {QStringLiteral("semiconductor/optical"), {QStringLiteral("mode"), QStringLiteral("P0"), QStringLiteral("eta"), QStringLiteral("RL")}},
        {QStringLiteral("semiconductor/stimulated"), {QStringLiteral("c"), QStringLiteral("Jth"), QStringLiteral("t")}},
        {QStringLiteral("semiconductor/impact"), {QStringLiteral("currents"), QStringLiteral("driving"), QStringLiteral("model"), QStringLiteral("an"), QStringLiteral("bn"), QStringLiteral("ap"), QStringLiteral("bp"), QStringLiteral("an2"), QStringLiteral("bn2"), QStringLiteral("ap2"), QStringLiteral("bp2"), QStringLiteral("E0"), QStringLiteral("betan"), QStringLiteral("betap"), QStringLiteral("Eph")}}};
    auto solvedIn3D = [](const QString& type) {
        if (semi3.count(type)) return true;
        if (type == QLatin1String("flow/porous")) return false;   // (not in 3D's flow)
        if (type == QLatin1String("acoustics/init")) return false;   // (3D's acoustics not in time)
        for (const char* p : {"heat", "electrostatics", "currents", "solid", "magnetic", "flow", "acoustics", "rays"})
            if (type == QLatin1String(p) || type.startsWith(QLatin1String(p) + QLatin1Char('/'))) return true;
        return type == QLatin1String("study") || type == QLatin1String("stationary") || type == QLatin1String("transient")
               || type == QLatin1String("sweep") || type == QLatin1String("eigenfrequency") || type == QLatin1String("frequency");
    };
    for (NodeKind& kind : k) {
        if (shared.contains(kind.type) || solvedIn3D(kind.type)) kind.spaces = Spaces::All;
        if (const auto it = semi3.find(kind.type); it != semi3.end()) {
            for (P& p : kind.properties) {
                if (p.kind == P::Selection || it->second.contains(p.key)) continue;
                p.spaces = Spaces::TwoD;
            }
            // (Its doping not the process flow's in 3D.)
            for (P& p : kind.properties) {
                // (Wurtzite's c axis along z: a 3D model's alone.)
                if (p.key == QLatin1String("axis") && kind.type == QLatin1String("semiconductor/polarization"))
                    for (int c = 0; c < p.choices.size(); ++c) {
                        if (p.choiceSpaces.size() < p.choices.size()) p.choiceSpaces = QList<unsigned>(p.choices.size(), Spaces::All);
                        if (p.choices.at(c) == QLatin1String("z")) p.choiceSpaces[c] = Spaces::ThreeD;
                    }
                if (p.key == QLatin1String("profile") && kind.type == QLatin1String("semiconductor/doping"))
                    for (int c = 0; c < p.choices.size(); ++c) {
                        if (p.choiceSpaces.size() < p.choices.size()) p.choiceSpaces = QList<unsigned>(p.choices.size(), Spaces::All);
                        const QString v = p.choices.at(c);
                        if (v == QLatin1String("process")) p.choiceSpaces[c] = Spaces::TwoD;
                    }
            }
        }
        else if (threeD.contains(kind.type)) kind.spaces = Spaces::ThreeD;
        // An eigenmode expansion and its wavelengths: a 3D model's and the
        // plane's (not about an axis); its wavelengths one at a time there.
        if (kind.type == QLatin1String("eme") || kind.type == QLatin1String("eme/port") || kind.type == QLatin1String("eme/periodic")
            || kind.type == QLatin1String("wavelength"))
            kind.spaces = Spaces::Plane | Spaces::ThreeD;
        if (kind.type == QLatin1String("wavelength"))
            for (P& p : kind.properties)
                if (p.key == QLatin1String("parallel")) p.spaces = Spaces::ThreeD;
        if (kind.type == QLatin1String("sweep"))
            for (P& p : kind.properties)
                if (p.key == QLatin1String("parallel")) p.spaces = Spaces::TwoD;
        // A 3D model's exports: VTU, its alone; Field on a Grid, its z too;
        // a Touchstone file of an eigenmode expansion's S-matrix.
        if (kind.type == QLatin1String("vtu")) kind.spaces = Spaces::ThreeD;
        if (kind.type == QLatin1String("touchstone")) {
            kind.spaces = Spaces::All;
            for (P& p : kind.properties)
                if (QStringList{QStringLiteral("of"), QStringLiteral("line"), QStringLiteral("length"), QStringLiteral("zref"), QStringLiteral("mixed"),
                                QStringLiteral("physics")}
                        .contains(p.key))
                    p.spaces = Spaces::TwoD;
        }
        if (kind.type == QLatin1String("fieldexport")) {
            kind.spaces = Spaces::All;
            for (P& p : kind.properties)
                if (p.key == QLatin1String("frequency") || p.key == QLatin1String("mode")) p.spaces = Spaces::TwoD;
        }
        // A 3D model's plot groups and their plots (surfaces and the mesh as
        // the plane's are).
        if (kind.type == QLatin1String("plotgroup3d") || kind.type == QLatin1String("slice") || kind.type == QLatin1String("isosurface")
            || kind.type == QLatin1String("arrowvolume") || kind.type == QLatin1String("streamline"))
            kind.spaces = Spaces::ThreeD;
        if (kind.type == QLatin1String("surface") || kind.type == QLatin1String("meshplot") || kind.type == QLatin1String("deformation")
            || kind.type == QLatin1String("rayplot"))
            kind.spaces = Spaces::All;
        // (A solid's contact and a magnetic force are a 3D model's alone.)
        if (kind.type == QLatin1String("solid/contact") || kind.type == QLatin1String("magnetic/force")) kind.spaces = Spaces::ThreeD;
        // (An electrostatic force on a solid, the plane's alone.)
        if (kind.type == QLatin1String("solid/esforce")) kind.spaces = Spaces::TwoD;
        // (A thermoelectric effect, the plane's alone.)
        if (kind.type == QLatin1String("currents/thermoelectric")) kind.spaces = Spaces::TwoD;
        // Derived values of a 3D solution: globals, integrals, averages and
        // extrema over its domains, faces or edges, values at points - an
        // axisymmetric model's revolution the plane's.
        if (QStringList{QStringLiteral("global"), QStringLiteral("integral"), QStringLiteral("average"), QStringLiteral("maximum"),
                        QStringLiteral("minimum"), QStringLiteral("pointeval")}
                .contains(kind.type)) {
            kind.spaces = Spaces::All;
            for (P& p : kind.properties)
                if (p.key == QLatin1String("revolved")) p.spaces = Spaces::TwoD;
        }
        if (kind.type != QLatin1String("stationary")) continue;
        for (P& p : kind.properties) {
            if (QStringList{QStringLiteral("adaptive"), QStringLiteral("adaptsteps"), QStringLiteral("adaptphysics"), QStringLiteral("lightloop"),
                            QStringLiteral("lighttol"), QStringLiteral("lightmax")}
                    .contains(p.key))
                p.spaces = Spaces::TwoD;
        }
    }
    // A colour of its own, over the view's colour by domain: each feature that
    // makes objects (a 3D model's solids) named as it is - their domains -,
    // and each material - its domains. A feature's comes before a material's.
    for (NodeKind& kind : k) {
        const bool feature = kind.group == QLatin1String("geometry") && objectColorKinds().contains(kind.type);
        if (!feature && kind.type != QLatin1String("material")) continue;
        P color;
        color.key = QStringLiteral("color");
        color.label = tr("Color");
        color.kind = P::Color;
        color.defaultValue = QString();
        color.tooltip = feature ? tr("The colour its domains are drawn in, over the view's own colours and its material's; "
                                     "empty: theirs. \"#3a7bd5\" or a name")
                                : tr("The colour its domains are drawn in, over the view's own colours; a geometry "
                                     "object's colour comes before it; empty: the view's. \"#3a7bd5\" or a name");
        kind.properties.append(color);
    }
    return k;
}

const QList<NodeKind>& kinds()
{
    static const QList<NodeKind> all = makeKinds();
    return all;
}

const QHash<QString, const NodeKind*>& kindIndex()
{
    static const QHash<QString, const NodeKind*> index = [] {
        QHash<QString, const NodeKind*> h;
        for (const NodeKind& k : kinds()) h.insert(k.type, &k);
        return h;
    }();
    return index;
}

} // namespace

const NodeKind* nodeKind(const QString& type)
{
    return kindIndex().value(type, nullptr);
}

QList<const NodeKind*> nodeKinds()
{
    QList<const NodeKind*> list;
    for (const NodeKind& k : kinds()) list << &k;
    return list;
}

QStringList childKinds(const Node& parent, unsigned space)
{
    QStringList out;
    const NodeKind* k = parent.kind();
    if (!k) return out;
    for (const QString& type : k->children) {
        const NodeKind* ck = nodeKind(type);
        if (ck && (ck->spaces & space)) out << type;
    }
    return out;
}

QStringList physicsTypes()
{
    return {QStringLiteral("electrostatics"), QStringLiteral("currents"), QStringLiteral("heat"), QStringLiteral("species"), QStringLiteral("solid"),
            QStringLiteral("flow"), QStringLiteral("acoustics"), QStringLiteral("magnetic"), QStringLiteral("modes"), QStringLiteral("waves"), QStringLiteral("resonator"), QStringLiteral("semiconductor"),
            QStringLiteral("rays"), QStringLiteral("quantum"), QStringLiteral("pde"), QStringLiteral("nernstplanck"), QStringLiteral("eme"),
            QStringLiteral("waves3"), QStringLiteral("waves3t"), QStringLiteral("waves25"), QStringLiteral("rf3")};
}

// ------------------------------------------------------------------ Node

QString Node::name() const
{
    if (!label.isEmpty()) return label;
    const NodeKind* k = kind();
    return k ? k->title : type;
}

QJsonValue Node::value(const QString& key) const
{
    auto it = props.constFind(key);
    if (it != props.constEnd() && !it->isUndefined() && !it->isNull()) return *it;
    if (const NodeKind* k = kind())
        if (const PropertyDef* p = k->property(key)) return p->defaultValue;
    return {};
}

QString Node::text(const QString& key) const
{
    const QJsonValue v = value(key);
    if (v.isDouble()) return formatNumber(v.toDouble(), 15);
    if (v.isBool()) return v.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    if (v.isArray()) {
        // A list given as JSON's - [1.2, 1.4, "1.6[V]"] -: its values, as a
        // list's text writes them. (It read as no values: a Laser L-I's
        // voltages - the update check of 110e8b9.)
        QStringList parts;
        for (const QJsonValue& e : v.toArray())
            if (e.isDouble()) parts << formatNumber(e.toDouble(), 15);
            else if (e.isString()) parts << e.toString();
        return parts.join(QLatin1String(", "));
    }
    return v.toString();
}

bool Node::flag(const QString& key) const
{
    const QJsonValue v = value(key);
    // (A number - "excitons": 1, from fem_edit or a file - true where not 0,
    // and "True" true: the first was false, said nowhere, the second refused
    // as an expression.)
    if (v.isDouble()) return v.toDouble() != 0;
    if (v.isString()) {
        const QString t = v.toString().trimmed();
        return t.compare(QLatin1String("true"), Qt::CaseInsensitive) == 0 || t == QLatin1String("1");
    }
    return v.toBool();
}

bool propertyVisible(const Node& node, const PropertyDef& p, const NodeKind* kind)
{
    if (p.showIf.isEmpty()) return true;
    // A value as it stands: the node's own, else its kind's default.
    const auto valueOf = [&node, kind](const QString& key) {
        const auto it = node.props.constFind(key);
        if (it != node.props.constEnd() && !it->isUndefined() && !it->isNull()) return QJsonValue(*it);
        if (kind != nullptr)
            if (const PropertyDef* def = kind->property(key)) return def->defaultValue;
        return QJsonValue();
    };
    const auto textOf = [&valueOf](const QString& key) {
        const QJsonValue v = valueOf(key);
        if (v.isString()) return v.toString();
        if (v.isDouble()) return formatNumber(v.toDouble(), 15);
        if (v.isBool()) return v.toBool() ? QStringLiteral("true") : QStringLiteral("false");
        return QString();
    };
    // Alternatives split by |, each conditions that all hold, split by &.
    for (const QString& alternative : p.showIf.split(QLatin1Char('|'))) {
        bool all = true;
        for (const QString& cond : alternative.split(QLatin1Char('&'))) {
            const bool negate = cond.contains(QLatin1String("!="));
            const QStringList kv = cond.split(negate ? QStringLiteral("!=") : QStringLiteral("="));
            if (kv.size() != 2) continue;
            const QString key = kv[0].trimmed(), wanted = kv[1].trimmed();
            // A flag by its value - 1, "True" as true -, and one given as an
            // expression of the parameters either: what it shows wanted at
            // some point. (Compared as a text, the exciton model, its size
            // and pairs were hidden while "excitons": "ex" had them on.)
            const PropertyDef* def = kind != nullptr ? kind->property(key) : nullptr;
            if (def != nullptr && def->kind == PropertyDef::Bool
                && (wanted == QLatin1String("true") || wanted == QLatin1String("false"))) {
                const QJsonValue v = valueOf(key);
                if (v.isString() && !flagWord(v.toString())) continue;
                const QString t = textOf(key).trimmed();
                const bool on = t.compare(QLatin1String("true"), Qt::CaseInsensitive) == 0 || t == QLatin1String("1");
                const bool equal = on == (wanted == QLatin1String("true"));
                all = all && (negate ? !equal : equal);
                continue;
            }
            const bool equal = textOf(key) == wanted;
            all = all && (negate ? !equal : equal);
        }
        if (all) return true;
    }
    return false;
}

bool flagWord(const QString& text)
{
    const QString t = text.trimmed();
    return t.isEmpty() || t.compare(QLatin1String("true"), Qt::CaseInsensitive) == 0
           || t.compare(QLatin1String("false"), Qt::CaseInsensitive) == 0 || t == QLatin1String("1") || t == QLatin1String("0");
}

bool flagIn(const Node& node, const QString& key, const Scope& scope, QString* error)
{
    const QJsonValue v = node.value(key);
    if (!v.isString() || flagWord(v.toString())) return node.flag(key);
    // (An expression of the parameters, read where the flag is: it was read
    // for a solve alone, false to the mesh, the geometry, a plot.)
    QString why;
    const std::optional<double> x = evaluateConstant(v.toString(), scope, Dim(), &why);
    if (!x) {
        if (error)
            *error = QObject::tr("its \"%1\" is \"%2\" - true, false or an expression of the parameters: %3").arg(key, v.toString(), why);
        return false;
    }
    return *x != 0;
}

namespace {

/// Whether \a node is skipped by the flags' reading: a node disabled, another
/// study, the results unless \a results. (A disabled step's or a plot's
/// malformed flag failed every study.)
bool flagsSkipped(const Node& node, const QString& study, bool results)
{
    if (!node.enabled) return true;
    if (!study.isEmpty() && node.type == QLatin1String("study") && node.tag != study) return true;
    // (An optimization's are its own to read, not a study's.)
    if (node.type == QLatin1String("optimization") || node.type == QLatin1String("convergence")) return true;
    return !results && node.type == QLatin1String("results");
}

} // namespace

bool hasExpressionFlags(const Node& node, const QString& study, bool results)
{
    if (flagsSkipped(node, study, results)) return false;
    if (const NodeKind* kind = node.kind())
        for (auto it = node.props.begin(); it != node.props.end(); ++it)
            if (const PropertyDef* def = kind->property(it.key());
                def && def->kind == PropertyDef::Bool && it.value().isString() && !flagWord(it.value().toString()))
                return true;
    for (const Node& c : node.children)
        if (hasExpressionFlags(c, study, results)) return true;
    return false;
}

void readExpressionFlags(Node& node, const Scope& scope, const QString& study, bool results, QStringList* errors)
{
    if (flagsSkipped(node, study, results)) return;
    if (const NodeKind* kind = node.kind())
        for (auto it = node.props.begin(); it != node.props.end(); ++it) {
            const PropertyDef* def = kind->property(it.key());
            if (!def || def->kind != PropertyDef::Bool || !it.value().isString() || flagWord(it.value().toString())) continue;
            QString why;
            const bool on = flagIn(node, it.key(), scope, &why);
            if (!why.isEmpty()) {
                if (errors) *errors << QObject::tr("%1: %2").arg(node.name(), why);
                continue;
            }
            it.value() = on;
        }
    for (Node& c : node.children) readExpressionFlags(c, scope, study, results, errors);
}

int Node::integer(const QString& key) const
{
    const QJsonValue v = value(key);
    if (v.isString()) return v.toString().toInt();
    return v.toInt();
}

QStringList Node::pair(const QString& key) const
{
    const QJsonArray a = value(key).toArray();
    QStringList out;
    for (const QJsonValue& v : a) out << (v.isDouble() ? formatNumber(v.toDouble(), 15) : v.toString());
    while (out.size() < 2) out << QStringLiteral("0");
    return out;
}

QStringList Node::list(const QString& key) const
{
    const QJsonValue v = value(key);
    QStringList out;
    if (v.isString()) {
        for (const QString& s : v.toString().split(QLatin1Char(','), Qt::SkipEmptyParts)) out << s.trimmed();
        return out;
    }
    for (const QJsonValue& e : v.toArray()) out << e.toString();
    return out;
}

Node* Node::find(const QString& t)
{
    if (tag == t) return this;
    for (Node& c : children)
        if (Node* f = c.find(t)) return f;
    return nullptr;
}

const Node* Node::find(const QString& t) const
{
    return const_cast<Node*>(this)->find(t);
}

Node* Node::child(const QString& t)
{
    for (Node& c : children)
        if (c.type == t) return &c;
    return nullptr;
}

const Node* Node::child(const QString& t) const
{
    return const_cast<Node*>(this)->child(t);
}

// ------------------------------------------------------------------ Model

Model::Model()
{
    root.type = QStringLiteral("model");
    root.tag = QStringLiteral("model");
    normalise();
}

Model Model::blank()
{
    Model m;
    Node study = m.make(QStringLiteral("study"));
    m.add(QStringLiteral("model"), study);
    return m;
}

Model Model::blank3d()
{
    Model m;
    m.component().props.insert(QStringLiteral("space"), QStringLiteral("3D"));
    m.normalise();   // (no Optimization node: not a 3D model's)
    // (A study at rest, as a 2D model's: its physics solved by Compute.)
    Node study = m.make(QStringLiteral("study"));
    m.add(QStringLiteral("model"), study);
    return m;
}

unsigned Model::space() const
{
    const QString s = component().text(QStringLiteral("space"));
    return s == QLatin1String("3D") ? Spaces::ThreeD : s == QLatin1String("axisymmetric") ? Spaces::Axisymmetric : Spaces::Plane;
}

unsigned Model::spaceUnder(const Node& parent) const
{
    // (An Extrude's sketch is of the plan.)
    return parent.type == QLatin1String("extrude") ? unsigned(Spaces::Plane) : space();
}

Node& Model::definitions()
{
    return *root.child(QStringLiteral("definitions"));
}

Node& Model::component()
{
    return *root.child(QStringLiteral("component"));
}

const Node& Model::component() const
{
    return *root.child(QStringLiteral("component"));
}

Node& Model::results()
{
    return *root.child(QStringLiteral("results"));
}

const Node& Model::results() const
{
    return *root.child(QStringLiteral("results"));
}

QList<Model::Parameter> Model::parameters() const
{
    QList<Parameter> out;
    const Node* defs = root.child(QStringLiteral("definitions"));
    const Node* params = defs ? defs->child(QStringLiteral("parameters")) : nullptr;
    if (!params) return out;
    for (const QJsonValue& v : params->value(QStringLiteral("rows")).toArray()) {
        const QJsonObject o = v.toObject();
        out.append({o.value(QStringLiteral("name")).toString(), o.value(QStringLiteral("expression")).toString(),
                    o.value(QStringLiteral("description")).toString()});
    }
    return out;
}

void Model::setParameters(const QList<Parameter>& parameters)
{
    QJsonArray rows;
    for (const Parameter& p : parameters) {
        QJsonObject o{{QStringLiteral("name"), p.name}, {QStringLiteral("expression"), p.expression}};
        if (!p.description.isEmpty()) o.insert(QStringLiteral("description"), p.description);
        rows.append(o);
    }
    definitions().child(QStringLiteral("parameters"))->props.insert(QStringLiteral("rows"), rows);
}

std::vector<const Node*> Model::physics() const
{
    std::vector<const Node*> out;
    for (const Node& c : component().children)
        if (physicsTypes().contains(c.type)) out.push_back(&c);
    return out;
}

std::vector<const Node*> Model::studies() const
{
    std::vector<const Node*> out;
    for (const Node& c : root.children)
        if (c.type == QLatin1String("study")) out.push_back(&c);
    return out;
}

Node* Model::find(const QString& tag)
{
    return root.find(tag);
}

const Node* Model::find(const QString& tag) const
{
    return root.find(tag);
}

namespace {

Node* parentIn(Node& node, const QString& tag, int* index)
{
    for (int i = 0; i < int(node.children.size()); ++i) {
        if (node.children[std::size_t(i)].tag == tag) {
            if (index) *index = i;
            return &node;
        }
        if (Node* p = parentIn(node.children[std::size_t(i)], tag, index)) return p;
    }
    return nullptr;
}

void collectTags(const Node& node, QSet<QString>& tags)
{
    tags.insert(node.tag);
    for (const Node& c : node.children) collectTags(c, tags);
}

} // namespace

Node* Model::parentOf(const QString& tag, int* index)
{
    return parentIn(root, tag, index);
}

QString Model::newTag(const QString& prefix) const
{
    QSet<QString> tags;
    collectTags(root, tags);
    const QString p = prefix.isEmpty() ? QStringLiteral("n") : prefix;
    for (int i = 1;; ++i) {
        const QString t = p + QString::number(i);
        if (!tags.contains(t)) return t;
    }
}

Node Model::make(const QString& type) const
{
    Node n;
    n.type = type;
    const NodeKind* k = nodeKind(type);
    if (!k) return n;
    if (k->group == QLatin1String("physics")) {
        QSet<QString> tags;
        collectTags(root, tags);
        n.tag = k->prefix;
        for (int i = 2; tags.contains(n.tag); ++i) n.tag = k->prefix + QString::number(i);
    } else {
        n.tag = newTag(k->prefix);
    }
    if (k->group == QLatin1String("geometry")) n.label = n.tag;   // the object's name
    if (type == QLatin1String("study") || type == QLatin1String("plotgroup") || type == QLatin1String("plotgroup1d")) {
        // Study 1, 2D Plot Group 2: numbered.
        int count = 1;
        for (const Node& c : root.children) count += c.type == type ? 1 : 0;
        if (type != QLatin1String("study"))
            for (const Node& c : root.child(QStringLiteral("results"))->children) count += c.type == type ? 1 : 0;
        n.label = k->title + QLatin1Char(' ') + QString::number(count);
    }
    for (const QString& d : k->defaults) {
        Node c;
        c.type = d;
        const NodeKind* ck = nodeKind(d);
        c.tag = (ck ? ck->prefix : QStringLiteral("n")) + QLatin1Char('_') + n.tag;
        c.isDefault = k->group == QLatin1String("physics");
        n.children.push_back(c);
    }
    // (A 3D model's physics of order 1: a quadratic prism has some eight
    // times as many unknowns - order 2 its own choice. A solid's of order 2:
    // a linear prism locks in bending, a cantilever of one layer far too
    // stiff. A 2.5D solve's of order 2 too: its elements the plan's, a 2D
    // problem's.)
    if (k->group == QLatin1String("physics") && is3D() && k->property(QStringLiteral("order")))
        n.props.insert(QStringLiteral("order"),
                       k->type == QLatin1String("solid") || k->type == QLatin1String("waves25") ? QStringLiteral("2") : QStringLiteral("1"));
    return n;
}

Node* Model::add(const QString& parentTag, Node node, int index, QString* error)
{
    Node* parent = find(parentTag);
    if (!parent) {
        if (error) *error = tr("there is no node %1").arg(parentTag);
        return nullptr;
    }
    // (Added to the model: under the node its optimizations go under.)
    if (parent == &root && node.type == QLatin1String("optimization"))
        if (Node* group = root.child(QStringLiteral("optimizations"))) parent = group;
    if (parent == &root && node.type == QLatin1String("convergence"))
        if (Node* group = root.child(QStringLiteral("convergences"))) parent = group;
    const NodeKind* pk = parent->kind();
    const NodeKind* k = node.kind();
    if (!k) {
        if (error) *error = tr("%1 is not a kind of node").arg(node.type);
        return nullptr;
    }
    if (!pk || !pk->children.contains(node.type)) {
        if (error) *error = tr("a %1 may not go under %2").arg(k->title, parent->name());
        return nullptr;
    }
    // Of the space it goes in: a box a 3D model's, a rectangle a 2D one's
    // (or a 3D Extrude's sketch's).
    if (!(k->spaces & spaceUnder(*parent))) {
        if (error) {
            if (!(k->spaces & Spaces::TwoD)) *error = tr("a %1 is a 3D model's, not a 2D one's").arg(k->title);
            else if (is3D() && parent->type == QLatin1String("geometry") && (k->spaces & Spaces::Plane))
                *error = tr("a %1 is of the plan: in a 3D model it goes in an Extrude's sketch").arg(k->title);
            else *error = tr("a %1 is not a 3D model's (not yet)").arg(k->title);
        }
        return nullptr;
    }
    if (k->unique && parent->child(node.type)) {
        if (error) *error = tr("%1 has a %2 already").arg(parent->name(), k->title);
        return nullptr;
    }
    // Unique tags, the node's and its children's.
    QSet<QString> tags;
    collectTags(root, tags);
    std::function<void(Node&)> retag = [&](Node& n) {
        const NodeKind* nk = n.kind();
        if (n.tag.isEmpty() || tags.contains(n.tag)) {
            const QString prefix = nk && !nk->prefix.isEmpty() ? nk->prefix : QStringLiteral("n");
            QString t = n.tag.isEmpty() ? prefix + QLatin1Char('1') : n.tag;
            for (int i = 1; tags.contains(t); ++i) t = prefix + QString::number(i);
            n.tag = t;
        }
        tags.insert(n.tag);
        for (Node& c : n.children) retag(c);
    };
    retag(node);
    // A geometry object's name, unique among the objects.
    if (k->group == QLatin1String("geometry") && node.type != QLatin1String("form union")) {
        const QStringList names = objectNames();
        if (node.label.isEmpty() || names.contains(node.label)) {
            QString name = node.label.isEmpty() ? node.tag : node.label;
            for (int i = 2; names.contains(name); ++i) name = (node.label.isEmpty() ? node.tag : node.label) + QString::number(i);
            node.label = name;
        }
    }
    // A terminal's name: the next number among its physics' terminals.
    if (k->icon == QLatin1String("terminal") && node.type.endsWith(QLatin1String("/terminal"))
        && !node.props.contains(QStringLiteral("name"))) {
        QStringList used;
        for (const Node& c : parent->children)
            if (c.type == node.type) used << c.text(QStringLiteral("name"));
        int i = 1;
        while (used.contains(QString::number(i))) ++i;
        node.props.insert(QStringLiteral("name"), QString::number(i));
    }
    std::vector<Node>& list = parent->children;
    int at = index < 0 || index > int(list.size()) ? int(list.size()) : index;
    // The tree's order kept: Form Union last of the geometry, the mesh after
    // the physics, the studies before the results, Derived Values last of them.
    const QString last = parent->type == QLatin1String("geometry")    ? QStringLiteral("form union")
                         : parent->type == QLatin1String("component") ? QStringLiteral("mesh")
                         : parent->type == QLatin1String("model")     ? (parent->child(QStringLiteral("optimizations")) ? QStringLiteral("optimizations") : QStringLiteral("results"))
                         : parent->type == QLatin1String("results")   ? QStringLiteral("derived")
                                                                      : QString();
    // (Results: before Derived Values and Export.)
    if (!last.isEmpty())
        for (int i = 0; i < int(list.size()); ++i)
            if (list[std::size_t(i)].type == last && at > i) at = i;
    // A study's sweep before its steps.
    if (node.type == QLatin1String("sweep")) at = 0;
    list.insert(list.begin() + at, std::move(node));
    return &list[std::size_t(at)];
}

bool Model::remove(const QString& tag, QString* error)
{
    int index = -1;
    Node* parent = parentOf(tag, &index);
    if (!parent) {
        if (error) *error = tr("there is no node %1").arg(tag);
        return false;
    }
    const Node& node = parent->children[std::size_t(index)];
    const NodeKind* k = node.kind();
    if ((k && k->fixed) || node.isDefault) {
        if (error) *error = tr("%1 is a part of the model: it may be disabled, not deleted").arg(node.name());
        return false;
    }
    parent->children.erase(parent->children.begin() + index);
    return true;
}

namespace {

void renameIn(QJsonValue& value, const QString& from, const QString& to)
{
    if (value.isObject()) {
        QJsonObject o = value.toObject();
        for (auto it = o.begin(); it != o.end(); ++it) {
            QJsonValue v = it.value();
            renameIn(v, from, to);
            it.value() = v;
        }
        value = o;
    } else if (value.isArray()) {
        QJsonArray a = value.toArray();
        for (int i = 0; i < a.size(); ++i) {
            QJsonValue v = a.at(i);
            if (v.isString() && v.toString() == from) v = to;
            else renameIn(v, from, to);
            a[i] = v;
        }
        value = a;
    }
}

void renameNode(Node& node, const QString& from, const QString& to)
{
    for (const QString& key : {QStringLiteral("selection"), QStringLiteral("input"), QStringLiteral("tools")}) {
        if (!node.props.contains(key)) continue;
        QJsonValue v = node.props.value(key);
        renameIn(v, from, to);
        node.props.insert(key, v);
    }
    for (Node& c : node.children) renameNode(c, from, to);
}

void namesIn(const Node& geometry, const QString& before, QStringList& out)
{
    for (const Node& f : geometry.children) {
        if (!before.isEmpty() && f.tag == before) return;
        // (A process flow's: its regions', by its steps.)
        if (f.type == QLatin1String("process")) {
            for (const QString& name : processObjectNames(f))
                if (!out.contains(name)) out << name;
            continue;
        }
        // (A 3D Extrude's sketch's objects, each a solid of its name, and a
        // Layer Stack's rows; the feature's name all of them.)
        if (f.type == QLatin1String("extrude") || f.type == QLatin1String("stack")) {
            if (!f.label.isEmpty() && !out.contains(f.label)) out << f.label;
            for (const Node& c : f.children) {
                if (!before.isEmpty() && c.tag == before) return;
                if (!c.label.isEmpty() && !out.contains(c.label)) out << c.label;
            }
            for (const QJsonValue& v : f.value(QStringLiteral("stack")).toArray()) {
                const QJsonValue cell = v.toArray().at(0);
                const QString name = cell.isDouble() ? formatNumber(cell.toDouble(), 15) : cell.toString().trimmed();
                if (!name.isEmpty() && !out.contains(name)) out << name;
            }
            continue;
        }
        if (f.type == QLatin1String("form union") || f.label.isEmpty()) continue;
        if (!out.contains(f.label)) out << f.label;
    }
}

} // namespace

void Model::renameObject(const QString& from, const QString& to)
{
    if (from == to || from.isEmpty()) return;
    renameNode(root, from, to);
}

QStringList Model::objectNames(const QString& beforeTag) const
{
    QStringList out;
    namesIn(geometry(), beforeTag, out);
    return out;
}

// ------------------------------------------------------------------ The file

namespace {

/// A child's type as the file writes it under its parent: "terminal"
/// under an electrostatics, not "electrostatics/terminal".
QString shortType(const Node& parent, const QString& type)
{
    const QString prefix = parent.type + QLatin1Char('/');
    if (type.startsWith(prefix)) return type.mid(prefix.size());
    if (parent.type == QLatin1String("mesh") && type.startsWith(QLatin1String("mesh/"))) return type.mid(5);
    return type;
}

QString longType(const QString& parentType, const QString& type)
{
    if (nodeKind(parentType + QLatin1Char('/') + type)) return parentType + QLatin1Char('/') + type;
    return type;
}

QJsonObject nodeObject(const Node& parent, const Node& node, const QString& childKey = QStringLiteral("features"))
{
    QJsonObject o;
    o.insert(QStringLiteral("type"), shortType(parent, node.type));
    o.insert(QStringLiteral("tag"), node.tag);
    if (!node.label.isEmpty()) o.insert(QStringLiteral("label"), node.label);
    if (!node.enabled) o.insert(QStringLiteral("enabled"), false);
    if (node.isDefault) o.insert(QStringLiteral("default"), true);
    if (!node.visibility.isEmpty()) o.insert(QStringLiteral("visibility"), node.visibility);
    for (auto it = node.props.begin(); it != node.props.end(); ++it) o.insert(it.key(), it.value());
    if (!node.children.empty()) {
        QJsonArray children;
        for (const Node& c : node.children) children.append(nodeObject(node, c));
        o.insert(childKey, children);
    }
    return o;
}

const QStringList Reserved = {QStringLiteral("type"), QStringLiteral("tag"), QStringLiteral("label"),
                              QStringLiteral("enabled"), QStringLiteral("default"), QStringLiteral("features"),
                              QStringLiteral("steps"), QStringLiteral("plots"), QStringLiteral("visibility")};

std::optional<Node> nodeFrom(const QString& parentType, const QJsonValue& value, QStringList& problems,
                             const QString& childKey = QStringLiteral("features"), const QString& defaultType = {})
{
    if (!value.isObject()) {
        problems << tr("a node that is not an object");
        return std::nullopt;
    }
    const QJsonObject o = value.toObject();
    Node n;
    n.type = longType(parentType, o.value(QStringLiteral("type")).toString(defaultType));
    // "name" is a geometry object's label too.
    n.tag = o.value(QStringLiteral("tag")).toString();
    n.label = o.value(QStringLiteral("label")).toString();
    n.enabled = o.value(QStringLiteral("enabled")).toBool(true);
    n.isDefault = o.value(QStringLiteral("default")).toBool(false);
    // (Shown, hidden or frame: another word read as shown.)
    const QString visibility = o.value(QStringLiteral("visibility")).toString();
    if (visibility == QLatin1String("hidden") || visibility == QLatin1String("frame") || visibility == QLatin1String("transparent"))
        n.visibility = visibility;
    const NodeKind* k = nodeKind(n.type);
    if (!k) problems << tr("an unknown kind of node, %1 (kept as it is)").arg(n.type);
    if (k && k->group == QLatin1String("geometry") && n.label.isEmpty() && o.contains(QStringLiteral("name")))
        n.label = o.value(QStringLiteral("name")).toString();
    for (auto it = o.begin(); it != o.end(); ++it) {
        if (Reserved.contains(it.key())) continue;
        if (k && k->group == QLatin1String("geometry") && it.key() == QLatin1String("name")) continue;
        n.props.insert(it.key(), it.value());
    }
    for (const QJsonValue& c : o.value(childKey).toArray())
        if (std::optional<Node> child = nodeFrom(n.type, c, problems)) n.children.push_back(*child);
    return n;
}

/// A selection rule in its short form: {"bottom of": [...]} is
/// {"of": [...], "side": "bottom"}.
void normaliseRule(QJsonObject& rule)
{
    for (const char* side : {"bottom", "top", "left", "right"}) {
        const QString key = QString::fromLatin1(side) + QStringLiteral(" of");
        if (rule.contains(key)) {
            rule.insert(QStringLiteral("of"), rule.value(key));
            rule.insert(QStringLiteral("side"), QString::fromLatin1(side));
            rule.remove(key);
        }
    }
}

void normaliseSelections(Node& node)
{
    // "domains"/"boundaries"/"points", a selection's short form.
    for (const char* key : {"domains", "boundaries", "points"}) {
        const QString k = QString::fromLatin1(key);
        if (node.props.contains(k) && node.props.value(k).isObject() && !node.props.contains(QStringLiteral("selection"))) {
            node.props.insert(QStringLiteral("selection"), node.props.value(k));
            node.props.remove(k);
        }
    }
    if (node.props.contains(QStringLiteral("selection"))) {
        QJsonValue v = node.props.value(QStringLiteral("selection"));
        if (v.isArray()) v = QJsonObject{{QStringLiteral("numbers"), v}};   // [1, 2]: those numbers
        else if (v.isString() && v.toString() == QLatin1String("all")) v = QJsonObject{{QStringLiteral("all"), true}};
        QJsonObject rule = v.toObject();
        normaliseRule(rule);
        node.props.insert(QStringLiteral("selection"), rule);
    }
    for (Node& c : node.children) normaliseSelections(c);
}

} // namespace

void Model::normalise(QStringList* notes)
{
    auto ensure = [](Node& parent, const QString& type, int at = -1) -> Node& {
        if (Node* n = parent.child(type)) return *n;
        Node n;
        n.type = type;
        n.tag = type == QLatin1String("component") ? QStringLiteral("comp1") : type;
        auto pos = at < 0 || at > int(parent.children.size()) ? parent.children.end() : parent.children.begin() + at;
        parent.children.insert(pos, n);
        return *parent.child(type);
    };
    Node& defs = ensure(root, QStringLiteral("definitions"), 0);
    ensure(defs, QStringLiteral("parameters"), 0);
    Node& comp = ensure(root, QStringLiteral("component"), 1);
    ensure(comp, QStringLiteral("selections"), 0);
    ensure(comp, QStringLiteral("geometry"), 1);
    ensure(comp, QStringLiteral("materials"), 2);
    // The mesh after the physics.
    if (!comp.child(QStringLiteral("mesh"))) ensure(comp, QStringLiteral("mesh"));
    else {
        auto it = std::find_if(comp.children.begin(), comp.children.end(), [](const Node& n) { return n.type == QLatin1String("mesh"); });
        Node mesh = *it;
        comp.children.erase(it);
        comp.children.push_back(mesh);
    }
    // Form Union last of the geometry.
    {
        Node& geometry = *comp.child(QStringLiteral("geometry"));
        auto it = std::find_if(geometry.children.begin(), geometry.children.end(),
                               [](const Node& n) { return n.type == QLatin1String("form union"); });
        Node fin;
        if (it != geometry.children.end()) {
            fin = *it;
            geometry.children.erase(it);
        } else {
            fin.type = QStringLiteral("form union");
            fin.tag = QStringLiteral("fin");
        }
        geometry.children.push_back(fin);
    }
    // The mesh convergence checks and the optimizations each under their node,
    // after the studies. (A 2D model's: a 3D one has none to offer, and what a
    // file gives it stays where it can be refused.)
    for (const char* kinds : {"convergence", "optimization"}) {
        const QString each = QLatin1String(kinds), all = each + QLatin1Char('s');
        Node group;
        group.type = all;
        group.tag = all;
        const auto isGroup = [&all](const Node& n) { return n.type == all; };
        const auto it = std::find_if(root.children.begin(), root.children.end(), isGroup);
        if (it != root.children.end()) {
            group = *it;
            root.children.erase(it);
        }
        if (is3D()) {
            for (const Node& n : group.children) root.children.push_back(n);
        } else {
            for (auto c = root.children.begin(); c != root.children.end();) {
                if (c->type == each) {
                    group.children.push_back(*c);
                    c = root.children.erase(c);
                } else {
                    ++c;
                }
            }
            root.children.push_back(group);
        }
    }
    // Results after the studies, Derived Values in them.
    {
        auto it = std::find_if(root.children.begin(), root.children.end(), [](const Node& n) { return n.type == QLatin1String("results"); });
        Node results;
        if (it != root.children.end()) {
            results = *it;
            root.children.erase(it);
        } else {
            results.type = QStringLiteral("results");
            results.tag = QStringLiteral("results");
        }
        root.children.push_back(results);
        Node& r = root.children.back();
        // Derived Values, then Export, last of them.
        for (const QString& type : {QStringLiteral("derived"), QStringLiteral("exports")}) {
            auto d = std::find_if(r.children.begin(), r.children.end(), [&](const Node& n) { return n.type == type; });
            Node fixed;
            if (d != r.children.end()) {
                fixed = *d;
                r.children.erase(d);
            } else {
                fixed.type = type;
                fixed.tag = type;
            }
            r.children.push_back(fixed);
        }
    }
    // Every node a tag, each its own.
    QSet<QString> tags;
    std::function<void(Node&)> retag = [&](Node& n) {
        if (n.tag.isEmpty() || tags.contains(n.tag)) {
            const NodeKind* k = n.kind();
            const QString prefix = k && !k->prefix.isEmpty() ? k->prefix : QStringLiteral("n");
            QString t = prefix + QLatin1Char('1');
            for (int i = 1; tags.contains(t); ++i) t = prefix + QString::number(i);
            // (A tag of the file's taken by a node before it - a plot
            // group's the same as a study's: said, with the one it has now.)
            if (notes && !n.tag.isEmpty())
                *notes << tr("%1's tag %2 is another node's already: it is %3 here").arg(n.label.isEmpty() ? n.type : n.label, n.tag, t);
            n.tag = t;
        }
        tags.insert(n.tag);
        for (Node& c : n.children) retag(c);
    };
    retag(root);
    normaliseSelections(root);
    // A physics has its default features (Charge Conservation, Zero
    // Charge...), on all, first: a file written by hand may leave them out.
    for (Node& p : root.child(QStringLiteral("component"))->children) {
        const NodeKind* k = p.kind();
        if (!k || k->group != QLatin1String("physics")) continue;
        int at = 0;
        for (const QString& d : k->defaults) {
            auto it = std::find_if(p.children.begin(), p.children.end(), [&](const Node& c) { return c.type == d && c.isDefault; });
            if (it != p.children.end()) {
                // (The next one made after it: the defaults in their order.)
                at = std::max(at, int(it - p.children.begin()) + 1);
                continue;
            }
            Node c;
            c.type = d;
            const NodeKind* ck = nodeKind(d);
            QString t = (ck ? ck->prefix : QStringLiteral("n")) + QLatin1Char('_') + p.tag;
            for (int i = 2; tags.contains(t); ++i) t = (ck ? ck->prefix : QStringLiteral("n")) + QLatin1Char('_') + p.tag + QString::number(i);
            tags.insert(t);
            c.tag = t;
            c.isDefault = true;
            p.children.insert(p.children.begin() + at++, c);
        }
    }
}

std::optional<Model> Model::fromJson(const QByteArray& json, QString* error)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &parseError);
    if (doc.isNull() || !doc.isObject()) {
        if (error) *error = tr("not a model (JSON: %1)").arg(parseError.errorString());
        return std::nullopt;
    }
    const QJsonObject o = doc.object();
    const QString format = o.value(QStringLiteral("format")).toString();
    if (!format.startsWith(QLatin1String("qucs-s multiphysics"))) {
        if (error) *error = tr("not a Qucs-S multiphysics model: its \"format\" is not \"%1\"").arg(FormatName);
        return std::nullopt;
    }
    Model m;
    m.root.children.clear();
    m.root.label = o.value(QStringLiteral("title")).toString();
    if (o.contains(QStringLiteral("description"))) m.root.props.insert(QStringLiteral("description"), o.value(QStringLiteral("description")));
    QStringList problems;

    Node defs;
    defs.type = QStringLiteral("definitions");
    defs.tag = QStringLiteral("definitions");
    Node params;
    params.type = QStringLiteral("parameters");
    params.tag = QStringLiteral("parameters");
    params.props.insert(QStringLiteral("rows"), o.value(QStringLiteral("parameters")).toArray());
    defs.children.push_back(params);
    for (const QJsonValue& f : o.value(QStringLiteral("functions")).toArray())
        if (std::optional<Node> n = nodeFrom(QStringLiteral("definitions"), f, problems)) defs.children.push_back(*n);
    m.root.children.push_back(defs);

    const QJsonArray components = o.value(QStringLiteral("components")).toArray();
    if (components.size() > 1) problems << tr("only the first of %1 components is read").arg(components.size());
    const QJsonObject c = components.isEmpty() ? QJsonObject() : components.first().toObject();
    Node comp;
    comp.type = QStringLiteral("component");
    comp.tag = c.value(QStringLiteral("tag")).toString(QStringLiteral("comp1"));
    comp.label = c.value(QStringLiteral("label")).toString();
    for (const char* key : {"unit", "thickness"})
        if (c.contains(QString::fromLatin1(key))) comp.props.insert(QString::fromLatin1(key), c.value(QString::fromLatin1(key)));
    // A 3D model's format says so ("qucs-s multiphysics 3d 1"), and its space.
    const bool format3D = format.startsWith(QLatin1String("qucs-s multiphysics 3d"));
    if (c.contains(QStringLiteral("space"))) {
        // "2D", or about an axis: "axisymmetric" ("2D axisymmetric", "2Daxi"),
        // or "3D".
        const QString space = c.value(QStringLiteral("space")).toString().trimmed().toLower();
        if (space.contains(QLatin1String("axi"))) comp.props.insert(QStringLiteral("space"), QStringLiteral("axisymmetric"));
        else if (space == QLatin1String("3d")) comp.props.insert(QStringLiteral("space"), QStringLiteral("3D"));
        else if (space != QLatin1String("2d")) problems << tr("the space %1 is not built: 2D, 2D axisymmetric and 3D are").arg(space);
    }
    if (format3D && comp.props.value(QStringLiteral("space")).toString() != QLatin1String("3D")) {
        if (c.contains(QStringLiteral("space")))
            problems << tr("its format is a 3D model's and its space %1: read as 3D").arg(c.value(QStringLiteral("space")).toString());
        comp.props.insert(QStringLiteral("space"), QStringLiteral("3D"));
    }
    Node selections;
    selections.type = QStringLiteral("selections");
    selections.tag = QStringLiteral("selections");
    for (const QJsonValue& s : c.value(QStringLiteral("selections")).toArray())
        if (std::optional<Node> n = nodeFrom(QStringLiteral("selections"), s, problems, QStringLiteral("features"), QStringLiteral("selection"))) {
            selections.children.push_back(*n);
        }
    comp.children.push_back(selections);
    Node geometry;
    geometry.type = QStringLiteral("geometry");
    geometry.tag = QStringLiteral("geom1");
    for (const QJsonValue& g : c.value(QStringLiteral("geometry")).toArray())
        if (std::optional<Node> n = nodeFrom(QStringLiteral("geometry"), g, problems)) geometry.children.push_back(*n);
    comp.children.push_back(geometry);
    Node materials;
    materials.type = QStringLiteral("materials");
    materials.tag = QStringLiteral("materials");
    for (const QJsonValue& mat : c.value(QStringLiteral("materials")).toArray())
        if (std::optional<Node> n = nodeFrom(QStringLiteral("materials"), mat, problems, QStringLiteral("features"), QStringLiteral("material"))) {
            // {"material": "FR-4"} names its library entry (and the node).
            if (n->props.contains(QStringLiteral("material")) && !n->props.contains(QStringLiteral("library"))) {
                n->props.insert(QStringLiteral("library"), n->props.value(QStringLiteral("material")));
                n->props.remove(QStringLiteral("material"));
            }
            if (n->label.isEmpty()) n->label = n->props.value(QStringLiteral("library")).toString();
            materials.children.push_back(*n);
        }
    comp.children.push_back(materials);
    for (const QJsonValue& ph : c.value(QStringLiteral("physics")).toArray())
        if (std::optional<Node> n = nodeFrom(QStringLiteral("component"), ph, problems)) comp.children.push_back(*n);
    Node mesh;
    mesh.type = QStringLiteral("mesh");
    mesh.tag = QStringLiteral("mesh1");
    {
        const QJsonObject mo = c.value(QStringLiteral("mesh")).toObject();
        for (auto it = mo.begin(); it != mo.end(); ++it)
            if (!Reserved.contains(it.key())) mesh.props.insert(it.key(), it.value());
        if (mo.contains(QStringLiteral("tag"))) mesh.tag = mo.value(QStringLiteral("tag")).toString();
        for (const QJsonValue& f : mo.value(QStringLiteral("features")).toArray())
            if (std::optional<Node> n = nodeFrom(QStringLiteral("mesh"), f, problems)) mesh.children.push_back(*n);
    }
    comp.children.push_back(mesh);
    m.root.children.push_back(comp);

    for (const QJsonValue& s : o.value(QStringLiteral("studies")).toArray()) {
        std::optional<Node> n = nodeFrom(QStringLiteral("model"), s, problems, QStringLiteral("steps"), QStringLiteral("study"));
        if (!n) continue;
        m.root.children.push_back(*n);
    }
    for (const QJsonValue& s : o.value(QStringLiteral("optimizations")).toArray()) {
        std::optional<Node> n = nodeFrom(QStringLiteral("model"), s, problems, QStringLiteral("features"), QStringLiteral("optimization"));
        if (!n) continue;
        m.root.children.push_back(*n);
    }
    for (const QJsonValue& s : o.value(QStringLiteral("convergences")).toArray()) {
        std::optional<Node> n = nodeFrom(QStringLiteral("model"), s, problems, QStringLiteral("features"), QStringLiteral("convergence"));
        if (!n) continue;
        m.root.children.push_back(*n);
    }
    Node results;
    results.type = QStringLiteral("results");
    results.tag = QStringLiteral("results");
    const QJsonObject ro = o.value(QStringLiteral("results")).toObject();
    for (const QJsonValue& p : ro.value(QStringLiteral("plots")).toArray()) {
        std::optional<Node> n = nodeFrom(QStringLiteral("results"), p, problems, QStringLiteral("plots"), QStringLiteral("plotgroup"));
        if (!n) continue;
        results.children.push_back(*n);
    }
    Node derived;
    derived.type = QStringLiteral("derived");
    derived.tag = QStringLiteral("derived");
    for (const QJsonValue& d : ro.value(QStringLiteral("derived")).toArray())
        if (std::optional<Node> n = nodeFrom(QStringLiteral("derived"), d, problems)) derived.children.push_back(*n);
    results.children.push_back(derived);
    Node exports;
    exports.type = QStringLiteral("exports");
    exports.tag = QStringLiteral("exports");
    for (const QJsonValue& e : ro.value(QStringLiteral("exports")).toArray())
        if (std::optional<Node> n = nodeFrom(QStringLiteral("exports"), e, problems)) exports.children.push_back(*n);
    results.children.push_back(exports);
    m.root.children.push_back(results);

    m.normalise(&problems);
    // A 3D model's physics without an order: order 1 (a solid's and a 2.5D
    // solve's 2), as one made in it.
    if (m.is3D())
        for (Node& c : m.component().children)
            if (c.kind() && c.kind()->group == QLatin1String("physics") && c.kind()->property(QStringLiteral("order"))
                && !c.props.contains(QStringLiteral("order")))
                c.props.insert(QStringLiteral("order"), c.type == QLatin1String("solid") || c.type == QLatin1String("waves25")
                                                            ? QStringLiteral("2")
                                                            : QStringLiteral("1"));
    if (error) *error = problems.join(QLatin1String("; "));
    return m;
}

namespace {

/// \a node (a node as toObject() writes it) without its colour, nor its
/// children's (a 3D Extrude's sketch: nodes in a list of its).
QJsonObject withoutColor(QJsonObject node)
{
    node.remove(QStringLiteral("color"));
    for (auto it = node.begin(); it != node.end(); ++it) {
        if (!it.value().isArray()) continue;
        QJsonArray list = it.value().toArray();
        bool nodes = false;
        for (int i = 0; i < list.size(); ++i)
            if (list.at(i).isObject() && list.at(i).toObject().contains(QStringLiteral("type"))) {
                list.replace(i, withoutColor(list.at(i).toObject()));
                nodes = true;
            }
        if (nodes) it.value() = list;
    }
    return node;
}

} // namespace

QJsonArray Model::withoutAppearance(const QJsonArray& components)
{
    QJsonArray out;
    for (const QJsonValue& v : components) {
        QJsonObject c = v.toObject();
        for (const char* section : {"geometry", "materials"}) {
            if (!c.contains(QLatin1String(section))) continue;
            QJsonArray items = c.value(QLatin1String(section)).toArray();
            for (int i = 0; i < items.size(); ++i) items.replace(i, withoutColor(items.at(i).toObject()));
            c.insert(QLatin1String(section), items);
        }
        out.append(c);
    }
    return out;
}

QJsonObject Model::toObject() const
{
    QJsonObject o;
    o.insert(QStringLiteral("format"), is3D() ? FormatName3D : FormatName);
    if (!root.label.isEmpty()) o.insert(QStringLiteral("title"), root.label);
    if (root.props.contains(QStringLiteral("description")))
        o.insert(QStringLiteral("description"), root.props.value(QStringLiteral("description")));
    const Node* defs = root.child(QStringLiteral("definitions"));
    o.insert(QStringLiteral("parameters"), defs->child(QStringLiteral("parameters"))->value(QStringLiteral("rows")).toArray());
    QJsonArray functions;
    for (const Node& f : defs->children)
        if (f.type != QLatin1String("parameters")) functions.append(nodeObject(*defs, f));
    if (!functions.isEmpty()) o.insert(QStringLiteral("functions"), functions);

    const Node& comp = component();
    QJsonObject c;
    c.insert(QStringLiteral("tag"), comp.tag);
    if (!comp.label.isEmpty()) c.insert(QStringLiteral("label"), comp.label);
    c.insert(QStringLiteral("space"), QStringLiteral("2D"));
    for (auto it = comp.props.begin(); it != comp.props.end(); ++it) c.insert(it.key(), it.value());
    if (!c.contains(QStringLiteral("unit"))) c.insert(QStringLiteral("unit"), comp.text(QStringLiteral("unit")));
    QJsonArray selections, geometry, materials, physics;
    for (const Node& s : comp.child(QStringLiteral("selections"))->children)
        selections.append(nodeObject(*comp.child(QStringLiteral("selections")), s));
    for (const Node& g : this->geometry().children) geometry.append(nodeObject(this->geometry(), g));
    for (const Node& mat : this->materials().children) materials.append(nodeObject(this->materials(), mat));
    for (const Node& ph : comp.children)
        if (physicsTypes().contains(ph.type) || (!ph.kind() && ph.type != QLatin1String("mesh"))) physics.append(nodeObject(comp, ph));
    if (!selections.isEmpty()) c.insert(QStringLiteral("selections"), selections);
    c.insert(QStringLiteral("geometry"), geometry);
    c.insert(QStringLiteral("materials"), materials);
    c.insert(QStringLiteral("physics"), physics);
    {
        const Node& m = mesh();
        QJsonObject mo;
        mo.insert(QStringLiteral("tag"), m.tag);
        for (auto it = m.props.begin(); it != m.props.end(); ++it) mo.insert(it.key(), it.value());
        QJsonArray features;
        for (const Node& f : m.children) features.append(nodeObject(m, f));
        if (!features.isEmpty()) mo.insert(QStringLiteral("features"), features);
        c.insert(QStringLiteral("mesh"), mo);
    }
    o.insert(QStringLiteral("components"), QJsonArray{c});

    QJsonArray studies;
    for (const Node& s : root.children)
        if (s.type == QLatin1String("study")) studies.append(nodeObject(root, s, QStringLiteral("steps")));
    o.insert(QStringLiteral("studies"), studies);
    // (Only where there is one: a model without any writes what it wrote before.)
    QJsonArray optimizations;
    for (const Node& s : root.children) {
        if (s.type == QLatin1String("optimization")) optimizations.append(nodeObject(root, s));
        if (s.type == QLatin1String("optimizations"))
            for (const Node& c : s.children) optimizations.append(nodeObject(root, c));
    }
    if (!optimizations.isEmpty()) o.insert(QStringLiteral("optimizations"), optimizations);
    // (As theirs: written only where there is one.)
    QJsonArray convergences;
    for (const Node& s : root.children) {
        if (s.type == QLatin1String("convergence")) convergences.append(nodeObject(root, s));
        if (s.type == QLatin1String("convergences"))
            for (const Node& c : s.children) convergences.append(nodeObject(root, c));
    }
    if (!convergences.isEmpty()) o.insert(QStringLiteral("convergences"), convergences);
    QJsonObject r;
    QJsonArray plots, derived, exports;
    for (const Node& p : results().children) {
        if (p.type == QLatin1String("derived")) {
            for (const Node& d : p.children) derived.append(nodeObject(p, d));
        } else if (p.type == QLatin1String("exports")) {
            for (const Node& e : p.children) exports.append(nodeObject(p, e));
        } else {
            plots.append(nodeObject(results(), p, QStringLiteral("plots")));
        }
    }
    r.insert(QStringLiteral("plots"), plots);
    r.insert(QStringLiteral("derived"), derived);
    if (!exports.isEmpty()) r.insert(QStringLiteral("exports"), exports);
    o.insert(QStringLiteral("results"), r);
    return o;
}

QByteArray Model::toJson() const
{
    return QJsonDocument(toObject()).toJson(QJsonDocument::Indented);
}

// ------------------------------------------------------------------ Parameters

std::shared_ptr<ParameterScope> evaluateParameters(const Model& model, const QHash<QString, QString>& overrides)
{
    auto ps = std::make_shared<ParameterScope>();
    // The functions first: a parameter may use one.
    const Node* defs = model.root.child(QStringLiteral("definitions"));
    for (const Node& f : defs->children) {
        if (!f.enabled) continue;
        const QString name = f.text(QStringLiteral("name")).trimmed();
        if (f.type == QLatin1String("analytic")) {
            Scope::Function fn;
            for (const QString& a : f.text(QStringLiteral("arguments")).split(QLatin1Char(','), Qt::SkipEmptyParts)) fn.arguments << a.trimmed();
            const QStringList units = f.text(QStringLiteral("argunits")).split(QLatin1Char(','));
            for (int i = 0; i < fn.arguments.size(); ++i) {
                const std::optional<Unit> u = parseUnit(i < units.size() ? units[i].trimmed() : QString());
                fn.argumentDims << (u ? u->dim : Dim());
            }
            fn.body = f.text(QStringLiteral("expression"));
            const std::optional<Unit> u = parseUnit(f.text(QStringLiteral("unit")));
            fn.dim = u ? u->dim : Dim();
            ps->scope.setFunction(name, fn);
        } else if (f.type == QLatin1String("interpolation") && f.text(QStringLiteral("dimension")) == QLatin1String("2")) {
            // Its grid: the x's and y's of its rows, each pair's value.
            auto table = std::make_shared<Expression::Table>();
            const QStringList units = f.text(QStringLiteral("argunit")).split(QLatin1Char(','));
            const std::optional<Unit> xu = parseUnit(units.value(0).trimmed()), vu = parseUnit(units.value(1).trimmed());
            const std::optional<Unit> fu = parseUnit(f.text(QStringLiteral("unit")));
            auto number = [](const QJsonValue& v) { return v.isDouble() ? v.toDouble() : v.toString().toDouble(); };
            std::map<std::pair<double, double>, double> at;
            std::set<double> xs, ys;
            for (const QJsonValue& row : f.value(QStringLiteral("grid")).toArray()) {
                const QJsonArray r = row.toArray();
                if (r.size() < 3) continue;
                const double x = number(r.at(0)) * (xu ? xu->scale : 1) + (xu ? xu->offset : 0);
                const double y = number(r.at(1)) * (vu ? vu->scale : 1) + (vu ? vu->offset : 0);
                at[{x, y}] = number(r.at(2)) * (fu ? fu->scale : 1) + (fu ? fu->offset : 0);
                xs.insert(x);
                ys.insert(y);
            }
            table->x.assign(xs.begin(), xs.end());
            table->grid.assign(ys.begin(), ys.end());
            if (table->x.empty() || at.size() != xs.size() * ys.size()) {
                ps->errors.insert(name, tr("%1: its table is not a grid of every x with every y (%2 points for %3 x %4)")
                                            .arg(name)
                                            .arg(at.size())
                                            .arg(xs.size())
                                            .arg(ys.size()));
                continue;
            }
            for (double x : table->x)
                for (double y : table->grid) table->z.push_back(at.at({x, y}));
            Scope::Function fn;
            fn.arguments << QStringLiteral("x") << QStringLiteral("y");
            fn.argumentDims << (xu ? xu->dim : Dim()) << (vu ? vu->dim : Dim());
            fn.table = table;
            fn.dim = fu ? fu->dim : Dim();
            ps->scope.setFunction(name, fn);
        } else if (f.type == QLatin1String("interpolation") && f.text(QStringLiteral("dimension")) == QLatin1String("3")) {
            // Its grid: the x's, y's and z's of its rows, each triple's value.
            auto table = std::make_shared<Expression::Table>();
            const QStringList units = f.text(QStringLiteral("argunit")).split(QLatin1Char(','));
            std::optional<Unit> au[3];
            for (int k = 0; k < 3; ++k) au[k] = parseUnit(units.value(k).trimmed());
            const std::optional<Unit> fu = parseUnit(f.text(QStringLiteral("unit")));
            auto number = [](const QJsonValue& v) { return v.isDouble() ? v.toDouble() : v.toString().toDouble(); };
            std::map<std::array<double, 3>, double> at;
            std::set<double> axis[3];
            for (const QJsonValue& row : f.value(QStringLiteral("grid3")).toArray()) {
                const QJsonArray r = row.toArray();
                if (r.size() < 4) continue;
                std::array<double, 3> c;
                for (int k = 0; k < 3; ++k) {
                    c[std::size_t(k)] = number(r.at(k)) * (au[k] ? au[k]->scale : 1) + (au[k] ? au[k]->offset : 0);
                    axis[k].insert(c[std::size_t(k)]);
                }
                at[c] = number(r.at(3)) * (fu ? fu->scale : 1) + (fu ? fu->offset : 0);
            }
            table->x.assign(axis[0].begin(), axis[0].end());
            table->grid.assign(axis[1].begin(), axis[1].end());
            table->grid3.assign(axis[2].begin(), axis[2].end());
            if (table->x.empty() || at.size() != axis[0].size() * axis[1].size() * axis[2].size()) {
                ps->errors.insert(name, tr("%1: its table is not a grid of every x with every y and every z (%2 points for %3 x %4 x %5)")
                                            .arg(name)
                                            .arg(at.size())
                                            .arg(axis[0].size())
                                            .arg(axis[1].size())
                                            .arg(axis[2].size()));
                continue;
            }
            for (double x : table->x)
                for (double y : table->grid)
                    for (double z : table->grid3) table->z.push_back(at.at({x, y, z}));
            Scope::Function fn;
            fn.arguments << QStringLiteral("x") << QStringLiteral("y") << QStringLiteral("z");
            for (int k = 0; k < 3; ++k) fn.argumentDims << (au[k] ? au[k]->dim : Dim());
            fn.table = table;
            fn.dim = fu ? fu->dim : Dim();
            ps->scope.setFunction(name, fn);
        } else if (f.type == QLatin1String("interpolation")) {
            auto table = std::make_shared<Expression::Table>();
            const std::optional<Unit> xu = parseUnit(f.text(QStringLiteral("argunit")));
            const std::optional<Unit> yu = parseUnit(f.text(QStringLiteral("unit")));
            std::vector<std::pair<double, double>> points;
            for (const QJsonValue& row : f.value(QStringLiteral("data")).toArray()) {
                const QJsonArray r = row.toArray();
                if (r.size() < 2) continue;
                auto number = [](const QJsonValue& v) { return v.isDouble() ? v.toDouble() : v.toString().toDouble(); };
                points.emplace_back(number(r.at(0)) * (xu ? xu->scale : 1) + (xu ? xu->offset : 0),
                                    number(r.at(1)) * (yu ? yu->scale : 1) + (yu ? yu->offset : 0));
            }
            std::sort(points.begin(), points.end());
            for (const auto& p : points) {
                table->x.push_back(p.first);
                table->y.push_back(p.second);
            }
            Scope::Function fn;
            fn.arguments << QStringLiteral("x");
            fn.argumentDims << (xu ? xu->dim : Dim());
            fn.table = table;
            fn.dim = yu ? yu->dim : Dim();
            ps->scope.setFunction(name, fn);
        }
    }
    evaluateParameterRows(*ps, model.parameters(), overrides);
    return ps;
}

std::shared_ptr<ParameterScope> evaluateParameters(const QList<Model::Parameter>& parameters, const QHash<QString, QString>& overrides)
{
    auto ps = std::make_shared<ParameterScope>();
    evaluateParameterRows(*ps, parameters, overrides);
    return ps;
}

void evaluateParameterRows(ParameterScope& scope, const QList<Model::Parameter>& parameters, const QHash<QString, QString>& overrides)
{
    ParameterScope* ps = &scope;
    static const QRegularExpression identifier(QStringLiteral("^[A-Za-z_][A-Za-z0-9_]*$"));
    for (const Model::Parameter& p : parameters) {
        const QString name = p.name.trimmed();
        if (name.isEmpty()) continue;
        if (!identifier.match(name).hasMatch()) {
            ps->errors.insert(name, tr("'%1' is not a name: letters, digits and _, not a digit first").arg(name));
            continue;
        }
        const QString text = overrides.contains(name) ? overrides.value(name) : p.expression;
        const Expression e = Expression::compile(text, ps->scope);
        if (!e.isValid()) {
            ps->errors.insert(name, e.error());
            continue;
        }
        if (!e.isConstant()) {
            ps->errors.insert(name, tr("a parameter must be a constant"));
            continue;
        }
        if (!e.warnings().isEmpty()) ps->warnings.insert(name, e.warnings().join(QLatin1String("; ")));
        ps->scope.setConstant(name, e.constant(), e.dim());
        ps->values.insert(name, e.constant());
        ps->dims.insert(name, e.dim());
    }
}

} // namespace qucs_s::fem
