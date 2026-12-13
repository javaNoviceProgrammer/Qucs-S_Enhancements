/*
 * test_rf25_stack_drawing.cpp - an RF 2.5D model's stack drawn as a PDF of
 *                               its cross-section, as EMX draws a process
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * What is drawn (the layers and what is said of each, the boxes and their
 * columns, the key), where it goes on the page, the PDF, and the pixels of
 * a page painted. With QUCS_STACK_DRAWING_OF naming a model (.qrf25) and
 * QUCS_STACK_DRAWING_TO a folder, that model's drawing is written there as
 * a PDF and a PNG of each page, to be looked at - QUCS_STACK_DRAWING_ENDED,
 * given, the layers that end, by name and comma apart.
 */
#include <QtTest>

#include "rf25/rf25_model.h"
#include "rf25/rf25_stackfile.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontMetricsF>
#include <QImage>
#include <QPageSize>
#include <QPainter>
#include <QTemporaryDir>

#include <cmath>

using namespace qucs_s::rf25;

namespace {

Model modelOf(const QString& stack)
{
    const QString json = QStringLiteral(R"({"format": "qucs-s rf 2.5d 1", "tree": {"type": "rf_model", "children": [
        {"type": "rf_stack", "tag": "stack", "children": [%1]},
        {"type": "rf_layout", "tag": "layout", "children": [{"type": "rf_layer_map", "tag": "layer_map"}]},
        {"type": "rf_ports", "tag": "ports"},
        {"type": "rf_study", "tag": "study", "properties": {"kind": "full_wave", "from": "1[GHz]", "to": "10[GHz]", "points": "4"}}]}})")
                             .arg(stack);
    QString why;
    const std::optional<Model> m = Model::fromJson(json.toUtf8(), &why);
    if (!m) qFatal("the test's model does not read: %s", qPrintable(why));
    return *m;
}

/// A plane, lossy silicon, an oxide, M1, an oxide a via goes through up to
/// M2, M2 and a passivation; \a more goes on top.
QString twoMetals(const QString& more = {}, const QString& ground = QStringLiteral("perfect"))
{
    return QStringLiteral(R"(
        {"type": "rf_ground", "tag": "g", "label": "GND", "properties": {"kind": "%2", "sigma": "4.1e7"}},
        {"type": "rf_substrate", "tag": "s", "label": "Si", "properties": {"thickness": "300[um]", "epsr": "11.9", "tand": "0.001", "sigma": "10"}},
        {"type": "rf_dielectric", "tag": "d1", "label": "Ox1", "properties": {"thickness": "2[um]", "epsr": "4.1", "tand": "0.002"}},
        {"type": "rf_metal", "tag": "m1", "label": "M1", "properties": {"thickness": "0.5[um]", "sigma": "3.3e7"}},
        {"type": "rf_dielectric", "tag": "d2", "label": "Ox2", "properties": {"thickness": "1[um]", "epsr": "4.2", "tand": "0"}},
        {"type": "rf_via", "tag": "v1", "label": "V1", "properties": {"from": "M1", "to": "M2", "sigma": "2e7"}},
        {"type": "rf_metal", "tag": "m2", "label": "M2", "properties": {"thickness": "2[um]", "sigma": "4e7", "model": "faces", "roughness": "0.3[um]"}},
        {"type": "rf_dielectric", "tag": "d3", "label": "Pass", "properties": {"thickness": "1.5[um]", "epsr": "7", "tand": "0.01"}}%1)")
        .arg(more.isEmpty() ? QString() : QStringLiteral(",\n        ") + more, ground);
}

const StackDrawing::Box* boxNamed(const StackDrawing& d, const QString& name, int column = -1)
{
    for (const StackDrawing::Box& b : d.boxes)
        if (b.name == name && (column < 0 || b.column == column)) return &b;
    return nullptr;
}

const QSizeF kA4 = QPageSize(QPageSize::A4).size(QPageSize::Point);
const QSizeF kLetter = QPageSize(QPageSize::Letter).size(QPageSize::Point);

bool near(double a, double b, double tolerance = 1e-9)
{
    return std::abs(a - b) <= tolerance;
}

/// \a text, said beside a layer, is its \a words: a line of each, or
/// packed into lines two or more joined by ", ", any line cut short at its
/// end with an ellipsis - a word too long for the column, or the last line
/// carrying the rest.
bool saysWords(const QString& text, const QStringList& words)
{
    if (text == words.join(QLatin1Char('\n'))) return true;
    const QStringList lines = text.split(QLatin1Char('\n'));
    qsizetype k = 0;
    for (qsizetype l = 0; l < lines.size(); ++l) {
        const QString& line = lines.at(l);
        const bool cut = line.endsWith(QChar(0x2026));
        const QString said = cut ? line.chopped(1).trimmed() : line;
        // (The words it began with up to where the next line begins.)
        bool found = false;
        for (qsizetype m = k; m < words.size() && !found; ++m) {
            const QString joined = words.mid(k, m - k + 1).join(QStringLiteral(", "));
            const bool next = l + 1 == lines.size() ? m + 1 == words.size() || cut
                                                    : m + 1 < words.size() && (lines.at(l + 1).startsWith(words.at(m + 1))
                                                                               || words.at(m + 1).startsWith(lines.at(l + 1).chopped(1).trimmed()));
            if ((cut ? joined.startsWith(said) : joined == said) && next) {
                found = true;
                k = m + 1;
            }
        }
        if (!found) return false;
        if (l + 1 == lines.size()) return k == words.size() || cut;
    }
    return false;
}

/// How wide \a text is at \a points, as the drawing measures it: Helvetica
/// on a device of 72 dots an inch.
double drawnWidth(const QString& text, double points)
{
    static const QImage device = [] {
        QImage i(1, 1, QImage::Format_ARGB32);
        i.setDotsPerMeterX(2835);
        i.setDotsPerMeterY(2835);
        return i;
    }();
    QFont f(QStringLiteral("Helvetica"));
    f.setStyleHint(QFont::SansSerif);
    f.setPointSizeF(points);
    return QFontMetricsF(f, &device).horizontalAdvance(text);
}

/// \a words packed into lines \a width wide at \a points, as the drawing
/// packs them: two or more on a line joined by ", " where they fit.
QStringList packedForTests(const QStringList& words, double points, double width)
{
    QStringList lines;
    for (const QString& word : words) {
        const QString longer = lines.isEmpty() ? word : lines.last() + QStringLiteral(", ") + word;
        if (!lines.isEmpty() && drawnWidth(longer, points) <= width) lines.last() = longer;
        else lines << word;
    }
    return lines;
}

