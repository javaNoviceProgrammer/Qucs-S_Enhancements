/*
 * fem_eme_core.h - what an eigenmode expansion is whatever its dimension:
 *                  the S-matrices of interfaces and sections and their
 *                  cascade (Redheffer's star product), periodic sections
 *                  by squaring, the ports' S between their modes, the
 *                  globals and the Touchstone file of the result, and the
 *                  cache of the cuts solved - the 3D model's expansion
 *                  (fem3_eme.h) and the 2D model's (fem_eme.h) alike
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_FEM_EME_CORE_H
#define QUCS_FEM_EME_CORE_H

#include "fem_expr.h"
#include "fem_geometry.h"

#include <Eigen/Core>

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <complex>
#include <functional>
#include <list>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace qucs_s::fem {

/// Where the line O + u A (N across it) crosses segment \a seg of \a plan
/// (on its curve: a line, an arc of an ellipse, a polyline): its u, into
/// \a out - a piece along the line gives both its ends. A cut of a 2D
/// geometry, or of a 3D one's plan.
void emeLineCrossings(const Topology& plan, const Topology::Segment& seg, QPointF O, QPointF A, QPointF N, std::vector<double>& out);

/// A scattering matrix between a basis on the left (n1 modes) and one on the
/// right (n2): s21 what goes right of what comes from the left.
struct SMatrix {
    Eigen::MatrixXcd s11, s12, s21, s22;
    int left() const { return int(s11.rows()); }
    int right() const { return int(s22.rows()); }
};
/// An interface's, of the overlap O(m, n) = ⟨e_m left, h_n right⟩ of two
/// bases normalized each to ⟨e_m, h_n⟩ = δ_mn: E continuous projected on the
/// right's h, H on the left's e - R = (I + OOᵀ)⁻¹(I - OOᵀ), T = 2Oᵀ(I + OOᵀ)⁻¹
/// from the left; symmetric, so reciprocal, whatever the modes kept.
SMatrix interfaceS(const Eigen::MatrixXcd& overlap);
/*!
 * An interface's as the expansion takes it: the mean of interfaceS() of
 * \a ab = ⟨e left, h right⟩ and of the other way - E on the left's h, H on the
 * right's e, interfaceS() of \a ba = ⟨e right, h left⟩ turned round. Each
 * converges to the interface's S as the modes kept do, but slowly where a
 * cut has corners (a wire's): of a 0.5 to 1 µm silicon wire's TE0 they
 * gave |T|² 0.912 and 0.892 with 40 modes, 0.906 and 0.895 with 100, 0.900
 * and 0.901 with 200 - their mean 0.902, 0.901, 0.901. Reciprocal, as each
 * is.
 */
SMatrix junctionS(const Eigen::MatrixXcd& ab, const Eigen::MatrixXcd& ba);
/// A section's: its modes carried a length \a length (m), e^-jβL.
SMatrix propagationS(const std::vector<std::complex<double>>& beta, double length);
/// The two cascaded, \a a then \a b (Redheffer's star product).
SMatrix cascade(const SMatrix& a, const SMatrix& b);
/// The identity of \a n modes (no interface).
SMatrix identityS(int n);
/// \a s cascaded with itself \a n times (n ≥ 1; its two sides the same
/// basis), by squaring: log2 n products for a grating's thousand periods.
SMatrix powerS(const SMatrix& s, long long n);

/// A port of an eigenmode expansion: at the start or the end of its axis,
/// over its whole window or a box of it, the modes of its cut it takes. (A
/// 2D model's box is an interval across: z0 and z1 not read.)
struct EmePort {
    QString name;
    bool atEnd = false;
    bool whole = true;
    double u0 = 0, u1 = 0, z0 = 0, z1 = 0;   ///< its box (the geometry's unit; u along the cut)
    QStringList modes{QStringLiteral("TE0")};
    bool excite = true;
    /// An RF solve's: a lumped port, its reference impedance (Ω); else a
    /// waveguide port, its modes of 1 W.
    bool lumped = false;
    double impedance = 0;
};

/// A piece of a path through a 3D model's plan or the plane: straight, from
/// a point along a direction, or an arc about a centre (its sweep signed:
/// positive turning left, counter-clockwise). Lengths in the geometry's
/// unit; an arc's its length at its radius.
struct EmePiece {
    bool arc = false;
    QPointF start, dir;            ///< a straight piece's
    QPointF center;                ///< an arc's
    double radius = 0, angle0 = 0, sweep = 0;   ///< its radius, the angle of its start, its sweep (radians)
    double length = 0;
};

