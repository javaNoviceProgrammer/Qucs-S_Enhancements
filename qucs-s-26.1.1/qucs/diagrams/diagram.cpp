/***************************************************************************
                                diagram.cpp
                               -------------
    begin                : Thu Oct 2 2003
    copyright            : (C) 2003, 2004, 2005 by Michael Margraf
    email                : michael.margraf@alumni.tu-berlin.de
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/

/*!
  \class Diagram
  \brief The Diagram class is a superclass for diagrams.

  \todo Should probably use QFontMetrics::boundingRect(QString).width instead
        of QFontMetrics::width(QString), since only the first gives the actual
	width (see Qt docs)
*/

#if HAVE_CONFIG_H

# include <config.h>

#endif

#include <cstdlib>
#include <cmath>
#include <cfloat>

#if HAVE_IEEEFP_H
# include <ieeefp.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <climits>
#include <limits>
#include <memory>
#include <clocale>
#include <cstring>
#include <exception>
#include <future>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>

#include "diagram.h"
#include "main.h"
#include "mnemo.h"
#include "schematic.h"

#include "rect3ddiagram.h"
#include "misc.h"
#include "datasetfile.h"
#include "dataset.h"
#include <QHash>
#include "ink.h"

#include <QTextStream>
#include <QMessageBox>
#include <QRegularExpression>
#include <QDateTime>
#include <QPainter>
#include <QDebug>
#include <QtAlgorithms>
#include "qucs_assert.h"

Diagram::Diagram(int _cx, int _cy) {
    static std::atomic<quint64> serials{0};
    a_serial = ++serials;
    cx = _cx;
    cy = _cy;

    // x1, x2, y1, y2 are the selectable boundings of the diagram, but these
    // are the real boundings. They are set in "createAxisLabels()".
    Bounding_x1 = Bounding_x2 = Bounding_y1 = Bounding_y2 = 0;

    xAxis.numGraphs = yAxis.numGraphs = zAxis.numGraphs = 0;
    xAxis.min = xAxis.low =
    yAxis.min = yAxis.low = zAxis.min = zAxis.low = 0.0;
    xAxis.max = xAxis.up =
    yAxis.max = yAxis.up = zAxis.max = zAxis.up = 1.0;
    xAxis.GridOn = yAxis.GridOn = true;
    zAxis.GridOn = false;
    xAxis.log = yAxis.log = zAxis.log = false;
    xAxis.Units = Axis::NoUnits;
    yAxis.Units = Axis::NoUnits;
    zAxis.Units = Axis::NoUnits;

    xAxis.limit_min = yAxis.limit_min = zAxis.limit_min = 0.0;
    xAxis.limit_max = yAxis.limit_max = zAxis.limit_max = 1.0;
    xAxis.step = yAxis.step = zAxis.step = 1.0;
    xAxis.autoScale = yAxis.autoScale = zAxis.autoScale = true;

    rotX = 315;  // for 3D diagram
    rotY = 0;
    rotZ = 225;
    hideLines = true;  // hide invisible lines

    notation = qucs_s::numberformat::Notation::Engineering;
    notationDecimals = -1;
    legendPos = LegendOff;

    Type = isDiagram;
    isSelected = false;
    GridPen = QPen(Qt::lightGray, 0);
}

Diagram::~Diagram() {
    qDeleteAll(Graphs);
    qDeleteAll(Arcs);
    qDeleteAll(Lines);
    qDeleteAll(Texts);
}

/*!
   Paint function for most diagrams (cartesian, smith, polar, ...)
*/
void Diagram::paint(QPainter *p) {
    paintDiagram(p);
    paintMarkers(p);
}

void Diagram::paintDiagram(QPainter *painter) {
    // Each part in its theme's colour, on the paper in use (the canvas's).
    const Colors colors = this->colors();
    paintBackground(painter, colors);
    painter->save();

    painter->translate(cx, cy);
    painter->save();
    {
        // Inside the frame: what is in a colour of its own (the traces, a
        // warning) fitted to the plot area, as the markers' are.
        const qucs_s::ink::Paper inside(colors.inside);
        for (qucs::Line* line : Lines) {
            painter->setPen(line->part ? colors.pen(line->penHint(), line->part) : qucs_s::ink::on(line->penHint()));
            painter->drawLine(QLineF{line->x1, - line->y1, line->x2, - line->y2});
        }

        for (qucs::Arc* arc : Arcs) {
            painter->setPen(arc->part ? colors.pen(arc->penHint(), arc->part) : qucs_s::ink::on(arc->penHint()));
            painter->drawArc(QRectF{arc->x, - arc->y, arc->w, arc->h}, arc->angle, arc->arclen);
        }

        painter->scale(1.0, -1.0); // make Y-axis grow upwards
        paintBehindGraphs(painter);
        // (The ghosts first, behind the others.)
        if (paintsGraphs())
            for (const bool ghosts : {true, false})
                for (Graph *pg: Graphs)
                    if (pg->ghost == ghosts && !pg->hidden) pg->paint(painter);
        paintLimits(painter);
    }
    painter->restore();  // to translated(cx, cy) with no negative y-scale

    {
        // (A graph's name on an axis, in its colour: fitted to the paper
        // around the frame.)
        const qucs_s::ink::Paper outside(colors.outside);
        // (Each in its font: the document font unless one is chosen.)
        const QFont base = painter->font();
        for (Text *pt: Texts) {
            painter->save();

            painter->setFont(drawnFont(roleOf(*pt), base));
            painter->setPen(pt->part ? colors.part[pt->part] : qucs_s::ink::on(pt->Color));
            painter->translate(pt->x, -pt->y);
            painter->rotate(pt->angle());
            painter->drawText(0, 0, pt->s);

            painter->restore();
        }
    }

    paintInFront(painter, colors);
    paintLegend(painter, colors);
    paintVerdict(painter);

    // The title, centred above the frame.
    if (!title.isEmpty()) {
        const QFont base = painter->font();
        painter->save();
        painter->setFont(drawnFont(FontRole::Title, base));
        painter->setPen(colors.of(Part::Title));
        const QFontMetricsF fm(painter->font());
        const qreal w = fm.horizontalAdvance(title);
        painter->drawText(QPointF(x2 / 2.0 - w / 2, -y2 - 6 - fm.descent()), title);
        painter->restore();
    }

    if (isSelected) {
        QRectF bounds(0, -y2, x2, y2);
        painter->setPen(QPen(Qt::darkGray, 3));
        painter->drawRect(bounds.marginsAdded(QMargins{5, 5, 5, 5}));

        misc::draw_resize_handle(painter, bounds.topLeft());
        misc::draw_resize_handle(painter, bounds.bottomLeft());
        misc::draw_resize_handle(painter, bounds.bottomRight());
        misc::draw_resize_handle(painter, bounds.topRight());
    }
    painter->restore();
}

void Diagram::paintBackground(QPainter *painter, const Colors &colors) const {
    if (colors.card.isValid() && colors.card.alpha() > 0) {
        // All it draws, with a margin: the numbers centred on the edges of
        // its frame too, a table's scroll bar left of it.
        constexpr qreal margin = 6;
        const QRectF drawn = paintedRect(QFontMetricsF(painter->font()));
        painter->fillRect(drawn.adjusted(-margin, -margin, margin, margin) | QRectF(boundingRect()), colors.card);
    }
    if (colors.plotArea.isValid() && colors.plotArea.alpha() > 0) {
        painter->save();
        painter->translate(cx, cy);
        painter->fillPath(plotAreaShape(), colors.plotArea);
        painter->restore();
    }
}

QPainterPath Diagram::plotAreaShape() const {
    QPainterPath path;
    path.addRect(QRectF(0, -y2, x2, y2));
    return path;
}

Diagram::Theme Diagram::theme() const {
    Theme t = a_theme;
    const QColor grid = GridPen.color();
    if (grid != qucs_s::diagramtheme::defaultGridColor() && themeParts().contains(Part::Grid)) t.choose(Part::Grid, grid);
    return t;
}

void Diagram::setTheme(const Theme &theme) {
    // Only the parts it has (a table has no legend); the grid's colour in
    // GridPen, where the grid lines are drawn from and it is saved.
    const QList<Part> parts = themeParts();
    a_theme = Theme();
    for (Part p : parts)
        if (p != Part::Grid) a_theme.choose(p, theme.chosen(p));
    const QColor grid = theme.chosen(Part::Grid);
    if (parts.contains(Part::Grid))
        GridPen.setColor(grid.isValid() ? grid : qucs_s::diagramtheme::defaultGridColor());
}

Diagram::Colors Diagram::colors() const {
    return qucs_s::diagramtheme::colorsOn(theme(), qucs_s::ink::paper(), numbersInside());
}

QList<Diagram::Part> Diagram::themeParts() const {
    return {Part::Background, Part::PlotArea, Part::Frame, Part::Grid, Part::XAxis, Part::YAxis, Part::RightAxis,
            Part::Title, Part::LegendBackground, Part::LegendBorder, Part::LegendText};
}

Diagram::Part Diagram::partOf(const Axis *axis) const {
    if (axis == &xAxis) return Part::XAxis;
    return axis == &zAxis ? Part::RightAxis : Part::YAxis;
}

namespace {

/// A legend's row: a graph's (or one of its curves') sample and name.
struct LegendRow {
    QColor color;
    graphstyle_t style = GRAPHSTYLE_SOLID;
    int thick = 0;
    QString text;
    bool sample = true;
    Graph::PointMarker marker = Graph::PointMarker::None;
};

constexpr qreal legendPad = 4.0, legendSample = 20.0, legendGap = 6.0, legendMargin = 6.0;

/// How long a row's line sample is: a marker sits in the middle of it, so
/// a legend with markers gets a longer one - the line is seen on both
/// sides of the marker, not only the ring of paper round it.
qreal sampleWidth(const QList<LegendRow>& rows)
{
    for (const LegendRow& row : rows)
        if (row.marker != Graph::PointMarker::None) return legendSample + 12.0;
    return legendSample;
}

/// \a pattern - which Qt measures in pen widths - scaled so that two of
/// its dashes and gaps fit in a sample \a sample pixels long: a dashed
/// trace of thickness 2 (its dash 20 pixels) and a long-dashed one of any
/// thickness drew a single dash across the whole sample, so the legend
/// said "solid line" whatever the style was. The proportions are kept, so
/// dashes, dots and long dashes still look different.
QList<qreal> fittedPattern(QList<qreal> pattern, qreal width, qreal sample)
{
    qreal period = 0;
    for (const qreal part : pattern) period += part;
    const qreal drawn = period * std::max(qreal(1.0), width);
    if (drawn > 0.0 && 2 * drawn > sample) {
        const qreal factor = sample / (2 * drawn);
        for (qreal& part : pattern) part *= factor;
    }
    return pattern;
}

/// A row per graph; a graph in auto colors or markers has a row per curve,
/// with the values of the parameters swept (at most a few dozen, then how
/// many more there are).
QList<LegendRow> legendRows(const QList<Graph*>& graphs)
{
    constexpr int maxCurveRows = 24;
    using Row = LegendRow;
    QList<Row> rows;
    for (Graph *pg: graphs) {
        if (pg->hidden) continue;
        const qsizetype first = rows.size();
        if (pg->distinguishesCurves() && pg->countY > 1) {
            const int shown = std::min(pg->countY, maxCurveRows);
            for (int c = 0; c < shown; ++c)
                rows.append({pg->curveColor(c), pg->Style, pg->Thick, pg->withValuePart(pg->Var) + "  " + pg->curveLabel(c), true,
                             pg->curveMarker(c)});
            if (pg->countY > shown)
                rows.append({QColor(), GRAPHSTYLE_SOLID, 0,
                             QObject::tr("... %1 more curves of %2").arg(pg->countY - shown).arg(pg->withValuePart(pg->Var)), false});
        } else {
            rows.append({pg->curveColor(0), pg->Style, pg->Thick, pg->withValuePart(pg->Var), true, pg->curveMarker(0)});
        }
        // (A ghost's samples as faint as it is.)
        if (pg->ghost)
            for (qsizetype i = first; i < rows.size(); ++i)
                if (rows[i].color.isValid()) rows[i].color.setAlphaF(Graph::GhostOpacity);
    }
    return rows;
}

}

QRectF Diagram::legendRect(const QFontMetricsF& metrics) const {
    if (legendPos == LegendOff || Graphs.isEmpty()) return {};
    const QFontMetricsF fm = metricsOf(FontRole::Legend, metrics);
    const QList<LegendRow> rows = legendRows(Graphs);
    qreal textWidth = 0.0;
    for (const LegendRow &row: rows)
        textWidth = std::max(textWidth, fm.horizontalAdvance(row.text));
    const qreal width = legendPad + sampleWidth(rows) + legendGap + textWidth + legendPad;
    const qreal height = legendPad + rows.size() * fm.height() + legendPad;
    if (legendPos == LegendOutside) {
        // Right of all it draws there - its frame, the right axis' numbers
        // and label - level with its frame's top.
        qreal right = std::max<qreal>(x2, x3);
        for (const Text* text : Texts)
            right = std::max(right, textRect(*text, metricsOf(roleOf(*text), metrics)).right());
        return QRectF(right + 2 * legendMargin, -y2, width, height);
    }
    const bool left = legendPos == LegendTopLeft || legendPos == LegendBottomLeft;
    const bool top = legendPos == LegendTopLeft || legendPos == LegendTopRight;
    const qreal x = left ? legendMargin : x2 - legendMargin - width;
    const qreal y = top ? -y2 + legendMargin : -legendMargin - height;
    return QRectF(x, y, width, height);
}

/*!
   The legend: one row per graph with a sample of its line (colour,
   thickness, style or symbol) and its variable, in a box in the corner
   chosen by legendPos, or outside the diagram on its right. Drawn in the
   diagram's own coordinates (origin at the lower left corner, y
   downwards), after the graphs and the axis texts, so it lies on top of
   them.
*/
void Diagram::paintLegend(QPainter *painter, const Colors &colors) {
    if (legendPos == LegendOff || Graphs.isEmpty()) return;
    // (The samples' colours, fitted to the legend's paper.)
    const qucs_s::ink::Paper paper(colors.legend);
    using Row = LegendRow;
    const QList<Row> rows = legendRows(Graphs);

    const QFontMetricsF base(painter->font());
    const QFontMetricsF fm = metricsOf(FontRole::Legend, base);
    const qreal pad = legendPad, sample = sampleWidth(rows), gap = legendGap;
    const qreal rowHeight = fm.height();
    const QRectF box = legendRect(base);
    const qreal x = box.x(), y = box.y(), width = box.width(), height = box.height();

    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    painter->setPen(QPen(colors.of(Part::LegendBorder), 1));
    painter->setBrush(colors.of(Part::LegendBackground));
    painter->drawRect(QRectF(x, y, width, height));

    qreal rowTop = y + pad;
    for (const Row &row: rows) {
        const qreal mid = rowTop + rowHeight / 2.0;
        const qreal x0 = x + pad, x1 = x0 + sample;
        QPen pen(qucs_s::ink::on(row.color), row.thick);
        pen.setCapStyle(Qt::RoundCap);
        // (A dashed sample's caps flat: a round cap grows by half the pen's
        // width at each end of every dash, which closed the gaps of the
        // short pattern a sample has room for - a long-dashed trace of
        // thickness 2 came out solid but for a grey pixel.)
        const bool dashed = row.style == GRAPHSTYLE_DASH || row.style == GRAPHSTYLE_DOT || row.style == GRAPHSTYLE_LONGDASH;
        if (dashed) pen.setCapStyle(Qt::FlatCap);
        // (The same patterns Graph::drawLines() uses, fitted to the sample:
        // two dashes and two gaps of it fit, so a marker in the middle
        // cannot hide them all.)
        const auto fitted = [&pen, sample](QList<qreal> pattern) { return fittedPattern(pattern, pen.widthF(), sample); };
        switch (row.style) {
        case GRAPHSTYLE_DASH:     pen.setDashPattern(fitted({10.0, 6.0})); break;
        case GRAPHSTYLE_DOT:      pen.setDashPattern(fitted({2.0, 4.0}));  break;
        case GRAPHSTYLE_LONGDASH: pen.setDashPattern(fitted({24.0, 8.0})); break;
        default: break;
        }
        painter->setPen(pen);
        painter->setBrush(Qt::NoBrush);
        if (row.sample) {
            switch (row.style) {
            case GRAPHSTYLE_STAR:
                painter->drawLine(QPointF(x0 + sample / 2 - 4, mid - 4), QPointF(x0 + sample / 2 + 4, mid + 4));
                painter->drawLine(QPointF(x0 + sample / 2 - 4, mid + 4), QPointF(x0 + sample / 2 + 4, mid - 4));
                painter->drawLine(QPointF(x0 + sample / 2, mid - 5), QPointF(x0 + sample / 2, mid + 5));
                break;
            case GRAPHSTYLE_CIRCLE:
                painter->drawEllipse(QPointF(x0 + sample / 2, mid), 4.0, 4.0);
                break;
            case GRAPHSTYLE_ARROW:
                painter->drawLine(QPointF(x0 + sample / 2, mid + 6), QPointF(x0 + sample / 2, mid - 6));
                painter->drawLine(QPointF(x0 + sample / 2 - 3, mid - 2), QPointF(x0 + sample / 2, mid - 6));
                painter->drawLine(QPointF(x0 + sample / 2 + 3, mid - 2), QPointF(x0 + sample / 2, mid - 6));
                break;
            default:
                painter->drawLine(QPointF(x0, mid), QPointF(x1, mid));
            }
            if (row.marker != Graph::PointMarker::None) {
                painter->setPen(QPen(qucs_s::ink::on(row.color), 1));
                Graph::drawPointMarker(painter, row.marker, QPointF(x0 + sample / 2, mid), Graph::markerSize(row.thick),
                                       colors.legend);
            }
        }
        painter->setPen(colors.of(Part::LegendText));
        painter->setFont(drawnFont(FontRole::Legend, painter->font()));
        painter->drawText(QPointF(x1 + gap, rowTop + fm.ascent()), row.text);
        rowTop += rowHeight;
    }
    painter->restore();
}