/// Everything a sheet puts on its pages, checked: the levels in order, each
/// layer at least a line of small print, each box where its z is, nothing
/// off the page, and nothing said beside a layer outside its rows.
void checkSheet(const StackDrawing& d, const StackSheet& s)
{
    QCOMPARE(s.levels.size(), d.bands.size() + 1);
    QCOMPARE(s.bandRects.size(), d.bands.size());
    for (int i = 1; i < s.levels.size(); ++i) {
        QVERIFY2(s.levels.at(i) > s.levels.at(i - 1), qPrintable(QString::number(i)));
        QVERIFY2(s.levelY.at(i) < s.levelY.at(i - 1), qPrintable(QString::number(i)));
        QVERIFY(near(s.bandRects.at(i - 1).height(), s.levelY.at(i - 1) - s.levelY.at(i), 1e-6));
        QVERIFY2(s.bandRects.at(i - 1).height() >= 3.4, qPrintable(d.bands.at(i - 1).name));
    }
    const QRectF page(QPointF(0, 0), s.size);
    for (int p = 0; p < s.pages.size(); ++p) {
        for (const StackSheet::Text& t : s.pages.at(p).texts) {
            QVERIFY2(page.contains(t.rect), qPrintable(t.text));
            QVERIFY2(t.points >= 3, qPrintable(t.text));
        }
        for (const StackSheet::Shape& sh : s.pages.at(p).shapes) QVERIFY2(page.contains(sh.rect), qPrintable(sh.name));
    }
    // The layers' rows on the page, under its title and what is said under
    // it.
    const qsizetype header = d.anyEnded() ? 3 : 2;
    QVERIFY(s.pages.first().texts.size() > header);
    for (int i = 0; i < d.bands.size(); ++i) {
        const QRectF& rows = s.bandRects.at(i);
        QVERIFY2(page.contains(rows), qPrintable(d.bands.at(i).name));
        for (qsizetype h = 0; h < header; ++h)
            QVERIFY2(rows.top() >= s.pages.first().texts.at(h).rect.bottom() - 1e-6,
                     qPrintable(QStringLiteral("%1's rows at %2, over \"%3\"").arg(d.bands.at(i).name).arg(rows.top()).arg(s.pages.first().texts.at(h).text)));
    }
    // Each box spans its z, and a via stands between the metals it joins.
    int boxes = 0;
    for (const StackSheet::Shape& sh : s.pages.first().shapes) {
        if (sh.kind != StackSheet::Shape::Metal && sh.kind != StackSheet::Shape::Via) continue;
        const StackDrawing::Box& b = d.boxes.at(boxes++);
        QCOMPARE(sh.name, b.name);
        QVERIFY(near(sh.rect.top(), s.yOf(b.z1), 1e-6));
        QVERIFY(near(sh.rect.bottom(), s.yOf(b.z0), 1e-6));
    }
    QCOMPARE(boxes, d.boxes.size());
    // What each layer is, said within its rows (a line of each word there,
    // or the words packed into lines across, any line cut short at its
    // end), its lines as tall as the rows hold, a line and a quarter each -
    // at the smallest size too, one line where the rows hold none -, and
    // each as wide as its column.
    for (int i = 0; i < d.bands.size(); ++i) {
        const QString one = d.bands.at(i).words.join(QStringLiteral(", "));
        const QRectF& rows = s.bandRects.at(i);
        const StackSheet::Text* said = nullptr;
        for (const StackSheet::Text& t : s.pages.first().texts)
            if (near(t.rect.top(), rows.top(), 1e-6) && near(t.rect.height(), rows.height(), 1e-6) && saysWords(t.text, d.bands.at(i).words))
                said = &t;
        QVERIFY2(said != nullptr, qPrintable(one));
        const QStringList saidLines = said->text.split(QLatin1Char('\n'));
        if (saidLines.size() > 1 || said->points > 3.5 + 1e-9) {
            const double tall = double(saidLines.size()) * 1.25 * said->points;
            QVERIFY2(tall <= rows.height() + 1e-6, qPrintable(QStringLiteral("%1: lines %2 points tall in rows of %3").arg(one).arg(tall).arg(rows.height())));
        }
        // A row of its words packed, none cut: as packed at its size, and
        // that size the largest its rows and its column hold them at.
        const bool cutShort = said->text.contains(QChar(0x2026));
        if (said->text != d.bands.at(i).words.join(QLatin1Char('\n')) && !cutShort) {
            const double width = said->rect.width() - 2;
            QCOMPARE(saidLines, packedForTests(d.bands.at(i).words, said->points, width));
            if (said->points < 8 - 1e-9) {
                const double larger = said->points + 0.01;
                const QStringList there = packedForTests(d.bands.at(i).words, larger, width);
                bool across = true;
                for (const QString& line : there) across = across && drawnWidth(line, larger) <= width;
                QVERIFY2(!(across && double(there.size()) * 1.25 * larger <= rows.height()),
                         qPrintable(QStringLiteral("%1: at %2 points, where %3 fits").arg(one).arg(said->points).arg(larger)));
            }
        }
        for (const QString& line : saidLines)
            QVERIFY2(drawnWidth(line, said->points) <= said->rect.width() + 1e-6,
                     qPrintable(QStringLiteral("%1: %2 points wide in a column of %3").arg(line).arg(drawnWidth(line, said->points)).arg(said->rect.width())));
        QVERIFY2(said->points >= 3.5 - 1e-9, qPrintable(one));
    }
}

} // namespace

class TestRf25StackDrawing : public QObject
{
    Q_OBJECT

private slots:
    void whatIsDrawn();
    void groundsAndCovers();
    void viasStandInColumns();
    void itIsLaidOutOnThePage();
    void aTallStackPutsItsKeyApart();
    void aLayerThatEndsIsDrawnWhereItIs();
    void thePdfIsWrittenAndNotRead();
    void aPageIsPainted();
    void aModelDrawnToLookAt();
};

