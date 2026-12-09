/*
 * rf25_model.h - an RF 2.5D model: the tree, its kinds, and the stack read
 *                out of it
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * The document, the stack and the layout, with no solver. The nodes are the
 * same objects the multiphysics model uses (multiphysics/fem_model.h: a
 * kind, its properties with their units and defaults, what it may hold),
 * so the panel, the undo, the file and the tests work the same way - but
 * the kinds are this model's own, in a table of its own, so nothing of the
 * multiphysics tree offers them or is offered them.
 */
#ifndef QUCS_RF25_MODEL_H
#define QUCS_RF25_MODEL_H

#include "multiphysics/fem_model.h"

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QRectF>
#include <QString>
#include <QStringList>

#include <complex>

#include <optional>

namespace qucs_s::rf25 {

using fem::Node;
using fem::NodeKind;
using fem::PropertyDef;

/// The kinds of an RF 2.5D tree, by type ("rf_metal"); null for one this
/// build does not know. The types all begin "rf_", so they never collide
/// with the multiphysics kinds.
const NodeKind* nodeKind(const QString& type);
QList<const NodeKind*> nodeKinds();
/// The kind of \a node, from this table (Node::kind() reads the
/// multiphysics one and is not used here).
const NodeKind* kindOf(const Node& node);

/// A node's property as it stands, its kind's default where it has none of
/// its own, and the same read as a text, a flag or a whole number. The
/// node's own Node::value() and its fellows read the multiphysics table,
/// which has not these kinds, and answer nothing for every one of their
/// properties: these are what reads an RF 2.5D node.
QJsonValue valueOf(const Node& node, const QString& key);
QString textOf(const Node& node, const QString& key);
/// A table cell's text - a layer map's "31", "0", "M1" -: a number, as a
/// file written by hand or a tool may give one, as its text ("31"), where
/// QJsonValue::toString() gave nothing and the row was lost.
QString tableCell(const QJsonValue& cell);
bool flagOf(const Node& node, const QString& key);
int integerOf(const Node& node, const QString& key);
/// The label a node is known by, else its kind's title ("Metal") - as
/// Node::name() does it, from this table.
QString nameOf(const Node& node);

/// What the file calls itself, and what this build writes.
QString formatName();

/*!
 * One layer of the stack, as the solver will read it: SI throughout, and
 * placed in z by stackOf() from the bottom up.
 */
/*!
 * Djordjevic and Sarkar's wideband Debye model (IEEE Trans. EMC 43(4), 2001):
 * the relative permittivity at \a frequency (Hz), eps' - j eps'', of a
 * dielectric whose \a epsr and \a tand are given at \a at (Hz):
 *
 *     eps(f) = eps_inf + d_eps ln((f2 + j f)/(f1 + j f)) / ln(f2/f1)
 *
 * its poles spread evenly in log f from f1 = 1 kHz to f2 = 1 THz, so that its
 * loss tangent is nearly flat between them and eps' falls slowly with f -
 * causal, as a constant eps' with a constant tand is not. d_eps and eps_inf
 * are fixed by the value at \a at. A tand of nought is no dispersion.
 */
std::complex<double> djordjevicSarkar(double epsr, double tand, double at, double frequency);

struct Layer {
    enum Kind { Substrate, Dielectric, Metal, Via, Ground, Cover };
    Kind kind = Dielectric;
    QString name;          ///< the label the tree gives it: "M1", "ILD1"
    QString tag;           ///< its tag in the model
    double thickness = 0;  ///< m (a ground plane's is 0)
    double epsr = 1;       ///< a dielectric's or substrate's
    double tand = 0;       ///< its loss tangent
    double sigma = 0;      ///< S/m: a metal's, a via's, a lossy substrate's
    /// A dielectric's or the substrate's relative permittivity beyond its
    /// shapes, where the layer map gives it any (rf25_dielectric.h).
    double beyond = 1;
    double roughness = 0;  ///< m, rms
    /// A metal's roughness by Huray's snowball model rather than Hammerstad's
    /// (hurayFactor()): its nodules' radius, m, and their surface over the
    /// flat surface's they stand on.
    bool huray = false;
    double nodule = 0;
    double surfaceRatio = 0;
    /// A dielectric's or the substrate's dispersion: empty, its epsr and tand
    /// the same at every frequency; "djordjevic_sarkar", the wideband Debye
    /// model through epsr and tand at \a dispersionAt (djordjevicSarkar()).
    QString dispersion;
    double dispersionAt = 1e9;   ///< Hz: where epsr and tand are given
    /// A dielectric's or the substrate's relative permeability and magnetic
    /// loss tangent: a ferrite's, a magnetic film's. 1 and 0: not magnetic.
    double mur = 1, mtand = 0;
    /// A uniaxial dielectric's or substrate's relative permittivity along z,
    /// its axis; epsr then the one in the plane. Nought: isotropic.
    double epsz = 0;
    /// Where its permittivity in the plane is not the same along x as along
    /// y: those two as given, epsr then the geometric mean of them - a
    /// layered solver has no in-plane anisotropy (said beside the answer).
    double epsx = 0, epsy = 0;
    bool averaged() const { return epsx > 0 && epsy > 0 && epsy != epsx; }
    QString from, to;      ///< a via's metals, by name
    /// A ground's or a cover's own kind: "perfect", "metal", "impedance" or
    /// "open" for a ground, "open" or "perfect" (a metal lid) for a cover.
    QString variant;
    /// A metal or impedance ground's loss counted in the full-wave solve
    /// too (its "Its loss in the full-wave solve"), on the ground current
    /// the runs' mirror images carry; the quasi-static counts it always.
    bool lossInFullWave = false;
    /// A metal lid's side walls (its "Side walls"): a box, perfect, its
    /// rectangle in the plane, m - the layout's coordinates.
    bool walls = false;
    QRectF box;
    /// A metal that stands for a round wire (a bond wire's, rf25_bondwire.h):
    /// a strip 4a wide with no edges for its current to crowd to.
    bool roundWire = false;
    /// Where it stands for a round wire, that wire's radius, m, and
    /// conductivity, S/m: the full wave gives its runs and legs the wire's
    /// own internal impedance (roundWireImpedance()), its strips e^1.5 a wide
    /// and its legs a/0.44705 square as rf25_bondwire.cpp makes them. Nought:
    /// its own sigma and thickness, as any metal's or via's.
    double wireRadius = 0, wireSigma = 0;
    /// A layer that is not the board's but stands in for a bond wire
    /// (rf25_bondwire.h): that wire's name. Only Model::solveStack() has any.
    QString standsFor;
    double z0 = 0, z1 = 0; ///< where it sits, m (z0 at the bottom; a ground's is 0)
    /// A metal solved as its two faces - a sheet at its bottom and one at
    /// its top, joined along its edges by its walls - rather than as one
    /// sheet: its thickness in the field as well as in its loss (its
    /// "Solved as"; thickened() makes the second sheet).
    bool twoSheets = false;
    /// Its "Solved as" Automatic: as its two faces where it is at least a
    /// fortieth as thick as the narrowest gap beside it, else as a sheet -
    /// what thickened() decides from the mesh (Mesh::gapByLayer).
    bool automatic = false;
    /// In a stack thickened() made: which part of a metal solved as two
    /// sheets this layer is - its bottom face (the metal itself), its top
    /// face, or the walls that join them - and the metal it is part of.
    enum Face { Whole, Bottom, Top, Walls };
    Face face = Whole;
    QString faceOf;

