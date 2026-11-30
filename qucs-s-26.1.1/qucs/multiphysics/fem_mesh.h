/*
 * fem_mesh.h - a multiphysics model's mesh: triangles, Delaunay, of the
 *              sizes the model asks - a size for all, for some domains,
 *              boundaries or points, finer on curves and across narrow
 *              gaps, growing no faster than a rate - their angles made good
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_FEM_MESH_H
#define QUCS_FEM_MESH_H

#include "fem_geometry.h"

#include <array>
#include <functional>
#include <memory>
#include <vector>

namespace qucs_s::fem {

/*!
 * A mesh of triangles over a geometry's domains: its nodes (in the
 * geometry's unit), triangles (counter-clockwise), each one's domain; the
 * edges on the geometry's boundaries, each with its boundary and the curve
 * it lies on (a quadratic element's middle node goes on that curve); the
 * node at each point of the geometry.
 */
struct Mesh {
    std::vector<QPointF> nodes;
    std::vector<std::array<int, 3>> triangles;
    std::vector<int> domain;
    struct Edge {
        int a = -1, b = -1;      ///< nodes, in the boundary's direction
        int boundary = -1;
        int curve = -1;          ///< a curve of the topology (an arc's middle on it), or -1
        double ta = 0, tb = 0;   ///< its parameters at a and b
        int left = -1;           ///< the triangle on its left (the boundary's up side), or -1
        int right = -1;          ///< and on its right
    };
    std::vector<Edge> edges;
    std::vector<int> pointNode;  ///< each point of the geometry's node
    std::shared_ptr<const Topology> topology;
    double unitScale = 1e-3;

    // Its quality: the smallest angle (degrees); a triangle's quality, 1 for
    // an equilateral one, 0 a flat one - the worst, the mean, how many of
    // each tenth.
    double minAngle = 0;
    double minQuality = 0;
    double meanQuality = 0;
    std::array<int, 10> histogram{};
    /// Triangles whose smallest angle comes from the geometry (a sharp
    /// corner), not made better.
    int sharpCorners = 0;

    QRectF bounds() const;
    /// A triangle's quality: 4√3 A / (sum of its edges squared).
    double quality(int triangle) const;
    void computeStatistics();
};

/// The sizes a mesh is built to, in the geometry's unit.
struct MeshSizes {
    double hmax = 0, hmin = 0;
    /// The least a Size feature's own size is met to, when under hmin (0:
    /// hmin): its sizes met, while curvature and narrow regions still stop
    /// at hmin.
    double sizedMin = 0;
    /// The least any size is: a Size feature's, or hmin.
    double least() const { return sizedMin > 0 ? std::min(sizedMin, hmin) : hmin; }
    double growth = 1.3;
    double curvature = 0.3;
    double narrow = 1;
    std::vector<double> domainMax;     // by domain (infinite: none)
    std::vector<double> boundaryMax;   // by boundary
    std::vector<double> pointMax;      // by point
    std::vector<int> boundaryCount;    // elements on a boundary (0: by size)
    /// Sizes asked for at points (x, y, h): an adaptive refinement's.
    std::vector<std::array<double, 3>> points;
    /// By domain: kept Delaunay - a semiconductor's (drift-diffusion's box
    /// method weighs each edge as the Laplacian does, a weight below 0
    /// making carriers oscillate): its edges flipped after smoothing, a
    /// segment with an obtuse angle across it split.
    std::vector<char> delaunay;
    /// By boundary: the boundary it is moved from - a periodic condition's
    /// sides, meshed alike (-1: none) - and whether walked the other way.
    std::vector<int> copyOf;
    std::vector<char> copyReversed;
    /// The periodic conditions' sides (boundaries) and the move from the
    /// source's to the destination's (the geometry's unit): made the same
    /// node for node once triangulated, where refinement split one.
    struct Periodic {
        std::vector<int> source, destination;
        QPointF shift;
    };
    std::vector<Periodic> periodic;
    /// By domain: a layered region's - a rectangle of layers stacked along
    /// y (layerAxis 1) or x (0) - lateral size (0: not one) and elements
    /// across it: a structured grid of stretched triangles, not refined,
    /// its sides never split.
    std::vector<double> layerLateral;
    std::vector<int> layerCount;
    std::vector<char> layerAxis;
    /// Its lateral size at a wall - a material's side across its layers
    /// (layerWalls) -, the columns from it growing to the lateral size (0:
    /// a thirty-second of the lateral size).
    std::vector<double> layerWall;
    /// By boundary: a wall the columns are graded toward - between two of a
    /// semiconductor's domains of different materials (a heterojunction's
    /// side wall, an oxide aperture's edge).
    std::vector<char> layerWalls;
};

/// The sizes \a model's mesh node asks for on \a topology: its preset,
/// customized, and its Size and Distribution features. Errors in \a error.
MeshSizes meshSizes(const Model& model, const ParameterScope& parameters, const Topology& topology, QString* error);
/// The sizes Size features ask for (each with its feature's name), in the
/// geometry's unit \a unitName, met in \a s: one under hmin lowers the
/// least for Size features alone (MeshSizes::sizedMin) - or, Customize's
/// hmin given in \a model, hmin is kept and each said into \a problems.
void meetAskedSizes(MeshSizes& s, const Model& model, const ParameterScope& parameters, const std::vector<std::pair<double, QString>>& asked,
                    const QString& unitName, QStringList& problems);
/// The sizes for the whole of a geometry \a extent long (its largest side, in
/// its unit, \a unitScale metres) that \a model's mesh node asks for: its
/// preset's, customized - none of its features' (a 3D model's swept mesh, its
/// extent its height's too). Errors in \a error.
MeshSizes globalMeshSizes(const Model& model, const ParameterScope& parameters, double extent, double unitScale, QString* error);

/// A mesh built, or why not.
struct MeshBuild {
    std::shared_ptr<Mesh> mesh;
    QString error;
    QStringList warnings;
};

/// Called as the mesh is built: how far (0 to 1); false cancels.
using Progress = std::function<bool(double fraction, const QString& what)>;

/// Meshes \a topology to \a sizes.
MeshBuild buildMesh(std::shared_ptr<const Topology> topology, const MeshSizes& sizes, const Progress& progress = {});
/// Boundary edge \a e of \a m split at \a p, \a s of the way from its a to
/// its b: each triangle by it in two, the edges that bound them told (a
/// periodic side's, a 3D mesh's band's plan's matched to another's).
void splitBoundaryEdge(Mesh& m, int e, QPointF p, double s);
/// Each periodic condition of \a sizes' two sides made the same node for node:
/// a node of one moved onto the other where it has none, splitting its edge
/// there.
void matchPeriodicSides(Mesh& mesh, const MeshSizes& sizes);
/// Meshes \a model's geometry as its mesh node says.
MeshBuild buildMesh(const Model& model, const ParameterScope& parameters, std::shared_ptr<const Topology> topology,
                    const Progress& progress = {});

} // namespace qucs_s::fem

#endif // QUCS_FEM_MESH_H