void TestRf25StackDrawing::whatIsDrawn()
{
    const StackDrawing d = stackDrawingOf(modelOf(twoMetals()), QStringLiteral("two"));
    QVERIFY2(d.ok(), qPrintable(d.problems.join(QLatin1Char(' '))));
    QCOMPARE(d.title, QStringLiteral("The stack of two"));
    // The layers from the bottom up; a metal's room of the dielectric above.
    QStringList bands;
    for (const StackDrawing::Band& b : d.bands) bands << b.name + QStringLiteral(": ") + b.words.join(QStringLiteral(", "));
    QCOMPARE(bands, (QStringList{QStringLiteral("Si: h=300 µm, ε=11.9, tan δ=0.001, σ=10 S/m, ρ=10 Ω-cm"),
                                 QStringLiteral("Ox1: h=2 µm, ε=4.1, tan δ=0.002"),
                                 QStringLiteral("M1: h=0.5 µm, ε=4.2 (Ox2)"),
                                 QStringLiteral("Ox2: h=1 µm, ε=4.2"),
                                 QStringLiteral("M2: h=2 µm, ε=7 (Pass), tan δ=0.01"),
                                 QStringLiteral("Pass: h=1.5 µm, ε=7, tan δ=0.01")}));
    QCOMPARE(d.bands.at(2).kind, StackDrawing::Band::Room);
    for (int i = 1; i < d.bands.size(); ++i) QVERIFY(near(d.bands.at(i).z0, d.bands.at(i - 1).z1));
    // M1, V1 and M2 in one column, the via from M1's top to M2's bottom.
    QCOMPARE(d.columns, 1);
    QCOMPARE(d.boxes.size(), 3);
    const StackDrawing::Box* v1 = boxNamed(d, QStringLiteral("V1"));
    QVERIFY(v1 != nullptr && v1->via);
    QVERIFY(near(v1->z0, 302.5e-6, 1e-12) && near(v1->z1, 303.5e-6, 1e-12));
    QVERIFY(near(boxNamed(d, QStringLiteral("M2"))->z1, 305.5e-6, 1e-12));
    QCOMPARE(d.ground, QStringLiteral("GND: a perfect plane"));
    QCOMPARE(d.top, QStringLiteral("h=∞, ε=1"));
    QVERIFY(!d.lid);
    // The key, from the top: thickness, conductivity, sheet resistance and
    // what else the model says of each.
    QCOMPARE(d.metals, (QStringList{QStringLiteral("M2: t=2 µm, σ=4e+07 S/m, 12.5 mΩ/sq, solved as its two faces, roughness 0.3 µm rms"),
                                    QStringLiteral("M1: t=0.5 µm, σ=3.3e+07 S/m, 60.6 mΩ/sq")}));
    QCOMPARE(d.vias, (QStringList{QStringLiteral("V1: M1 to M2, h=1 µm, σ=2e+07 S/m")}));
    // A dielectric anisotropic, along z and in the plane: its eps_z said,
    // and its two in the plane with their mean taken.
    Model anisotropic = modelOf(twoMetals());
    anisotropic.find(QStringLiteral("d1"))->props.insert(QStringLiteral("epsz"), QStringLiteral("5"));
    anisotropic.find(QStringLiteral("d1"))->props.insert(QStringLiteral("epsy"), QStringLiteral("4.5"));
    const StackDrawing a = stackDrawingOf(anisotropic);
    QVERIFY2(a.ok(), qPrintable(a.problems.join(QLatin1Char(' '))));
    const QString ox1 = a.bands.at(1).words.join(QStringLiteral(", "));
    QVERIFY2(ox1.contains(QStringLiteral("εz=5")) && ox1.contains(QStringLiteral("εx=4.1, εy=4.5 (their mean taken)")), qPrintable(ox1));
}

void TestRf25StackDrawing::groundsAndCovers()
{
    const QString lid = QStringLiteral(R"({"type": "rf_cover", "tag": "c", "label": "Lid", "properties": {"kind": "perfect", "height": "500[um]"}})");
    StackDrawing d = stackDrawingOf(modelOf(twoMetals(lid, QStringLiteral("metal"))));
    QVERIFY(d.ok());
    QCOMPARE(d.ground, QStringLiteral("GND: a metal plane, σ=4.1e+07 S/m"));
    QVERIFY(d.lid);
    QCOMPARE(d.top, QStringLiteral("Lid: a perfect metal lid"));
    QCOMPARE(d.bands.last().kind, StackDrawing::Band::Gap);
    QCOMPARE(d.bands.last().words, (QStringList{QStringLiteral("h=500 µm"), QStringLiteral("ε=1")}));
    StackSheet s = stackSheetOf(d, kA4);
    checkSheet(d, s);
    QVERIFY(std::any_of(s.pages.first().shapes.cbegin(), s.pages.first().shapes.cend(),
                        [](const StackSheet::Shape& sh) { return sh.kind == StackSheet::Shape::Lid; }));
    // Open below: no plane, a dashed level, and said; a via to it left out.
    const QString tsv = QStringLiteral(R"({"type": "rf_via", "tag": "v0", "label": "TSV", "properties": {"from": "GND", "to": "M1", "sigma": "5.8e7"}})");
    d = stackDrawingOf(modelOf(twoMetals(tsv, QStringLiteral("open"))));
    QVERIFY2(d.ok(), qPrintable(d.problems.join(QLatin1Char(' '))));
    QVERIFY(d.ground.isEmpty());
    QVERIFY(boxNamed(d, QStringLiteral("TSV")) == nullptr);
    s = stackSheetOf(d, kA4);
    QVERIFY(s.pages.first().lines.first().dashed);
    QVERIFY(std::none_of(s.pages.first().shapes.cbegin(), s.pages.first().shapes.cend(),
                         [](const StackSheet::Shape& sh) { return sh.kind == StackSheet::Shape::Ground; }));
    QVERIFY(std::any_of(s.pages.first().texts.cbegin(), s.pages.first().texts.cend(),
                        [](const StackSheet::Text& t) { return t.text.startsWith(QLatin1String("No ground plane")); }));
    // An impedance plane, said by its ohms a square.
    const QString impedance = twoMetals({}, QStringLiteral("impedance")).replace(QLatin1String("\"sigma\": \"4.1e7\"}}"),
                                                                                QLatin1String("\"impedance\": \"0.02\"}}"));
    QCOMPARE(stackDrawingOf(modelOf(impedance)).ground, QStringLiteral("GND: a plane of 20 mΩ/sq"));
}