    bool isConductor() const { return kind == Metal || kind == Via || kind == Ground; }
};

/*!
 * The stack as read: its layers from the bottom up, and what is wrong with
 * it. A stack with problems is still returned - the panel shows both - but
 * nothing may be solved on one.
 */
struct Stack {
    QList<Layer> layers;
    QStringList problems;
    /// Of its problems, the values that would not read - "1e400[um]", a NaN,
    /// a typo -, each left at nought or its default: what no solve may take
    /// (setUpSolve() refuses them). Others - a metal of no thickness, which
    /// the solvers take as a sheet - the panel shows and a solve may meet.
    QStringList unread;
    bool ok() const { return problems.isEmpty(); }
    /// Whether any of its dielectrics is dispersive (Layer::dispersion).
    bool dispersive() const;
    /// Whether any of its dielectrics is magnetic (Layer::mur not 1).
    bool magnetic() const;
    /// The same with each dispersive dielectric's epsr and tand as they are
    /// at \a frequency (Hz), and dispersive no more: what a solve of one
    /// frequency, the quasi-static, takes.
    Stack atFrequency(double frequency) const;
    /// The metals and the ground, in order, by name.
    QStringList conductors() const;
    /// The layer of that name, or null.
    const Layer* named(const QString& name) const;
    /// Whether \a name is the stack's ground: its name, or the word
    /// "ground" as a port or a via names it.
    bool isGround(const QString& name) const;
    /// How high the stack reaches, m.
    double height() const { return layers.isEmpty() ? 0 : layers.last().z1; }
};

/*!
 * An RF 2.5D model: a tree rooted in a node of kind "rf_model" -
 * parameters, the stack, the layout, the ports, the mesh, the studies, the
 * results and the exports. Read from and written to JSON:
 *
 *     {"format": "qucs-s rf 2.5d 1",
 *      "tree": {"type": "rf_model", "children": [...]}}
 *
 * The tree is written as it stands, each node with its type, tag, label,
 * whether it is enabled and the properties that are set.
 */
class Model
{
public:
    Model();
    /// A new model: the parts of the tree, a stack of a substrate and one
    /// metal, a study, nothing else.
    static Model blank();
    static std::optional<Model> fromJson(const QByteArray& json, QString* error = nullptr);
    QByteArray toJson() const;
    QJsonObject toObject() const;

    Node root;

    Node& stackNode();
    const Node& stackNode() const;
    Node& layout();
    const Node& layout() const;
    Node& ports();
    const Node& ports() const;
    Node& mesh();
    const Node& mesh() const;

