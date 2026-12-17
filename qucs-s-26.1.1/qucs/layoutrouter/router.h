/*
 * router.h - the layout viewer's metal router: lines along x and y, and at
 *            45° on the metals that allow it, on a few metals, from device
 *            contacts to pads, for DC and low-speed
 *            nets. A lattice a plane a metal, each obstacle grown by the
 *            line it keeps away, A* a net, negotiated congestion
 *            (PathFinder's) between them, and the routes drawn with exact
 *            ends; checked again on the shapes drawn (router_verify.h)
 *
 *            Qt Core and the router's own geometry only: Claude's tools,
 *            the viewer's panel and the tests share it, with or without a
 *            window.
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_ROUTER_H
#define QUCS_ROUTER_H

#include "router_geometry.h"

#include <QJsonObject>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QVector>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <memory>

namespace qucs_s::router {

// ----------------------------------------------------------------------
// The technology: one file a process (router_tech.cpp reads it)

struct LayerId {
    quint32 layer = 0;
    quint32 datatype = 0;
    bool operator==(const LayerId& o) const { return layer == o.layer && datatype == o.datatype; }
    QString text() const { return QStringLiteral("%1/%2").arg(layer).arg(datatype); }
};

/// A metal lines run on, bottom first.
struct Metal {
    QString name;
    LayerId layer;
    /// 'h' or 'v': the way lines are cheaper on it; 0: either.
    char direction = 0;
    /// Lines may run at 45° on it as well as along x and y.
    bool diagonals = false;
};

/// A via between two neighbouring metals: its cut and the metal round it.
struct Via {
    QString name;
    LayerId layer;
    int lower = 0;              ///< Technology::metals' index; upper is lower + 1
    double size = 0;            ///< a cut's side, µm
    int cols = 1, rows = 1;     ///< an array of cuts: columns by rows (1 x 1: one cut)
    double cutSpacing = 0;      ///< between the cuts of one array, µm
    /// The array's outline, µm: what the router places and keeps apart.
    double outlineWidth() const { return cols * size + (cols - 1) * cutSpacing; }
    double outlineHeight() const { return rows * size + (rows - 1) * cutSpacing; }
    double outline() const { return std::max(outlineWidth(), outlineHeight()); }
    double landingLower = 0;    ///< the lower metal's square round it, µm
    double landingUpper = 0;
    double spacing = 0;         ///< via to via (array to array), µm (0: not checked)
};

/// A kind of line: its width, and how far it keeps from other lines - the
/// same on every metal, or each metal its own.
struct NetClass {
    QString name;
    double width = 0;           ///< µm: the one width, or the narrowest of widths
    double spacing = 0;         ///< to another net's line on its metal, µm (the pair: the larger)
    /// By metal (Technology::metals' index), when the technology gives an
    /// object: a width of 0 keeps the class off that metal but for landings.
    /// Empty: 'width' and 'spacing' on every metal.
    QVector<double> widths, spacings;
    /// Its via between each pair of neighbouring metals (Technology::vias'
    /// index), by the pair's lower metal; -1: the pair's default.
    QVector<int> vias;
};

/// A design rule as the technology names it (a deck's "M1.S.1"), kept for
/// the check's findings and reports. Each is honoured where the router
/// draws (router_tech.cpp says how) and checked on the shapes drawn.
struct DesignRule {
    /// width, spacing, exclusion, inclusion, enclosure, area, notch
    QString type;
    QString name;
    QString layer;              ///< the metal or via it is of, by name
    QString other;              ///< exclusion's 'to', inclusion's 'of', enclosure's 'by'
    double min = 0;             ///< µm, or µm² for area
    double width = 0;           ///< wide_spacing: from what width of metal on, µm
};

/// Lines on a metal must lie inside a layer's shapes, by 'min' at least.
struct InclusionRule {
    QString name;
    LayerId of;
    int metal = 0;
    double min = 0;
};

/// Shapes on a layer of the layout that lines keep away from: an etched
/// or open area, optical structures, a resistor. It applies to the metals
/// named, each line keeping 'clearance' from it.
struct ObstacleRule {
    QString name;
    LayerId layer;
    double clearance = 0;       ///< µm; 0: no metal over it
    QVector<int> metals;        ///< Technology::metals' indices
    /// A via landing may sit on a net's own contact inside it (the contact
    /// on the lower metal where that metal may not run).
    bool landings = false;
};

struct Technology {
    QString name;
    QString file;               ///< where it was read from, if from a file
    double grid = 1;            ///< the lattice's pitch, µm
    QVector<Metal> metals;
    /// Every via: between neighbouring metals, several between a pair when
    /// classes or nets use different cuts; the first listed for a pair is
    /// its default (defaultVias).
    QVector<Via> vias;
    QVector<int> defaultVias;   ///< [pair (its lower metal)]: Technology::vias' index
    QVector<NetClass> classes;
    int defaultClass = 0;
    double sameLayer = 0;       ///< line to line of another net, µm (a class may ask more)
    double toMetal = 0;         ///< to metal of no net, µm
    double toTerminal = 0;      ///< to another net's contact or pad (the shapes its terminals are on), µm
    /// A slot narrower than this between a net's line and its own metal is
    /// filled with the net's metal where that keeps clear; where it cannot
    /// be, the net is routed again with the slot kept out (three times at
    /// most), and failing that reported as not routed; 0: neither. Read as
    /// 'same_layer' when the technology does not give it.
    double notch = 0;
    QVector<ObstacleRule> obstacles;
    /// The design rules as given, and what they come to by metal (index):
    /// the least distance from new metal to any other metal there, the least
    /// width, the least area of a net's metal (µm²), the notch rule (else
    /// 'notch'), the regions lines must keep inside.
    QVector<DesignRule> rules;
    QVector<double> metalSpacing, minWidth, minArea, metalNotch;
    /// By metal: the wide_spacing rules there, (width, spacing) in µm.
    QVector<QVector<QPair<double, double>>> wideSpacing;
    QVector<InclusionRule> inclusions;
    double bendCost = 2;        ///< in lattice steps: a 90° turn
    double viaCost = 10;
    double wrongWayCost = 2;    ///< a step against a metal's direction costs this many
    /// On metals with diagonals: a 45° turn (< 0: a quarter of bendCost),
    /// and what a diagonal step's length (√2 steps) is multiplied by.
    double bend45Cost = -1;
    double diagonalCost = 1;
    /// The shortest diagonal run, µm (0: one grid step's).
    double minDiagonal = 0;
    double bend45() const { return bend45Cost >= 0 ? bend45Cost : bendCost / 4; }
    bool anyDiagonals() const
    {
        for (const Metal& m : metals)
            if (m.diagonals) return true;
        return false;
    }
    /// The area lines may use: the terminals' box grown by this (µm), or
    /// 'box' when it is not empty.
    double margin = 100;
    QVector<double> box;        ///< x0, y0, x1, y1 µm, or empty

    int metalIndex(const QString& name) const;
    int classIndex(const QString& name) const;
    /// The default via between metals \a m and \a m + 1, or null.
    const Via* viaAbove(int m) const { return m >= 0 && m < defaultVias.size() ? &vias.at(defaultVias.at(m)) : nullptr; }
    /// The via a net of class \a cls uses between metals \a pair and
    /// \a pair + 1: the net's own (\a netVias), else its class's, else the
    /// pair's default (an index of vias).
    int viaFor(int cls, const QVector<int>& netVias, int pair) const;
    /// The square a via lands on \a metal (its lower or upper one) under a
    /// line \a lineWidth wide: its landing, the line's width, the metal's
    /// least width and the side its least area needs (in whole steps of
    /// two grids) - the largest. µm.
    double landing(int via, int metal, double lineWidth) const;
    /// The notch rule on \a metal: its own notch rule, else the larger of
    /// 'notch' and its spacing rule (which a deck holds between a net's own
    /// shapes as much as between nets'). µm.
    double notchOn(int metal) const
    {
        if (metal < metalNotch.size() && metalNotch.at(metal) > 0) return metalNotch.at(metal);
        return std::max(notch, metal < metalSpacing.size() ? metalSpacing.at(metal) : 0.0);
    }
    /// The width of class \a cls's lines on \a metal, µm; 0 where its widths
    /// leave the metal out.
    double widthOn(int cls, int metal) const
    {
        const NetClass& k = classes.at(cls);
        return metal >= 0 && metal < k.widths.size() ? k.widths.at(metal) : k.width;
    }
    /// The width its landings and tails take on \a metal: its width there,
    /// or where it does not run there, its narrowest. µm.
    double lineOn(int cls, int metal) const
    {
        const double w = widthOn(cls, metal);
        return w > 0 ? w : classes.at(cls).width;
    }
    /// Its spacing to other nets' lines on \a metal, µm.
    double classSpacingOn(int cls, int metal) const
    {
        const NetClass& k = classes.at(cls);
        return metal >= 0 && metal < k.spacings.size() ? k.spacings.at(metal) : k.spacing;
    }
    /// Whether a line of class \a cls may run on \a metal (the metal's least
    /// width, and the class's widths).
    bool classOn(int cls, int metal) const
    {
        const double w = widthOn(cls, metal);
        return w > 0 && (metal >= minWidth.size() || w >= minWidth.at(metal) - 1e-9);
    }
    /// The spacing the wide_spacing rules ask on \a metal next to metal
    /// \a width wide (µm); 0: none.
    double wideSpacingOn(int metal, double width) const
    {
        double s = 0;
        if (metal >= 0 && metal < wideSpacing.size())
            for (const auto& [from, spacing] : wideSpacing.at(metal))
                if (width >= from - 1e-9) s = std::max(s, spacing);
        return s;
    }
};

/// Reads a technology, refusing a key it does not know by name. Empty
/// name and why in \a error when it cannot.
Technology readTechnology(const QJsonObject& o, QString* error);
Technology readTechnologyFile(const QString& path, QString* error);
/// The vias \a names (a JSON list of names) chooses - one at most between a
/// pair of metals - into \a choice by the pair's lower metal (-1 the rest):
/// a class's 'vias' and a net's. False, and why, naming \a who.
bool readViaChoice(const Technology& t, const QJsonValue& names, QVector<int>* choice, const QString& who, QString* error);
QJsonObject technologyJson(const Technology& t);

// ----------------------------------------------------------------------
// What is to be routed

/// Where a net starts or ends.
struct Terminal {
    Pt at;                      ///< units
    int metal = -1;             ///< the metal it is on; -1: any it finds there
    /// Centre: the line ends in the middle of the shape under the point
    /// (the point itself when no shape is there). Exact: at the point.
    /// Anywhere: anywhere on the shape and the metal joined to it (through
    /// its own vias too), with no tail.
    enum class Mode : quint8 { Centre, Exact, Anywhere };
    Mode mode = Mode::Centre;
    QString text;               ///< a label it was named by, for reports
};

struct Net {
    QString name;
    int netClass = 0;
    QVector<Terminal> terminals;    ///< the start first, then its pads
    /// A rough path the line keeps to: within 'band' of it as far as its
    /// last point, then free (units).
    Poly guide;
    Coord band = 0;
    /// Already drawn: not routed, its terminals kept for it.
    bool fixed = false;
    /// Its own via between each pair of metals (by the pair's lower metal;
    /// Technology::vias' index), -1 (or none): its class's.
    QVector<int> vias;
};

/// A region lines keep out of, on the metals given (all when empty). A net
/// named in 'except', or one with a terminal inside it, may go in - only
/// as far as its way in unless 'free'.
struct KeepOut {
    QString name;
    Poly outline;
    QVector<int> metals;
    QStringList except;
    enum class LetThrough : quint8 { WayIn, Free, None };
    LetThrough letThrough = LetThrough::WayIn;
};

/// A shape already in the layout.
struct Shape {
    Poly outline;
    int layer = -1;             ///< for metal: Technology::metals' index; cuts: vias' index; obstacles: obstacles' index
};

struct Options {
    int passes = 40;            ///< negotiation passes at most
    int stallPasses = 8;        ///< stop when the best has not improved in this many (0: never)
    int threads = 0;            ///< 0: the machine's
    qint64 maxMemory = 4096;    ///< MB the router may hold; past it the run stops with its best
    double presentStart = 0.5;  ///< PathFinder's present-sharing factor, and its growth a pass
    double presentGrowth = 1.6;
    /// ... and at most: past it a net shared with others only takes longer
    /// ways round, which meet others in turn (the 200-net chip at 20/10 µm,
    /// 4 µm grid: 194 of 200 routed capped at 16; 185 uncapped, 186 at 64,
    /// 188 at 8 - one run each).
    double presentMost = 16;
    double historyGain = 0.4;
    bool negotiate = true;      ///< false: each net once, in order, around those before it
    /// Negotiated passes weigh the distance left this much more (VPR's
    /// astar_fac): fewer cells searched where congestion has raised the
    /// costs, for routes up to this much dearer than the least - in vias
    /// as much as in length. 1: the least (and slowest).
    double searchWeight = 1.0;
};

struct Problem {
    Technology tech;
    double unit = 0.001;        ///< µm a unit
    QVector<Shape> metal;       ///< every metal shape on a routing metal
    QVector<Shape> cuts;        ///< via cuts already there (they join metal)
    QVector<Shape> obstacles;   ///< shapes on the obstacle rules' layers
    QVector<Shape> regions;     ///< shapes on the inclusion rules' layers (layer: Technology::inclusions' index)
    QVector<KeepOut> keepOuts;
    QVector<Net> nets;
    Options options;

    Coord units(double um) const { return Coord(std::llround(um / unit)); }
    double um(Coord u) const { return double(u) * unit; }

    /// Whether every shape and keep-out runs counterclockwise, as the
    /// router and its check want (orient() turns those that do not).
    bool oriented() const;
    void orient();
};

// ----------------------------------------------------------------------
// What came of it

/// A straight run of line on a metal, from a to b: along x or y, or at
/// 45° (|dx| = |dy|) on a metal with diagonals. Drawn as the pen swept from
/// a to b: a square of its width - a rectangle carried half a width past
/// each end, so that corners are full - or, with a chamfer, that square
/// with its corners cut by 'chamfer' along each side (an octagon), which
/// joins a diagonal cleanly at 45° or 90°. An end that joins no diagonal
/// has the square there as well ('cap'): a tapered end is narrower across
/// its chamfers than the line.
struct Run {
    int metal = 0;
    Pt a, b;
    Coord width = 0;
    Coord chamfer = 0;          ///< units; 0: the square pen
    bool capA = false, capB = false;   ///< with a chamfer: the square at a, at b too
    /// What it covers: its rectangle, or a diagonal's bounding box.
    Box box() const
    {
        const Coord h = width / 2;
        return {std::min(a.x, b.x) - h, std::min(a.y, b.y) - h, std::max(a.x, b.x) - h + width, std::max(a.y, b.y) - h + width};
    }
    bool diagonal() const { return a.x != b.x && a.y != b.y; }
    /// The pen swept from a to b, counterclockwise.
    Poly outline() const;
    /// The shapes drawn: the sweep, and the square at each capped end.
    QVector<Poly> outlines() const;
};

struct ViaPlaced {
    int via = 0;                ///< Technology::vias' index
    Pt at;
};

struct NetResult {
    enum class Status : quint8 { Routed, Failed, Fixed, Kept, NotRun };
    Status status = Status::NotRun;
    QString reason;             ///< why it failed, in words
    Pt where;                   ///< where it was stopped (Failed)
    bool hasWhere = false;
    QVector<Run> runs;
    QVector<ViaPlaced> vias;
    /// Metal that fills slots under the notch rule between its lines and its
    /// own metal: metal and polygon.
    QVector<QPair<int, Poly>> fills;
    Coord length = 0;           ///< of its runs' centre lines
    /// The lattice cells it uses: (plane << 32) | cell, for a later run.
    QVector<quint64> cells;
    quint64 key = 0;            ///< what it depends on (incremental routing)
};

struct PassRow {
    int pass = 0;
    int routed = 0;             ///< found a way
    int failed = 0;             ///< no way at all
    int contested = 0;          ///< too near another net's line
    double length = 0;          ///< µm, all nets'
    double seconds = 0;         ///< this pass alone
    bool cleanup = false;       ///< the final pass, after the negotiation
    bool partial = false;       ///< stopped part way through: not every net was routed again
};

/// A place where more nets want through than fit, before a run.
struct Crowding {
    Box where;
    double use = 0;             ///< the nets' estimated tracks over the tracks there (1: full)
};

struct TerminalReading {
    QString net;
    int index = 0;              ///< in its net's terminals
    Pt centre;                  ///< where the line ends
    QVector<int> metals;        ///< the metals it is on
    Box shape;                  ///< the shape under it (empty: none)
    int joined = 0;             ///< shapes of metal joined to it
    QString note;               ///< a warning: it cannot be left with its line, and so on
};

struct Result {
    QVector<NetResult> nets;    ///< as Problem::nets
    QVector<PassRow> passes;
    int bestPass = 0;
    /// converged, stalled, passes, memory, cancelled, ordered, nothing
    QString stopped;
    QStringList notes;
    QVector<Crowding> crowding;
    QVector<TerminalReading> terminals;
    quint64 statesSearched = 0;
    qint64 peakBytes = 0;       ///< the router's own maps and searches at most
    double seconds = 0;
    int routed() const;
    int failed() const;
};

/// What a run is told as it goes, and how it is stopped.
struct Progress {
    std::function<void(const PassRow&)> pass;    ///< each pass as it ends, from the routing thread
    /// Each batch of nets as it is drawn, from the routing thread: where a
    /// test sets 'cancel' to stop a run at a point of its choosing.
    std::function<void()> batch;
    const std::atomic_bool* cancel = nullptr;
};

/// A route kept from an earlier run, for routing what changed.
struct Kept {
    QString net;
    NetResult route;
};

class Router
{
public:
    explicit Router(Problem problem);
    ~Router();
    Router(const Router&) = delete;
    Router& operator=(const Router&) = delete;

    /// Reads the terminals, the obstacles and how crowded it looks; false,
    /// and why in error(), when it cannot be routed at all (a technology
    /// or a net that makes no sense, more memory than allowed).
    bool prepare();
    QString error() const;
    /// The bytes the run is expected to hold at most, from prepare().
    qint64 estimatedBytes() const;
    const QVector<TerminalReading>& terminals() const;
    const QVector<Crowding>& crowding() const;

    /// Routes the nets \a which names (all when empty); others keep \a kept
    /// routes as they are, when those are still clear and agree with
    /// their nets. A route in \a kept whose key no longer matches is
    /// routed again.
    Result run(const QStringList& which = {}, const QVector<Kept>& kept = {}, const Progress& progress = {});

    /// What a net's route depends on: its terminals, class, guide and the
    /// shapes and keep-outs near it, the technology. Equal keys: the same
    /// route would do.
    quint64 keyOf(int net) const;

    const Problem& problem() const;
    /// The lattice's maps given back (a result kept for later reads holds
    /// none); keys and terminal readings stay. A later run prepares again.
    void releaseMaps();

private:
    void closeNotches(Result* r, const Progress& progress);
    struct Impl;
    std::unique_ptr<Impl> d;
};

/// How long a line between \a a and \a b is at least, units: along x and y,
/// or where lines may run at 45° (\a diagonals) at 45° and then straight.
double lineDistance(Pt a, Pt b, bool diagonals);

/// The least total distance (lineDistance()) pairing of \a starts with
/// \a pads (each at most once), with \a fixed pairs (start, pad) kept: for
/// each start, its pad's index (-1 when there are fewer pads). Hungarian
/// algorithm.
QVector<int> assignPads(const QVector<Pt>& starts, const QVector<Pt>& pads, const QVector<QPair<int, int>>& fixed = {}, bool diagonals = false);

} // namespace qucs_s::router

#endif // QUCS_ROUTER_H