void TestRf25StackDrawing::viasStandInColumns()
{
    // A via from the plane to M1, the two of M1 to M2 overlap: the second
    // goes in a column of its own, with M1 and M2 drawn again there.
    const QString more = QStringLiteral(R"(
        {"type": "rf_via", "tag": "v0", "label": "TSV", "properties": {"from": "GND", "to": "M1", "sigma": "5.8e7"}},
        {"type": "rf_via", "tag": "v2", "label": "V1b", "properties": {"from": "M2", "to": "M1", "sigma": "1e7", "fill": "0.6"}})");
    const StackDrawing d = stackDrawingOf(modelOf(twoMetals(more)));
    QVERIFY2(d.ok(), qPrintable(d.problems.join(QLatin1Char(' '))));
    QCOMPARE(d.columns, 2);
    const StackDrawing::Box* tsv = boxNamed(d, QStringLiteral("TSV"));
    QVERIFY(tsv != nullptr && tsv->column == 0);
    QVERIFY(near(tsv->z0, 0) && near(tsv->z1, 302e-6, 1e-12));
    QCOMPARE(boxNamed(d, QStringLiteral("V1"))->column, 0);
    const StackDrawing::Box* v1b = boxNamed(d, QStringLiteral("V1b"));
    QVERIFY(v1b != nullptr && v1b->column == 1);
    // (Named from M2 to M1: drawn from the lower up all the same.)
    QVERIFY(near(v1b->z0, 302.5e-6, 1e-12) && near(v1b->z1, 303.5e-6, 1e-12));
    for (int c = 0; c < 2; ++c) {
        QVERIFY(boxNamed(d, QStringLiteral("M1"), c) != nullptr);
        QVERIFY(boxNamed(d, QStringLiteral("M2"), c) != nullptr);
    }
    // No two boxes of a column overlap.
    for (const StackDrawing::Box& a : d.boxes)
        for (const StackDrawing::Box& b : d.boxes)
            if (&a != &b && a.column == b.column) QVERIFY2(a.z1 <= b.z0 + 1e-12 || b.z1 <= a.z0 + 1e-12, qPrintable(a.name + b.name));
    QCOMPARE(d.vias, (QStringList{QStringLiteral("V1b: M1 to M2, h=1 µm, σ=1e+07 S/m, 60% filled"),
                                  QStringLiteral("V1: M1 to M2, h=1 µm, σ=2e+07 S/m"),
                                  QStringLiteral("TSV: GND to M1, h=302 µm, σ=5.8e+07 S/m")}));
    // A metal no via joins goes in the first column with room for it.
    const QString lone = QStringLiteral(R"(
        {"type": "rf_metal", "tag": "m3", "label": "M3", "properties": {"thickness": "1[um]", "sigma": "3e7"}},
        {"type": "rf_dielectric", "tag": "d4", "label": "Top", "properties": {"thickness": "1[um]", "epsr": "3"}})");
    const StackDrawing three = stackDrawingOf(modelOf(twoMetals(lone)));
    QVERIFY(three.ok());
    QCOMPARE(boxNamed(three, QStringLiteral("M3"))->column, 0);
    checkSheet(three, stackSheetOf(three, kLetter));
}

void TestRf25StackDrawing::itIsLaidOutOnThePage()
{
    // A layer of 1 nm beside one of 300 µm: still a line of small print.
    const QString thin = QStringLiteral(R"(
        {"type": "rf_dielectric", "tag": "d4", "label": "Cap", "properties": {"thickness": "1[nm]", "epsr": "9"}})");
    const StackDrawing d = stackDrawingOf(modelOf(twoMetals(thin)));
    QVERIFY(d.ok());
    for (const QSizeF& size : {kA4, kLetter}) {
        const StackSheet s = stackSheetOf(d, size, QStringLiteral("Drawn by a test."));
        QCOMPARE(s.pages.size(), 1);
        checkSheet(d, s);
        // Thicker draws taller, the thinnest no thinner than the least.
        QVERIFY(s.bandRects.first().height() > s.bandRects.at(1).height());
        QVERIFY(s.bandRects.at(1).height() > s.bandRects.at(2).height());
        QVERIFY(s.bandRects.last().height() >= 6.99);
        // ...and by the cube root: 300 µm some eight times 0.5 µm, not 600.
        const double ratio = s.bandRects.first().height() / s.bandRects.at(2).height();
        QVERIFY2(ratio > 6 && ratio < 10, qPrintable(QString::number(ratio)));
        // The key under the ground, inside the page; the footer at its foot.
        double keyBottom = 0;
        for (const StackSheet::Text& t : s.pages.first().texts) {
            if (t.text.startsWith(QLatin1String("M1: t="))) {
                QVERIFY(t.rect.top() > s.levelY.first());
                keyBottom = t.rect.bottom();
            }
        }
        QVERIFY(keyBottom > 0);
        QVERIFY(std::any_of(s.pages.first().texts.cbegin(), s.pages.first().texts.cend(),
                            [&](const StackSheet::Text& t) { return t.text == QLatin1String("Drawn by a test.") && t.rect.top() > keyBottom; }));
        // The levels' z where there is room: the plane's always.
        QVERIFY(std::any_of(s.pages.first().texts.cbegin(), s.pages.first().texts.cend(),
                            [&](const StackSheet::Text& t) { return t.text == QLatin1String("0.000"); }));
        QVERIFY(std::any_of(s.pages.first().texts.cbegin(), s.pages.first().texts.cend(),
                            [&](const StackSheet::Text& t) { return t.text == QLatin1String("300.000"); }));
    }
}