/// The path through \a points (the geometry's unit), each corner between
/// them rounded by an arc of \a radius tangent to its two pieces: its
/// straight pieces and arcs in order, into \a pieces. False and why in
/// \a why (two points at least, a radius more than nought, each piece
/// long enough for its bends).
bool emePath(const std::vector<QPointF>& points, double radius, std::vector<EmePiece>* pieces, QString* why);

/// Where an axis (from \a origin along \a along, \a across a quarter to
/// its left) or a path - if \a path has pieces, s from 0 at its start - is
/// at s: its point, its direction, the cut's (a quarter left of it), and on
/// an arc the bend's radius and its axis's u (+R turning left, -R turning
/// right), the piece it is on (-1: the axis).
struct EmeFrame {
    QPointF point, along, across;
    double bendRadius = 0, bendCenter = 0;
    int piece = -1;
};
EmeFrame emeFrameAt(const std::vector<EmePiece>& path, QPointF origin, QPointF along, QPointF across, double s);

/// A section of a device repeated: its cells from s0 to s1 along the axis -
/// one period, as drawn - taken \a periods times in a row in their place, the
/// period's S-matrix with the junction back to its start raised to that
/// power by squaring: a grating or a Bragg mirror of many periods drawn once.
struct EmePeriodic {
    double s0 = 0, s1 = 0;   ///< along the axis (the geometry's unit)
    long long periods = 1;
};

/// A cell of the expansion: from s0 to s1 along the axis, cut at its middle.
struct EmeCell {
    double s0 = 0, s1 = 0;
    int section = -1;   ///< its cut, among the device's distinct ones
};

/// One frequency's expansion: the S-matrix between the ports' modes, each
/// port mode a column of what it feeds.
struct EmeResult {
    double frequency = 0;
    struct PortMode {
        int port = -1;
        QString label;                 ///< "TE0"
        std::complex<double> neff;     ///< β/k0, Im ≤ 0
        double te = 0;
    };
    std::vector<PortMode> portModes;
    Eigen::MatrixXcd S;                ///< [out][in], by port mode
    std::vector<EmeCell> cells;
    int sections = 0;                  ///< distinct cuts solved
    /// Of each fed port mode, of 1 fed: in 3D (emePortS()) the power that
    /// leaves by the ports' modes (1 - it is lost: radiated, absorbed, into
    /// modes no port takes); in a 2D expansion, and a full wave's, the power
    /// out in every mode through the end cuts, taken by a port or not (back
    /// below its part by its own port: Rall, the rest Tall).
    std::vector<double> balance;
    /// A full wave's or a 2D expansion's, of each fed port mode: of its
    /// balance (then the power out in every mode), the power back by its own
    /// port in every mode carrying power, taken or not (empty: R over the
    /// modes taken).
    std::vector<double> back;
    QStringList log;
    /// What may make it less than it should be: a cut whose modes kept are
    /// all propagating (the window's radiation not all carried).
    QStringList warnings;
    QString error;
    bool ok() const { return error.isEmpty(); }
};

/// The junctions a cascade of \a cells wants, each a pair of distinct cuts
/// (left, right) once, in the order first met: two cells one after another,
/// and a periodic section's last cell back to its first. \a stol: within
/// it, a cell's end is a section's.
std::vector<std::pair<int, int>> emeJunctions(const std::vector<EmeCell>& cells, const std::vector<EmePeriodic>& periodic, double stol);

/// The cascade of a device's cells: each carried along it, each change of
/// cut an interface, a periodic section's cells one period - its S-matrix
/// with the junction back to its start raised to all its periods but the
/// last by squaring, then the last.
struct EmeCascade {
    SMatrix total;
    long long repeated = 0;                          ///< the periodic sections' periods, all of them
    std::map<std::pair<int, int>, long long> uses;   ///< each junction's, the periods' with them
};
/// \a carried(c) cell c's propagation; \a junction(a, b) the interface from
/// cut a to cut b (a == b: none).
EmeCascade emeCascade(const std::vector<EmeCell>& cells, const std::vector<EmePeriodic>& periodic, double stol,
                      const std::function<SMatrix(std::size_t)>& carried, const std::function<const SMatrix&(int, int)>& junction);