    /// The stack read out of the tree, in SI, with its problems: the board's
    /// own layers, what the stack panel, its drawing and the exports show.
    Stack stack() const;
    /// The stack a solve takes: stack() with its bond wires' stand-ins - air
    /// slabs, metals and legs (rf25_bondwire.h, Layer::standsFor) - and what
    /// keeps a wire from being read or placed among its problems. What the
    /// layout's shapes, the mesh and every solve look their layers up in.
    Stack solveStack() const;
    /// Everything wrong with the model as it stands: the stack's problems,
    /// a layout that names no file, a port that names no conductor of the
    /// stack. Empty when it is ready for the next step.
    QStringList problems() const;

    /// The parameters, in order (the same shape the multiphysics model
    /// uses: name, expression, description).
    QList<fem::Model::Parameter> parameters() const;

    Node* find(const QString& tag);
    const Node* find(const QString& tag) const;
    /// The parent of the node \a tag, and its index there.
    Node* parentOf(const QString& tag, int* index = nullptr);
    /// A tag no node has yet: \a prefix and a number.
    QString newTag(const QString& prefix) const;
    /// The node other than \a tag's whose tag is \a label: a node is found
    /// by its tag or its label (rf25_edit, Stack::named()), so a label that
    /// is another node's tag would find that node. Null where there is none.
    const Node* taggedAs(const QString& label, const QString& tag) const;
    /// Every node, other than a part of the tree itself, whose tag is
    /// another node's label is given a tag clear of every tag and label: for
    /// nodes made with make() and labelled afterwards from a file's names,
    /// once all of them are (an import's vias and ports). Not of a model
    /// read back: a sweep or an optimisation is named by its tag.
    void tagClearOfLabels();
    /// A node of kind \a type as one is added: a tag, and the name the
    /// layer map, the vias and the ports will call it by (M2, ILD2, P1) -
    /// a layer without one could be named by nothing.
    Node make(const QString& type) const;
    /// Adds \a node under \a parentTag (at \a index, -1: where its kind
    /// belongs - the substrate at the bottom, the ground and the cover at
    /// the ends); its tag, and its children's, made unique. The node
    /// added, or null and why when it may not go there.
    Node* add(const QString& parentTag, Node node, int index = -1, QString* error = nullptr);
    bool remove(const QString& tag, QString* error = nullptr);
    /// The tags of the parts of the tree itself ("stack", "layout",
    /// "layer_map"...), given where a file has them not: every node of the
    /// tree can be found by tag, which is how the panel, the undo and the
    /// tools name one. A node with a tag keeps it, and a tag two nodes
    /// share is made its own.
    void normalise();
    /// A layer renamed wherever the model names it: the vias that join it,
    /// the ports and terminals on it, the rows of the layer map that send
    /// shapes to it and the Cutout's regions that cut it. Nothing happens
    /// for an empty name or one that is not a layer's.
    void renameLayer(const QString& from, const QString& to);
    /// A port or a terminal renamed wherever the model names it: the ports'
    /// returns (a port's "returns") and pairs.
    void renamePort(const QString& from, const QString& to);
};

/*!
 * \a nodes' tags made again, each one of its kind's in order, none another's
 * nor any label among them or in \a rest (its tags kept clear of too):
 * nodes made one by one with Model::make() were each tagged before the
 * later ones' labels were there to avoid - a stack file's layer "poly" was
 * tagged m1 under the metal labelled m1, and the strips drawn on "m1" were
 * solved on poly.
 */
void tagApart(QList<Node>& nodes, const Model* rest = nullptr);

/// The names a node's list of them holds (a port's "returns"): a list of
/// texts, or a text of them apart by commas or spaces, as a file written by
/// hand may give them.
QStringList namesOf(const Node& node, const QString& key);
/// What a port or a terminal is called where another names it: its label,
/// else its tag.
QString portName(const Node& node);

/// \a node read as a stack (its children in order). Numbers are
/// expressions of \a parameters, as everywhere else in a model.
Stack stackOf(const Node& node, const QList<fem::Model::Parameter>& parameters);

/*!
 * What the tab's view draws of a layer of the stack (its Visibility, as
 * Multiphysics 3D's parts have it): shown, hidden, or its frame alone -
 * Node::visibility, "hidden" or "frame", empty where it is shown. It changes
 * what is drawn alone: nothing is processed, meshed or solved again for it.
 */
/// Whether \a node may be hidden: a layer of the stack.
bool canHide(const Node& node);
/// \a model with every node shown: what the solver, and a solution's stamp,
/// are given.
Model withoutVisibility(const Model& model);
/// \a model with every node shown and Results' children - how its solution
/// is drawn - left out: what changes nothing made of it but the picture.
Model withoutDrawing(const Model& model);
/// The layers of the stack not shown, by name: "hidden" or "frame".
QHash<QString, QString> layerVisibility(const Model& model);

} // namespace qucs_s::rf25

#endif