void TestRf25StackDrawing::aTallStackPutsItsKeyApart()
{
    // Sixty metals: the key on a second page.
    QStringList layers{QStringLiteral(R"({"type": "rf_ground", "tag": "g", "label": "GND", "properties": {"kind": "perfect"}})"),
                       QStringLiteral(R"({"type": "rf_substrate", "tag": "s", "label": "Si", "properties": {"thickness": "100[um]", "epsr": "11.9"}})")};
    for (int i = 1; i <= 60; ++i) {
        layers << QStringLiteral(R"({"type": "rf_dielectric", "tag": "d%1", "label": "D%1", "properties": {"thickness": "0.3[um]", "epsr": "4"}})").arg(i);
        layers << QStringLiteral(R"({"type": "rf_metal", "tag": "m%1", "label": "M%1", "properties": {"thickness": "0.2[um]", "sigma": "3e7"}})").arg(i);
        if (i > 1) layers << QStringLiteral(R"({"type": "rf_via", "tag": "v%1", "label": "V%1", "properties": {"from": "M%2", "to": "M%1", "sigma": "2e7"}})").arg(i).arg(i - 1);
    }
    layers << QStringLiteral(R"({"type": "rf_dielectric", "tag": "top", "label": "Top", "properties": {"thickness": "1[um]", "epsr": "3"}})");
    const StackDrawing d = stackDrawingOf(modelOf(layers.join(QStringLiteral(",\n"))));
    QVERIFY2(d.ok(), qPrintable(d.problems.join(QLatin1Char(' '))));
    QCOMPARE(d.columns, 1);
    const StackSheet s = stackSheetOf(d, kA4, QStringLiteral("Foot."));
    QCOMPARE(s.pages.size(), 2);
    checkSheet(d, s);
    QVERIFY(std::any_of(s.pages.at(1).texts.cbegin(), s.pages.at(1).texts.cend(),
                        [](const StackSheet::Text& t) { return t.text.startsWith(QLatin1String("M60: t=")); }));
    QVERIFY(std::any_of(s.pages.at(1).texts.cbegin(), s.pages.at(1).texts.cend(),
                        [](const StackSheet::Text& t) { return t.text == QLatin1String("Foot. Page 2 of 2."); }));
    QVERIFY(std::none_of(s.pages.first().texts.cbegin(), s.pages.first().texts.cend(),
                         [](const StackSheet::Text& t) { return t.text.startsWith(QLatin1String("M60: t=")); }));
    // The same with long names, every fourth dielectric's and every one's,
    // and every fourth's that ends: the rows on the page, under its header,
    // and each one's words within it - those that end, more than a line of
    // the smallest size holds, cut short. (Each layer's room for its words
    // scaled to the page alone, those raised back to a line of small print,
    // the rows ran 101 and 157 points past the header; their words packed
    // once and shrunk to the smallest size, up to 2.4 times their rows.)
    for (const auto& [every, ends] : {std::pair{4, false}, std::pair{1, false}, std::pair{4, true}}) {
        QStringList named = layers, ended;
        for (int i = every; i <= 60; i += every) {
            const QString name = QStringLiteral("TheOxideBetweenTheTwoMetalLayersNumber%1").arg(i);
            named.replaceInStrings(QStringLiteral(R"("label": "D%1")").arg(i), QStringLiteral(R"("label": "%1")").arg(name));
            if (ends) ended << name;
        }
        const StackDrawing longer = stackDrawingOf(modelOf(named.join(QStringLiteral(",\n"))), QStringLiteral("longer"), ended);
        QVERIFY2(longer.ok(), qPrintable(longer.problems.join(QLatin1Char(' '))));
        QCOMPARE(longer.anyEnded(), ends);
        const StackSheet sheet = stackSheetOf(longer, kA4, QStringLiteral("Foot."));
        checkSheet(longer, sheet);
        // (None cut that a smaller size shows whole: none but where a layer
        //  ends, its words more than its row holds at 3.5 points.)
        QCOMPARE(std::any_of(sheet.pages.first().texts.cbegin(), sheet.pages.first().texts.cend(),
                             [](const StackSheet::Text& t) { return t.text.contains(QChar(0x2026)); }),
                 ends);
    }
    // Ten metals under dielectrics of names 50 to 70 characters long, lossy:
    // each name whole, at the size the column holds it - and three under
    // names of 120, which no size of 3.5 points or more holds, cut short at
    // the column, a line of each word or packed. (Sized by the rows alone,
    // the 50 to 70 were cut at 6.3 points that 5.5 and 4.5 show whole; a
    // line of each word, never cut, ran the 120 twice across the column.)
    for (const auto& [metals, shortest, longest] : {std::tuple{10, 50, 70}, std::tuple{3, 120, 120}}) {
        QStringList named{layers.at(0), layers.at(1)};
        for (int i = 1; i <= metals; ++i) {
            QString name = QStringLiteral("TheOxideBetweenTheMetalLayers%1").arg(i);
            const int want = shortest + (longest - shortest) * (i - 1) / std::max(1, metals - 1);
            while (name.size() < want) name += QStringLiteral("AndTheOneAbove");
            name.truncate(want);
            named << QStringLiteral(R"({"type": "rf_dielectric", "tag": "d%1", "label": "%2", "properties": {"thickness": "0.3[um]", "epsr": "4", "tand": "0.002"}})").arg(i).arg(name);
            named << QStringLiteral(R"({"type": "rf_metal", "tag": "m%1", "label": "M%1", "properties": {"thickness": "0.2[um]", "sigma": "3e7"}})").arg(i);
            if (i > 1) named << QStringLiteral(R"({"type": "rf_via", "tag": "v%1", "label": "V%1", "properties": {"from": "M%2", "to": "M%1", "sigma": "2e7"}})").arg(i).arg(i - 1);
        }
        const StackDrawing longNames = stackDrawingOf(modelOf(named.join(QStringLiteral(",\n"))));
        QVERIFY2(longNames.ok(), qPrintable(longNames.problems.join(QLatin1Char(' '))));
        const StackSheet sheet = stackSheetOf(longNames, kA4, QStringLiteral("Foot."));
        checkSheet(longNames, sheet);
        const bool anyCut = std::any_of(sheet.pages.first().texts.cbegin(), sheet.pages.first().texts.cend(),
                                        [](const StackSheet::Text& t) { return t.text.contains(QChar(0x2026)); });
        QStringList cuts;
        for (const StackSheet::Text& t : sheet.pages.first().texts)
            if (t.text.contains(QChar(0x2026)))
                cuts << QStringLiteral("%1 at %2 in %3 (%4 at 3.5)").arg(QString(t.text).replace(QLatin1Char('\n'), QStringLiteral(" / "))).arg(t.points).arg(t.rect.height())
                            .arg(drawnWidth(t.text.split(QLatin1Char('\n')).value(1), 3.5));
        QVERIFY2(anyCut == (longest > 100), qPrintable(QStringLiteral("%1 to %2: %3").arg(shortest).arg(longest).arg(cuts.join(QStringLiteral(" | ")))));
        // (Cut, at the largest size the rows hold, not the smallest.)
        for (const StackSheet::Text& t : sheet.pages.first().texts)
            if (t.text.contains(QChar(0x2026))) QVERIFY2(t.points > 3.5 + 1e-9, qPrintable(cuts.join(QStringLiteral(" | "))));
    }
    // Twenty metals under dielectrics of long names: rows set at some 5.5
    // points, their words packed as at that size - not as at kLegible, 6,
    // which packs some of them otherwise (checkSheet: as packed at its
    // size).
    {
        QStringList twenty{layers.at(0),
                           QStringLiteral(R"({"type": "rf_substrate", "tag": "s", "label": "Si", "properties": {"thickness": "100[um]", "epsr": "11.9", "tand": "0.001", "sigma": "10"}})")};
        for (int i = 1; i <= 20; ++i) {
            twenty << QStringLiteral(R"({"type": "rf_dielectric", "tag": "d%1", "label": "TheOxideBetweenTheTwoMetalLayersNumber%1", "properties": {"thickness": "1[um]", "epsr": "4.1", "tand": "0.002"}})").arg(i);
            twenty << QStringLiteral(R"({"type": "rf_metal", "tag": "m%1", "label": "M%1", "properties": {"thickness": "0.5[um]", "sigma": "3e7"}})").arg(i);
        }
        const StackDrawing longNames = stackDrawingOf(modelOf(twenty.join(QStringLiteral(",\n"))));
        QVERIFY2(longNames.ok(), qPrintable(longNames.problems.join(QLatin1Char(' '))));
        const StackSheet sheet = stackSheetOf(longNames, kA4, QStringLiteral("Foot."));
        checkSheet(longNames, sheet);
        // (The rows this is of: packed, not cut, otherwise at 6 points.)
        int otherwise = 0;
        for (int i = 0; i < longNames.bands.size(); ++i)
            for (const StackSheet::Text& t : sheet.pages.first().texts)
                if (near(t.rect.top(), sheet.bandRects.at(i).top(), 1e-6) && near(t.rect.height(), sheet.bandRects.at(i).height(), 1e-6)
                    && t.text != longNames.bands.at(i).words.join(QLatin1Char('\n')) && !t.text.contains(QChar(0x2026))
                    && saysWords(t.text, longNames.bands.at(i).words) && !near(t.points, 6, 1e-3)
                    && packedForTests(longNames.bands.at(i).words, 6, t.rect.width() - 2) != t.text.split(QLatin1Char('\n')))
                    ++otherwise;
        QVERIFY2(otherwise > 0, "no row packed otherwise at 6 points");
    }
    // Fifty-six dielectrics 1 µm thick, every other one's name long, over
    // a lossy substrate: its row room for a line of each of its words, but
    // not for 8 points of each - set no larger than the row holds. (At the
    // size the column alone gave, its lines were 1.01 times as tall as its
    // row.)
    {
        QStringList thin{layers.at(0),
                         QStringLiteral(R"({"type": "rf_substrate", "tag": "s", "label": "Si", "properties": {"thickness": "100[um]", "epsr": "11.9", "tand": "0.001", "sigma": "10"}})")};
        for (int i = 1; i <= 56; ++i)
            thin << QStringLiteral(R"({"type": "rf_dielectric", "tag": "d%1", "label": "%2", "properties": {"thickness": "1[um]", "epsr": "4.1", "tand": "0.002"}})")
                        .arg(i)
                        .arg(i % 2 ? QStringLiteral("D%1").arg(i) : QStringLiteral("TheOxideBetweenTheTwoMetalLayersNumber%1").arg(i));
        thin << QStringLiteral(R"({"type": "rf_metal", "tag": "m1", "label": "M1", "properties": {"thickness": "0.5[um]", "sigma": "3e7"}})");
        const StackDrawing many = stackDrawingOf(modelOf(thin.join(QStringLiteral(",\n"))));
        QVERIFY2(many.ok(), qPrintable(many.problems.join(QLatin1Char(' '))));
        const StackSheet sheet = stackSheetOf(many, kA4, QStringLiteral("Foot."));
        checkSheet(many, sheet);
        // (The row this is of: a line of each word, in less than 8 points
        //  of each.)
        const qsizetype si = std::find_if(many.bands.cbegin(), many.bands.cend(), [](const StackDrawing::Band& b) { return b.name == QLatin1String("Si"); })
                             - many.bands.cbegin();
        QVERIFY(si < many.bands.size());
        const double words = double(many.bands.at(si).words.size()), tall = sheet.bandRects.at(si).height();
        QVERIFY2(tall >= words * 9.5 + 1 && tall < words * 10, qPrintable(QStringLiteral("%1 words in %2 points").arg(words).arg(tall)));
        QVERIFY(std::any_of(sheet.pages.first().texts.cbegin(), sheet.pages.first().texts.cend(),
                            [&](const StackSheet::Text& t) { return t.text == many.bands.at(si).words.join(QLatin1Char('\n')); }));
    }
}