void Diagram::paintMarkers(QPainter *p, bool paintAll) {
    // On the plot area: their automatic colours are its paper's.
    const qucs_s::ink::Paper inside(colors().inside);
    // draw markers last, so they are at the top of painting layers
    for (Graph *pg: Graphs)
        for (Marker *pm: pg->Markers)
            if (!pg->hidden && (paintAll || (pm->Type & 1))) {
                pm->paint(p);
            }
}

// ------------------------------------------------------------
void Diagram::paintScheme(Schematic *p) {
    p->PostPaintEvent(_Rect, cx, cy - y2, x2, y2);
}

// The ink of a graph's name on an axis: its color, or plain when its
// curves each have one - then the axis' (labelPart()).
static QColor labelColor(const Graph *pg) {
    return pg->colorsEachCurve() ? QColor(Qt::black) : pg->Color;
}

static Diagram::Part labelPart(const Graph *pg, Diagram::Part axis) {
    return pg->colorsEachCurve() ? axis : Diagram::Part::None;
}

/*!
   Put axis labels into the text list.
*/
void Diagram::createAxisLabels() {
    int x, y, w, wmax = 0;
    QString Str;
    // get size of text using the screen-compatible metric: each axis'
    // label in its font, the first below the x axis' numbers by as much as
    // the two fonts need (a line, when they are the same)
    QFontMetrics metrics(fontOf(FontRole::XLabel), nullptr);
    int LineSpacing = metrics.lineSpacing();
    const int firstLine = LineSpacing + QFontMetrics(numbersFont(&xAxis), nullptr).descent() - metrics.descent();


    x = (x2 >> 1);
    y = -y1;
    // How many graphs each x variable is of: one several share is written
    // once, in the axis' colour (each graph's the same word under the
    // axis, once a graph); one graph's alone
    // in its colour, as before.
    QHash<QString, int> sharing;
    for (const Graph *pg: Graphs)
        if (const DataX *pD = pg->axis(0); pD && !pg->ghost && !pg->hidden) ++sharing[pD->Var];
    QSet<QString> written;
    // (The next label's baseline: the first below the numbers.)
    auto nextLine = [&y, &LineSpacing, firstLine, first = true]() mutable {
        y -= first ? firstLine : LineSpacing;
        first = false;
    };
    if (xAxis.Label.isEmpty()) {
        // write all x labels ----------------------------------------
        // (A ghost - a kept run's - no label: it is in the legend.)
        for (Graph *pg: Graphs) {
            DataX const *pD = pg->axis(0);
            if (!pD || pg->ghost || pg->hidden) continue;
            if (Name[0] != 'C' && sharing.value(pD->Var) > 1) {   // (a locus curve's is each graph's own: real(...))
                if (written.contains(pD->Var)) continue;
                written.insert(pD->Var);
                nextLine();
                w = metrics.boundingRect(pD->Var).width() >> 1;
                if (w > wmax) wmax = w;
                Texts.append(in(FontRole::XLabel, as(Part::XAxis, new Text(x - w, y, pD->Var, Qt::black, 12.0))));
                continue;
            }
            nextLine();
            if (Name[0] != 'C') {   // locus curve ?
                w = metrics.boundingRect(pD->Var).width() >> 1;
                if (w > wmax) wmax = w;
                Texts.append(in(FontRole::XLabel, as(labelPart(pg, Part::XAxis), new Text(x - w, y, pD->Var, labelColor(pg), 12.0))));
            } else {
                w = metrics.boundingRect("real(" + pg->Var + ")").width() >> 1;
                if (w > wmax) wmax = w;
                Texts.append(in(FontRole::XLabel, as(labelPart(pg, Part::XAxis), new Text(x - w, y, "real(" + pg->Var + ")",
                                                                  labelColor(pg), 12.0))));
            }
        }
    } else {
        nextLine();
        encode_String(xAxis.Label, Str);
        w = metrics.boundingRect(Str).width() >> 1;
        if (w > wmax) wmax = w;
        Texts.append(in(FontRole::XLabel, as(Part::XAxis, new Text(x - w, y, Str, Qt::black, 12.0))));
    }
    Bounding_y2 = 0;
    Bounding_y1 = y - LineSpacing;
    Bounding_x2 = wmax - (x2 >> 1);
    if (Bounding_x2 < 0) Bounding_x2 = 0;
    Bounding_x1 = Bounding_x2;


    wmax = 0;
    metrics = QFontMetrics(fontOf(FontRole::YLabel), nullptr);
    LineSpacing = metrics.lineSpacing();
    // (Its glyphs' feet towards the numbers: further out in a font with
    // deeper ones than the document font's.)
    const int baseDescent = QFontMetrics(QucsSettings.font, nullptr).descent();
    x = -x1 - std::max(0, metrics.descent() - baseDescent);
    y = y2 >> 1;

    QStringList used_kernels, used_simulations;
    for (const auto pg: Graphs) {
        QString kernel_name;
        const QString var_name = qucs_s::dataset::withoutSimulator(pg->Var, &kernel_name);
        if (kernel_name.isEmpty() || pg->ghost || pg->hidden) continue; // Qucsator data; a kept run's; a hidden one
        for (const QString &sim_name : Graph::analysesOf(var_name))
            if (!used_simulations.contains(sim_name))
                used_simulations.append(sim_name);
        if (!used_kernels.contains(kernel_name))
            used_kernels.append(kernel_name);
    }

    // A label no longer than the diagram is high: one longer cut in its
    // middle, its ends kept (a long expression's ran far above and below the
    // diagram: the update check of 7451b1c). The legend names it whole.
    auto fit = [&metrics, this](const QString& text) {
        return metrics.boundingRect(text).width() > y2 ? metrics.elidedText(text, Qt::ElideMiddle, y2) : text;
    };
    if (yAxis.Label.isEmpty()) {
        // draw left y-label for all graphs ------------------------------

        // strip simulator name and simulation name like ngspice/ac.
        // if all graphs are from the same simulator and simulation

        for (Graph *pg: Graphs) {
            if (pg->yAxisNo != 0 || pg->ghost || pg->hidden) continue;
            if (pg->cPointsY) {
                QString var_name = pg->Var;
                if (!QucsSettings.fullTraceName) {
                    if (used_kernels.count() == 1) var_name = pg->unprefixed();
                    if (used_simulations.count() == 1) var_name = Graph::withoutAnalysis(var_name, used_simulations.first());
                }
                var_name = pg->withValuePart(var_name);
                if (Name[0] != 'C') {   // location curve ?
                    const QString shown = fit(var_name);
                    w = metrics.boundingRect(shown).width() >> 1;
                    if (w > wmax) wmax = w;
                    Texts.append(in(FontRole::YLabel, as(labelPart(pg, Part::YAxis), new Text(x, y - w, shown, labelColor(pg), 12.0, 0.0, 1.0))));
                } else {
                    const QString shown = fit("imag(" + var_name + ")");
                    w = metrics.boundingRect(shown).width() >> 1;
                    if (w > wmax) wmax = w;
                    Texts.append(in(FontRole::YLabel, as(labelPart(pg, Part::YAxis), new Text(x, y - w, shown,
                                                                      labelColor(pg), 12.0, 0.0, 1.0))));
                }
            } else {     // if no data => <invalid>
                const QString shown = fit(pg->Var + INVALID_STR);
                w = metrics.boundingRect(shown).width() >> 1;
                if (w > wmax) wmax = w;
                Texts.append(in(FontRole::YLabel, new Text(x, y - w, shown,
                                      pg->Color, 12.0, 0.0, 1.0)));
            }
            x -= LineSpacing;
        }
    } else {
        encode_String(yAxis.Label, Str);
        Str = fit(Str);
        w = metrics.boundingRect(Str).width() >> 1;
        if (w > wmax) wmax = w;
        Texts.append(in(FontRole::YLabel, as(Part::YAxis, new Text(x, y - w, Str, Qt::black, 12.0, 0.0, 1.0))));
        x -= LineSpacing;
    }
    if (Bounding_x1 < -x) Bounding_x1 = -x;


    metrics = QFontMetrics(fontOf(FontRole::RightLabel), nullptr);
    LineSpacing = metrics.lineSpacing();
    x = x3 + std::max(0, metrics.descent() - baseDescent);
    y = y2 >> 1;
    if (zAxis.Label.isEmpty()) {
        // draw right y-label for all graphs ------------------------------
        for (Graph *pg: Graphs) {
            if (pg->yAxisNo != 1 || pg->ghost || pg->hidden) continue;
            if (pg->cPointsY) {
                QString var_name = pg->Var;
                if (!QucsSettings.fullTraceName) {
                    if (used_kernels.count() == 1) var_name = pg->unprefixed();
                    if (used_simulations.count() == 1) var_name = Graph::withoutAnalysis(var_name, used_simulations.first());
                }
                var_name = pg->withValuePart(var_name);
                if (Name[0] != 'C') {   // location curve ?
                    const QString shown = fit(var_name);
                    w = metrics.boundingRect(shown).width() >> 1;
                    if (w > wmax) wmax = w;
                    Texts.append(in(FontRole::RightLabel, as(labelPart(pg, Part::RightAxis), new Text(x, y + w, shown,
                                                                          labelColor(pg), 12.0, 0.0, -1.0))));
                } else {
                    const QString shown = fit("imag(" + var_name + ")");
                    w = metrics.boundingRect(shown).width() >> 1;
                    if (w > wmax) wmax = w;
                    Texts.append(in(FontRole::RightLabel, as(labelPart(pg, Part::RightAxis), new Text(x, y + w, shown,
                                                                          labelColor(pg), 12.0, 0.0, -1.0))));
                }
            } else {     // if no data => <invalid>
                const QString shown = fit(pg->Var + INVALID_STR);
                w = metrics.boundingRect(shown).width() >> 1;
                if (w > wmax) wmax = w;
                Texts.append(in(FontRole::RightLabel, new Text(x, y + w, shown,
                                      pg->Color, 12.0, 0.0, -1.0)));
            }
            x += LineSpacing;
        }
    } else {
        encode_String(zAxis.Label, Str);
        Str = fit(Str);
        w = metrics.boundingRect(Str).width() >> 1;
        if (w > wmax) wmax = w;
        Texts.append(in(FontRole::RightLabel, as(Part::RightAxis, new Text(x, y + w, Str, Qt::black, 12.0, 0.0, -1.0))));
    }
    x -= x2;
    if (Bounding_x2 < x) Bounding_x2 = x;

    wmax -= y2 >> 1;
    if (wmax > 0) {
        Bounding_y2 = wmax;
        wmax *= -1;
        if (wmax < Bounding_y1) Bounding_y1 = wmax;
    }
}

// ------------------------------------------------------------
int Diagram::regionCode(float x, float y) const {
    int code = 0;   // code for clipping
    if (x < 0.0)
        code |= 1;
    else if (x > float(x2))  // compare as float to avoid integer overflow
        code |= 2;

    // (Within a band of the frame, when one is set: a pane.)
    const float low = clipBand ? clipLow : 0.0f, high = clipBand ? clipHigh : float(y2);
    if (y < low)
        code |= 4;
    else if (y > high)  // compare as float to avoid integer overflow
        code |= 8;

    return code;
}

// ------------------------------------------------------------
// Is virtual. This one is for round diagrams only.
bool Diagram::insideDiagram(float x, float y) const {
  float tol = 0.5;  // Tolerance. Otherwise, it may discard points close to the circular plot border
  float R = float(x2) / 2.0 + 1.0; // +1 seems better (graph sometimes little outside)
  x -= R;
  y -= R;

  float rTol = R + tol; // Radius plus tolerance
  return ((x * x + y * y) <= rTol * rTol);
}

void Diagram::forgetMarker(const Marker* gone)
{
    // Those measuring from it measure from nothing now: their texts
    // without its Δ lines.
    for (Marker* m : markers())
        if (m != gone && m->referenceSet() == gone) {
            m->setReference(nullptr);
            m->createText();
        }
}

QVector<bool> Diagram::hiddenNow() const {
    QVector<bool> hidden;
    hidden.reserve(Graphs.size());
    for (const Graph *pg: Graphs) hidden.append(pg->hidden);
    return hidden;
}

QList<Marker *> Diagram::markers() const {
    QList<Marker *> all;
    for (Graph *pg: Graphs) all += pg->Markers;
    return all;
}

/*!
   (try to) set a Marker to a diagram
*/
Marker *Diagram::setMarker(int x, int y) {
    if (getSelected(x, y)) {
        // test all graphs of the diagram (those shown)
        for (Graph *pg: Graphs) {
            if (pg->hidden) continue;
            int n = pg->getSelected(x - cx, cy - y); // sic!
            if (n >= 0) {
                QUCS_ASSERT(pg->parentDiagram() == this);
                Marker *pm = new Marker(pg, n, x - cx, y - cy);
                pg->Markers.append(pm);
                return pm;
            }
        }
    }
    return nullptr;
}

/*!
   Cohen-Sutherland clipping algorithm
*/
void Diagram::rectClip(Graph::iterator &p) const {
    int code, z = 0;
    float x = 0, y = 0, dx, dy;
    float x_1 = (p - 2)->getScrX(), y_1 = (p - 2)->getScrY();
    float x_2 = (p - 1)->getScrX(), y_2 = (p - 1)->getScrY();

    int code1 = regionCode(x_1, y_1);
    int code2 = regionCode(x_2, y_2);
    if ((code1 | code2) == 0) return;  // line completely inside ?

    if (code1 != 0)
        if ((p - 3)->isPt()) {
            p++;
            (p - 3)->setStrokeEnd();
        }
    if (code1 & code2)   // line not visible at all ?
        goto endWithHidden;

    if (code2 != 0) {
        p->setStrokeEnd();
        (p + 1)->setScr(x_2, y_2);
        z += 2;
    }


    for (;;) {
        if ((code1 | code2) == 0) break;  // line completely inside ?

        if (code1) code = code1;
        else code = code2;

        dx = x_2 - x_1;  // dx and dy never equals zero !
        dy = y_2 - y_1;
        if (code & 1) {
            y = y_1 - dy * x_1 / dx;
            x = 0.0;
        } else if (code & 2) {
            y = y_1 + dy * (x2 - x_1) / dx;
            x = float(x2);
        } else if (code & 4) {
            const float low = clipBand ? clipLow : 0.0f;
            x = x_1 + dx * (low - y_1) / dy;
            y = low;
        } else if (code & 8) {
            const float high = clipBand ? clipHigh : float(y2);
            x = x_1 + dx * (high - y_1) / dy;
            y = high;
        }

        if (code == code1) {
            x_1 = x;
            y_1 = y;
            code1 = regionCode(x, y);
        } else {
            x_2 = x;
            y_2 = y;
            code2 = regionCode(x, y);
        }
        if (code1 & code2)
            goto endWithHidden; // line not visible at all ?
    }

    (p - 2)->setScr(x_1, y_1);
    (p - 1)->setScr(x_2, y_2);
    p += z;
    return;

    endWithHidden:
    (p - 2)->setScr(x_2, y_2);
    p -= 1;
}

/*!
   Clipping for round diagrams (smith, polar, ...)
*/
void Diagram::clip(Graph::iterator &p) const {
    float R = float(x2) / 2.0;
    float x_1 = (p - 2)->getScrX() - R, y_1 = (p - 2)->getScrY() - R;
    float x_2 = (p - 1)->getScrX() - R, y_2 = (p - 1)->getScrY() - R;

    float dt1 = R * R;   // square of radius
    float dt2 = dt1 - x_2 * x_2 - y_2 * y_2;
    dt1 -= x_1 * x_1 + y_1 * y_1;

    if (dt1 >= 0.0) if (dt2 >= 0.0) return;  // line completely inside ?

    if (dt1 < 0.0)
        if ((p - 3)->isPt()) { // is there already a line end flag ?
            p++;
            (p - 3)->setStrokeEnd();
        }

    float x = x_1 - x_2;
    float y = y_1 - y_2;
    float C = x_1 * x + y_1 * y;
    float D = x * x + y * y;
    float F = C * C + dt1 * D;

    x_1 += R;
    y_1 += R;
    x_2 += R;
    y_2 += R;
    if (F <= 0.0) {   // line not visible at all ?
        (p - 2)->setScr(x_2, y_2);
        p -= 1;
        return;
    }

    int code = 0;
    R = std::sqrt(F);
    dt1 = C - R;
    if ((dt1 > 0.0) && (dt1 < D)) { // intersection outside start/end point ?
        (p - 2)->setScr(x_1 - x * dt1 / D, y_1 - y * dt1 / D);
        code |= 1;
    } else {
        (p - 2)->setScr(x_1, y_1);
    }

    dt2 = C + R;
    if ((dt2 > 0.0) && (dt2 < D)) { // intersection outside start/end point ?
        (p - 1)->setScr(x_1 - x * dt2 / D, y_1 - y * dt2 / D);
        p->setStrokeEnd();
        p += 2;
        code |= 2;
    }
    (p - 1)->setScr(x_2, y_2);

    if (code == 0) {   // intersections both lie outside ?
        (p - 2)->setScr(x_2, y_2);
        --p;
    }

}


