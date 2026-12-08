/*
 * rf25_currents.h - RF 2.5D: a full-wave solve's surface current density as
 * the Results > Current density node draws it - what of it (its magnitude,
 * its value at a phase, its x or its y), on what scale, and sampled finer
 * than the mesh where it is asked.
 *
 * The solve gives each run's current: the current across the edge between
 * two cells. A cell's density is the mean of its runs along each direction
 * (currentVectorsOf()), one value the whole cell over - which on a coarse
 * mesh draws as blocks. Sampled, each cell is read at points of a grid:
 *
 *  - flat: the cell's own value at each of its points, as before;
 *  - linear: along each of the cell's two axes, the current between the
 *    runs on its one side and those on its other, each at its run's
 *    middle - the current across each edge as the solve has it, and
 *    nothing it does not say. A side with no run (the metal's edge, a
 *    port's face) takes the other side's value: a current across it is not
 *    made up. Across its way the current stays the cell's: a row of cells
 *    still shows as a step;
 *  - smooth: linear, and across its way between the cell and the cell
 *    beside it there - the one its run on that side reaches -, each at its
 *    middle, so that it meets its neighbour's at their edge. At the
 *    metal's edge, where there is none, the cell's own: the current that
 *    crowds there is not spread inwards.
 *
 * and then, where a width is given, smoothed by a Gaussian of it - within
 * the metal alone, as heat spreads in it: along the current's own paths
 * (a cell's points, and the cells a run joins), the same along every way,
 * so that no current is spread across a gap, between two conductors or
 * between the turns of one (a meander's, a spiral's) - and of the vector,
 * so that currents that oppose each other cancel as a probe of that size
 * would read them. Neither
 * makes the solve finer: a finer mesh does. Smoothing wider than a cell
 * also spreads the current that crowds at a metal's edges, which is real.
 */
#ifndef QUCS_RF25_CURRENTS_H
#define QUCS_RF25_CURRENTS_H

#include "rf25_fullwave.h"
#include "rf25_mesh.h"
#include "rf25_model.h"

#include <QImage>
#include <QList>
#include <QPointF>
#include <QRectF>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>

namespace qucs_s::rf25 {

/// How the current density is drawn: the Results > Current density node's
/// settings (currentDrawingOf()).
struct CurrentDrawing {
    /// A wave of a watt into the port, the others ended in their own
    /// references - what a circuit does to it -; or an ampere, the others
    /// open.
    enum Drive { Wave, Ampere };
    Drive drive = Wave;
    /// Its magnitude, sqrt(|Jx|^2 + |Jy|^2) - the cells' currentDensity():
    /// the peak over a cycle where x and y are in phase, above it by up to
    /// sqrt(2) where they are not (a current that turns round); its peak,
    /// the largest |Re(J e^(j phase))| over a cycle; |Re(J e^(j phase))|,
    /// the current at that instant; or |Jx|, |Jy| alone.
    enum Quantity { Magnitude, Instant, AlongX, AlongY, Peak };
    Quantity quantity = Magnitude;
    double phase = 0;            ///< degrees: the instant's, and the arrows'
    bool decibels = true;        ///< on a scale of decibels, else linear
    double decades = 3;          ///< the decibels' range, in decades below the largest
    int bands = 24;              ///< colours; nought: as many as can be told apart
    enum Interpolation { Flat, Linear, Smooth };
    Interpolation interpolation = Flat;
    double smoothing = 0;        ///< µm, the Gaussian's sigma; nought: none
    double resolution = 0;       ///< µm, a sample's side; nought: chosen from the layout's size
    bool arrows = false;         ///< arrows of Re(J e^(j phase)) over it
    int arrowsAcross = 40;       ///< how many across the layout's longer side

    /// Whether it is drawn sampled, not cell by cell.
    bool sampled() const { return interpolation != Flat || smoothing > 0; }
    bool operator==(const CurrentDrawing& o) const;
};

/// \a model's Results > Current density node read; a setting that does not
/// read (an expression not a number, one out of range) left as its default,
/// and said in \a problems. A model with none: the defaults.
CurrentDrawing currentDrawingOf(const Model& model, QStringList* problems = nullptr);

/// \a j as \a quantity of it, at \a phase degrees for the instant's.
double currentValue(const CurrentVector& j, CurrentDrawing::Quantity quantity, double phase);

/// One layer's current density sampled on a grid: \a width by \a height
/// points \a step apart, the first at \a box's lowest x and y plus half a
/// step, row by row from the lowest y. NaN off the metal.
struct CurrentRaster {
    QString layer;
    QRectF box;            ///< µm: the grid's, whole samples
    double step = 0;       ///< µm
    int width = 0, height = 0;
    QVector<float> values;
};

/// An arrow of the current's way at an instant: where, its unit direction
/// (µm's axes, y up), and how much (the drawing's quantity there).
struct CurrentArrow {
    QPointF at;
    QPointF along;
    double value = 0;
};

/// The current density sampled as \a how says, on each layer of \a mesh's
/// cells but those in \a leftOut - a via's own cells are not sampled (drawn
/// as their cells) -, and its arrows where it asks for them; \a most the
/// largest value sampled, and in \a notes what was changed from what it asks
/// (a resolution, given or chosen, coarsened to keep the samples within
/// kMostCurrentSamples).
struct CurrentPicture {
    QList<CurrentRaster> layers;
    QList<CurrentArrow> arrows;
    double most = 0;
    double step = 0;      ///< µm, the samples' side
    double spacing = 0;   ///< µm, the arrows' grid's
    QStringList notes;
};
/// The most samples a picture takes over all its layers.
constexpr qint64 kMostCurrentSamples = 2500000;
/// Samples across the layout's longer side, where no resolution is given.
constexpr int kCurrentSamplesAcross = 1000;
/// The most samples a smoothing's sigma spans: a finer step is coarsened to
/// it (what is finer it smooths away), so that its cost, which grows with
/// sigma in samples, stays within bounds.
constexpr int kMostSigmaSamples = 24;
/// The most it spans where two samples are kept across the narrowest
/// metal drawn (Mesh::narrowestByLayer) at a finer step than
/// kMostSigmaSamples gives.
constexpr int kMostSigmaSamplesNarrow = 48;
CurrentPicture currentPicture(const Mesh& mesh, const FullWave& solved, const QList<Complex>& runs, const CurrentDrawing& how,
                              const QSet<QString>& leftOut = {});

/// \a raster as a picture: a pixel a sample, coloured by \a colourOf (0,
/// transparent: none - off the metal, or below the scale), its first row
/// the highest y, as the layout is seen.
QImage currentImage(const CurrentRaster& raster, const std::function<QRgb(float)>& colourOf);

} // namespace qucs_s::rf25

#endif
