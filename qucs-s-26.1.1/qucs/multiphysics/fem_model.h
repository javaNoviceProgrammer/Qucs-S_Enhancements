/*
 * fem_model.h - a multiphysics model as a model builder has it: a
 *               tree that is also the order of work - parameters, a
 *               component's geometry, materials, physics and mesh, studies,
 *               results - each node of a kind that says what it holds; read
 *               from and written to a .qfem file (JSON)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_FEM_MODEL_H
#define QUCS_FEM_MODEL_H

#include "fem_expr.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QString>
#include <QStringList>

#include <optional>
#include <vector>

namespace qucs_s::fem {

/// What a selection picks: domains, boundaries or points - and in a 3D model
/// edges, where a boundary is a face.
enum class Level { None, Domain, Boundary, Point, Edge };
QString levelName(Level level);   // "domain", "boundary", "point", "edge"
/// Their plural, where a message speaks of more than one: an "s" added to
/// levelName() made "boundarys".
QString levelNames(Level level);   // "domains", "boundaries", "points", "edges"
Level levelOf(const QString& name);

/// The spaces a model is of, and those a node kind (a choice) applies in, as
/// a mask: a 2D model's plane, a 2D axisymmetric one's, a 3D model's.
namespace Spaces {
enum : unsigned { Plane = 1, Axisymmetric = 2, ThreeD = 4, TwoD = Plane | Axisymmetric, All = Plane | Axisymmetric | ThreeD };
}

/// One of a node kind's properties: what it is, how it is entered.
struct PropertyDef {
    enum Kind {
        Expression,   ///< a value: an expression of the parameters (or, where said, of x, y, the fields)
        Pair,         ///< two expressions: a point or a size, x and y
        Text,         ///< a name, a text
        Choice,       ///< one of choices
        Bool,
        Integer,
        Selection,    ///< domains, boundaries or points: a rule or numbers (selection level)
        Objects,      ///< geometry objects by name
        Points,       ///< a polygon's corners: pairs of expressions
        Physics,      ///< physics interfaces by tag
        Study,        ///< a study by tag
        Rows,         ///< a table (the parameters: name, expression, description; others: columns as choiceLabels)
        Terminal,     ///< a terminal of a physics, by its name
        File,         ///< a file, relative to the model's folder
        Instant,      ///< a time of a solution's (s; empty: the last)
        SweepPoint,   ///< a point of a study's sweep, from 1 (0: the last)
        Dataset,      ///< a cut line or cut point of the results, by tag
        Reference,    ///< a node of the kinds in choices, by tag (a Line Parameters node)
        Color,        ///< a colour the view draws it in: "#rrggbb" or a name; empty, the default
    };
    QString key;
    QString label;
    Kind kind = Expression;
    /// An expression's unit: "length" for the geometry's (its unit, mm...),
    /// else SI ("V", "W/(m*K)"); empty: a number.
    QString unit;
    QJsonValue defaultValue;
    QStringList choices;        // as written in the file
    QStringList choiceLabels;   // as shown (a table's: its columns)
    Level level = Level::None;  // a Selection's, when the kind's own is not meant
    QString tooltip;
    /// Shown only when another property is so: "key=value" (or "key!=value";
    /// alternatives split by |, conditions that all hold by &).
    QString showIf;
    /// An expression evaluated where the physics are: of x, y and fields.
    bool spatial = false;
    /// A Choice that takes a value of its unit in its place too (Absorption
    /// per: a length) - its step reads and checks it.
    bool orValue = false;
    /// A table's (Rows) columns, by column, that are one of these (empty: free
    /// text): a combo box in its cell, "@parameters" the model's parameters,
    /// "@studies" its studies.
    QList<QStringList> columnChoices;
    /// By choice, the spaces it is offered in (empty: every choice in every
    /// space) - a selection's edges, a 3D model's.
    QList<unsigned> choiceSpaces;
    /// The spaces it is shown and read in (Spaces): a Stationary step's
    /// adaptive refinement is the plane's, not a 3D model's.
    unsigned spaces = Spaces::All;

    Dim dim() const;
    /// Whether choice \a index is offered in \a space (Spaces).
    bool choiceIn(int index, unsigned space) const;
};

/// A kind of node: a rectangle, a material, a terminal, a surface plot.
struct NodeKind {
    QString type;               ///< as the file writes it: "rectangle"
    QString title;              ///< as the tree shows it: "Rectangle"
    QString group;              ///< what adds it: "geometry", "material", "es", "plot"...
    QString icon;               ///< a glyph's name (multiphysicspanel.cpp)
    Level selection = Level::None;   ///< what its selection picks ("selection" property)
    QList<PropertyDef> properties;
    QStringList children;       ///< the kinds that may be added under it
    QStringList defaults;       ///< the children a new one comes with
    bool fixed = false;         ///< a part of the tree itself: not deleted, not copied
    bool unique = false;        ///< one at most under its parent
    QString prefix;             ///< of its tags: "r" for r1, r2...
    QString help;
    /// The spaces it applies in (Spaces): a rectangle a 2D model's (and a 3D
    /// Extrude's sketch's), a box a 3D model's, a material each one's.
    unsigned spaces = Spaces::TwoD;

    const PropertyDef* property(const QString& key) const;
};

/// The node kinds, by type; null for one unknown.
const NodeKind* nodeKind(const QString& type);
QList<const NodeKind*> nodeKinds();
struct Node;
/// The kinds that may go under \a parent in \a space (Spaces): its kind's
/// children that apply there.
QStringList childKinds(const Node& parent, unsigned space);
/// The physics interfaces' kinds, and the defaults of their tags.
QStringList physicsTypes();

/*!
 * A node of a model: its kind, a tag that names it in the model ("es",
 * "r1"), a label the user gives it (a geometry object's name: "trace"),
 * whether it is enabled, the properties set (those not set are their
 * kind's defaults), its children.
 */