// ------------------------------------------------------------
// g->Points must already be empty!!!
// is this a Graph Member?
void Diagram::calcData(Graph *g) {
    double *px;
    double *pz = g->cPointsY;
    if (!pz) return;
    if (g->numAxes() < 1) return;
    if (g->count(0) < 1 || g->countY < 1) return;   // nothing to draw

    int i, z, Counter = 2;
    int Size = ((2 * (g->count(0)) + 1) * g->countY) + 10;

    // (Clipped when a band is set too: a pane's.)
    if (xAxis.autoScale)
        if (yAxis.autoScale)
            if (zAxis.autoScale)
                if (!clipBand)
                    Counter = -50000;

    double Dummy = 0.0;  // not used
    double *py = &Dummy;

    g->resizeScrPoints(Size);
    // Where the data points fall, for the point markers: before clipping
    // moves any, and only those inside the diagram.
    g->clearMarkerPoints();
    const bool marks = g->drawsPointMarkers();
    auto mark = [&](int curve, Graph::iterator const &at) {
        if (marks && insideDiagramP(at)) g->addMarkerPoint(curve, QPointF(at->getScrX(), at->getScrY()));
    };
    auto p = g->begin();
    auto p_end = g->begin();
    p_end += Size - 9;   // limit of buffer
    p->setStrokeEnd();
    ++p;
    QUCS_ASSERT(p != g->end());

    const Axis *pa = graphAxis(g);

    switch (g->Style) {
        case GRAPHSTYLE_SOLID: // ***** solid line ****************************
        case GRAPHSTYLE_DASH:
        case GRAPHSTYLE_DOT:
        case GRAPHSTYLE_LONGDASH:

            for (i = g->countY; i > 0; i--) {  // every branch of curves
                const int curve = g->countY - i;
                px = g->axis(0)->Points;
                // A value not there - NaN, a gap in the data (a digitized
                // curve's) - ends the line; it starts again after it, its
                // first point not clipped against the gap.
                const auto missing = [&] { return !std::isfinite(*px) || !std::isfinite(pz[0]) || !std::isfinite(pz[1]); };
                bool fresh = missing();
                if (!fresh) {
                    calcCoordinateP(px, pz, py, p, pa);
                    mark(curve, p);
                    ++p;
                }
                ++px;
                pz += 2;
                for (z = g->axis(0)->count - 1; z > 0; z--) {  // every point
                    FIT_MEMORY_SIZE;  // need to enlarge memory block ?
                    if (missing()) {
                        // (A lone point after a stroke's end goes, as at a
                        // branch's end - only the point: the stroke's end
                        // before it stays. Taking that too, as "p -= 2" did,
                        // took the buffer's first entry when the curve's
                        // first value stood alone, and the look-back below
                        // then read before the buffer.)
                        if (p - g->begin() >= 2 && (p - 2)->isStrokeEnd() && !(p - 2)->isBranchEnd() && !(p - 1)->isStrokeEnd()) --p;
                        QUCS_ASSERT(p != g->begin());
                        if (!(p - 1)->isStrokeEnd()) (p++)->setStrokeEnd();
                        fresh = true;
                        ++px;
                        pz += 2;
                        continue;
                    }
                    calcCoordinateP(px, pz, py, p, pa);
                    mark(curve, p);
                    ++px;
                    pz += 2;
                    ++p;
                    if (fresh) {
                        fresh = false;
                        continue;
                    }
                    if (Counter >= 2)   // clipping only if an axis is manual
                        clip(p);
                }
                // Look-behinds must stay inside the buffer: a branch with a
                // single sample has only two entries before p.
                // Offsets in points: upstream's float array had one float
                // for a marker and two for a point, and its "p-3" / "p -= 3"
                // were carried over unchanged - which erased every stroke
                // of two points (a graph of two samples, the last segment
                // back inside a clipped diagram).
                const auto filled = p - g->begin();
                if (filled >= 2 && (p - 2)->isStrokeEnd() && !(p - 2)->isBranchEnd())
                    p -= 2;  // no single point after "no stroke"
                else if (filled >= 2 && (p - 2)->isBranchEnd() && !(p - 1)->isGraphEnd()) {
                    if ((!(p - 1)->isPt()))
                        --p; // erase last hidden point
                }
                (p++)->setBranchEnd();
            }

            p->setGraphEnd();
/*z = p-g->Points+1;
p = g->Points;
qDebug("\n****** p=%p", p);
for(int zz=0; zz<z; zz+=2)
  qDebug("c: %d/%d", *(p+zz), *(p+zz+1));*/
            return;

        default:  // symbol (e.g. star) at each point **********************
            for (i = g->countY; i > 0; i--) {  // every branch of curves
                px = g->axis(0)->Points;
                for (z = g->axis(0)->count; z > 0; z--) {  // every point
                    calcCoordinateP(px, pz, py, p, pa);
                    ++px;
                    pz += 2;
                    if (insideDiagramP(p))    // within diagram ?
                        ++p;
                }
                (p++)->setBranchEnd();
                QUCS_ASSERT(p != g->end());
            }
            (p++)->setGraphEnd();
/*qDebug("\n******");
for(int zz=0; zz<60; zz+=2)
  qDebug("c: %d/%d", *(g->Points+zz), *(g->Points+zz+1));*/
            return;
    }

    // unreachable
}

// -------------------------------------------------------
void Diagram::Bounding(int &_x1, int &_y1, int &_x2, int &_y2) {
    _x1 = cx - Bounding_x1;
    _y1 = cy - y2 - std::max(Bounding_y2, titleHeight());
    _x2 = cx + x2 + Bounding_x2;
    _y2 = cy - Bounding_y1;
}

QFont Diagram::fontOf(FontRole role) const {
    return a_fonts.of(role, QucsSettings.font);
}

QFont Diagram::drawnFont(FontRole role, const QFont &painterFont) const {
    if (role == FontRole::None || (role != FontRole::Title && !a_fonts.chosen(role))) return painterFont;
    if (painterFont.pixelSize() <= 0) return a_fonts.of(role, painterFont);
    // (In points as on screen, then in the pixels they are there.)
    QFont font = fontOf(role);
    if (font.pointSizeF() > 0) font.setPixelSize(QFontInfo(font).pixelSize());
    return font;
}

void Diagram::setFonts(const Fonts &fonts) {
    // Only the texts it has (a table has no axes).
    a_fonts = Fonts();
    for (FontRole r : fontRoles()) a_fonts.choose(r, fonts.chosen(r));
}

QList<Diagram::FontRole> Diagram::fontRoles() const {
    const QList<Part> parts = themeParts();
    QList<FontRole> roles;
    if (parts.contains(Part::Title)) roles << FontRole::Title;
    if (parts.contains(Part::XAxis)) roles << FontRole::XLabel << FontRole::XNumbers;
    if (parts.contains(Part::YAxis)) roles << FontRole::YLabel << FontRole::YNumbers;
    if (parts.contains(Part::RightAxis)) roles << FontRole::RightLabel << FontRole::RightNumbers;
    if (parts.contains(Part::LegendText)) roles << FontRole::Legend;
    if (parts.contains(Part::XAxis)) roles << FontRole::Markers;
    if (parts.contains(Part::Text)) roles << FontRole::Text;
    // (In the order the Fonts tab lists them.)
    QList<FontRole> ordered;
    for (FontRole r : qucs_s::diagramfonts::allRoles())
        if (roles.contains(r)) ordered << r;
    return ordered;
}

Diagram::FontRole Diagram::roleOf(const Text &text) {
    if (text.font != 0) return FontRole(text.font);
    switch (Part(text.part)) {
    case Part::XAxis: return FontRole::XNumbers;
    case Part::YAxis: return FontRole::YNumbers;
    case Part::RightAxis: return FontRole::RightNumbers;
    case Part::Text: return FontRole::Text;
    default: return FontRole::None;
    }
}

QFont Diagram::numbersFont(const Axis *axis) const {
    const Part part = partOf(axis);
    return fontOf(part == Part::XAxis ? FontRole::XNumbers : part == Part::RightAxis ? FontRole::RightNumbers : FontRole::YNumbers);
}

int Diagram::numberDrop(const Axis *axis) const {
    const Part part = partOf(axis);
    const auto chosen = a_fonts.chosen(part == Part::XAxis ? FontRole::XNumbers : part == Part::RightAxis ? FontRole::RightNumbers
                                                                                                      : FontRole::YNumbers);
    if (!chosen) return 6;
    // (Half a digit's height: digits fill the cap height. 6 in the
    // document font, as it always was, and half as much lower again as
    // their cap height is greater - the document font chosen as it is
    // lies where automatic does.)
    const int cap = QFontMetrics(*chosen, nullptr).capHeight();
    const int documentCap = QFontMetrics(QucsSettings.font, nullptr).capHeight();
    return 6 + int(std::lround((cap - documentCap) / 2.0));
}

QFontMetricsF Diagram::metricsOf(FontRole role, const QFontMetricsF &metrics) const {
    if (role == FontRole::Title) return QFontMetricsF(titleFont());
    if (const auto chosen = a_fonts.chosen(role)) return QFontMetricsF(*chosen);
    return metrics;
}

int Diagram::titleHeight() const {
    if (title.isEmpty()) return 0;
    return QFontMetrics(titleFont(), nullptr).lineSpacing() + 6;
}

// -------------------------------------------------------
bool Diagram::getSelected(int x_, int y_) {
    if (x_ >= cx - x1)
        if (x_ <= cx + x3)
            if (y_ >= cy - y2 - titleHeight())
                if (y_ <= cy + y1)
                    return true;

    return false;
}

/*!
   Checks if the resize area was clicked. If so return "true" and sets
   x1/y1 and x2/y2 to the border coordinates to draw a rectangle.
*/
bool Diagram::resizeTouched(float fX, float fY, float len) {
    float fCX = float(cx), fCY = float(cy);
    float fX2 = float(cx + x2), fY2 = float(cy - y2);
    if (fX < fCX - len) return false;
    if (fX > fX2 + len) return false;
    if (fY < fY2 - len) return false;
    if (fY > fCY + len) return false;

    State = 0;
    if (fX < fCX + len) State = 1;
    else if (fX <= fX2 - len) return false;
    if (fY > fCY - len) State |= 2;
    else if (fY >= fY2 + len) return false;

    return true;
}

const Axis *Diagram::graphAxis(const Graph *g) const {
    return g->yAxisNo == 0 ? &yAxis : &zAxis;
}

// --------------------------------------------------------------------------
// Whether \a g has points above 0 and others at or below (by its x when
// \a x, else by the value its y axis is laid out by): those a log axis
// leaves out.
bool Diagram::logLeavesOut(const Graph* g, bool x) const
{
    bool above = false, below = false;
    if (x) {
        const DataX* pD = g->axis(0);
        if (pD == nullptr || pD->Points == nullptr) return false;
        for (int i = 0; i < pD->count && !(above && below); ++i) {
            const double v = pD->Points[i];
            if (v > 0.0) above = true;
            else if (v <= 0.0) below = true;
        }
        return above && below;
    }
    const DataX* pD = g->axis(0);
    if (g->cPointsY == nullptr || pD == nullptr) return false;
    const qsizetype n = qsizetype(g->countY) * pD->count;
    for (qsizetype i = 0; i < n && !(above && below); ++i) {
        double v = g->cPointsY[2 * i];
        const double im = g->cPointsY[2 * i + 1];
        if (fabs(im) >= 1e-250) v = sqrt(v * v + im * im);
        if (v > 0.0) above = true;
        else if (v <= 0.0) below = true;
    }
    return above && below;
}

int Diagram::leftOffLogAxis(const Graph* g) const
{
    const DataX* pD = g->axis(0);
    if (pD == nullptr || pD->Points == nullptr || Name.isEmpty() || Name[0] == 'C') return 0;
    // (One that draws what it makes of its graphs - a bathtub's rates on a
    // log axis, a spectrum's lines - leaves none of their values off it: a
    // bathtub of a signal through 0 said its points were.)
    if (!paintsGraphs()) return 0;
    int n = 0;
    const bool xLog = xAxis.log && logLeavesOut(g, true);
    const Axis* pa = graphAxis(g);
    const bool yLog = pa != nullptr && pa->log && logLeavesOut(g, false);
    if (!xLog && !yLog) return 0;
    for (int c = 0; c < g->countY; ++c)
        for (int i = 0; i < pD->count; ++i) {
            const qsizetype k = qsizetype(c) * pD->count + i;
            bool out = xLog && pD->Points[i] <= 0.0;
            if (!out && yLog && g->cPointsY != nullptr) {
                double v = g->cPointsY[2 * k];
                const double im = g->cPointsY[2 * k + 1];
                if (fabs(im) >= 1e-250) v = sqrt(v * v + im * im);
                out = v <= 0.0;
            }
            if (out) ++n;
        }
    return n;
}

void Diagram::getAxisLimits(Graph *pg) {
    // FIXME: Graph should know the limits. but it doesn't yet.
    //        we should only copy here. better: just wrap, dont use {x,y,z}Axis
    int z;
    double x, y, *p;
    // (A hidden graph: the axes fit those shown.)
    if (pg->hidden) return;
    DataX const *pD = pg->axis(0);
    if (pD == nullptr || pD->Points == nullptr || pD->count <= 0) return;  // no data

    // On a log axis a point at or below 0 has no place (it is drawn off the
    // axis, at "negative infinity"): left out of the limits when the graph
    // has points above 0, not making the whole graph invalid - a linear AC
    // sweep from 0 Hz, an FFT's spectrum. A
    // graph all below 0 is laid out mirrored, as it always was.
    const bool xLog = xAxis.log && Name[0] != 'C' && logLeavesOut(pg, true);
    const bool yLog = graphAxis(pg)->log && Name[0] != 'C' && logLeavesOut(pg, false);

    if (Name[0] != 'C') {   // not for location curves
        p = pD->Points;
        for (z = pD->count; z > 0; z--) { // check x coordinates (1. dimension)
            x = *(p++);
            if (xLog && x <= 0.0) continue;
            if (std::isfinite(x)) {
                if (x > xAxis.max) xAxis.max = x;
                if (x < xAxis.min) xAxis.min = x;
            }
        }
    }

    if (Name == "Rect3D") {
        DataX const *pDy = pg->axis(1);
        if (pDy && pDy->Points) {
            p = pDy->Points;
            for (z = pDy->count; z > 0; z--) { // check y coordinates (2. dimension)
                y = *(p++);
                if (std::isfinite(y)) {
                    if (y > yAxis.max) yAxis.max = y;
                    if (y < yAxis.min) yAxis.min = y;
                }
            }
        }
    }

    Axis *pa = graphAxis(pg);
    (pa->numGraphs)++;    // count graphs
    p = pg->cPointsY;
    if (p == nullptr) return;    // if no data => invalid
    for (z = pg->countY * pD->count; z > 0; z--) {  // check every y coordinate
        x = *(p++);
        y = *(p++);

        if (Name[0] != 'C') {
            if (fabs(y) >= 1e-250) x = sqrt(x * x + y * y);
            if (yLog && x <= 0.0) continue;
            if (std::isfinite(x)) {
                if (x > pa->max) pa->max = x;
                if (x < pa->min) pa->min = x;
            }
        } else {   // location curve needs different treatment
            if (std::isfinite(x)) {
                if (x > xAxis.max) xAxis.max = x;
                if (x < xAxis.min) xAxis.min = x;
            }
            if (std::isfinite(y)) {
                if (y > pa->max) pa->max = y;
                if (y < pa->min) pa->min = y;
            }
        }
    }
}

