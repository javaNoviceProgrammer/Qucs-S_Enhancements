/*
 * router_verify.h - the routes checked on the shapes drawn, not on the
 *                   lattice: each net one piece touching its terminals,
 *                   its new metal (what it draws outside its own) kept
 *                   from other nets, other metal and pads, obstacles and
 *                   keep-outs; via cuts apart; the technology's design
 *                   rules (width, area, inclusion, enclosure, notch); every
 *                   net not routed too. It complements a foundry's DRC, and
 *                   does not replace it (no densities, antennas, or rules
 *                   the technology does not give)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_ROUTER_VERIFY_H
#define QUCS_ROUTER_VERIFY_H

#include "router.h"

namespace qucs_s::router {

struct Finding {
    /// unroutable, open, short, spacing, pad, metal, obstacle, keep_out, via_spacing,
    /// notch, width, inclusion, enclosure, area, diagonal (a 45° run under min_diagonal)
    QString kind;
    QString rule;               ///< the design rule it breaks, by its name, when one does
    QString net;
    QString other;              ///< the other net, or what is in the way
    int metal = -1;             ///< Technology::metals' index (-1: none)
    Pt at;                      ///< where to look
    Box box;                    ///< what to show round it
    double measured = 0;        ///< µm
    double required = 0;        ///< µm
    QString text;               ///< the whole finding in words
};

struct Verification {
    QVector<Finding> findings;
    /// Things worth knowing that are not wrong: a net let into a keep-out.
    QStringList notes;
    int netsChecked = 0;
    double seconds = 0;
    bool clean() const { return findings.isEmpty(); }
};

/// Checks \a result's routes against \a problem's shapes. A net Failed is
/// a finding of its own (kind unroutable), so clean() means every net
/// asked for is routed and correct.
Verification verify(const Problem& problem, const Result& result);

/// Fills each slot narrower than the technology's notch rule between a
/// routed net's lines and its own metal (or its other lines), where the fill
/// keeps clear of everything else; the fills go in each NetResult's fills
/// (those there before are dropped). Nothing when the rule is 0.
void fillNotches(const Problem& problem, Result* result);

/// A slot under the notch rule that a routed net leaves against its own
/// metal and no fill closed: the net, the metal, the slot.
struct OpenNotch {
    int net = 0;
    int metal = 0;
    Poly slot;
};
/// The slots verify() reports as notches, after fillNotches().
QVector<OpenNotch> openNotches(const Problem& problem, const Result& result);

/// The new metal of each net, on each metal: its runs and landings less
/// its own metal (exposed for the tests).
QVector<QVector<Poly>> newMetal(const Problem& problem, const NetResult& route, int net);

/// The union of \a polys shrunk by \a by (units): what an inclusion rule
/// leaves lines (holes wound the other way round, as boxesOf takes them).
std::vector<Poly> shrunkUnion(const std::vector<Poly>& polys, Coord by);
/// For each of \a boxes, the widest of \a widths (units) that \a metal, joined,
/// is as wide as over some of the box - opened by it, edges offset in by half
/// of it and out again - where a wide_spacing rule from that width measures
/// from; 0: none.
std::vector<Coord> wideOver(const std::vector<Poly>& metal, const std::vector<Box>& boxes, const std::vector<Coord>& widths);
/// The parts of \a keep, less \a less, over which \a metal, joined, is \a from
/// units wide (opened by it, as wideOver) - of the metal within \a within
/// only, when given (a box a width larger all round than \a keep's leaves it
/// the same).
std::vector<Poly> widePartsOf(const std::vector<Poly>& metal, Coord from, const std::vector<Poly>& keep, const std::vector<Poly>& less,
                              const Box& within = Box{0, 0, -1, -1});
/// \a area less shrunkUnion(in, by).
std::vector<Poly> outsideOf(const Box& area, const std::vector<Poly>& in, Coord by);

} // namespace qucs_s::router

#endif // QUCS_ROUTER_VERIFY_H