struct Node {
    QString type;
    QString tag;
    QString label;
    bool enabled = true;
    bool isDefault = false;   ///< made with its parent, not deleted (Zero Charge...)
    /// How a 3D view draws what it makes (a solid's feature, a material's
    /// domains): empty shown, "hidden" not drawn, "frame" its edges alone,
    /// "transparent" its faces see-through.
    /// The view's alone: no geometry, mesh or solve reads it. Written as
    /// "visibility" where not shown.
    QString visibility;
    QJsonObject props;
    std::vector<Node> children;

    const NodeKind* kind() const { return nodeKind(type); }
    /// The label, else the kind's title (and its tag's number).
    QString name() const;
    /// A property's value, or its default.
    QJsonValue value(const QString& key) const;
    QString text(const QString& key) const;
    /// A flag as such: true, 1 (as a text or a number, any but 0); not one
    /// given as an expression of the parameters - flagIn() reads that.
    bool flag(const QString& key) const;
    int integer(const QString& key) const;
    /// A Pair's two texts.
    QStringList pair(const QString& key) const;
    QStringList list(const QString& key) const;
    /// The selection (rule or numbers).
    QJsonObject selection() const { return value(QStringLiteral("selection")).toObject(); }

    Node* find(const QString& tag);
    const Node* find(const QString& tag) const;
    /// The child of type \a type (the first), or null.
    Node* child(const QString& type);
    const Node* child(const QString& type) const;
};

/// Whether property \a p is shown on \a node, by its showIf
/// ("kind=impedance"; alternatives split by |, conditions that all hold by
/// &). \a kind is the node's own kind, handed in rather than read from the
/// node, because a value the node has not set is its kind's default - and
/// an RF 2.5D node's kinds live in a table of their own (rf25/rf25_model.h),
/// which Node::kind() does not read.
bool propertyVisible(const Node& node, const PropertyDef& p, const NodeKind* kind);

/*!
 * A model: a tree rooted in a node of kind "model" - Global Definitions
 * (parameters, functions), a component (definitions, geometry, materials,
 * physics, mesh), studies, results. Read from and written to JSON:
 *
 *     {"format": "qucs-s multiphysics 1",
 *      "parameters": [{"name": "w", "expression": "3[mm]"}],
 *      "components": [{"unit": "mm", "geometry": [...], "materials": [...],
 *                      "physics": [...], "mesh": {...}}],
 *      "studies": [...], "results": {"plots": [...], "derived": [...]}}
 */
class Model
{
public:
    Model();
    /// A new model: the tree's parts, a study, empty.
    static Model blank();
    /// A new 3D model (a .qfem3d's): the tree's parts, its component's space
    /// 3D; no study (none solves in 3D yet).
    static Model blank3d();
    static std::optional<Model> fromJson(const QByteArray& json, QString* error = nullptr);
    QByteArray toJson() const;
    QJsonObject toObject() const;
    /// \a components (as toObject() writes them) without what only says how
    /// they are drawn - a geometry object's and a material's colour -: what a
    /// built geometry, a mesh, a solution or a run is of. A colour changed
    /// leaves them as they are.
    static QJsonArray withoutAppearance(const QJsonArray& components);

    Node root;