// --------------------------------------------------------------------------
void Diagram::loadGraphData(const QString &defaultDataSet, const int *loaded) {
    a_dataSet = defaultDataSet;
    int yNum = yAxis.numGraphs;
    int zNum = zAxis.numGraphs;
    yAxis.numGraphs = zAxis.numGraphs = 0;

    double xmin = xAxis.min, ymin = yAxis.min, zmin = zAxis.min;
    double xmax = xAxis.max, ymax = yAxis.max, zmax = zAxis.max;
    yAxis.min = zAxis.min = xAxis.min = DBL_MAX;
    yAxis.max = zAxis.max = xAxis.max = -DBL_MAX;
    clearExtraRanges();

    int No = 0;
    for (Graph *pg: Graphs) {
        qDebug() << "load GraphData load" << defaultDataSet << pg->Var;
        const int read = loaded != nullptr ? *loaded++ : pg->loadDatFile(defaultDataSet);   // load data, determine max/min values
        if (read != 1)
            No++;
        getAxisLimits(pg);
    }

    // All dataset files unchanged - and laid out with them once: a diagram
    // without graphs, or whose data did not change, still has to show its
    // own axes and notation after it was loaded. (A graph hidden or shown
    // since: laid out again, the axes of those shown.)
    if (No <= 0 && laidOut && hiddenNow() == hiddenLaidOut) {
        yAxis.numGraphs = yNum;  // rebuild scrollbar position
        zAxis.numGraphs = zNum;

        xAxis.min = xmin;
        yAxis.min = ymin;
        zAxis.min = zmin;
        xAxis.max = xmax;
        yAxis.max = ymax;
        zAxis.max = zmax;
        return;    // -> no update necessary
    }

    if (xAxis.min > xAxis.max)
        xAxis.min = xAxis.max = 0.0;
    if (yAxis.min > yAxis.max)
        yAxis.min = yAxis.max = 0.0;
    if (zAxis.min > zAxis.max)
        zAxis.min = zAxis.max = 0.0;
    settleExtraRanges();

/*  if((Name == "Polar") || (Name == "Smith")) {  // one axis only
    if(yAxis.min > zAxis.min)  yAxis.min = zAxis.min;
    if(yAxis.max < zAxis.max)  yAxis.max = zAxis.max;
  }*/
    updateGraphData();
}

/*!
   Calculate diagram again without reading dataset from file.
*/
void Diagram::recalcGraphData() {
    yAxis.min = zAxis.min = xAxis.min = DBL_MAX;
    yAxis.max = zAxis.max = xAxis.max = -DBL_MAX;
    yAxis.numGraphs = zAxis.numGraphs = 0;
    clearExtraRanges();

    // get maximum and minimum values
    for (Graph *pg: Graphs)
        getAxisLimits(pg);

    if (xAxis.min > xAxis.max) {
        xAxis.min = 0.0;
        xAxis.max = 1.0;
    }
    if (yAxis.min > yAxis.max) {
        yAxis.min = 0.0;
        yAxis.max = 1.0;
    }
    if (zAxis.min > zAxis.max) {
        zAxis.min = 0.0;
        zAxis.max = 1.0;
    }
    settleExtraRanges();
    if ((Name == "Polar") || (Name == "Smith")) {  // one axis only
        if (yAxis.min > zAxis.min) yAxis.min = zAxis.min;
        if (yAxis.max < zAxis.max) yAxis.max = zAxis.max;
    }

    updateGraphData();
}

// ------------------------------------------------------------------------
void Diagram::updateGraphData() {
    laidOut = true;
    hiddenLaidOut = hiddenNow();
    int valid = calcDiagram();   // do not calculate graph data if invalid

    for (Graph *pg: Graphs) {
        pg->clear();
        if (drawsGraph(valid, pg))
            calcData(pg);   // calculate screen coordinates
        else if (pg->cPointsY) {
            delete[] pg->cPointsY;
            pg->cPointsY = nullptr;
        }
    }

    // Where its traces are beyond its limits.
    a_violations = limits.isEmpty() || !takesLimits() ? QList<qucs_s::limits::Violation>() : qucs_s::limits::check(this);

    createAxisLabels();  // virtual function

    // Setting markers must be done last, because in 3D diagram "Mem"
    // is released in "createAxisLabels()".
    for (Graph *pg: Graphs) {
        pg->createMarkerText();
    }
}

// --------------------------------------------------------------------------
// A text dataset at hand, as the graphs read it: mapped privately - the
// parse's end marks go to copies of its pages, never to the file - or read
// when it cannot be mapped (a 480 MB dataset was read whole into memory for
// every graph); its last byte made the end of the string. Its blocks found
// by name: each graph searched it from the top with strstr, for its
// variable and for its sweep's - on a page of twelve traces over a 42 MB
// dataset a third of its reload. Read only once it is open - the graphs
// loading at once (Graph::loadAll) read it together.
struct Graph::TextFile {
    QFile file;
    QByteArray content;
    char *begin = nullptr;
    char *end = nullptr;    // past its last byte (the NUL put in place of it)
    char *stop = nullptr;   // its first NUL: where a search through it stopped
    /// A name's first "<dep NAME " or "<indep NAME ": at its "dep", where
    /// the search for "dep NAME " found it.
    QHash<QByteArray, char *> dep;
    /// A name's first "<indep NAME ": at its '<'.
    QHash<QByteArray, char *> indep;
    /// The sweeps' values as loadIndepVarData() parsed them (null: it could
    /// not) - or will have, the graph parsing one first.
    std::mutex sweepsMutex;
    QHash<QByteArray, std::shared_future<std::shared_ptr<const QVector<double>>>> sweeps;

    bool open(const QString &path) {
        file.setFileName(path);
        if (!file.open(QIODevice::ReadOnly)) return false;
        const qint64 size = file.size();
        if (size <= 0) return false;   // nothing to parse
        begin = reinterpret_cast<char *>(file.map(0, size, QFileDevice::MapPrivateOption));
        if (begin == nullptr) {
            content = file.readAll();
            // An empty QByteArray hands out a shared read-only buffer;
            // writing the terminator into it (below) would fault.
            if (content.size() != size) return false;
            begin = content.data();
        }
        // Its last byte made the NUL - unless it is in the middle of a line
        // (a dataset being written, caught cut mid-number): that line left
        // out, from the line break before it, the blocks above it read
        // (they were not read at all, where one cut at a line break was).
        char *last = begin + size - 1;
        if (*last > ' ' && *last != '>') {
            while (last > begin && *last != '\n') --last;
            if (*last != '\n') return false;   // one line, cut
        }
        *last = 0;
        end = last + 1;
        stop = begin + strlen(begin);
        // Each '<' that begins "dep " or "indep ", its name up to the space
        // after it (a block over nothing, "<dep x>", the search passed by).
        for (char *q = begin; q < stop; ++q) {
            q = static_cast<char *>(memchr(q, '<', size_t(stop - q)));
            if (q == nullptr) break;
            const bool isIndep = strncmp(q + 1, "indep ", 6) == 0;
            if (!isIndep && strncmp(q + 1, "dep ", 4) != 0) continue;
            char *const name = q + (isIndep ? 7 : 5);
            char *e = name;
            while (*e != ' ' && *e != 0 && *e != '\n') ++e;   // (*stop is 0)
            if (*e != ' ' || e == name) continue;
            const QByteArray key(name, e - name);
            if (!dep.contains(key)) dep.insert(key, isIndep ? q + 3 : q + 1);
            if (isIndep && !indep.contains(key)) indep.insert(key, q);
            q = e;
        }
        return true;
    }

    /// Where "dep NAME " begins, its block's (null: none); whether it is an
    /// independent variable's said in \a isIndep (set only when it is).
    char *findDep(const QByteArray &name, bool *isIndep) const {
        char *const at = dep.value(name, nullptr);
        if (at != nullptr && at - begin >= 3 && strncmp(at - 3, "<in", 3) == 0) *isIndep = true;
        return at;
    }
};

struct Graph::SharedReading::Files {
    std::mutex mutex;
    QHash<QString, std::shared_future<std::shared_ptr<TextFile>>> texts;          // (null: it does not read)
    QHash<QString, std::shared_future<std::shared_ptr<const qucs_s::dataset::Dataset>>> datasets;   // by their names (null: it does not read)
};

namespace {
thread_local Graph::SharedReading::Files *sharedFiles = nullptr;
// LC_NUMERIC set to "C" for this thread's loading already: a loader of
// Graph::loadAll's, set before they began (setlocale() is no call for
// threads to make at once).
thread_local bool numbersInC = false;

void numbersReadInC() {
    /* WORK-AROUND: A bug in SCIM (libscim) which Qt is linked to causes
       to change the locale to the default. */
    if (!numbersInC) setlocale(LC_NUMERIC, "C");
}

// What \a make makes for \a key, made once for all who ask - the first to
// ask makes it, outside the lock; the others, then or meanwhile, wait for it.
template <class Key, class T, class Make>
T madeOnce(std::mutex &mutex, QHash<Key, std::shared_future<T>> &made, const Key &key, Make make) {
    std::promise<T> promise;
    std::shared_future<T> result;
    bool mine = false;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (const auto it = made.constFind(key); it != made.constEnd()) {
            result = *it;
        } else {
            result = promise.get_future().share();
            made.insert(key, result);
            mine = true;
        }
    }
    if (mine) {
        try {
            promise.set_value(make());
        } catch (...) {
            promise.set_exception(std::current_exception());
        }
    }
    return result.get();
}

// A file as it is now: its name, when it was written and its size.
QString versionKey(const QFileInfo &info) {
    return info.filePath() + QLatin1Char('\n') + QString::number(info.lastModified().toMSecsSinceEpoch())
           + QLatin1Char(' ') + QString::number(info.size());
}

// \a path's text, shared while a reading is; null when it does not read.
std::shared_ptr<Graph::TextFile> textOf(const QString &path) {
    const auto open = [&path] {
        auto text = std::make_shared<Graph::TextFile>();
        if (!text->open(path)) text.reset();
        return text;
    };
    if (sharedFiles == nullptr) return open();
    return madeOnce(sharedFiles->mutex, sharedFiles->texts, versionKey(QFileInfo(path)), open);
}

// \a path's dataset by its names: the independent variables' values, the
// dependent ones' names and what they are over (Dataset::read's only),
// shared while a reading is; null when it does not read.
std::shared_ptr<const qucs_s::dataset::Dataset> namesOf(const QString &path) {
    const auto read = [&path] {
        auto data = std::make_shared<qucs_s::dataset::Dataset>();
        return data->read(path, QSet<QString>()) ? std::shared_ptr<const qucs_s::dataset::Dataset>(std::move(data)) : nullptr;
    };
    if (sharedFiles == nullptr) return read();
    return madeOnce(sharedFiles->mutex, sharedFiles->datasets, versionKey(QFileInfo(path)), read);
}
} // namespace

Graph::SharedReading::SharedReading() {
    if (sharedFiles == nullptr) sharedFiles = a_files = new Files;
}

Graph::SharedReading::~SharedReading() {
    if (a_files == nullptr) return;
    sharedFiles = nullptr;
    delete a_files;
}