/// The S-matrix between port modes, into \a r (its portModes already in
/// the ports' order, each of a port of \a ports): \a projL and \a projR the
/// port modes at the start and at the end, in that order, each a row over
/// its end cut's modes (\a firstCount, \a lastCount of them); r.S [out][in]
/// in r.portModes' order and r.balance (each column's power out) set.
void emePortS(EmeResult& r, const std::vector<EmePort>& ports, const SMatrix& total, const std::vector<Eigen::RowVectorXcd>& projL,
              const std::vector<Eigen::RowVectorXcd>& projR, int firstCount, int lastCount);

/// A port's name as a global's part: what is not a letter, a digit or _ made _.
QString emeGlobalPart(const QString& name);
/// What sets a global: its name, value, dimension, description.
using EmeGlobalSetter = std::function<void(const QString&, double, const Dim&, const QString&)>;
/// An eigenmode expansion's globals at one wavelength: the wavelength, each
/// port mode's index, loss and TE fraction, the S-parameters of the fed
/// port modes' columns (by their numbers as S-parameter ports: eme.S21,
/// eme.S21dB...; eme.S_12_3 past nine), and the first fed one's R, T and
/// what is lost (a full wave's, its Rall and Tall).
/// (\a teFraction: what TEfraction_ is said to be - a 2D model's modes
/// are Ez's or Hz's; empty, a 3D model's description.)
void emeGlobals(const QString& tag, const std::vector<EmePort>& ports, const EmeResult& r, const EmeGlobalSetter& set,
                const QString& teFraction = QString());

/// \a results (an expansion's at each wavelength solved) as a Touchstone
/// 1.1 file (.sNp: # Hz S RI R 50): its port modes the file's ports, in
/// order, each normalized to its own mode at 1 W - the reference impedance
/// a placeholder, the same at every port -, the frequencies rising,
/// comments naming each port of \a ports. Their count in \a portCount;
/// empty and why in \a error.
/// \a fullWave: a full-wave solve's ports (their names and modes alone, no
/// axis). \a rf: an RF solve's - its lumped ports' reference impedance the
/// file's (one for every port: the first's where they differ, said), a
/// waveguide port's modes of 1 W.
/// \a method: light's, how it was solved, as its header names it
/// ("Optical S-parameters by <method>"); an eigenmode expansion when empty.
QString emeTouchstone(const std::vector<EmePort>& ports, bool fullWave, const std::vector<EmeResult>& results, const QStringList& comments,
                      int* portCount, QString* error, bool rf = false, const QString& method = QString());

/*!
 * Cuts solved, kept: a cut's modes depend on nothing but what it is (its
 * pieces, their materials, its mesh's sizes, its walls, the modes asked,
 * the frequency) and the parameters it reads - so a length swept (an
 * MMI's, a coupler's) solves each cut once, not once a point. Keyed by
 * those; the most recently used first, \a limit bytes at most (an entry
 * of more than a quarter of it not kept).
 */
template <class Modes>
class EmeCutCache
{
public:
    explicit EmeCutCache(std::size_t limit) : a_limit(limit) {}
    bool find(const QByteArray& key, Modes* out)
    {
        std::lock_guard<std::mutex> lock(a_mutex);
        for (auto it = a_cache.begin(); it != a_cache.end(); ++it)
            if (it->key == key) {
                a_cache.splice(a_cache.begin(), a_cache, it);
                *out = a_cache.front().modes;
                return true;
            }
        return false;
    }
    void keep(const QByteArray& key, const Modes& modes, std::size_t bytes)
    {
        if (bytes > a_limit / 4) return;
        std::lock_guard<std::mutex> lock(a_mutex);
        for (const Entry& c : a_cache)
            if (c.key == key) return;
        a_cache.push_front({key, modes, bytes});
        a_bytes += bytes;
        while (a_bytes > a_limit && a_cache.size() > 1) {
            a_bytes -= a_cache.back().bytes;
            a_cache.pop_back();
        }
    }
    void clear()
    {
        std::lock_guard<std::mutex> lock(a_mutex);
        a_cache.clear();
        a_bytes = 0;
    }

private:
    struct Entry {
        QByteArray key;
        Modes modes;
        std::size_t bytes = 0;
    };
    std::mutex a_mutex;
    std::list<Entry> a_cache;
    std::size_t a_bytes = 0;
    std::size_t a_limit;
};

} // namespace qucs_s::fem

#endif // QUCS_FEM_EME_CORE_H