// A layer that ends - a dielectric the layout gives shapes, there only
// inside them - drawn so: said beside it with what is beyond, shaded round
// the metals with a margin of what is beyond either side, and a metal's room
// it fills ending with it. None named, none ends: the model alone runs every
// layer on without end, as the drawing did for every model.
void TestRf25StackDrawing::aLayerThatEndsIsDrawnWhereItIs()
{
    const Model m = modelOf(twoMetals());
    const StackDrawing plain = stackDrawingOf(m, QStringLiteral("two"));
    QVERIFY(!plain.anyEnded());
    const StackSheet flat = stackSheetOf(plain, kA4);
    for (const StackSheet::Shape& sh : flat.pages.first().shapes) QVERIFY(sh.kind != StackSheet::Shape::Region);

    // (By its name or its tag.)
    for (const QString& named : {QStringLiteral("Ox2"), QStringLiteral("d2")}) {
        const StackDrawing d = stackDrawingOf(m, QStringLiteral("two"), {named});
        QVERIFY(d.anyEnded());
        QStringList ended;
        for (const StackDrawing::Band& b : d.bands) {
            if (!b.ended) continue;
            ended << b.name;
            QCOMPARE(b.beyond, 1.0);
            QVERIFY2(b.words.contains(QStringLiteral("there only inside its shapes, ε=1 beyond")), qPrintable(b.words.join(", ")));
        }
        // Ox2, and M1's room, which Ox2 fills; M2's, of the passivation, not.
        QCOMPARE(ended, (QStringList{QStringLiteral("M1"), QStringLiteral("Ox2")}));
    }
    const StackDrawing d = stackDrawingOf(m, QStringLiteral("two"), {QStringLiteral("Ox2")});
    const StackSheet s = stackSheetOf(d, kA4, QStringLiteral("Drawn by a test."));
    checkSheet(d, s);
    const StackSheet::Page& page = s.pages.first();
    // Each layer's words at 6 points or more: the rows of M1 (0.5 µm) and
    // Ox2 (1 µm), their words longer by "there only inside its shapes",
    // given room for them - under ten layers of 500 µm too, whose cube
    // roots leave them no more than a line of small print, M1's words two
    // lines long by its dielectric's long name. (So, each put its words on
    // one line of some 5 points.)
    const auto legible = [](const StackDrawing& drawing, const StackSheet& sheet) {
        for (int i = 0; i < drawing.bands.size(); ++i) {
            const QRectF rows = sheet.bandRects.at(i);
            double points = 0;
            for (const StackSheet::Text& t : sheet.pages.first().texts)
                if (near(t.rect.top(), rows.top(), 1e-6) && near(t.rect.height(), rows.height(), 1e-6) && t.rect.left() > rows.center().x())
                    points = t.points;
            if (points < 6 - 1e-9) return QStringLiteral("%1 at %2 points in rows of %3").arg(drawing.bands.at(i).name).arg(points).arg(rows.height());
        }
        return QString();
    };
    QVERIFY2(legible(d, s).isEmpty(), qPrintable(legible(d, s)));
    {
        QString thick;
        for (int i = 0; i < 10; ++i)
            thick += QStringLiteral(R"(%1{"type": "rf_dielectric", "tag": "t%2", "label": "Thick%2", "properties": {"thickness": "500[um]", "epsr": "3"}})")
                         .arg(i > 0 ? QStringLiteral(",\n        ") : QString()).arg(i);
        const QString between = QStringLiteral("TheOxideBetweenTheTwoMetalLayers");
        const QString tallStack = twoMetals(thick).replace(QStringLiteral(R"("label": "Ox2")"), QStringLiteral(R"("label": "%1")").arg(between));
        const StackDrawing tall = stackDrawingOf(modelOf(tallStack), QStringLiteral("tall"), {between});
        QVERIFY(tall.anyEnded());
        const StackSheet tallSheet = stackSheetOf(tall, kA4, QStringLiteral("Drawn by a test."));
        checkSheet(tall, tallSheet);
        QVERIFY2(legible(tall, tallSheet).isEmpty(), qPrintable(legible(tall, tallSheet)));
    }
    QList<int> regions;
    int firstBox = -1;
    for (int i = 0; i < page.shapes.size(); ++i) {
        if (page.shapes.at(i).kind == StackSheet::Shape::Region) regions << i;
        if (firstBox < 0 && (page.shapes.at(i).kind == StackSheet::Shape::Metal || page.shapes.at(i).kind == StackSheet::Shape::Via)) firstBox = i;
    }
    QCOMPARE(regions.size(), 2);
    // Each in its band's rows, narrower than the band, under the metals
    // (painted first), the metals and vias within it across.
    for (const int r : std::as_const(regions)) {
        const StackSheet::Shape& region = page.shapes.at(r);
        QVERIFY(r < firstBox);
        int band = -1;
        for (int i = 0; i < d.bands.size(); ++i)
            if (d.bands.at(i).name == region.name && d.bands.at(i).ended) band = i;
        QVERIFY2(band >= 0, qPrintable(region.name));
        const QRectF rows = s.bandRects.at(band);
        QVERIFY(near(region.rect.top(), rows.top(), 1e-6) && near(region.rect.bottom(), rows.bottom(), 1e-6));
        QVERIFY2(region.rect.left() >= rows.left() + 20, qPrintable(QStringLiteral("%1 from %2").arg(region.rect.left()).arg(rows.left())));
        for (const StackSheet::Shape& sh : page.shapes)
            if (sh.kind == StackSheet::Shape::Metal || sh.kind == StackSheet::Shape::Via)
                QVERIFY2(sh.rect.left() > region.rect.left() && sh.rect.right() < region.rect.right(), qPrintable(sh.name));
        // (The words beside it, right of it.)
        for (const StackSheet::Text& t : page.texts)
            if (t.text.contains(QLatin1String("there only inside its shapes")) && near(t.rect.top(), rows.top(), 1e-6))
                QVERIFY(t.rect.left() > region.rect.right());
    }
    // What the shading is, said; not where nothing ends.
    const auto says = [](const StackSheet& sheet) {
        for (const StackSheet::Text& t : sheet.pages.first().texts)
            if (t.text.startsWith(QLatin1String("Shaded: a layer there only inside its shapes"))) return true;
        return false;
    };
    QVERIFY(says(s));
    QVERIFY(!says(flat));
    // In room of its own under the scale: over every level, shape and
    // other line of words, and as far above the drawing's top as the scale
    // is where nothing ends. (With no room made, it overlapped nothing,
    // the top layer's words 2 pt under it where the scale has 13.)
    const auto textOf = [](const StackSheet& sheet, const QString& start) -> const StackSheet::Text* {
        for (const StackSheet::Text& t : sheet.pages.first().texts)
            if (t.text.startsWith(start)) return &t;
        return nullptr;
    };
    const StackSheet::Text* note = textOf(s, QStringLiteral("Shaded: a layer there only inside its shapes"));
    QVERIFY(note != nullptr);
    for (const StackSheet::Text& t : page.texts)
        if (&t != note) QVERIFY2(!t.rect.intersects(note->rect), qPrintable(t.text));
    for (const StackSheet::Line& l : page.lines)
        QVERIFY2(std::min(l.line.y1(), l.line.y2()) >= note->rect.bottom(),
                 qPrintable(QStringLiteral("a line at %1, the note to %2").arg(std::min(l.line.y1(), l.line.y2())).arg(note->rect.bottom())));
    for (const StackSheet::Shape& sh : page.shapes) QVERIFY2(sh.rect.top() >= note->rect.bottom(), qPrintable(sh.name));
    const StackSheet::Text* topWords = textOf(s, d.top);
    const StackSheet::Text* flatTop = textOf(flat, plain.top);
    const StackSheet::Text* flatScale = textOf(flat, QStringLiteral("Lengths in"));
    QVERIFY(topWords != nullptr && flatTop != nullptr && flatScale != nullptr);
    QVERIFY2(topWords->rect.top() - note->rect.bottom() >= flatTop->rect.top() - flatScale->rect.bottom() - 1e-9,
             qPrintable(QStringLiteral("%1 pt under the note, %2 under the scale where nothing ends")
                            .arg(topWords->rect.top() - note->rect.bottom())
                            .arg(flatTop->rect.top() - flatScale->rect.bottom())));
    // Painted a pale blue, not the metals' grey: beside the metals, inside
    // the region.
    {
        QImage image(int(kA4.width() * 2), int(kA4.height() * 2), QImage::Format_RGB32);
        image.fill(Qt::white);
        {
            QPainter p(&image);
            p.scale(2, 2);
            paintStackPage(p, page);
        }
        for (const int r : std::as_const(regions)) {
            const QRectF& at = page.shapes.at(r).rect;
            const QColor c(image.pixel(int((at.left() + 4) * 2), int(at.center().y() * 2)));
            QVERIFY2(c.blue() - c.red() > 10 && c.lightness() > 200, qPrintable(c.name()));
        }
    }
    // The PDF says which, of the layers themselves.
    const StackWritten w = stackPdfOf(m, QStringLiteral("two"), QStringLiteral("a test"), {QStringLiteral("Ox2")});
    QVERIFY2(w.ok(), qPrintable(w.problems.join(' ')));
    QVERIFY2(w.notes.contains(QStringLiteral("Ox2 drawn as there only inside its shapes, what is beyond them beside.")),
             qPrintable(w.notes.join(" | ")));
    QVERIFY(stackPdfOf(m, QStringLiteral("two"), QStringLiteral("a test")).notes.join(' ').indexOf(QLatin1String("only inside")) < 0);
    // Two of them, "their" shapes.
    {
        const StackWritten both = stackPdfOf(m, QStringLiteral("two"), QStringLiteral("a test"), {QStringLiteral("Ox2"), QStringLiteral("Si")});
        QVERIFY2(both.ok(), qPrintable(both.problems.join(' ')));
        QVERIFY2(both.notes.join(' ').contains(QStringLiteral("drawn as there only inside their shapes")), qPrintable(both.notes.join(" | ")));
    }
    // The substrate too.
    const StackDrawing si = stackDrawingOf(m, {}, {QStringLiteral("Si")});
    QVERIFY(si.bands.first().ended && si.bands.first().kind == StackDrawing::Band::Substrate);
}