std::vector<int> Graph::loadAll(const std::vector<Graph *> &graphs, const QString &path) {
    std::vector<int> loaded(graphs.size(), 0);
    const unsigned cores = std::thread::hardware_concurrency();
    // (Half the cores, up to four: each expression's reading holds its
    // variables' values while it evaluates - more at once, more memory.)
    const size_t threads = std::min<size_t>({graphs.size(), std::max(1u, cores / 2), 4});
    if (threads <= 1) {
        for (size_t i = 0; i < graphs.size(); ++i) loaded[i] = graphs[i]->loadDatFile(path);
        return loaded;
    }
    numbersReadInC();   // (once, here: not by each loader at once)
    Graph::SharedReading::Files *const files = sharedFiles;
    // The expressions first: each reads its variables' values itself, the
    // longest to load - begun last, the others waited for it.
    std::vector<size_t> order(graphs.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_partition(order.begin(), order.end(), [&graphs](size_t i) {
        return qucs_s::dataset::isExpression(graphs[i]->Var);
    });
    std::atomic<size_t> next{0};
    std::mutex failedMutex;
    std::exception_ptr failed;
    // Each takes the next graph not taken, until none is left.
    const auto load = [&] {
        Graph::SharedReading::Files *const ownFiles = sharedFiles;
        const bool ownInC = numbersInC;
        sharedFiles = files;
        numbersInC = true;
        try {
            for (size_t k; (k = next++) < graphs.size();) loaded[order[k]] = graphs[order[k]]->loadDatFile(path);
        } catch (...) {
            const std::lock_guard<std::mutex> lock(failedMutex);
            if (!failed) failed = std::current_exception();
            next = graphs.size();
        }
        sharedFiles = ownFiles;
        numbersInC = ownInC;
    };
    std::vector<std::thread> helpers;
    for (size_t k = 1; k < threads; ++k) {
        try {
            helpers.emplace_back(load);
        } catch (const std::system_error &) {
            break;   // (no thread to be had: fewer load)
        }
    }
    load();   // (this thread too)
    for (std::thread &t : helpers) t.join();
    if (failed) std::rethrow_exception(failed);
    return loaded;
}

// --------------------------------------------------------------------------
/*!
 * does not (yet) load a dat file. only part of it.
 * this way, it would belong to graph.cpp. but it's too obsolete, lets see..
 *
 * FIXME: must invalidate markers.
 */
int Graph::loadDatFile(const QString &fileName) {
    Graph *g = this;
    QFile file;
    QString Variable;
    QFileInfo Info(fileName);

    numbersReadInC();

    // The simulator's signature (ngspice/: name.dat.ngspice) - not a
    // division's slash (v(out)/v(in)).
    QString simulator;
    QString svar = qucs_s::dataset::withoutSimulator(g->Var, &simulator);
    const QString tail = simulator.isEmpty() ? QString() : '.' + simulator;

    int pos = svar.indexOf(':');
    if (pos <= 0) {
        file.setFileName(fileName + tail);
        Variable = svar;
    } else {
        QString ss3 = Info.path() + QDir::separator() + svar.left(pos) + ".dat" + tail;
        qDebug() << ss3;
        file.setFileName(ss3);
        Variable = svar.mid(pos + 1);
    }

    Info.setFile(file);
    if (g->lastLoaded.isValid())
        if (g->lastLoaded.toMSecsSinceEpoch() >=
            Info.lastModified().toMSecsSinceEpoch()) //Millisecond resulution is needed for tuning
            return 1;    // dataset unchanged -> no update necessary
    qDebug() << "Loading data from " << Info.canonicalFilePath();

    // Whatever happens below, the graph must never be left with stale or
    // half-initialised data: every failure exit goes through clearData().
    g->clearData();
    if (Variable.isEmpty()) return 0;

#if 0 // FIXME encapsulation. implement digital waves later.
    if(Variable.right(2) == ".X")
      if(Name.at(0) != 'T')
        return 0;  // digital variables only for tabulars and ziming diagram
#endif

    // PlotVs() emulation
    bool hasExplIndep = false; // Ex[licit indep var
    QString ExplIndep = "";
    // (Not a device's vector: @r1[i].)
    if (const int at = Graph::plotVsSeparator(Variable); at > 0) {
        hasExplIndep = true;
        ExplIndep = Variable.mid(at + 1);
        Variable = Variable.left(at);
    }


    // An expression of the dataset's variables, dependent and independent
    // (2*L, db(v(out)/v(in)), 2*pi*frequency*L): evaluated sample by
    // sample - unless one variable is so named (a Nutmeg equation's own).
    g->loadError.clear();
    if (qucs_s::dataset::isExpression(Variable))
        if (const int read = loadExpression(file.fileName(), Variable, hasExplIndep, ExplIndep); read >= 0) return read;

    // A binary dataset (a large run's): from its blocks, the one asked for
    // and those it is over - not the whole file.
    if (qucs_s::datasetfile::isBinary(file.fileName()))
        return loadBinaryDatFile(file.fileName(), Variable, hasExplIndep, ExplIndep);

    // *****************************************************************
    // The whole file at hand at once (TextFile): the other graphs' too
    // while a SharedReading lives - a page's reload.
    const std::shared_ptr<TextFile> text = textOf(file.fileName());
    if (!text) return 0;
    char *const FileString = text->begin;
    char *const FileEnd = text->end;  // (its last byte is the terminating NUL)
    char *pPos;


    // *****************************************************************
    // look for variable name in data file  ****************************
    bool isIndep = false;
    const auto findVariable = [&](const QString &name) -> char * {
        return text->findDep(name.toLatin1(), &isIndep);
    };
    // "pFile" is used through-out the whole function and must NOT used
    // for other purposes!
    char *pFile = findVariable(Variable);
    // Spelt the other way (ac.gain as ac.v(gain), ac.v(s_1_1) as
    // ac.s_1_1): a trace named before the first run cannot know.
    if (!pFile)
        if (const QString other = Graph::otherSpelling(Variable); !other.isEmpty())
            if ((pFile = findVariable(other))) Variable = other;
    // Its simulation's name before it, as two simulations of a kind are
    // written (tr1.tran.v(out)): taken when one variable is so named.
    const int analysisDot = int(Variable.indexOf('.')), firstParen = int(Variable.indexOf('('));
    const bool ofAnalysis = analysisDot > 0 && (firstParen < 0 || analysisDot < firstParen);   // (tran.v(out), not v(out))
    if (!pFile && ofAnalysis) {
        const QByteArray tail = ("." + Variable + " ").toLatin1();
        QString found;
        int count = 0;
        for (char *at = strstr(FileString, tail.constData()); at; at = strstr(at + 1, tail.constData())) {
            char *start = at;
            while (start > FileString && (isalnum(static_cast<unsigned char>(start[-1])) || start[-1] == '_')) --start;
            const bool dep = start - FileString >= 5 && strncmp(start - 5, "<dep ", 5) == 0;
            const bool indep = start - FileString >= 7 && strncmp(start - 7, "<indep ", 7) == 0;
            if (start == at || (!dep && !indep)) continue;
            const QString candidate = QString::fromLatin1(start, at - start) + "." + Variable;
            if (candidate != found) {
                found = candidate;
                ++count;
            }
        }
        if (count == 1 && (pFile = findVariable(found))) Variable = found;
    }
    Variable = "dep " + Variable + " ";

    if (!pFile) return 0;   // data not found

    QString Line, tmp;
    pFile += Variable.length();
    pPos = strchr(pFile, '>');
    if (!pPos) return 0;   // file corrupt
    Line = QString::fromUtf8(pFile, pPos - pFile);   // (no mark written: others read the text too)
    pFile = pPos + 1;
    if (!isIndep) {
        pos = 0;
        tmp = Line.section(' ', pos, pos);
        while (!tmp.isEmpty()) {
            if (hasExplIndep)g->mutable_axes().push_back(new DataX(ExplIndep));
            else g->mutable_axes().push_back(new DataX(tmp));  // name of independent variable
            pos++;
            tmp = Line.section(' ', pos, pos);
        }
    }

    // A sample occupies at least two bytes in the file ("0\n"), so this is
    // the largest number of values the remainder of the file can hold. Any
    // header that claims more is corrupt; refusing it up front also keeps
    // absurd counts away from new[] (upstream #1539).
    auto fitsInFile = [&](long long n) {
        return n > 0 && n <= static_cast<long long>(FileEnd - pFile) / 2 + 1;
    };

    // *****************************************************************
    // get independent variable ****************************************
    bool ok = true;
    double *p;
    int counting = 0;
    if (isIndep) {    // create independent variable by myself ?
        counting = Line.toInt(&ok);  // get number of values
        if (!ok || !fitsInFile(counting)) {
            g->clearData();
            return 0;
        }
        p = new (std::nothrow) double[counting];  // memory of new independent variable
        if (!p) {
            g->clearData();
            return 0;
        }
        g->mutable_axes().push_back(new DataX("number", p, counting));
        g->countY = 1;
        for (int z = 1; z <= counting; z++) *(p++) = double(z);
        auto Axis = g->mutable_axes().back();
        Axis->min(1.);
        Axis->max(double(counting));
    } else {  // ...................................
        // get independent variables from data file
        if (g->numAxes() == 0) {   // "<dep name>" without any sweep variable
            g->clearData();
            return 0;
        }
        g->countY = 1;
#if 0 // FIXME: we do not have a Name.
        DataX *bLast = 0;
        if(Name == "Rect3D")  bLast = g->axis(1);  // y axis for Rect3D
#endif

#if 0 // FIXME: this is about diagram. do after load.
        double min_tmp = xAxis.min, max_tmp = xAxis.max;
#endif
        DataX const *pD;
        for (int ii = g->numAxes(); (pD = g->axis(--ii));) {
#if 0 // FIXME: this is about diagram. do after load.
            pa = &xAxis;
            if(pD == g->axis(0)) {
              xAxis.min = min_tmp;    // only count first independent variable
              xAxis.max = max_tmp;
            }
            else if(pD == bLast)  pa = &yAxis;   // y axis for Rect3D
#endif
            counting = loadIndepVarData(pD->Var, *text, mutable_axis(ii));
            if (counting <= 0 || g->countY > INT_MAX / counting) {
                g->clearData();
                return 0;
            }

            g->countY *= counting;
        }
        g->countY /= counting;
    }


    // *****************************************************************
    // get dependent variables *****************************************
    // countY x counting is the total number of samples, one per point of
    // every sweep dimension.
    const long long total = static_cast<long long>(counting) * g->countY;
    if (!fitsInFile(total) || total > INT_MAX / 2) {
        g->clearData();
        return 0;
    }
    counting = static_cast<int>(total);
    p = new (std::nothrow) double[2 * static_cast<size_t>(counting)]; // memory for dependent variables
    if (!p) {
        g->clearData();
        return 0;
    }
    g->cPointsY = p;
#if 0 // FIXME: what does this do?!
    if(g->yAxisNo == 0)  pa = &yAxis;   // for which axis
    else  pa = &zAxis;
    (pa->numGraphs)++;    // count graphs
#endif

    char *pEnd;
    double x, y;
    pPos = pFile;

    if (Variable.right(3) != ".X ") { // not "digital"

        for (int z = counting; z > 0; z--) {
            pEnd = nullptr;
            while ((*pPos) && (*pPos <= ' ')) pPos++; // find start of next number
            x = qucs_s::datasetfile::strtodC(pPos, &pEnd);  // real part
            if (pEnd == pPos) {
                // Not a number: the block holds fewer samples than its
                // header promised, or it is corrupt. Never walk past it.
                g->clearData();
                return 0;
            }
            if (*pEnd < ' ') {  // no imaginary part (or end of buffer)
                y = 0.0;
                pPos = pEnd;    // the whitespace skip above resumes from here
            } else {
                pPos = pEnd + 1;
                if (((*pEnd != '+') && (*pEnd != '-')) || (*pPos != 'j')) {
                    g->clearData();
                    return 0;
                }
                // The imaginary part after the 'j', its sign the one before
                // it - read where it is, not with the sign written over the
                // 'j' (the text is others' too). As that was read: no space
                // or second sign after the 'j'.
                char *const digits = pPos + 1;
                pEnd = nullptr;
                y = (*digits > ' ' && *digits != '+' && *digits != '-') ? qucs_s::datasetfile::strtodC(digits, &pEnd) : 0.0;
                if (pEnd == nullptr || pEnd == digits) {
                    g->clearData();
                    return 0;
                }
                if (pPos[-1] == '-') y = -y;
                pPos = pEnd;
            }
            // The part of the value shown (dB, the phase, ...), as read.
            if (g->valuePart != Graph::ValuePart::Auto) Graph::takeValuePart(g->valuePart, &x, &y);
            *(p++) = x;
            *(p++) = y;
#if 0 // FIXME there is no Name here.
            if(Name[0] != 'C')
#endif
            {
                if (fabs(y) >= 1e-250) x = sqrt(x * x + y * y);
                if (std::isfinite(x)) {
                    auto Axis = g->mutable_axes().back();
                    Axis->min(x);
                    Axis->max(x);
                }
            }

#if 0 // this is not location curve code.
            else {   // location curve needs different treatment
              if(std::isfinite(x)) {
                if(x > xAxis.max) xAxis.max = x;
                if(x < xAxis.min) xAxis.min = x;
              }
              if(std::isfinite(y)) {
                if(y > pa->max) pa->max = y;
                if(y < pa->min) pa->min = y;
              }
            }
#endif
        }

    } else {  // of "if not digital"

        // Digital variables (e.g. 100ZX0) are stored as NUL-terminated bit
        // vector strings packed into the double buffer. The buffer was
        // obtained with new[], so it is grown by hand; the old code
        // realloc()ed it, which is undefined behaviour.
        size_t capacity = 2 * static_cast<size_t>(counting) * sizeof(double);
        size_t used = 0;
        char *pc = reinterpret_cast<char *>(g->cPointsY);
        auto reserve = [&](size_t extra) -> bool {
            if (used + extra <= capacity) return true;
            const size_t newCapacity = std::max(capacity * 2, used + extra + 1024);
            const size_t doubles = (newCapacity + sizeof(double) - 1) / sizeof(double);
            double *bigger = new (std::nothrow) double[doubles];
            if (!bigger) return false;
            memcpy(bigger, g->cPointsY, used);
            delete[] g->cPointsY;
            g->cPointsY = bigger;
            pc = reinterpret_cast<char *>(bigger);
            capacity = doubles * sizeof(double);
            return true;
        };
        // for digital variables (e.g. 100ZX0):
        for (int z = counting; z > 0; z--) {

            while ((*pPos) && (*pPos <= ' ')) pPos++; // find start of next bit vector
            if (*pPos == 0) {
                g->clearData();
                return 0;
            }

            while (*pPos > ' ') {    // copy bit vector
                if (!reserve(1)) {
                    g->clearData();
                    return 0;
                }
                pc[used++] = *(pPos++);
            }
            if (!reserve(1)) {
                g->clearData();
                return 0;
            }
            pc[used++] = 0;   // terminate each vector with NULL
        }

    }  // of "if not digital"

    lastLoaded = QDateTime::currentDateTime();
    return 2;
}

// An expression's graph: the whole dataset read (dataset.h - text or
// binary alike), the expression evaluated at each sample, the axes its
// dependencies' values (or one plotted against, @x), the part of each
// value shown.
int Graph::loadExpression(const QString &path, const QString &expression, bool hasExplIndep, const QString &explIndep)
{
    namespace ds = qucs_s::dataset;
    // The values of its own variables only: the dataset's names read first
    // (once for the page's expressions over it, SharedReading), then those
    // it names - a 42 MB dataset of ten variables was read whole for each
    // expression over two, two thirds of its page's reload.
    const std::shared_ptr<const ds::Dataset> names = namesOf(path);
    if (!names) return -1;   // (its file's own loading says why not)
    if (names->find(expression) != nullptr) return -1;   // a variable so named
    // (And what it is plotted against, @x - a dependent variable too - and
    // what each is over.)
    QSet<QString> wanted = ds::variablesOf(*names, expression);
    if (hasExplIndep) wanted.insert(explIndep);
    for (const QString &n : QSet<QString>(wanted))
        if (const ds::Variable *v = names->find(n))
            for (const QString &over : v->dependencies) wanted.insert(over);
    ds::Dataset data;
    if (!data.read(path, wanted, nullptr, names.get())) return -1;
    ds::Variable v;
    QString why;
    if (!ds::evaluate(data, expression, &v, &why)) {
        loadError = QObject::tr("%1: %2").arg(expression, why);
        return 0;
    }
    auto fail = [this](const QString &reason) {
        clearData();
        loadError = reason;
        return 0;
    };
    int counting = 0;
    if (v.dependencies.isEmpty()) {   // over its own index
        counting = v.size();
        if (counting <= 0) return fail(QObject::tr("%1 has no values").arg(expression));
        double *p = new (std::nothrow) double[counting];
        if (!p) return fail(QObject::tr("%1: no memory").arg(expression));
        mutable_axes().push_back(new DataX("number", p, counting));
        countY = 1;
        for (int z = 1; z <= counting; z++) *(p++) = double(z);
    } else {
        for (const QString &over : v.dependencies) mutable_axes().push_back(new DataX(hasExplIndep ? explIndep : over));
        countY = 1;
        for (int ii = int(numAxes()); ii-- > 0;) {
            DataX *x = mutable_axis(uint(ii));
            const ds::Variable *values = data.find(x->Var);
            // (A dependent variable can be the x too, over one variable,
            // as many values as it has.)
            qint64 n = -1;
            if (values != nullptr && values->independent) n = values->size();
            else if (values != nullptr && values->dependencies.size() == 1)
                if (const ds::Variable *over = data.find(values->dependencies.first())) n = std::min<qint64>(over->size(), values->size());
            if (n <= 0 || n > INT_MAX) return fail(QObject::tr("%1: no variable %2 to plot it against").arg(expression, x->Var));
            double *p = new (std::nothrow) double[n];
            if (!p) return fail(QObject::tr("%1: no memory").arg(expression));
            std::copy(values->re.cbegin(), values->re.cbegin() + n, p);
            x->Points = p;
            x->count = int(n);
            counting = int(n);
            if (countY > INT_MAX / counting) return fail(QObject::tr("%1: too many samples").arg(expression));
            countY *= counting;
        }
        countY /= counting;
    }
    const long long total = static_cast<long long>(counting) * countY;
    if (total <= 0 || total > v.size() || total > INT_MAX / 2)
        return fail(QObject::tr("%1: %2 values, its sweeps %3").arg(expression).arg(v.size()).arg(total));
    counting = int(total);
    double *p = new (std::nothrow) double[2 * static_cast<size_t>(counting)];
    if (!p) return fail(QObject::tr("%1: no memory").arg(expression));
    cPointsY = p;
    for (int z = 0; z < counting; ++z) {
        double x = v.re.at(z), y = v.isComplex() ? v.im.at(z) : 0.0;
        // The part of the value shown (dB, the phase, ...), as read.
        if (valuePart != Graph::ValuePart::Auto) Graph::takeValuePart(valuePart, &x, &y);
        p[2 * z] = x;
        p[2 * z + 1] = y;
    }
    lastLoaded = QDateTime::currentDateTime();
    return 2;
}

// The graph's data from a binary dataset: as the text's way above takes it,
// block by block - the variable's first block, the variables it is over
// (each its first independent block, or a dependent one over one variable),
// as many values as they make, the part of each value shown.
int Graph::loadBinaryDatFile(const QString &path, QString variable, bool hasExplIndep, const QString &explIndep)
{
    namespace df = qucs_s::datasetfile;
    df::BinaryReader data;
    if (!data.open(path)) return 0;
    int at = data.find(variable, true);
    // Spelt the other way (ac.gain as ac.v(gain), ac.v(s_1_1) as ac.s_1_1).
    if (at < 0)
        if (const QString other = Graph::otherSpelling(variable); !other.isEmpty()) at = data.find(other, true);
    // Its simulation's name before it (tr1.tran.v(out)), when one is so.
    const int analysisDot = int(variable.indexOf('.')), firstParen = int(variable.indexOf('('));
    if (at < 0 && analysisDot > 0 && (firstParen < 0 || analysisDot < firstParen)) {
        static const QRegularExpression simulation(QStringLiteral("^[A-Za-z_][A-Za-z0-9_]*$"));
        QString found;
        int count = 0;
        for (const df::Block &b : data.blocks()) {
            const QString name = b.name();
            if (!name.endsWith(QLatin1Char('.') + variable) || name == found) continue;
            if (!simulation.match(name.left(name.size() - variable.size() - 1)).hasMatch()) continue;
            found = name;
            ++count;
        }
        if (count == 1) at = data.find(found, true);
    }
    if (at < 0) return 0;   // data not found
    const df::Block &block = data.blocks().at(at);

    int counting = 0;
    if (block.independent()) {   // over its own index
        if (block.count <= 0 || block.count > INT_MAX) return 0;
        counting = int(block.count);
        double *p = new (std::nothrow) double[counting];
        if (!p) return 0;
        mutable_axes().push_back(new DataX("number", p, counting));
        countY = 1;
        for (int z = 1; z <= counting; z++) *(p++) = double(z);
    } else {
        for (const QString &over : block.dependencies())
            mutable_axes().push_back(new DataX(hasExplIndep ? explIndep : over));
        if (numAxes() == 0) {
            clearData();
            return 0;
        }
        countY = 1;
        DataX const *pD;
        for (int ii = numAxes(); (pD = axis(--ii));) {
            counting = loadIndepVarData(pD->Var, data, mutable_axis(ii));
            if (counting <= 0 || countY > INT_MAX / counting) {
                clearData();
                return 0;
            }
            countY *= counting;
        }
        countY /= counting;
    }

    // countY x counting values, one per point of every sweep dimension.
    const long long total = static_cast<long long>(counting) * countY;
    if (total <= 0 || total > block.count || total > INT_MAX / 2) {
        clearData();
        return 0;
    }
    counting = static_cast<int>(total);
    double *p = new (std::nothrow) double[2 * static_cast<size_t>(counting)];
    if (!p) {
        clearData();
        return 0;
    }
    cPointsY = p;
    if (!data.pairs(block, p, counting)) {
        clearData();
        return 0;
    }
    for (int z = 0; z < counting; ++z) {
        double x = p[2 * z], y = p[2 * z + 1];
        // The part of the value shown (dB, the phase, ...), as read.
        if (valuePart != Graph::ValuePart::Auto) Graph::takeValuePart(valuePart, &x, &y);
        p[2 * z] = x;
        p[2 * z + 1] = y;
    }
    // (Not the axis's min() and max() the text's way calls: they move only
    // outwards of the infinities they begin at, never.)
    lastLoaded = QDateTime::currentDateTime();
    return 2;
}

int Graph::loadIndepVarData(const QString &Variable, const qucs_s::datasetfile::BinaryReader &data, DataX *pD)
{
    namespace df = qucs_s::datasetfile;
    if (pD->Points) {
        delete[] pD->Points;
        pD->Points = nullptr;
    }
    pD->count = 0;
    const int at = data.find(Variable, true);
    if (at < 0) return -1;   // data not found
    const df::Block &block = data.blocks().at(at);
    qint64 n = block.count;
    if (!block.independent()) {   // a dependent variable can be used too...
        const QStringList over = block.dependencies();
        if (over.size() != 1) return -1;   // ...over one variable only, as many values as it has
        n = -1;
        for (const df::Block &b : data.blocks())
            if (b.independent() && b.name() == over.first()) {
                n = b.count;
                break;
            }
    }
    if (n <= 0 || n > block.count || n > INT_MAX) return -1;
    QVector<double> re;   // (a complex x: its real part)
    if (!data.values(block, &re, nullptr)) return -1;
    double *p = new (std::nothrow) double[n];
    if (!p) return -1;
    std::copy(re.cbegin(), re.cbegin() + n, p);
    pD->Points = p;
    pD->count = int(n);
    return int(n);
}

namespace {
// An independent variable's values from \a text into \a pD; how many
// (-1: none to read).
int readSweep(const QString &Variable, Graph::TextFile &text, DataX *pD) {
    bool isIndep = false;
    QString Line, tmp;

    numbersReadInC();

    // (Points, count) must stay consistent: callers trust that a non-null
    // Points holds exactly count values, so a failed load leaves both empty.
    if (pD->Points) {
        delete[] pD->Points;
        pD->Points = nullptr;
    }
    pD->count = 0;

    Line = "dep " + Variable + " ";
    // "pFile" is used through-out the whole function and must NOT used
    // for other purposes!
    char *pFile = text.findDep(Variable.toLatin1(), &isIndep);

    if (!pFile) return -1;   // data not found

    pFile += Line.length();
    char *pPos = strchr(pFile, '>');
    if (!pPos) return -1;   // file corrupt
    Line = QString::fromUtf8(pFile, pPos - pFile);   // (no mark written: others read the text too)
    pFile = pPos + 1;
    char *pEnd;
    if (!isIndep) {           // dependent variable can also be used...
        if (Line.indexOf(' ') >= 0) return -1; // ...if only one dependency
        pPos = text.indep.value(Line.toLatin1(), nullptr);   // its "<indep NAME "
        if (!pPos) return -1;
        pPos += Line.length() + 8;
        pEnd = strchr(pPos, '>');
        if (!pEnd) return -1;   // file corrupt
        Line = QString::fromUtf8(pPos, pEnd - pPos);
    }


    bool ok;
    int n = Line.toInt(&ok);  // number of values
    // A sample occupies at least two bytes in the file ("0\n"), so a count
    // that cannot fit into the rest of the file is corrupt. Refusing it here
    // also keeps negative or absurd counts away from new[] (upstream #1539).
    if (!ok || n <= 0 || static_cast<size_t>(n) > size_t(text.stop - pFile) / 2 + 1) return -1;

    double *p = new (std::nothrow) double[n];     // memory for new independent variable
    if (!p) return -1;
//  DataX *pD = pg->mutable_axes().back();
    pD->Points = p;
    pD->count = n;


    double x;
    pPos = pFile;
    // find first position containing no whitespace
    while ((*pPos) && (*pPos <= ' ')) pPos++;

    for (int z = 0; z < n; z++) {
        pEnd = 0;
        x = qucs_s::datasetfile::strtodC(pPos, &pEnd);  // real part

        if (pPos == pEnd) {
            // Not a number: fewer values than the header claims, or the
            // token is garbage. Either way the block is unusable.
            delete[] pD->Points;
            pD->Points = nullptr;
            pD->count = 0;
            return -1;
        }

        if (*pEnd > ' ')  // drop imaginary part because
            while (*pEnd > ' ') pEnd++; // Complex number on X-axis has no sense

        *(p++) = x;
#if 0 // this is not location curve code
        if(Name[0] != 'C')   // not for location curves
          if(std::isfinite(x)) {
            if(x > pa->max) pa->max = x;
            if(x < pa->min) pa->min = x;
          }
#endif

        pPos = pEnd;
        while ((*pPos) && (*pPos <= ' ')) pPos++;  // find start of next number
    }

    return n;   // return number of independent data
}
} // namespace

/*!
   Reads the data of an independent variable. Returns the number of points.
   (Parsed once for the graphs over it while a SharedReading lives.)
*/
int Graph::loadIndepVarData(const QString &Variable, TextFile &text, DataX *pD) {
    // (Parsed into \a pD by the graph that asks first, copied from it.)
    bool parsed = false;
    int n = -1;
    const std::shared_ptr<const QVector<double>> values =
        madeOnce(text.sweepsMutex, text.sweeps, Variable.toLatin1(), [&]() -> std::shared_ptr<const QVector<double>> {
            parsed = true;
            n = readSweep(Variable, text, pD);
            return n > 0 ? std::make_shared<const QVector<double>>(pD->Points, pD->Points + n) : nullptr;
        });
    if (parsed) return n;
    if (pD->Points) delete[] pD->Points;
    pD->Points = nullptr;
    pD->count = 0;
    if (!values) return -1;
    double *p = new (std::nothrow) double[values->size()];
    if (!p) return -1;
    std::copy(values->cbegin(), values->cend(), p);
    pD->Points = p;
    pD->count = int(values->size());
    return pD->count;
}

/*!
   Checks if the two graphs have the same independent variables.
*/
bool Diagram::sameDependencies(Graph const *g1, Graph const *g2) const {
    // FIXME
    // return g1->same(*g2);
    if (g1 == g2) return true;
    if (g1->numAxes() != g2->numAxes()) return false;

    for (unsigned i = 0; i < g1->numAxes(); ++i) {
        if (g1->axisName(i) != g2->axisName(i)) return false;
    }

    return true;
}

// ------------------------------------------------------------
int Diagram::checkColumnWidth(const QString &Str,
                              const QFontMetrics &metrics, int colWidth, int x, int y) {
    //qDebug("%i", metrics.charWidth(Str,0));
    int w = metrics.boundingRect(Str).width();  // width of text
    if (w > colWidth) {
        colWidth = w;
        if ((x + colWidth) >= x2) {    // enough space for text ?
            // mark lack of space with a small arrow
            Lines.append(new qucs::Line(x2 - 6, y - 4, x2 + 7, y - 4, QPen(Qt::red, 2)));
            Lines.append(new qucs::Line(x2, y - 7, x2 + 6, y - 4, QPen(Qt::red, 2)));
            Lines.append(new qucs::Line(x2, y - 1, x2 + 6, y - 4, QPen(Qt::red, 2)));
            return -1;
        }
    }
    return colWidth;
}

// ------------------------------------------------------------
Diagram *Diagram::newOne() {
    return new Diagram();
}

// ------------------------------------------------------------
void Diagram::finishMarkerCoordinates(float &fCX, float &fCY) const {
    if (!insideDiagram(fCX, fCY)) {
        fCX = float(x2 >> 1);
        fCY = float(y2 >> 1);
    }
}

// ------------------------------------------------------------
QString Diagram::save() {
    QString s = "<" + Name + " " + QString::number(cx) + " " + QString::number(cy) + " ";
    s += QString::number(x2) + " " + QString::number(y2) + " ";
    char c = '0';
    if (xAxis.GridOn) c |= 1;
    if (hideLines) c |= 2;
    s += c;
    s += " " + GridPen.color().name() + " " + QString::number(GridPen.style());

    if (xAxis.log) s += " 1"; else s += " 0";
    c = '0';
    if (yAxis.log) c |= 1;
    if (zAxis.log) c |= 2;
    s += c;

    if (xAxis.autoScale) s += " 1 ";
    else s += " 0 ";
    s += QString::number(xAxis.limit_min) + " ";
    s += QString::number(xAxis.step) + " ";
    s += QString::number(xAxis.limit_max);
    if (yAxis.autoScale) s += " 1 ";
    else s += " 0 ";
    s += QString::number(yAxis.limit_min) + " ";
    s += QString::number(yAxis.step) + " ";
    s += QString::number(yAxis.limit_max);
    if (zAxis.autoScale) s += " 1 ";
    else s += " 0 ";
    s += QString::number(zAxis.limit_min) + " ";
    s += QString::number(zAxis.step) + " ";
    s += QString::number(zAxis.limit_max) + " ";

    s += QString::number(rotX) + " " + QString::number(rotY) + " " +
         QString::number(rotZ);

    // 0 and 1 (automatic, engineering) are what older versions read; any
    // other they take for 0.
    s += " " + QString::number(int(notation)) + " ";

    s += QString::number(yAxis.Units) + " "
         + QString::number(zAxis.Units) + " "
         + QString::number(legendPos) + " "
         + QString::number(notationDecimals)
         + extraSaveFields();

    // labels can contain spaces -> must be last items in the line
    s += " \"" + xAxis.Label + "\" \"" + yAxis.Label + "\" \"" + zAxis.Label + "\"";
    // Then its title, and the colours chosen for its parts (older versions
    // read the title, and no more).
    const QString colors = a_theme.toString();
    // An axis that writes its numbers in its own notation: a field of its
    // own after the colours, which versions before it do not read. Written only when there is one.
    QStringList own;
    for (const auto& [key, axis] : {std::pair<const char*, const Axis*>{"x", &xAxis}, {"y", &yAxis}, {"y2", &zAxis}}) {
        if (axis->notation >= 0) own << QLatin1String(key) + QStringLiteral("n=") + QString::number(axis->notation);
        if (axis->decimals >= -1) own << QLatin1String(key) + QStringLiteral("d=") + QString::number(axis->decimals);
    }
    const QString options = own.join(QLatin1Char(' '));
    // The fonts chosen for its texts: a field after the axes' own, which
    // versions before it do not read. Written only when there is one.
    const QString fonts = a_fonts.toString();
    if (!title.isEmpty() || !colors.isEmpty() || !options.isEmpty() || !fonts.isEmpty()) s += " \"" + title + "\"";
    if (!colors.isEmpty() || !options.isEmpty() || !fonts.isEmpty()) s += " \"" + colors + "\"";
    if (!options.isEmpty() || !fonts.isEmpty()) s += " \"" + options + "\"";
    if (!fonts.isEmpty()) s += " \"" + fonts + "\"";
    s += ">\n";

    for (Graph *pg: Graphs)
        s += pg->save() + "\n";
    for (const qucs_s::limits::Limit &limit: limits)
        s += "\t" + limit.save() + "\n";

    s += "  </" + Name + ">";
    return s;
}

// ------------------------------------------------------------
bool Diagram::load(const QString &Line, QTextStream *stream) {
    bool ok;
    QString s = Line;

    if (s.length() < 2 || !s.startsWith('<') || !s.endsWith('>')) return false;
    s = s.mid(1, s.length() - 2);   // cut off start and end character

    QString n;
    n = s.section(' ', 1, 1);    // cx
    cx = misc::clampCoordinate(n.toInt(&ok));
    if (!ok) return false;

    n = s.section(' ', 2, 2);    // cy
    cy = misc::clampCoordinate(n.toInt(&ok));
    if (!ok) return false;

    n = s.section(' ', 3, 3);    // x2
    x2 = misc::clampCoordinate(n.toInt(&ok));
    if (!ok) return false;

    n = s.section(' ', 4, 4);    // y2
    y2 = misc::clampCoordinate(n.toInt(&ok));
    if (!ok) return false;

    char c;
    n = s.section(' ', 5, 5);    // GridOn
    c = misc::charAt(n, 0, '0').toLatin1() - '0';
    xAxis.GridOn = yAxis.GridOn = (c & 1) != 0;
    hideLines = (c & 2) != 0;

    n = s.section(' ', 6, 6);    // color for GridPen
    QColor co = misc::ColorFromString(n);
    GridPen.setColor(co);
    if (!GridPen.color().isValid()) return false;

    n = s.section(' ', 7, 7);    // line style
    GridPen.setStyle((Qt::PenStyle) n.toInt(&ok));
    if (!ok) return false;

    n = s.section(' ', 8, 8);    // xlog, ylog
    xAxis.log = misc::charAt(n, 0, '0') != '0';
    c = misc::charAt(n, 1, '0').toLatin1();
    yAxis.log = ((c - '0') & 1) == 1;
    zAxis.log = ((c - '0') & 2) == 2;

    n = s.section(' ', 9, 9);   // xAxis.autoScale
    if (misc::charAt(n, 0, '"') != '"') {      // backward compatible
        if (n == "1") xAxis.autoScale = true;
        else xAxis.autoScale = false;

        n = s.section(' ', 10, 10);    // xAxis.limit_min
        xAxis.limit_min = n.toDouble(&ok);
        if (!ok) return false;

        n = s.section(' ', 11, 11);  // xAxis.step
        xAxis.step = n.toDouble(&ok);
        if (!ok) return false;

        n = s.section(' ', 12, 12);  // xAxis.limit_max
        xAxis.limit_max = n.toDouble(&ok);
        if (!ok) return false;

        n = s.section(' ', 13, 13);    // yAxis.autoScale
        if (n == "1") yAxis.autoScale = true;
        else yAxis.autoScale = false;

        n = s.section(' ', 14, 14);    // yAxis.limit_min
        yAxis.limit_min = n.toDouble(&ok);
        if (!ok) return false;

        n = s.section(' ', 15, 15);    // yAxis.step
        yAxis.step = n.toDouble(&ok);
        if (!ok) return false;

        n = s.section(' ', 16, 16);    // yAxis.limit_max
        yAxis.limit_max = n.toDouble(&ok);
        if (!ok) return false;

        n = s.section(' ', 17, 17);    // zAxis.autoScale
        if (n == "1") zAxis.autoScale = true;
        else zAxis.autoScale = false;

        n = s.section(' ', 18, 18);    // zAxis.limit_min
        zAxis.limit_min = n.toDouble(&ok);
        if (!ok) return false;

        n = s.section(' ', 19, 19);    // zAxis.step
        zAxis.step = n.toDouble(&ok);
        if (!ok) return false;

        n = s.section(' ', 20, 20);    // zAxis.limit_max
        zAxis.limit_max = n.toDouble(&ok);
        if (!ok) return false;

        n = s.section(' ', 21, 21); // rotX
        if (misc::charAt(n, 0, '"') != '"') {      // backward compatible
            rotX = n.toInt(&ok);
            if (!ok) return false;

            n = s.section(' ', 22, 22); // rotY
            rotY = n.toInt(&ok);
            if (!ok) return false;

            n = s.section(' ', 23, 23); // rotZ
            rotZ = n.toInt(&ok);
            if (!ok) return false;

            n = s.section(' ', 24, 24);
            if (misc::charAt(n, 0, '"') != '"') {
                notation = qucs_s::numberformat::fromInt(n.toInt());
                n = s.section(' ', 25, 25);
                if (misc::charAt(n, 0, '"') != '"') {
                    yAxis.Units = n.toInt(&ok);
                    if (!ok) return false;

                    n = s.section(' ', 26, 26);
                    zAxis.Units = n.toInt(&ok);
                    if (!ok) return false;

                    n = s.section(' ', 27, 27);   // legend position (absent in older files)
                    if (misc::charAt(n, 0, '"') != '"') {
                        const int pos = n.toInt(&ok);
                        legendPos = ok && pos >= LegendOff && pos <= LegendOutside ? pos : LegendOff;
                        n = s.section(' ', 28, 28);   // decimal places (absent in older files)
                        if (misc::charAt(n, 0, '"') != '"') {
                            const int places = n.toInt(&ok);
                            notationDecimals = ok && places >= -1 && places <= 15 ? places : -1;
                            // What the diagram type keeps of its own (a histogram's bins, ...).
                            QStringList extra;
                            for (int i = 29;; ++i) {
                                n = s.section(' ', i, i);
                                if (n.isEmpty() || misc::charAt(n, 0, '"') == '"') break;
                                extra << n;
                            }
                            loadExtraFields(extra);
                        }
                    }
                }
            }
        }
    }

    xAxis.Label = s.section('"', 1, 1);   // xLabel
    yAxis.Label = s.section('"', 3, 3);   // yLabel left
    zAxis.Label = s.section('"', 5, 5);   // yLabel right
    title = s.section('"', 7, 7);         // its title (none in older files)
    // The colours of its parts (automatic in older files); the grid's is
    // GridPen's, read above.
    Theme read = Theme::fromString(s.section('"', 9, 9));
    read.choose(Part::Grid, GridPen.color() == qucs_s::diagramtheme::defaultGridColor() ? QColor() : GridPen.color());
    setTheme(read);
    // An axis' own notation and decimals (none in older files): "xn=1 yd=2".
    for (const QString& item : s.section('"', 11, 11).split(QLatin1Char(' '), Qt::SkipEmptyParts)) {
        const QString key = item.section(QLatin1Char('='), 0, 0);
        bool read = false;
        const int value = item.section(QLatin1Char('='), 1).toInt(&read);
        if (!read) continue;
        Axis* axis = key.startsWith(QLatin1String("y2")) ? &zAxis : key.startsWith(QLatin1Char('y')) ? &yAxis
                   : key.startsWith(QLatin1Char('x'))   ? &xAxis : nullptr;
        if (axis == nullptr) continue;
        if (key.endsWith(QLatin1Char('n'))) axis->notation = value >= 0 && value == int(qucs_s::numberformat::fromInt(value)) ? value : -1;
        else if (key.endsWith(QLatin1Char('d'))) axis->decimals = value >= -1 && value <= 15 ? value : -2;
    }
    // The fonts of its texts (automatic in older files).
    setFonts(Fonts::fromString(s.section('"', 13, 13)));

    Graph *pg;
    // .......................................................
    // load graphs of the diagram
    while (!stream->atEnd()) {
        s = stream->readLine();
        s = s.trimmed();
        if (s.isEmpty()) continue;

        if (s == ("</" + Name + ">")) {   // found end tag ?
            // The delta markers' references, now that all are there.
            const QList<Marker*> all = markers();
            for (Marker* m : all)
                if (m->pendingReference > 0 && m->pendingReference <= all.size()) {
                    m->setReference(all.at(m->pendingReference - 1));
                    m->pendingReference = 0;
                }
            for (Marker* m : all)
                if (m->reference()) m->createText();
            return true;
        }
        if (s.section(' ', 0, 0) == "<Limit") {   // a spec limit
            qucs_s::limits::Limit limit;
            // (One that does not read is left out, not the schematic.)
            if (qucs_s::limits::Limit::load(s, &limit)) limits.append(limit);
            continue;
        }
        if (s.section(' ', 0, 0) == "<Mkr") {

            // .......................................................
            // load markers of the diagram
            if (Graphs.isEmpty()) return false;   // a marker before any graph
            pg = Graphs.last();
            QUCS_ASSERT(pg->parentDiagram() == this);
            Marker *pm = new Marker(pg);
            if (!pm->load(s)) {
                delete pm;
                return false;
            }
            pg->Markers.append(pm);
            continue;
        }

        pg = new Graph(this);
        if (!pg->load(s)) {
            delete pg;
            return false;
        }
        Graphs.append(pg);
    }

    return false;   // end tag missing
}

// --------------------------------------------------------------
void Diagram::calcSmithAxisScale(Axis *Axis, int &GridX, int &GridY) {
    xAxis.low = xAxis.min;
    xAxis.up = xAxis.max;

    Axis->low = 0.0;
    if (fabs(Axis->min) > Axis->max)
        Axis->max = fabs(Axis->min);  // also fit negative values
    if (Axis->autoScale) {
        if (Axis->max > 1.01) Axis->up = 1.05 * Axis->max;
        else Axis->up = 1.0;
        GridX = GridY = 4;
    } else {
        Axis->up = Axis->limit_max = fabs(Axis->limit_max);
        // Qucs-S: the step is a count of arcs, taken as a double and kept
        // to MaxGridLines - of 1e307 an int was undefined, and the arcs
        // appended until memory ran out.
        const double arcs = Axis->step;
        GridX = GridY = arcs >= 0.0 ? int(arcs <= MaxGridLines ? arcs : MaxGridLines) : 0;
    }
    // Qucs-S: a radius that is not a number, none or past 1e100 has no chart
    // (its arcs' angles were an int of NaN).
    if (!(Axis->up >= 1e-100 && Axis->up <= 1e100)) Axis->up = 1.0;
}

// ------------------------------------------------------------
void Diagram::createSmithChart(Axis *Axis, int Mode) {
    int GridX;    // number of arcs with re(z)=const
    int GridY;    // number of arcs with im(z)=const
    calcSmithAxisScale(Axis, GridX, GridY);


    if (!xAxis.GridOn) return;

    bool Zplane = ((Mode & 1) == 1);   // impedance or admittance chart ?
    bool Above = ((Mode & 2) == 2);   // paint upper half ?
    bool Below = ((Mode & 4) == 4);   // paint lower half ?

    int dx2 = x2 >> 1;

    double im, n_cos, n_sin, real, real1, real2, root;
    double rMAXq = Axis->up * Axis->up;
    int theta, beta, phi, len, m, x, y;

    int R1 = gridPixel(std::round(x2 / Axis->up));
    // ....................................................
    // draw arcs with im(z)=const
    for (m = 1; m < GridY; m++) {
        n_sin = pi * double(m) / double(GridY);
        n_cos = cos(n_sin);
        n_sin = sin(n_sin);
        im = (1.0 - n_cos) / n_sin * pow(Axis->up, 0.7); // up^0.7 is beauty correction
        y = gridPixel(std::round(im / Axis->up * x2));  // diameter

        if (Axis->up <= 1.0) {       // Smith chart with |r|=1
            beta = int(16.0 * 180.0 * atan2(n_sin - im, n_cos - 1.0) / pi - 0.5);
            if (beta < 0) beta += 16 * 360;
            theta = 16 * 270 - beta;
        } else {         // Smith chart with |r|>1
            im = 1.0 / im;
            real = (rMAXq + 1.0) / (rMAXq - 1.0);
            root = real * real - im * im - 1.0;
            if (root < 0.0) {  // circle lies completely within the Smith chart ?
                beta = 0;       // yes, ...
                theta = 16 * 360; // ... draw whole circle
            } else {
                // calculate both intersections with most outer circle
                real1 = sqrt(root) - real;
                real2 = -sqrt(root) - real;

                root = (real1 + 1.0) * (real1 + 1.0) + im * im;
                n_cos = (real1 * real1 + im * im - 1.0) / root;
                n_sin = 2.0 * im / root;
                beta = int(16.0 * 180.0 * atan2(n_sin - 1.0 / im, n_cos - 1.0) / pi);
                if (beta < 0) beta += 16 * 360;

                root = (real2 + 1.0) * (real2 + 1.0) + im * im;
                n_cos = (real2 * real2 + im * im - 1.0) / root;
                n_sin = 2.0 * im / root;
                theta = int(16.0 * 180.0 * atan2(n_sin - 1 / im, n_cos - 1) / pi);
                if (theta < 0) theta += 16 * 360;
                theta = theta - beta;   // arc length
                if (theta < 0) theta = 16 * 360 + theta;
            }
        }

        if (Zplane)
            x = (x2 + R1 - y) >> 1;
        else {
            x = (x2 - R1 - y) >> 1;
            beta = 16 * 180 - beta - theta;  // mirror
            if (beta < 0) beta += 16 * 360;   // angle has to be > 0
        }

        if (Above)
            Arcs.append(as(Part::Grid, new struct qucs::Arc(x, dx2 + y, y, y, beta, theta, GridPen)));
        if (Below)
            Arcs.append(as(Part::Grid, new struct qucs::Arc(x, dx2, y, y, 16 * 360 - beta - theta, theta, GridPen)));
    }

    // ....................................................
    // draw  arcs with Re(z)=const
    theta = 0;       // arc length
    beta = 16 * 180;  // start angle
    if (Above) {
        beta = 0;
        theta = 16 * 180;
    }
    if (Below) theta += 16 * 180;

    for (m = 1; m < GridX; m++) {
        im = m * (Axis->up + 1.0) / GridX - Axis->up;
        y = gridPixel(std::round((1.0 - im) / Axis->up * double(dx2)));  // diameter

        if (Zplane)
            x = ((x2 + R1) >> 1) - y;
        else
            x = (x2 - R1) >> 1;
        if (fabs(fabs(im) - 1.0) > 0.2)   // if too near to |r|=1, it looks ugly
            Arcs.append(as(Part::Grid, new struct qucs::Arc(x, (x2 + y) >> 1, y, y, beta, theta, GridPen)));

        if (Axis->up > 1.0) {  // draw arcs on the rigth-handed side ?
            im = 1.0 - im;
            im = (rMAXq - 1.0) / (im * (im / 2.0 + 1.0)) - 1.0;
            if (Zplane) x += y;
            else x -= y;
            if (im >= 1.0)
                Arcs.append(as(Part::Grid, new struct qucs::Arc(x, (x2 + y) >> 1, y, y, beta, theta, GridPen)));
            else {
                phi = int(16.0 * 180.0 / pi * acos(std::max(im, -1.0)));   // Qucs-S: below -1 its acos was NaN
                len = 16 * 180 - phi;
                if (Above && Below) len += len;
                else if (Below) phi = 16 * 180;
                if (!Zplane) phi += 16 * 180;
                Arcs.append(as(Part::Grid, new struct qucs::Arc(x, (x2 + y) >> 1, y, y, phi, len, GridPen)));
            }
        }
    }


    // ....................................................
    if (Axis->up > 1.0) {  // draw circle with |r|=1 ?
        x = (x2 - R1) >> 1;
        y = (x2 + R1) >> 1;
        Arcs.append(as(Part::Frame, new struct qucs::Arc(x, y, R1, R1, beta, theta, QPen(Qt::black, 0))));

        // vertical line Re(r)=1 (visible only if |r|>1)
        if (Zplane) x = y;
        y = gridPixel(std::round(sqrt(rMAXq - 1) / Axis->up * dx2));
        if (Above) m = y;
        else m = 0;
        if (!Below) y = 0;
        Lines.append(as(Part::Grid, new qucs::Line(x, dx2 + m, x, dx2 - y, GridPen)));

        if (Below) y = 4;
        else y = y2 - 4 - numbersFont(Axis).pointSize();
        Texts.append(as(partOf(Axis), new Text(0, y, misc::StringNum(Axis->up))));
    }

}


// --------------------------------------------------------------
void Diagram::calcPolarAxisScale(Axis *Axis, double &numGrids,
                                 double &GridStep, double &zD) {
    if (Axis->autoScale) {  // auto-scale or user defined limits ?
        double Expo, Base;
        numGrids = floor(double(x2) / 80.0); // minimal grid is 40 pixel
        Expo = floor(log10(Axis->max / numGrids));
        Base = Axis->max / numGrids / pow(10.0, Expo);// get first significant digit
        if (Base < 3.5) {       // use only 1, 2 and 5, which ever is best fitted
            if (Base < 1.5) Base = 1.0;
            else Base = 2.0;
        } else {
            if (Base < 7.5) Base = 5.0;
            else {
                Base = 1.0;
                Expo++;
            }
        }
        GridStep = Base * pow(10.0, Expo); // grid distance in real values
        numGrids -= floor(numGrids - Axis->max / GridStep); // correct num errors
        Axis->up = GridStep * numGrids;

        zD = double(x2) / numGrids;   // grid distance in pixel
    } else {   // no auto-scale
        Axis->up = Axis->limit_max = fabs(Axis->limit_max);
        GridStep = Axis->step;
        zD = double(x2) / Axis->limit_max * Axis->step; // grid distance in pixel

        if (fabs(zD) < 2.0) {  // if grid too small, then no grid
            zD = double(x2);
            GridStep = Axis->step = Axis->up;
            numGrids = 1.0;
        } else numGrids = Axis->limit_max / Axis->step;
    }
}

// ------------------------------------------------------------
void Diagram::createPolarDiagram(Axis *Axis, int Mode) {
    xAxis.low = xAxis.min;
    xAxis.up = xAxis.max;
    Axis->low = 0.0;
    if (fabs(Axis->min) > Axis->max)
        Axis->max = fabs(Axis->min);  // also fit negative values


    bool Above = ((Mode & 1) == 1);  // paint upper half ?
    bool Below = ((Mode & 2) == 2);  // paint lower half ?

    int i, z, tmp;
    if (Above) i = y2; else i = y2 >> 1;
    if (Below) z = 0; else z = y2 >> 1;
    // y line
    Lines.append(as(Part::Grid, new qucs::Line(x2 >> 1, i, x2 >> 1, z, GridPen)));

    int len = 0;       // arc length
    int beta = 16 * 180;  // start angle
    if (Above) {
        beta = 0;
        len = 16 * 180;
    }
    if (Below) len += 16 * 180;

    int phi, tPos;
    int tHeight = numbersFont(Axis).pointSize() + 5;
    if (!Below) tPos = (y2 >> 1) + 3;
    else tPos = (y2 >> 1) - tHeight + 3;

    double Expo, Base, numGrids, GridStep, zD;
    if (xAxis.GridOn) {
        calcPolarAxisScale(Axis, numGrids, GridStep, zD);

        double zDstep = zD;
        double GridNum = 0.0;
        for (i = std::min(gridPixel(numGrids), MaxGridLines); i > 1; i--) {    // create all grid circles
            z = gridPixel(zD);
            GridNum += GridStep;
            QString lbl;
            lbl = numberText(GridNum, GridStep);
            Texts.append(as(partOf(Axis), new Text(((x2 + z) >> 1) - 10, tPos, lbl)));

            phi = int(16.0 * 180.0 / pi * atan(double(2 * tHeight) / zD));
            if (!Below) tmp = beta + phi;
            else tmp = beta;
            Arcs.append(as(Part::Grid, new struct qucs::Arc((x2 - z) >> 1, (y2 + z) >> 1, z, z, tmp, len - phi,
                                                            GridPen)));
            zD += zDstep;
        }
    } else {  // of  "if(GridOn)"
        Expo = floor(log10(Axis->max));
        Base = ceil(Axis->max / pow(10.0, Expo) - 0.01);
        Axis->up = Base * pow(10.0, Expo);  // separate Base * 10^Expo
    }

    // create outer circle
    Texts.append(as(partOf(Axis), new Text(x2 - 8, tPos, numberText(Axis->up))));
    phi = int(16.0 * 180.0 / pi * atan(double(2 * tHeight) / double(x2)));
    if (!Below) tmp = phi;
    else tmp = 0;
    Arcs.append(as(Part::Frame, new struct qucs::Arc(0, y2, x2, y2, tmp, 16 * 360 - phi, QPen(Qt::black, 0))));

    // get size of text using the screen-compatible metric
    QFontMetrics metrics(numbersFont(Axis), 0);
    QSize r = metrics.size(0, Texts.last()->s);  // width of text
    len = x2 + r.width() - 4;   // more space at the right
    if (len > x3) x3 = len;
}

/*!
 Calculations for Cartesian diagrams (RectDiagram and Rect3DDiagram).
 \param   Axis - pointer to the axis to scale
 \param   Dist - length of axis in pixel on the screen
 \return value: "true" if axis runs from largest to smallest value

  \param[out]             GridNum  - number where the first numbered grid is placed
  \param[out]             GridStep - distance from one grid to the next
  \param[out]             zD     - screen coordinate where the first grid is placed
  \param[out]             zDstep - distance on screen from one grid to the next
*/
bool Diagram::calcAxisScale(Axis *Axis, double &GridNum, double &zD,
                            double &zDstep, double &GridStep, double Dist) {
    bool back = false;
    double numGrids, Base, Expo, corr;
    if (Axis->autoScale) {

        if (fabs(Axis->max - Axis->min) < 1e-200) {
            if ((Axis->max == 0.0) && (Axis->min == 0.0)) {
                Axis->up = 1.0;
                Axis->low = -1.0;
            } else {   // if max = min, double difference
                Axis->up = Axis->max + fabs(Axis->max);
                Axis->low = Axis->min - fabs(Axis->min);
            }
        } else if (Axis != &xAxis) {
            // keep a small bounding between graph and  diagram limit
            Axis->up = Axis->max + 0.1 * (Axis->max - Axis->min);
            Axis->low = Axis->min - 0.1 * (Axis->max - Axis->min);
        } else {
            Axis->up = Axis->max;   // normal case for x axis
            Axis->low = Axis->min;
        }


        numGrids = floor(Dist / 60.0);   // minimal grid is 60 pixel
        if (numGrids < 1.0) Base = Axis->up - Axis->low;
        else Base = (Axis->up - Axis->low) / numGrids;
        Expo = floor(log10(Base));
        Base = Base / pow(10.0, Expo);        // separate first significant digit
        if (Base < 3.5) {     // use only 1, 2 and 5, which ever is best fitted
            if (Base < 1.5) Base = 1.0;
            else Base = 2.0;
        } else {
            if (Base < 7.5) Base = 5.0;
            else {
                Base = 1.0;
                Expo++;
            }
        }
        GridStep = Base * pow(10.0, Expo);   // grid distance in real coordinates
        corr = floor((Axis->up - Axis->low) / GridStep - numGrids);
        if (corr < 0.0) corr++;
        numGrids += corr;     // correct rounding faults


        // upper y boundary ...........................
        zD = fabs(fmod(Axis->up, GridStep));// expand grid to upper diagram edge ?
        GridNum = zD / GridStep;
        if ((1.0 - GridNum) < 1e-10) GridNum = 0.0;  // fix rounding errors
        if (Axis->up <= 0.0) {
            if (GridNum < 0.3) {
                Axis->up += zD;
                zD = 0.0;
            }
        } else if (GridNum > 0.7) Axis->up += GridStep - zD;
        else if (GridNum < 0.1)
            if (GridNum * Dist >= 1.0)// more than 1 pixel above ?
                Axis->up += 0.3 * GridStep;  // beauty correction


        // lower y boundary ...........................
        zD = fabs(fmod(Axis->low, GridStep));// expand grid to lower diagram edge ?
        GridNum = zD / GridStep;
        if ((1.0 - GridNum) < 1e-10) zD = GridNum = 0.0;  // fix rounding errors
        if (Axis->low <= 0.0) {
            if (GridNum > 0.7) {
                Axis->low -= GridStep - zD;
                zD = 0.0;
            }
            else if (GridNum < 0.1)
                if (GridNum * Dist >= 1.0) { // more than 1 pixel above ?
                    Axis->low -= 0.3 * GridStep;   // beauty correction
                    zD += 0.3 * GridStep;
                }
        } else {
            if (GridNum > 0.3) {
                zD = GridStep - zD;
                if (GridNum > 0.9) {
                    if ((1.0 - GridNum) * Dist >= 1.0) { // more than 1 pixel above ?
                        Axis->low -= 0.3 * GridStep;    // beauty correction
                        zD += 0.3 * GridStep;
                    }
                }
            } else {
                Axis->low -= zD;
                zD = 0.0;
            }
        }

        GridNum = Axis->low + zD;
        zD /= (Axis->up - Axis->low) / Dist;
    } else {   // user defined limits
        zD = 0.0;
        Axis->low = GridNum = Axis->limit_min;
        Axis->up = Axis->limit_max;
        if (Axis->limit_max < Axis->limit_min)
            back = true;
        GridStep = Axis->step;
    }

    zDstep = GridStep / (Axis->up - Axis->low) * Dist; // grid in pixel

    if (fabs(zDstep) < 2.0) {  // if grid too small, then no grid
        zDstep = Dist;
        GridStep = Axis->step = Axis->up - Axis->low;
    }

    return back;
}

/*!
  Calculations for logarithmical Cartesian diagrams
  (RectDiagram and  Rect3DDiagram).

 \param       Axis   - pointer to the axis to scale
 \param       len    - length of axis in pixel on the screen
 \return value: "true" if axis runs from largest to smallest value

 \param[out]  z      - screen coordinate where the first grid is placed
 \param[out]  zD     - number where the first grid is placed
 \param[out]  zDstep - number increment from one grid to the next
 \param[out]  corr   - scale factor for calculate screen coordinate

 \todo use this as example to document other methods
*/
bool Diagram::calcAxisLogScale(Axis *Axis, int &z, double &zD,
                               double &zDstep, double &corr, int len) {
    bool mirror = false;

    if (Axis->autoScale) {
	double minExp = floor(log10(Axis->min));
	double maxExp = ceil(log10(Axis->max));
	if ( minExp == maxExp ) {
	    minExp -= 1;
	    maxExp += 1;
	}
	Axis->low = pow(10.0, minExp);
	Axis->up = pow(10.0, maxExp);
    } else {
	Axis->low = Axis->limit_min;
	Axis->up = Axis->limit_max;
    }

    if (Axis->up < Axis->low) {
	double tmp = Axis->low;
	Axis->low = Axis->up;
	Axis->up = tmp;
	mirror = true;
    }

    double Expo = floor(log10(Axis->low));
    double Base = ceil(Axis->low / pow(10.0, Expo));
    zD = Base * pow(10.0, Expo);
    zDstep = pow(10.0, Expo);
    if (zD > 9.5 * zDstep) zDstep *= 10.0;

    corr = double(len) / log10(Axis->up / Axis->low);
    z = gridPixel(std::round(corr * log10(zD / Axis->low))); // int(..) implies floor(..)

    if (mirror) {   // set back values ?
	double tmp = Axis->low;
	Axis->low = Axis->up;
	Axis->up = tmp;
    }

    return mirror;
}

// --------------------------------------------------------------
bool Diagram::calcYAxis(Axis *Axis, int x0) {
    int z, w;
    double GridStep, corr, zD, zDstep, GridNum;

    QString tmp;
    // get size of text using the screen-compatible metric
    QFontMetrics metrics(numbersFont(Axis), 0);
    const int drop = numberDrop(Axis);   // (its baseline below the tick)
    int maxWidth = 0;

    bool back = false;
    if (Axis->log) {
        // (Negated, so that nan is invalid too.)
        if (Axis->autoScale) {
            if (!(Axis->max > 0.0 and Axis->min > 0.0)) return false;  // invalid
        } else if (!(Axis->limit_min > 0.0 and Axis->limit_max > 0.0)) return false;  // invalid

        back = calcAxisLogScale(Axis, z, zD, zDstep, corr, y2);

        if (back) z = y2;
        for (int gridLines = 0; (z <= y2) && (z >= 0) && gridLines < MaxGridLines; ++gridLines) {    // create all grid lines
            if (Axis->GridOn)
                if (z < y2)
                    if (z > 0) {
                        if (Axis->Units == Axis::NoUnits) {
                            Lines.prepend(as(Part::Grid, new qucs::Line(0, z, x2, z, GridPen)));  // y grid
                        }
                    }

            if ((zD < 1.5 * zDstep) || (z == 0)) {
                double yVal = qucs::num2db(zD, Axis->Units);
                tmp = numberText(Axis, yVal);

                if (Axis->up < 0.0) tmp = '-' + tmp;

                w = metrics.boundingRect(tmp).width();  // width of text
                if (maxWidth < w) maxWidth = w;
                if (x0 > 0)
                    Texts.append(as(partOf(Axis), new Text(x0 + 7, z - drop, tmp))); // text aligned left
                else
                    Texts.append(as(partOf(Axis), new Text(-w - 7, z - drop, tmp))); // text aligned right

                // y marks
                if (Axis->Units != Axis::NoUnits) {
                    Lines.prepend(as(Part::Grid, new qucs::Line(0, z, x2, z, GridPen)));  // y grid
                }
                Lines.append(as(partOf(Axis), new qucs::Line(x0 - 5, z, x0 + 5, z, QPen(Qt::black, 0))));
            }

            zD += zDstep;
            if (zD > 9.5 * zDstep) zDstep *= 10.0;
            if (back) {
                z = gridPixel(std::round(corr * log10(zD / fabs(Axis->up)))); // int() implies floor()
                z = y2 - z;
            } else
                z = gridPixel(std::round(corr * log10(zD / fabs(Axis->low))));// int() implies floor()
        }
    } else {  // not logarithmical
        back = calcAxisScale(Axis, GridNum, zD, zDstep, GridStep, double(y2));

        double Expo;
        if (Axis->up == 0.0) Expo = log10(fabs(Axis->up - Axis->low));
        else Expo = log10(fabs(Axis->up));

        zD += 0.5;     // perform rounding
        z = gridPixel(zD);   //  "int(...)" implies "floor(...)"
        for (int gridLines = 0; (z <= y2) && (z >= 0) && gridLines < MaxGridLines; ++gridLines) {  // create all grid lines
            if (fabs(GridNum) < 0.01 * pow(10.0, Expo)) GridNum = 0.0;// make 0 really 0
            tmp = numberText(Axis, GridNum, GridStep);

            w = metrics.boundingRect(tmp).width();  // width of text
            if (maxWidth < w) maxWidth = w;
            if (x0 > 0)
                Texts.append(as(partOf(Axis), new Text(x0 + 8, z - drop, tmp)));  // text aligned left
            else
                Texts.append(as(partOf(Axis), new Text(-w - 7, z - drop, tmp)));  // text aligned right
            GridNum += GridStep;

            if (Axis->GridOn)
                if (z < y2)
                    if (z > 0)
                        Lines.prepend(as(Part::Grid, new qucs::Line(0, z, x2, z, GridPen)));  // y grid
            Lines.append(as(partOf(Axis), new qucs::Line(x0 - 5, z, x0 + 5, z, QPen(Qt::black, 0)))); // y marks
            zD += zDstep;
            z = gridPixel(zD);
        }
    } // of "if(ylog) ... else ..."
    if (x0 == 0) x1 = maxWidth + 14;
    else x3 = x2 + maxWidth + 14;
    return true;
}

// convenience wrappers
bool Diagram::insideDiagramP(Graph::iterator const &p) const {
    float f1 = p->getScrX();
    float f2 = p->getScrY();
    return insideDiagram(f1, f2);
}

void Diagram::calcCoordinateP(const double *x, const double *y, const double *z, Graph::iterator &p, Axis const *A) const {
    float f1, f2;
    calcCoordinate(x, y, z, &f1, &f2, A);
    p->setScr(f1, f2);
};


QRect Diagram::boundingRect() const noexcept
{
    // Despite of having "Bounding_" in the name these are apparently
    // not boungings at all. Computations are taken "as is" from legacy
    // implementation, they work though it's hard to tell how.
    // (Its title too, above the frame, as Bounding() and getSelected()
    // have it.)
    int x1_ = cx - Bounding_x1;
    int y1_ = cy - y2 - std::max(Bounding_y2, titleHeight());
    int x2_ = cx + x2 + Bounding_x2;
    int y2_ = cy - Bounding_y1;
    return QRect{QPoint{x1_, y1_}, QPoint{x2_, y2_}}.normalized();
}

namespace {

// Where QPainter::drawArc(r, angle, span) draws (angles in 1/16 degree,
// counterclockwise from 3 o'clock): its ends, and the points of the circle
// straight up, down, left and right of its centre that it passes. A Smith
// chart's circles are arcs of circles many times its size.
QRectF arcRect(const QRectF& r, int angle, int span)
{
    if (std::abs(span) >= 16 * 360) return r;
    double from = angle / 16.0, to = (angle + span) / 16.0;
    if (to < from) std::swap(from, to);
    const QPointF c = r.center();
    const double rx = r.width() / 2, ry = r.height() / 2;
    double left = std::numeric_limits<double>::max(), top = left;
    double right = std::numeric_limits<double>::lowest(), bottom = right;
    const auto take = [&](double degrees) {
        const double t = qDegreesToRadians(degrees);
        const double x = c.x() + rx * std::cos(t), y = c.y() - ry * std::sin(t);
        left = std::min(left, x);
        right = std::max(right, x);
        top = std::min(top, y);
        bottom = std::max(bottom, y);
    };
    take(from);
    take(to);
    for (double quarter = std::ceil(from / 90) * 90; quarter < to; quarter += 90) take(quarter);
    return QRectF(QPointF(left, top), QPointF(right, bottom));
}

} // namespace

QRectF Diagram::paintedRect(const QFontMetricsF& metrics) const
{
    // Where it is selected: its frame, with the room of its axes' labels
    // or of its scroll bar.
    QRectF drawn(QPointF(-x1, -y2), QPointF(x3, y1));
    for (const qucs::Line* line : Lines)
        drawn |= QRectF(QPointF(line->x1, -line->y1), QPointF(line->x2, -line->y2)).normalized();
    for (const qucs::Arc* arc : Arcs) {
        // (A line's width at most: the arc drawn with a pen of 0 or 1.)
        const QRectF r = arcRect(QRectF(arc->x, -arc->y, arc->w, arc->h).normalized(), arc->angle, arc->arclen);
        drawn |= r.adjusted(-1, -1, 1, 1);
    }
    for (const Text* text : Texts)
        drawn |= textRect(*text, metricsOf(roleOf(*text), metrics));
    // Its legend, beside it or in a corner (wider than the frame in a large
    // font); not a table's, which has none. Its readouts.
    if (themeParts().contains(Part::LegendText)) drawn |= legendRect(metrics);
    drawn |= readoutsRect(metrics);
    if (!title.isEmpty()) {
        const QFontMetricsF titleMetrics(titleFont());
        const qreal w = titleMetrics.horizontalAdvance(title);
        drawn |= QRectF(x2 / 2.0 - w / 2, -y2 - titleHeight(), w, titleHeight());
    }
    return drawn.translated(cx, cy);
}

QRectF Diagram::textRect(const Text& text, const QFontMetricsF& metrics) const
{
    const QRectF box(0, -metrics.ascent(), metrics.horizontalAdvance(text.s), metrics.height());
    return QTransform().translate(text.x, -text.y).rotate(text.angle()).mapRect(box);
}

//void Diagram::SetLimitsBySelectionRect(QRectF) {}


// vim:ts=8:sw=2:noet

// ------------------------------------------------------------
void Diagram::paintLimits(QPainter *painter) {
    if (limits.isEmpty() || !takesLimits()) return;
    painter->save();
    // Inside the plot area (its shape is y down; the painter's y is up).
    painter->setClipPath(QTransform().scale(1.0, -1.0).map(plotAreaShape()), Qt::IntersectClip);
    painter->setRenderHint(QPainter::Antialiasing, true);
    const QColor red(210, 30, 30);

    // The traces again, in red, where they are beyond a limit: each trace's
    // lines cut to its stretches beyond (merged where they touch), or its
    // symbols' points in them, drawn once. Once a stretch, clipped, a trace
    // of 30,000 points with 7,500 of them was stroked 7,500 times; once,
    // clipped to all of them, a diagram 100,000 pixels tall rasterized the
    // clip for minutes.
    QHash<int, std::vector<std::pair<double, double>>> beyond;
    for (const qucs_s::limits::Violation &v: std::as_const(a_violations)) {
        Graph *g = Graphs.value(v.graph);
        if (g == nullptr || g->begin() == g->end()) continue;
        const Axis *a = graphAxis(g);
        float x0 = 0, x1 = 0, y = 0;
        const double y0[2] = {a->low, 0};
        calcCoordinate(&v.from, y0, nullptr, &x0, &y, a);
        calcCoordinate(&v.to, y0, nullptr, &x1, &y, a);
        if (!std::isfinite(x0) || !std::isfinite(x1)) continue;
        if (x1 < x0) std::swap(x0, x1);
        beyond[v.graph].push_back({double(x0) - 1, double(x1) + 1});
    }
    for (auto it = beyond.begin(); it != beyond.end(); ++it) {
        Graph *g = Graphs.value(it.key());
        std::vector<std::pair<double, double>> &spans = it.value();
        std::sort(spans.begin(), spans.end());
        std::vector<std::pair<double, double>> merged;
        for (const auto &span: spans)
            if (!merged.empty() && span.first <= merged.back().second) merged.back().second = std::max(merged.back().second, span.second);
            else merged.push_back(span);
        // The first span ending at or after x.
        const auto from = [&merged](double x) {
            return std::lower_bound(merged.begin(), merged.end(), x, [](const std::pair<double, double> &s, double v) { return s.second < v; });
        };
        const bool symbols = g->Style != GRAPHSTYLE_SOLID && g->Style != GRAPHSTYLE_DASH && g->Style != GRAPHSTYLE_DOT && g->Style != GRAPHSTYLE_LONGDASH;
        QList<QLineF> pieces;
        QList<QPointF> points;
        bool started = false;
        QPointF last;
        for (const auto &point: *g) {
            if (point.isGraphEnd()) break;
            if (point.isStrokeEnd()) {
                started = false;
                continue;
            }
            if (!point.isPt()) continue;
            const QPointF here(point.getScrX(), point.getScrY());
            if (!std::isfinite(here.x()) || !std::isfinite(here.y())) {
                started = false;
                continue;
            }
            if (symbols) {
                const auto s = from(here.x());
                if (s != merged.end() && s->first <= here.x()) points << here;
                continue;
            }
            if (started) {
                const QPointF a = last.x() <= here.x() ? last : here, b = last.x() <= here.x() ? here : last;
                for (auto s = from(a.x()); s != merged.end() && s->first <= b.x(); ++s) {
                    // The piece of a to b within the span.
                    const double lo = std::max(a.x(), s->first), hi = std::min(b.x(), s->second);
                    const auto at = [&](double x) { return b.x() > a.x() ? a.y() + (b.y() - a.y()) * (x - a.x()) / (b.x() - a.x()) : a.y(); };
                    if (b.x() > a.x()) pieces << QLineF(lo, at(lo), hi, at(hi));
                    else pieces << QLineF(a, b);
                }
            }
            last = here;
            started = true;
        }
        painter->save();
        if (symbols) {
            QPen dot(qucs_s::ink::on(red), g->Thick + 4, Qt::SolidLine, Qt::RoundCap);
            painter->setPen(dot);
            painter->drawPoints(points.constData(), int(points.size()));
        } else {
            painter->setPen(QPen(qucs_s::ink::on(red), g->Thick + 1, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            painter->drawLines(pieces);
        }
        painter->restore();
    }

    // The limits, dashed: straight between their points; a level across.
    for (const qucs_s::limits::Limit &limit: limits) {
        const Axis *a = limitAxis(limit);
        if (a == nullptr) continue;
        // (Back from the units the axis shows to the values it maps.)
        const auto mapped = [&](double x, double yShown) {
            double yv = yShown;
            if (a->log && a->Units != Axis::NoUnits) yv = qucs::db2num(yShown, a->Units);
            const double yd[2] = {yv, 0};
            float px = 0, py = 0;
            calcCoordinate(&x, yd, nullptr, &px, &py, a);
            return QPointF(px, py);
        };
        QPolygonF line;
        if (limit.isLevel()) {
            const QPointF p = mapped(xAxis.low, limit.points.first().y());
            line << QPointF(0, p.y()) << QPointF(x2, p.y());
        } else {
            for (const QPointF &p: limit.points) line << mapped(p.x(), p.y());
        }
        QPen pen(qucs_s::ink::on(red), 1.5, Qt::DashLine);
        painter->setPen(pen);
        painter->drawPolyline(line);
        // Its label beside its start (upright: the painter's y is up).
        if (!limit.label.isEmpty() && !line.isEmpty()) {
            painter->save();
            const QPointF at = line.first();
            painter->translate(std::clamp(at.x(), 0.0, double(x2) - 10), at.y());
            painter->scale(1.0, -1.0);
            painter->drawText(QPointF(3, limit.side == qucs_s::limits::Limit::Upper ? -3 : 12), limit.label);
            painter->restore();
        }
    }
    painter->restore();
}

void Diagram::paintVerdict(QPainter *painter) {
    if (limits.isEmpty() || !takesLimits()) return;
    bool data = false;
    for (const Graph *g: Graphs) data = data || g->cPointsY != nullptr;
    if (!data) return;
    // A limit no trace is drawn against checks nothing: not a pass.
    const bool pass = a_violations.isEmpty();
    const bool unchecked = pass && !qucs_s::limits::unchecked(this).isEmpty();
    const QString text = !pass ? QObject::tr("FAIL") : unchecked ? QObject::tr("UNCHECKED") : QObject::tr("PASS");
    painter->save();
    QFont font = painter->font();
    font.setBold(true);
    painter->setFont(font);
    const QFontMetricsF fm(font);
    const QRectF box(x2 - fm.horizontalAdvance(text) - 14, -y2 + 4, fm.horizontalAdvance(text) + 10, fm.height() + 2);
    const QColor colour = !pass ? QColor(210, 30, 30) : unchecked ? QColor(200, 130, 0) : QColor(30, 140, 60);
    painter->setPen(Qt::NoPen);
    painter->setBrush(colour);
    painter->setRenderHint(QPainter::Antialiasing, true);
    painter->drawRoundedRect(box, 3, 3);
    painter->setPen(Qt::white);
    painter->drawText(box, Qt::AlignCenter, text);
    painter->restore();
}