    Node& definitions();
    Node& component();
    const Node& component() const;
    Node& geometry() { return *component().child(QStringLiteral("geometry")); }
    const Node& geometry() const { return *component().child(QStringLiteral("geometry")); }
    Node& materials() { return *component().child(QStringLiteral("materials")); }
    const Node& materials() const { return *component().child(QStringLiteral("materials")); }
    Node& mesh() { return *component().child(QStringLiteral("mesh")); }
    const Node& mesh() const { return *component().child(QStringLiteral("mesh")); }
    Node& results();
    const Node& results() const;
    /// The parameters, in order: name, expression, description.
    struct Parameter {
        QString name, expression, description;
    };
    QList<Parameter> parameters() const;
    void setParameters(const QList<Parameter>& parameters);
    /// The physics interfaces of the component.
    std::vector<const Node*> physics() const;
    /// About an axis (2D axisymmetric): x is r, y is z.
    bool axisymmetric() const { return component().text(QStringLiteral("space")) == QLatin1String("axisymmetric"); }
    /// A 3D model's: its component's space 3D (a .qfem3d, "qucs-s multiphysics 3d 1").
    bool is3D() const { return component().text(QStringLiteral("space")) == QLatin1String("3D"); }
    /// Its space (Spaces::Plane, Axisymmetric or ThreeD).
    unsigned space() const;
    /// The space of the nodes under \a parent: the model's - a 2D one under a
    /// 3D Extrude, its sketch.
    unsigned spaceUnder(const Node& parent) const;
    std::vector<const Node*> studies() const;

    Node* find(const QString& tag);
    const Node* find(const QString& tag) const;
    /// The parent of the node \a tag, and its index there.
    Node* parentOf(const QString& tag, int* index = nullptr);
    /// A tag no node has yet: \a prefix and a number.
    QString newTag(const QString& prefix) const;
    /// A node of kind \a type as one is added: a tag, defaults, its default
    /// children. A geometry object a name of its own.
    Node make(const QString& type) const;
    /// Adds \a node under \a parentTag (at \a index, -1: the end); its tag
    /// (that of each child too) made unique. The node added, or null when
    /// it may not go there.
    Node* add(const QString& parentTag, Node node, int index = -1, QString* error = nullptr);
    bool remove(const QString& tag, QString* error = nullptr);
    /// A geometry object renamed and every rule that names it.
    void renameObject(const QString& from, const QString& to);
    /// The geometry objects' names defined before the feature \a tag (all
    /// of them: an empty tag).
    QStringList objectNames(const QString& beforeTag = {}) const;

    /// Where it was read from, for messages.
    QString fileName;

private:
    /// Its default nodes, tags each its own (one taken, said in \a notes),
    /// selections in one form, each physics' default features.
    void normalise(QStringList* notes = nullptr);
};

/// The scope of a model's parameters (and functions), on the built-in
/// constants: each parameter evaluated in turn, an error said in \a errors
/// (by name).
struct ParameterScope {
    Scope scope{&Scope::builtins()};
    QHash<QString, QString> errors;
    QHash<QString, QString> warnings;
    QHash<QString, double> values;
    QHash<QString, Dim> dims;
};
std::shared_ptr<ParameterScope> evaluateParameters(const Model& model, const QHash<QString, QString>& overrides = {});
/// \a parameters evaluated in order into \a ps, after what its scope holds
/// already (a model's functions): each a constant, or an error by its name.
/// \a overrides in place of the expressions they name.
void evaluateParameterRows(ParameterScope& ps, const QList<Model::Parameter>& parameters, const QHash<QString, QString>& overrides = {});
/// \a parameters alone evaluated (a model of another kind - RF 2.5D's - has
/// the same rows and no functions).
std::shared_ptr<ParameterScope> evaluateParameters(const QList<Model::Parameter>& parameters, const QHash<QString, QString>& overrides = {});

/// Whether \a text is a flag as such: true, false (in any case), 1, 0, or
/// none.
bool flagWord(const QString& text);
/// \a node's flag \a key read in \a scope: a flag as such (Node::flag), else
/// an expression of the parameters, true where not 0 ("ex", "ex > 0"). One
/// that is not a constant there is false, and \a error says why (its key and
/// text, not the node's name).
bool flagIn(const Node& node, const QString& key, const Scope& scope, QString* error = nullptr);
/// Whether \a node (or a child) has a flag given as an expression - of the
/// enabled nodes alone, of the study \a study's alone (empty: every study's),
/// and with \a results the results' too.
bool hasExpressionFlags(const Node& node, const QString& study = {}, bool results = true);
/// \a node's flags given as expressions (the same nodes) read in \a scope,
/// each set to true or false; one that is not a constant there said in
/// \a errors, the node named.
void readExpressionFlags(Node& node, const Scope& scope, const QString& study, bool results, QStringList* errors);

} // namespace qucs_s::fem

#endif // QUCS_FEM_MODEL_H
