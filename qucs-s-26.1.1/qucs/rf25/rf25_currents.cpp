/*
 * rf25_currents.cpp - RF 2.5D: the current density as Results > Current
 * density draws it (rf25_currents.h).
 */
#include "rf25_currents.h"

#include "multiphysics/fem_expr.h"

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

/// The widths of \a n boxes whose blurs one after another are a Gaussian of
/// \a sigma (samples) to a few per cent: Kovesi's, odd widths, the first
/// ones the narrower.
std::vector<int> boxesForGauss(double sigma, int n)
{
    const double ideal = std::sqrt(12 * sigma * sigma / n + 1);
    int lower = int(std::floor(ideal));
    if (lower % 2 == 0) --lower;
    lower = std::max(lower, 1);
    const int upper = lower + 2;
    const double mIdeal = (12 * sigma * sigma - n * lower * lower - 4.0 * n * lower - 3.0 * n) / (-4.0 * lower - 4);
    const int m = int(std::lround(mIdeal));
    std::vector<int> out;
    for (int i = 0; i < n; ++i) out.push_back(i < m ? lower : upper);
    return out;
}

/// \a count values \a stride apart from \a data, blurred by a box of radius
/// \a r: each the sum of those within r of it (nought beyond the ends).
void boxSum(float* data, int count, int stride, int r, std::vector<double>& line)
{
    if (r < 1 || count < 1) return;
    line.assign(size_t(count), 0.0);
    for (int i = 0; i < count; ++i) line[size_t(i)] = data[qsizetype(i) * stride];
    double sum = 0;
    for (int i = 0; i <= std::min(r, count - 1); ++i) sum += line[size_t(i)];
    for (int i = 0; i < count; ++i) {
        data[qsizetype(i) * stride] = float(sum);
        const int in = i + r + 1, out = i - r;
        if (in < count) sum += line[size_t(in)];
        if (out >= 0) sum -= line[size_t(out)];
    }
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
    for (int i = 0; i < 60 && samplesAt(step) > kMostCurrentSamples; ++i)
        step *= std::max(1.01, std::sqrt(double(samplesAt(step)) / kMostCurrentSamples));
    if (how.resolution > 0 && step > asked)
        out.notes << tr("The current density is sampled every %1 µm, not the %2 µm asked: that would take more than %3 samples.")
                         .arg(step, 0, 'g', 3)
                         .arg(asked, 0, 'g', 3)
                         .arg(kMostCurrentSamples);
    out.step = step;

    const double spacing = across / std::max(2, how.arrowsAcross);
    out.spacing = spacing;
    std::vector<double> line;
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
        // Smoothed: a Gaussian within each conductor - its samples that touch
        // - of the samples' vectors over the samples' own weight (nought off
        // the metal), so that nothing spreads across a gap and its edges are
        // not dimmed by the gap beside them. Three boxes one after another:
        // a Gaussian to a few per cent, at a cost that does not grow with it.
        const double sigma = how.smoothing / step;
        if (how.smoothing > 0 && sigma >= 0.5) {
            const std::vector<int> widths = boxesForGauss(sigma, 3);
            std::vector<int> label(size_t(n), -1);
            std::vector<qsizetype> stack;
            int labels = 0;
            for (qsizetype start = 0; start < n; ++start) {
                if (owner[size_t(start)] < 0 || label[size_t(start)] >= 0) continue;
                // One conductor: its samples, and their box.
                int x0 = w, x1 = -1, y0 = h, y1 = -1;
                std::vector<qsizetype> members;
                stack.assign(1, start);
                label[size_t(start)] = labels;
                while (!stack.empty()) {
                    const qsizetype s = stack.back();
                    stack.pop_back();
                    members.push_back(s);
                    const int x = int(s % w), y = int(s / w);
                    x0 = std::min(x0, x);
                    x1 = std::max(x1, x);
                    y0 = std::min(y0, y);
                    y1 = std::max(y1, y);
                    const std::array<std::pair<int, int>, 4> near{{{x - 1, y}, {x + 1, y}, {x, y - 1}, {x, y + 1}}};
                    for (const auto& [nx, ny] : near) {
                        if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                        const qsizetype t = qsizetype(ny) * w + nx;
                        if (owner[size_t(t)] < 0 || label[size_t(t)] >= 0) continue;
                        label[size_t(t)] = labels;
                        stack.push_back(t);
                    }
                }
                const int bw = x1 - x0 + 1, bh = y1 - y0 + 1;
                const qsizetype bn = qsizetype(bw) * bh;
                std::array<std::vector<float>, 5> local;   // the weight, then the channels
                for (std::vector<float>& l : local) l.assign(size_t(bn), 0.f);
                for (const qsizetype s : members) {
                    const qsizetype at = qsizetype(s / w - y0) * bw + (s % w - x0);
                    local[0][size_t(at)] = 1.f;
                    for (int k = 0; k < 4; ++k) local[size_t(k + 1)][size_t(at)] = channel[size_t(k)][size_t(s)];
                }
                for (std::vector<float>& l : local)
                    for (const int width : widths) {
                        const int r = (width - 1) / 2;
                        for (int y = 0; y < bh; ++y) boxSum(l.data() + qsizetype(y) * bw, bw, 1, r, line);
                        for (int x = 0; x < bw; ++x) boxSum(l.data() + x, bh, bw, r, line);
                    }
                for (const qsizetype s : members) {
                    const qsizetype at = qsizetype(s / w - y0) * bw + (s % w - x0);
                    const float weight = local[0][size_t(at)];
                    for (int k = 0; k < 4; ++k) channel[size_t(k)][size_t(s)] = weight > 0 ? local[size_t(k + 1)][size_t(at)] / weight : 0.f;
                }
                ++labels;
            }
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

} // namespace qucs_s::rf25
