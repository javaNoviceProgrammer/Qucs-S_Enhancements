/*
 * rf25_currents.cpp - RF 2.5D: the current density as Results > Current
 * density draws it (rf25_currents.h).
 */
#include "rf25_currents.h"

#include "multiphysics/fem_expr.h"
#include "multiphysics/fem_problem.h"

#include <QCoreApplication>
#include <QHash>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

namespace qucs_s::rf25 {

namespace {

QString tr(const char* text)
{
    return QCoreApplication::translate("qucs_s::rf25", text);
}

/// \a a and \a b, either way round, as one key.
quint64 pairKey(int a, int b)
{
    return (quint64(quint32(std::min(a, b))) << 32) | quint32(std::max(a, b));
}

double dot(QPointF a, QPointF b)
{
    return a.x() * b.x() + a.y() * b.y();
}

/// Whether \a outline is a rectangle of the axes: its box is all of it.
bool isAxisRectangle(const QPolygonF& outline)
{
    const qsizetype n = outline.size() > 1 && outline.first() == outline.last() ? outline.size() - 1 : outline.size();
    if (n != 4) return false;
    for (qsizetype i = 0; i < n; ++i) {
        const QPointF a = outline.at(i), b = outline.at((i + 1) % n);
        if (a.x() != b.x() && a.y() != b.y()) return false;
    }
    return true;
}

/// e^(-z) I_k(z) for k = 0 to \a most: the modified Bessel functions,
/// scaled - the Chebyshev coefficients of e^(z x) over [-1, 1] times
/// e^(-z). By Miller's recurrence downwards from well past \a most,
/// normalised by e^z = I_0(z) + 2 (I_1(z) + I_2(z) + ...).
std::vector<double> scaledBessels(double z, int most)
{
    const int start = most + 40 + int(std::sqrt(40 * z));
    std::vector<double> b(size_t(start) + 2, 0.0);
    b[size_t(start)] = 1e-30;
    for (int k = start; k >= 1; --k) {
        b[size_t(k) - 1] = b[size_t(k) + 1] + (2.0 * k / z) * b[size_t(k)];
        if (b[size_t(k) - 1] > 1e200)
            for (int i = k - 1; i <= start; ++i) b[size_t(i)] *= 1e-200;
    }
    double sum = b[0];
    for (int k = 1; k <= start; ++k) sum += 2 * b[size_t(k)];
    std::vector<double> out(size_t(most) + 1);
    for (int k = 0; k <= most; ++k) out[size_t(k)] = b[size_t(k)] / sum;
    return out;
}

/// The metal's samples \a values (four floats each, interleaved) smoothed
/// by a Gaussian of \a sigma samples within the metal: the heat equation
/// run for sigma^2 / 2 on the samples \a near joins (eight a sample, -1
/// where none: the four beside it, then the four corners), nothing
/// crossing out of them - so a constant stays as it is, and nothing
/// spreads across a gap. Its Laplacian the isotropic nine points' (4 a
/// side, 1 a corner, over 6), whose spread is the same along every way:
/// a strip at 45 degrees smoothed along it as far as one along x, where
/// passes along the rows and columns reached little further than its
/// width. exp(t L) as a sum of Chebyshev polynomials of L, its terms
/// down to 1e-8: some 6 sigma passes over the samples, not the 2 sigma^2
/// of steps one at a time.
void diffuse(std::vector<float>& values, const std::vector<int>& near, double sigma)
{
    const int m = int(near.size() / 8);
    if (m == 0) return;
    // (Its spectrum within [-lambda, 0]: Gershgorin's, (4 * 4 + 4) / 6
    //  each way at most.)
    constexpr double lambda = 40.0 / 6;
    const double t = sigma * sigma / 2, z = t * lambda / 2;
    int degree = int(std::ceil(std::sqrt(2 * z * std::log(1e7)))) + 10;
    std::vector<double> c = scaledBessels(z, degree);
    for (int k = 1; k <= degree; ++k) c[size_t(k)] *= 2;
    while (degree > 1 && c[size_t(degree)] < 1e-8) --degree;
    // (Each sum of them is 1 at a constant - T_k(1) = 1 -: that sum made 1,
    //  so that a constant is kept to the rounding.)
    double sum = 0;
    for (int k = 0; k <= degree; ++k) sum += c[size_t(k)];
    for (int k = 0; k <= degree; ++k) c[size_t(k)] /= sum;
    std::vector<float> weight(size_t(m), 0.f);
    for (int i = 0; i < m; ++i)
        for (int k = 0; k < 8; ++k)
            if (near[size_t(i) * 8 + k] >= 0) weight[size_t(i)] += k < 4 ? 4.f : 1.f;
    // X = I + (2 / lambda) L, its spectrum within [-1, 1]; exp(t L) =
    // e^(-z) exp(z X) = sum of c_k T_k(X).
    const float scale = float(2 / lambda / 6);
    // (Each pass: into = X from, less minus's where it is given - T_(k+1) =
    //  2 X T_k - T_(k-1) -, and c times it added to the sum, all at once.)
    std::vector<float> result(values.size());
    const auto pass = [&](const std::vector<float>& from, std::vector<float>& into, const std::vector<float>* minus, float c) {
        qucs_s::fem::detail::parallelFor(m, [&](int begin, int end) {
            for (int i = begin; i < end; ++i) {
                const int* n = near.data() + size_t(i) * 8;
                const float* own = from.data() + size_t(i) * 4;
                float acc[4] = {0, 0, 0, 0};
                for (int k = 0; k < 8; ++k) {
                    if (n[k] < 0) continue;
                    const float w = k < 4 ? 4.f : 1.f;
                    const float* other = from.data() + size_t(n[k]) * 4;
                    for (int q = 0; q < 4; ++q) acc[q] += w * other[q];
                }
                float* out = into.data() + size_t(i) * 4;
                float* sum = result.data() + size_t(i) * 4;
                for (int q = 0; q < 4; ++q) {
                    const float x = own[q] + scale * (acc[q] - weight[size_t(i)] * own[q]);
                    out[q] = minus != nullptr ? 2 * x - (*minus)[size_t(i) * 4 + q] : x;
                    sum[q] += c * out[q];
                }
            }
        });
    };
    std::vector<float> before = values, now(values.size()), next(values.size());
    for (size_t i = 0; i < values.size(); ++i) result[i] = float(c[0]) * before[i];
    if (degree >= 1) pass(before, now, nullptr, float(c[1]));
    for (int k = 2; k <= degree; ++k) {
        pass(now, next, &before, float(c[size_t(k)]));
        std::swap(before, now);
        std::swap(now, next);
    }
    values = std::move(result);
}

} // namespace

bool CurrentDrawing::operator==(const CurrentDrawing& o) const
{
    return drive == o.drive && quantity == o.quantity && phase == o.phase && decibels == o.decibels && decades == o.decades
           && bands == o.bands && interpolation == o.interpolation && smoothing == o.smoothing && resolution == o.resolution
           && arrows == o.arrows && arrowsAcross == o.arrowsAcross;
}

CurrentDrawing currentDrawingOf(const Model& model, QStringList* problems)
{
    CurrentDrawing out;
    const Node* results = model.root.child(QStringLiteral("rf_results"));
    const Node* node = results != nullptr ? results->child(QStringLiteral("rf_current_density")) : nullptr;
    if (node == nullptr) return out;
    const QString where = nameOf(*node);
    const auto said = [&](const QString& text) {
        if (problems != nullptr) *problems << text;
    };
    fem::Scope scope(&fem::Scope::builtins());
    for (const fem::Model::Parameter& p : model.parameters()) {
        const fem::Expression e = fem::Expression::compile(p.expression, scope);
        if (e.isValid() && e.isConstant()) scope.setConstant(p.name, e.constant(), e.dim());
    }
    // (An expression of the parameters; one that does not read, or is out of
    //  its range, said and its default kept.)
    const auto number = [&](const QString& key, double low, double high, const QString& range, double* into) {
        const QString text = textOf(*node, key).trimmed();
        if (text.isEmpty()) return;
        const fem::Expression e = fem::Expression::compile(text, scope);
        if (!e.isValid() || !e.isConstant() || !std::isfinite(e.constant())) {
            said(tr("%1: %2 is not a number (%3): its default is taken.").arg(where, key, e.isValid() ? tr("not a constant") : e.error()));
            return;
        }
        if (e.constant() < low || e.constant() > high) {
            said(tr("%1: %2 is %3, where it is %4: its default is taken.").arg(where, key).arg(e.constant()).arg(range));
            return;
        }
        *into = e.constant();
    };
    out.drive = textOf(*node, QStringLiteral("drive")) == QLatin1String("ampere") ? CurrentDrawing::Ampere : CurrentDrawing::Wave;
    const QString quantity = textOf(*node, QStringLiteral("quantity"));
    out.quantity = quantity == QLatin1String("instant") ? CurrentDrawing::Instant
                   : quantity == QLatin1String("x")     ? CurrentDrawing::AlongX
                   : quantity == QLatin1String("y")     ? CurrentDrawing::AlongY
                   : quantity == QLatin1String("peak")  ? CurrentDrawing::Peak
                                                        : CurrentDrawing::Magnitude;
    number(QStringLiteral("phase"), -1e6, 1e6, tr("within a million degrees"), &out.phase);
    out.decibels = textOf(*node, QStringLiteral("scale")) != QLatin1String("linear");
    number(QStringLiteral("decades"), 0.5, 15, tr("from 0.5 to 15"), &out.decades);
    double bands = out.bands;
    number(QStringLiteral("bands"), 0, 256, tr("from 2 to 256, or nought"), &bands);
    if (bands == 1 || bands != std::round(bands)) said(tr("%1: bands is %2, where it is a whole number from 2 to 256, or nought: its default is taken.").arg(where).arg(bands));
    else out.bands = int(bands);
    const QString interpolation = textOf(*node, QStringLiteral("interpolation"));
    out.interpolation = interpolation == QLatin1String("linear")   ? CurrentDrawing::Linear
                        : interpolation == QLatin1String("smooth") ? CurrentDrawing::Smooth
                                                                   : CurrentDrawing::Flat;
    // (Lengths in metres, as every length of the model is; drawn in µm.)
    double smoothing = 0, resolution = 0;
    number(QStringLiteral("smoothing"), 0, 1, tr("from nought to a metre"), &smoothing);
    number(QStringLiteral("resolution"), 0, 1, tr("from nought to a metre"), &resolution);
    out.smoothing = smoothing * 1e6;
    out.resolution = resolution * 1e6;
    out.arrows = flagOf(*node, QStringLiteral("arrows"));
    double across = out.arrowsAcross;
    number(QStringLiteral("arrows_across"), 2, 400, tr("from 2 to 400"), &across);
    out.arrowsAcross = int(std::lround(across));
    return out;
}

double currentValue(const CurrentVector& j, CurrentDrawing::Quantity quantity, double phase)
{
    switch (quantity) {
    case CurrentDrawing::Instant: {
        const Complex turn = std::polar(1.0, phase * M_PI / 180);
        return std::hypot((j.x * turn).real(), (j.y * turn).real());
    }
    case CurrentDrawing::AlongX:
        return std::abs(j.x);
    case CurrentDrawing::AlongY:
        return std::abs(j.y);
    case CurrentDrawing::Peak: {
        // |Re(J e^(jt))|^2 = (|Jx|^2 + |Jy|^2)/2 + Re((Jx^2 + Jy^2) e^(2jt))/2,
        // largest where the second term is |Jx^2 + Jy^2|/2: the ellipse's
        // half major axis.
        const double sum = std::norm(j.x) + std::norm(j.y);
        return std::sqrt(std::max(0.0, 0.5 * (sum + std::abs(j.x * j.x + j.y * j.y))));
    }
    case CurrentDrawing::Magnitude:
        break;
    }
    return j.magnitude();
}

CurrentPicture currentPicture(const Mesh& mesh, const FullWave& solved, const QList<Complex>& runs, const CurrentDrawing& how,
                              const QSet<QString>& leftOut)
{
    CurrentPicture out;
    const QHash<int, CurrentVector> cells = currentVectorsOf(solved, runs);
    const int nc = int(mesh.cells.size());

    // Linear: along each of a cell's two axes (its own frame's, where it is
    // turned), the current across its edges on the one side and on the
    // other, each at its run's middle.
    struct Side {
        Complex value;
        double at = 0;
        int count = 0;
        QList<int> beside;   // the cells its runs reach
    };
    struct Axes {
        QPointF u, v;
        std::array<Side, 4> sides;   // u below, u above, v below, v above
    };
    QHash<int, Axes> axes;
    if (how.interpolation != CurrentDrawing::Flat) {
        const int nr = int(std::min({solved.geometry.size(), solved.ends.size(), runs.size()}));
        for (int r = 0; r < nr; ++r) {
            const Filament& f = solved.geometry.at(r);
            if (!(f.width > 0) || f.z0 != f.z1) continue;
            double dx = 0, dy = 0;
            f.direction(&dx, &dy, nullptr);
            const Complex j = runs.at(r) / f.width;
            const QPointF middle = (f.from + f.to) * 0.5e6;   // µm
            for (const int cell : {solved.ends.at(r).first, solved.ends.at(r).second}) {
                if (cell < 0 || cell >= nc || solved.viaCells.contains(cell)) continue;
                const int other = cell == solved.ends.at(r).first ? solved.ends.at(r).second : solved.ends.at(r).first;
                const MeshCell& c = mesh.cells.at(cell);
                auto it = axes.find(cell);
                if (it == axes.end()) {
                    Axes a;
                    a.u = QPointF(std::cos(c.angle), std::sin(c.angle));
                    a.v = QPointF(-std::sin(c.angle), std::cos(c.angle));
                    it = axes.insert(cell, a);
                }
                const double du = dx * it->u.x() + dy * it->u.y(), dv = dx * it->v.x() + dy * it->v.y();
                const bool alongU = std::abs(du) >= std::abs(dv);
                const double s = dot(middle - c.centre, alongU ? it->u : it->v);
                Side& side = it->sides[size_t((alongU ? 0 : 2) + (s < 0 ? 0 : 1))];
                side.value += j * (alongU ? du : dv);
                side.at += s;
                ++side.count;
                if (other >= 0 && other < nc && !solved.viaCells.contains(other)) side.beside << other;
            }
        }
        for (Axes& a : axes)
            for (Side& s : a.sides)
                if (s.count > 0) {
                    s.value /= double(s.count);
                    s.at /= s.count;
                }
    }
    const auto between = [](const Side& below, const Side& above, double q) {
        if (below.count == 0 && above.count == 0) return Complex(0, 0);
        // (A side with no run - the metal's edge, a port's face - takes the
        //  other's value: no current across it is made up.)
        if (below.count == 0) return above.value;
        if (above.count == 0) return below.value;
        if (!(above.at > below.at)) return 0.5 * (below.value + above.value);
        const double t = std::clamp((q - below.at) / (above.at - below.at), 0.0, 1.0);
        return below.value + t * (above.value - below.value);
    };
    // A cell's current along \a axis (its own u or v) at \a p, linear.
    const auto alongAt = [&](const Axes& a, int cell, QPointF p, QPointF axis) {
        const QPointF off = p - mesh.cells.at(cell).centre;
        const Complex ju = between(a.sides[0], a.sides[1], dot(off, a.u));
        const Complex jv = between(a.sides[2], a.sides[3], dot(off, a.v));
        return ju * dot(a.u, axis) + jv * dot(a.v, axis);
    };
    const auto vectorAt = [&](int cell, QPointF p) {
        const auto it = axes.constFind(cell);
        if (it == axes.cend()) return cells.value(cell);
        const QPointF off = p - mesh.cells.at(cell).centre;
        Complex ju = between(it->sides[0], it->sides[1], dot(off, it->u));
        Complex jv = between(it->sides[2], it->sides[3], dot(off, it->v));
        if (how.interpolation == CurrentDrawing::Smooth) {
            // Across its way: toward the cell beside it on that side, the
            // one nearest along it, as far as their middles are apart - at
            // their edge, half way, as the neighbour has it from its side.
            const auto towards = [&](Complex own, QPointF axis, QPointF across, const Side& below, const Side& above) {
                const double q = dot(off, across);
                const Side& side = q < 0 ? below : above;
                int nearest = -1;
                double best = 0;
                for (const int n : side.beside) {
                    const double d = std::abs(dot(mesh.cells.at(n).centre - p, axis));
                    if (nearest < 0 || d < best) {
                        nearest = n;
                        best = d;
                    }
                }
                const auto other = nearest >= 0 ? axes.constFind(nearest) : axes.cend();
                if (other == axes.cend()) return own;
                const double apart = std::abs(dot(mesh.cells.at(nearest).centre - mesh.cells.at(cell).centre, across));
                if (!(apart > 0)) return own;
                const double t = std::clamp(std::abs(q) / apart, 0.0, 1.0);
                return (1 - t) * own + t * alongAt(*other, nearest, p, axis);
            };
            const Complex u = towards(ju, it->u, it->v, it->sides[2], it->sides[3]);
            const Complex v = towards(jv, it->v, it->u, it->sides[0], it->sides[1]);
            ju = u;
            jv = v;
        }
        return CurrentVector{ju * it->u.x() + jv * it->v.x(), ju * it->u.y() + jv * it->v.y()};
    };

    // The layers, in the order the mesh has them, and each one's box.
    QStringList order;
    QHash<QString, QList<int>> byLayer;
    QHash<QString, QRectF> boxes;
    QRectF all;
    for (int c = 0; c < nc; ++c) {
        const MeshCell& cell = mesh.cells.at(c);
        if (solved.viaCells.contains(c) || leftOut.contains(cell.layer) || cell.outline.size() < 3) continue;
        if (!byLayer.contains(cell.layer)) order << cell.layer;
        byLayer[cell.layer] << c;
        const QRectF box = cell.outline.boundingRect();
        boxes[cell.layer] = boxes.value(cell.layer).isNull() ? box : boxes.value(cell.layer).united(box);
        all = all.isNull() ? box : all.united(box);
    }
    if (order.isEmpty() || !(all.width() > 0 || all.height() > 0)) return out;
    const double across = std::max(all.width(), all.height());
    double step = how.resolution > 0 ? how.resolution : across / kCurrentSamplesAcross;
    const auto samplesAt = [&](double s) {
        qint64 n = 0;
        for (const QString& layer : std::as_const(order)) {
            const QRectF& b = boxes.value(layer);
            n += qint64(std::max(1.0, std::ceil(b.width() / s))) * qint64(std::max(1.0, std::ceil(b.height() / s)));
        }
        return n;
    };
    const double asked = step;
    // (Smoothed, no finer than a part of its sigma: what is finer it
    //  smooths away, and its cost grows with sigma in samples.)
    const bool bySmoothing = how.smoothing > 0 && how.smoothing / step > kMostSigmaSamples;
    if (bySmoothing) step = how.smoothing / kMostSigmaSamples;
    const double smoothed = step;
    for (int i = 0; i < 60 && samplesAt(step) > kMostCurrentSamples; ++i)
        step *= std::max(1.01, std::sqrt(double(samplesAt(step)) / kMostCurrentSamples));
    // (Said whether the step was asked or chosen: a thousandth of the
    //  layout's side over three layers is past the limit too.)
    if (step > smoothed)
        out.notes << (how.resolution > 0
                          ? tr("The current density is sampled every %1 µm, not the %2 µm asked: that would take more than %3 samples.")
                          : tr("The current density is sampled every %1 µm, not a thousandth of the layout's side (%2 µm): over its "
                               "layers that would take more than %3 samples."))
                         .arg(step, 0, 'g', 3)
                         .arg(asked, 0, 'g', 3)
                         .arg(kMostCurrentSamples);
    else if (bySmoothing)
        out.notes << (how.resolution > 0
                          ? tr("The current density is sampled every %1 µm, not the %2 µm asked: a %3th of the smoothing's sigma, finer "
                               "than which it smooths away.")
                          : tr("The current density is sampled every %1 µm, not a thousandth of the layout's side (%2 µm): a %3th of "
                               "the smoothing's sigma, finer than which it smooths away."))
                         .arg(step, 0, 'g', 3)
                         .arg(asked, 0, 'g', 3)
                         .arg(kMostSigmaSamples);
    // (The cells a run joins: the current's own paths, which the smoothing
    //  follows.)
    QSet<quint64> joined;
    if (how.smoothing > 0)
        for (const QPair<int, int>& e : solved.ends)
            if (e.first >= 0 && e.second >= 0) joined.insert(pairKey(e.first, e.second));
    out.step = step;

    const double spacing = across / std::max(2, how.arrowsAcross);
    out.spacing = spacing;
    for (const QString& layer : std::as_const(order)) {
        const QRectF b = boxes.value(layer);
        CurrentRaster raster;
        raster.layer = layer;
        raster.step = step;
        raster.width = int(std::max(1.0, std::ceil(b.width() / step)));
        raster.height = int(std::max(1.0, std::ceil(b.height() / step)));
        raster.box = QRectF(b.left(), b.top(), raster.width * step, raster.height * step);
        const int w = raster.width, h = raster.height;
        const qsizetype n = qsizetype(w) * h;
        // Which cell each sample is in: its middle within the cell's outline.
        std::vector<int> owner(size_t(n), -1);
        for (const int c : byLayer.value(layer)) {
            const MeshCell& cell = mesh.cells.at(c);
            const QRectF box = cell.outline.boundingRect();
            const bool rectangle = isAxisRectangle(cell.outline);
            const int i0 = std::max(0, int(std::ceil((box.left() - b.left()) / step - 0.5)));
            const int i1 = std::min(w - 1, int(std::floor((box.right() - b.left()) / step - 0.5)));
            const int j0 = std::max(0, int(std::ceil((box.top() - b.top()) / step - 0.5)));
            const int j1 = std::min(h - 1, int(std::floor((box.bottom() - b.top()) / step - 0.5)));
            bool any = false;
            for (int j = j0; j <= j1; ++j)
                for (int i = i0; i <= i1; ++i) {
                    const QPointF p(b.left() + (i + 0.5) * step, b.top() + (j + 0.5) * step);
                    if (!rectangle && !cell.outline.containsPoint(p, Qt::OddEvenFill)) continue;
                    owner[size_t(qsizetype(j) * w + i)] = c;
                    any = true;
                }
            // (A cell narrower than a sample still has one: the one at its
            //  middle, where no other has it - a thin strip is not lost.)
            if (!any) {
                const int i = std::clamp(int((cell.centre.x() - b.left()) / step), 0, w - 1);
                const int j = std::clamp(int((cell.centre.y() - b.top()) / step), 0, h - 1);
                int& o = owner[size_t(qsizetype(j) * w + i)];
                if (o < 0) o = c;
            }
        }
        // Each sample's vector: re and im of x, re and im of y.
        std::array<std::vector<float>, 4> channel;
        for (std::vector<float>& ch : channel) ch.assign(size_t(n), 0.f);
        for (qsizetype s = 0; s < n; ++s) {
            const int c = owner[size_t(s)];
            if (c < 0) continue;
            const QPointF p(b.left() + (s % w + 0.5) * step, b.top() + (s / w + 0.5) * step);
            const CurrentVector v = vectorAt(c, p);
            channel[0][size_t(s)] = float(v.x.real());
            channel[1][size_t(s)] = float(v.x.imag());
            channel[2][size_t(s)] = float(v.y.real());
            channel[3][size_t(s)] = float(v.y.imag());
        }
        // Smoothed: a Gaussian within the metal, of the samples' vectors -
        // the heat equation run on the metal's samples (diffuse()), two of
        // them joined where they are of one cell, or of two cells a run
        // joins: the current's own paths, so nothing spreads across a gap -
        // between conductors, or between a meander's turns, which a blur of
        // the plane cancelled where they carry their currents opposite
        // ways - and the edges are not dimmed by the gap beside them. The
        // same along every way, as passes along the rows and the columns
        // were not.
        const double sigma = how.smoothing / step;
        if (how.smoothing > 0 && sigma >= 0.5) {
            std::vector<int> index(size_t(n), -1);
            std::vector<qsizetype> metal;
            for (qsizetype s = 0; s < n; ++s)
                if (owner[size_t(s)] >= 0) {
                    index[size_t(s)] = int(metal.size());
                    metal.push_back(s);
                }
            const int m = int(metal.size());
            const auto joinedCells = [&](int a, int b) { return a == b || joined.contains(pairKey(a, b)); };
            std::vector<int> near(size_t(m) * 8, -1);
            static constexpr std::array<std::pair<int, int>, 8> around{{{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, 1}, {1, -1}, {-1, -1}}};
            for (int i = 0; i < m; ++i) {
                const qsizetype s = metal[size_t(i)];
                const int x = int(s % w), y = int(s / w), own = owner[size_t(s)];
                for (int k = 0; k < 8; ++k) {
                    const int nx = x + around[size_t(k)].first, ny = y + around[size_t(k)].second;
                    if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                    const qsizetype t = qsizetype(ny) * w + nx;
                    const int other = owner[size_t(t)];
                    if (other < 0 || !joinedCells(own, other)) continue;
                    near[size_t(i) * 8 + k] = index[size_t(t)];
                }
            }
            std::vector<float> values(size_t(m) * 4);
            for (int i = 0; i < m; ++i)
                for (int q = 0; q < 4; ++q) values[size_t(i) * 4 + q] = channel[size_t(q)][size_t(metal[size_t(i)])];
            diffuse(values, near, sigma);
            for (int i = 0; i < m; ++i)
                for (int q = 0; q < 4; ++q) channel[size_t(q)][size_t(metal[size_t(i)])] = values[size_t(i) * 4 + q];
        }
        const auto vectorOf = [&](qsizetype s) {
            return CurrentVector{Complex(channel[0][size_t(s)], channel[1][size_t(s)]), Complex(channel[2][size_t(s)], channel[3][size_t(s)])};
        };
        raster.values.resize(n);
        for (qsizetype s = 0; s < n; ++s) {
            if (owner[size_t(s)] < 0) {
                raster.values[s] = std::numeric_limits<float>::quiet_NaN();
                continue;
            }
            const double v = currentValue(vectorOf(s), how.quantity, how.phase);
            raster.values[s] = float(v);
            out.most = std::max(out.most, v);
        }
        // Its arrows: on a grid over the whole layout, where it is metal, the
        // way the current goes at the phase given.
        if (how.arrows) {
            const Complex turn = std::polar(1.0, how.phase * M_PI / 180);
            const int ai0 = int(std::ceil((b.left() - all.left()) / spacing - 0.5)), ai1 = int(std::floor((b.right() - all.left()) / spacing - 0.5));
            const int aj0 = int(std::ceil((b.top() - all.top()) / spacing - 0.5)), aj1 = int(std::floor((b.bottom() - all.top()) / spacing - 0.5));
            for (int aj = aj0; aj <= aj1; ++aj)
                for (int ai = ai0; ai <= ai1; ++ai) {
                    const QPointF p(all.left() + (ai + 0.5) * spacing, all.top() + (aj + 0.5) * spacing);
                    const int i = int((p.x() - b.left()) / step), j = int((p.y() - b.top()) / step);
                    if (i < 0 || j < 0 || i >= w || j >= h) continue;
                    const qsizetype s = qsizetype(j) * w + i;
                    if (owner[size_t(s)] < 0) continue;
                    const CurrentVector v = vectorOf(s);
                    const QPointF now((v.x * turn).real(), (v.y * turn).real());
                    const double size = std::hypot(now.x(), now.y());
                    if (!(size > 0)) continue;
                    out.arrows << CurrentArrow{p, now / size, size};
                }
        }
        out.layers << raster;
    }
    return out;
}

QImage currentImage(const CurrentRaster& raster, const std::function<QRgb(float)>& colourOf)
{
    QImage image(raster.width, raster.height, QImage::Format_ARGB32);
    image.fill(Qt::transparent);
    for (int j = 0; j < raster.height; ++j) {
        auto* row = reinterpret_cast<QRgb*>(image.scanLine(raster.height - 1 - j));
        for (int i = 0; i < raster.width; ++i) {
            const float v = raster.values.at(qsizetype(j) * raster.width + i);
            if (!std::isfinite(v)) continue;
            const QRgb c = colourOf(v);
            if (c != 0) row[i] = c;
        }
    }
    return image;
}

} // namespace qucs_s::rf25
