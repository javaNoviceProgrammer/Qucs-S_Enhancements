/*
 * fem3_results.h - a 3D solution's results: an expression's values at its
 *                  mesh's nodes, its slice by a plane across x, y or z, a
 *                  study's solutions by point and time, and derived values -
 *                  integrals, averages, extrema over domains, faces and
 *                  edges, values at points, globals
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_FEM3_RESULTS_H
#define QUCS_FEM3_RESULTS_H

#include "fem3_solver.h"
#include "fem_results.h"

#include <array>
#include <limits>
#include <optional>
#include <vector>

namespace qucs_s::fem {

/// \a e's value at each of the mesh's nodes: each prism's at its corner,
/// the prisms about a node averaged (where it jumps - a coefficient's, a
/// gradient's across two materials - their mean); NaN where none can read
/// it. A field's own variable (ht.T, V) is its values as they are.
std::vector<double> nodalValues(const Solution3& solution, const Expression& e);

/// A slice's triangle: its corners (the geometry's unit) and \a e's value at
/// each, of the prism it cuts (its domain's).
struct SliceTriangle {
    std::array<Vec3, 3> p;
    std::array<double, 3> value;
    int domain = -1;
    int prism = -1;                              ///< the prism it cuts
    std::array<std::array<double, 3>, 3> ref{};  ///< each corner's (ξ, η, ζ) in it
};
/// The prisms cut by the plane \a axis (0 x, 1 y, 2 z) = \a at (the
/// geometry's unit): each cut - a triangle across z, a quadrilateral as two
/// across x or y - with \a e at its corners, read in its prism. (A node
/// 1e-12 of the mesh's largest coordinate from a cut or nearer is on it,
/// here and by slicePlane().)
std::vector<SliceTriangle> slice(const Solution3& solution, const Expression& e, int axis, double at);

/// The model cut by the plane through \a origin of normal \a normal (the
/// geometry's unit): its triangles, \a e at their corners read in their
/// prisms. (The prisms split as isosurfaces() splits them.)
std::vector<SliceTriangle> slicePlane(const Solution3& solution, const Expression& e, const Vec3& origin, const Vec3& normal);

/// An isosurface's triangle: its corners (the geometry's unit), its level's
/// place among the levels asked, its prism's domain.
struct IsoTriangle {
    std::array<Vec3, 3> p;
    int level = 0;
    int domain = -1;
    int prism = -1;                              ///< the prism it is in
    std::array<std::array<double, 3>, 3> ref{};  ///< each corner's (ξ, η, ζ) in it
};
/// Where \a nodal - an expression's values at the mesh's nodes, as
/// nodalValues() gives them - is each of \a levels: each prism split into
/// three tetrahedra, each wall along its diagonal through its corner of the
/// least number (as the prism beside it splits it: no cracks between them),
/// the values linear in each.
std::vector<IsoTriangle> isosurfaces(const Solution3& solution, const std::vector<double>& nodal, const std::vector<double>& levels);

/// A vector field's arrows on a grid of \a nx by \a ny by \a nz points across
/// \a box (the geometry's unit), each in the middle of its cell: where, and
/// its vector (SI); none where no domain defines it.
struct Arrow3 {
    Vec3 at;
    Vec3 v;
    int prism = -1;                    ///< the prism it is in
    std::array<double, 3> ref{};       ///< its (ξ, η, ζ) there
};
std::vector<Arrow3> arrows3(const Solution3& solution, const std::array<Expression, 3>& v, const Box3& box, int nx, int ny, int nz);

/// A streamline's starting point (the geometry's unit) and, where it is on
/// a face, that face's normal: tried a hair to either side of it where no
/// prism holds the point itself.
struct Seed3 {
    Vec3 at;
    Vec3 normal;
};
/// \a count starting points spread evenly by area over the mesh's faces on
/// the geometry's faces \a faces - each mesh face's share its area's, each
/// point in its own part of its face (the same points each time).
std::vector<Seed3> seedsOnFaces(const Mesh3& mesh, const QVector<int>& faces, int count);
/// \a count starting points evenly along the line from \a from to \a to,
/// each in the middle of its part.
std::vector<Seed3> seedsOnLine(const Vec3& from, const Vec3& to, int count);

/// A streamline: its points (the geometry's unit), each in its prism at its
/// (ξ, η, ζ), and the value it is coloured by there (SI).
struct Streamline3 {
    std::vector<Vec3> points;
    std::vector<int> prism;
    std::vector<std::array<double, 3>> ref;
    std::vector<double> value;
};
/// The curves along the vector field \a v from each of \a seeds, traced
/// \a direction: 1 along it, -1 against it, 0 both ways (the two joined at
/// the seed; a loop closed against it not traced again along it). v and the colour are their values at the mesh's nodes (as
/// nodalValues() gives them) blended across each prism, so a field constant
/// in each prism is followed smoothly. Steps of the classic fourth order
/// Runge-Kutta along v's
/// direction, each a fraction of the mesh's cell (the model's volume over its
/// prisms, its cube root, a third of it); a curve stops where it leaves where
/// v is defined, where v is nought or not finite, where it comes back to its
/// seed (closed), or after 4000 steps a way. Each point's value \a colour's
/// where it is valid, else |v|. A seed no prism holds, nor a hair to either
/// side of its face, is left out.
std::vector<Streamline3> streamlines3(const Solution3& solution, const std::array<Expression, 3>& v, const std::vector<Seed3>& seeds,
                                      int direction, const Expression& colour);

/// A geometrical optics' traced ray: its points - x, y, z (m), its power
/// (W), its optical path (m) -, its wavelength (m), its release (from 1) and
/// how it ended (0 a limit, 1 a wall or absorber, 2 a stopping detector, 3
/// lost - outside the physics -, 4 under the power threshold).
struct RayPath3 {
    std::vector<std::array<double, 5>> points;
    double lambda = 0;
    int index = 0;
    int status = 0;
};
/// A geometrical optics field's rays (its snapshot's, as selected).
std::vector<RayPath3> rayPaths3(const Field3& field);

/// Plots drawn where a solid has moved: each node's displacement (m), the
/// x, y and z of a Deformation plot's expressions, times a scale - asked (0:
/// drawn at rest; less than 0, the other way), or (none) the largest a
/// tenth of the model's largest side.
struct Deformation3 {
    std::array<std::vector<double>, 3> nodal;   ///< by node (NaN read as 0)
    double used = 0;                            ///< the scale drawn with
    double largest = 0;                         ///< the largest displacement (m)
    QString error;
    /// Node \a n moved (the geometry's unit).
    Vec3 node(const Mesh3& mesh, int n) const;
    /// The point (ξ, η, ζ) of prism \a prism, at \a x (the geometry's unit),
    /// moved: the nodes' displacements interpolated linearly across it.
    Vec3 at(const Mesh3& mesh, int prism, const std::array<double, 3>& ref, const Vec3& x) const;
};
Deformation3 deformation3(const Solution3& solution, const std::array<Expression, 3>& u, std::optional<double> scale);

/// The phase (rad) at which field \a f - a frequency domain's solid, its
/// imaginary parts after its real ones - moves most: Σ |Re(û e^{jφ})|² its
/// greatest. 0 where it holds no imaginary parts.
double largestPhase(const Solution3& solution, int f);

/// One solution of a 3D study's, as results take it: its sweep's point and
/// its output time.
struct Instance3 {
    int point = 0;        ///< from 0
    int snapshot = -1;    ///< its output time; -1 at rest
    double time = 0;      ///< s
    QString label;        ///< "t = 1 ms", "P = 10 mW", both; empty: the only one
};
using Solutions3 = std::vector<std::shared_ptr<Solution3>>;
/// Every instance of \a set - each point of its sweep, each output time -
/// or (\a all false) the one asked: point \a point (from 1; 0 the last),
/// output time \a time (empty: the snapshot the study ends on; else the
/// nearest output time). A time that does not read: none, and why in
/// \a error.
std::vector<Instance3> instances3(const Solutions3& set, bool all, int point = 0, const QString& time = {}, QString* error = nullptr);

/// The frequency (Hz) \a text asks of 3D solution \a s, over wavelengths
/// or in frequency: a wavelength where its unit is a length (c over it), a
/// frequency where it is Hz; a plain number in the study's own kind - a
/// wavelength over wavelengths, in m -, or in the other where only that one
/// comes within a thousand times its spectrum (193.4e12 over wavelengths:
/// Hz); one neither brings within that is refused (1550 over wavelengths:
/// its unit asked for). None, and why in \a why, where it does not read,
/// is of a unit of neither kind or is not more than 0. \a hertz: whether
/// it was written in Hz (its unit a frequency's).
std::optional<double> frequencyAsked3(const QString& text, const Solution3& s, QString* why = nullptr, bool* hertz = nullptr);
/// Spectral 3D solution \a s's snapshot nearest the frequency \a f (Hz):
/// the spectrum's alone, or (\a withHarmonics) a Frequency Domain step's of
/// other physics beside it as well - a value in Hz reaches those, a
/// wavelength or a plain number the spectrum alone. Between the two kinds
/// the nearer by ratio (|log f/fi|), then within that kind the nearest in
/// hertz. -1: none.
int spectralSnapshotNear3(const Solution3& s, double f, bool withHarmonics);
/// 3D solution \a s's last step at rest's snapshot after steps not in
/// time (-1: none).
int lastAtRest3(const Solution3& s);

/// Where a study in time's solution \a s ends when that is not its last
/// output time - a mode, a Frequency Domain step's frequency, a step at
/// rest's -, said; empty where it is.
QString studyEnd3(const Solution3& s);
/// The solution of \a at, its output time selected (null: none).
Solution3* select3(const Solutions3& set, const Instance3& at);

/// What an expression comes to over a 3D solution's domains
/// (Level::Domain), faces (Boundary) or edges (Edge) \a picked: its
/// integral, the volume (area, length) it is defined on, its least and
/// greatest - read at the quadrature's points and the cells' corners.
struct Over3 {
    double integral = 0, measure = 0;
    double min = std::numeric_limits<double>::infinity(), max = -std::numeric_limits<double>::infinity();
    bool any = false;
};
Over3 over3(const Solution3& solution, const Expression& e, Level level, const QVector<int>& picked);

/// \a e at the model's point \a x (m); none where no prism holds it, or it
/// is not finite there.
std::optional<double> evaluateAt3(const Solution3& solution, const Expression& e, const Vec3& x);

/// Evaluates a Derived Values node - global, integral, average, maximum,
/// minimum, pointeval - on a 3D solution as it is selected.
DerivedResult evaluateDerived3(const Solution3& solution, const Node& node);

} // namespace qucs_s::fem

#endif // QUCS_FEM3_RESULTS_H