void TestRf25StackDrawing::thePdfIsWrittenAndNotRead()
{
    QCOMPARE(stackFormatOf(QStringLiteral("a/b.PDF")), std::optional<StackFormat>(StackFormat::Pdf));
    const QString lid = QStringLiteral(R"({"type": "rf_cover", "tag": "c", "label": "Lid", "properties": {"kind": "perfect", "height": "500[um]"}})");
    const StackWritten w = stackPdfOf(modelOf(twoMetals(lid)), QStringLiteral("two"), QStringLiteral("a test"));
    QVERIFY2(w.ok(), qPrintable(w.problems.join(QLatin1Char(' '))));
    QVERIFY(w.data.startsWith("%PDF-"));
    QVERIFY(w.data.trimmed().endsWith("%%EOF"));
    QCOMPARE(w.bytes(), w.data);
    QCOMPARE(w.pages, 1);
    QCOMPARE(w.layers, 7);
    QCOMPARE(w.vias, 1);
    QVERIFY(w.data.count("/Type /Page\n") + w.data.count("/Type /Page ") + w.data.count("/Type /Page\r") + w.data.count("/Type /Page/") >= 1
            || w.data.contains("/Type /Page"));
    // (A lid is solved now, and nothing says it is not.)
    QVERIFY2(!w.notes.join(QLatin1Char(' ')).contains(QLatin1String("does not solve a metal lid")), qPrintable(w.notes.join(QLatin1Char(' '))));
    // A stack with problems is not drawn: why is said.
    const StackWritten none = stackPdfOf(modelOf(QStringLiteral(R"({"type": "rf_substrate", "tag": "s", "label": "Si", "properties": {"thickness": "100[um]", "epsr": "11.9"}})")));
    QVERIFY(!none.ok());
    QVERIFY(none.data.isEmpty());
    QVERIFY(none.problems.join(QLatin1Char(' ')).contains(QLatin1String("no metal")));
    // Never read back, by its suffix or by what it begins with.
    QTemporaryDir dir;
    for (const QString& name : {QStringLiteral("drawn.pdf"), QStringLiteral("drawn")}) {
        QFile f(dir.filePath(name));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(w.data);
        f.close();
        QString why;
        QVERIFY(!stackFileRead(f.fileName(), &why));
        QVERIFY2(why.contains(QLatin1String("drawing of a stack")), qPrintable(why));
    }
}

void TestRf25StackDrawing::aPageIsPainted()
{
    const StackDrawing d = stackDrawingOf(modelOf(twoMetals()));
    const StackSheet s = stackSheetOf(d, kA4);
    QImage image(int(kA4.width() * 2), int(kA4.height() * 2), QImage::Format_RGB32);
    image.fill(Qt::white);
    image.setDotsPerMeterX(2835);   // (72 an inch, the PDF's: a point a pixel before the scale)
    image.setDotsPerMeterY(2835);
    {
        QPainter p(&image);
        p.scale(2, 2);
        paintStackPage(p, s.pages.first());
    }
    // The plane dark under the substrate, M2 grey at its middle, the paper
    // white beside the layers where nothing is drawn.
    const auto at = [&](double x, double y) { return QColor(image.pixel(int(x * 2), int(y * 2))); };
    QVERIFY(at(kA4.width() / 2, s.levelY.first() + 2).lightness() < 100);
    for (const StackSheet::Shape& sh : s.pages.first().shapes) {
        if (sh.name != QLatin1String("M2")) continue;
        const QColor c = at(sh.rect.left() + 2, sh.rect.center().y());
        QVERIFY2(c.lightness() > 200 && c.lightness() < 240, qPrintable(c.name()));
    }
    const QRectF ox1 = s.bandRects.at(1);
    QCOMPARE(at(ox1.left() + 3, ox1.center().y()), QColor(Qt::white));
}

void TestRf25StackDrawing::aModelDrawnToLookAt()
{
    const QString of = qEnvironmentVariable("QUCS_STACK_DRAWING_OF"), to = qEnvironmentVariable("QUCS_STACK_DRAWING_TO");
    if (of.isEmpty() || to.isEmpty()) QSKIP("QUCS_STACK_DRAWING_OF and QUCS_STACK_DRAWING_TO name no model and folder");
    QFile f(of);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QString why;
    const std::optional<Model> m = Model::fromJson(f.readAll(), &why);
    QVERIFY2(m, qPrintable(why));
    const QString base = QDir(to).filePath(QFileInfo(of).completeBaseName());
    const QStringList ended = qEnvironmentVariable("QUCS_STACK_DRAWING_ENDED").split(QLatin1Char(','), Qt::SkipEmptyParts);
    const StackWritten w = stackPdfOf(*m, QFileInfo(of).completeBaseName(), QStringLiteral("test_rf25_stack_drawing"), ended);
    QVERIFY2(w.ok(), qPrintable(w.problems.join(QLatin1Char(' '))));
    QFile pdf(base + QStringLiteral(".pdf"));
    QVERIFY(pdf.open(QIODevice::WriteOnly));
    pdf.write(w.data);
    const StackDrawing d = stackDrawingOf(*m, QFileInfo(of).completeBaseName(), ended);
    const StackSheet s = stackSheetOf(d, kA4, QStringLiteral("Drawn by test_rf25_stack_drawing."));
    checkSheet(d, s);
    for (int i = 0; i < s.pages.size(); ++i) {
        QImage image(int(kA4.width() * 2), int(kA4.height() * 2), QImage::Format_RGB32);
        image.fill(Qt::white);
        image.setDotsPerMeterX(2835);   // (72 an inch, the PDF's: a point a pixel before the scale)
        image.setDotsPerMeterY(2835);
        QPainter p(&image);
        p.scale(2, 2);
        paintStackPage(p, s.pages.at(i));
        p.end();
        QVERIFY(image.save(QStringLiteral("%1_%2.png").arg(base).arg(i + 1)));
    }
}

QTEST_MAIN(TestRf25StackDrawing)
#include "test_rf25_stack_drawing.moc"
