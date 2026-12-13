/***************************************************************************
                            test_rf25_export.cpp
                           ----------------------
 *  An RF 2.5D model's shapes and stack written out (rf25_export.h): the
 *  GDSII file read back by the layout reader, the DXF drawing by the
 *  drawing importer, the 3D model built by Multiphysics 3D's geometry with
 *  every material on its solids, and two thin pads' capacitances solved
 *  there against a boundary-element answer.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 ***************************************************************************/

#include <QtTest>

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include "multiphysics/fem3_geometry.h"
#include "multiphysics/fem3_mesh.h"
#include "multiphysics/fem3_results.h"
#include "multiphysics/fem3_solver.h"
#include "multiphysics/fem_import.h"
#include "multiphysics/fem_model.h"
#include "layout.h"
#include "rf25/rf25_export.h"
#include "rf25/rf25_layout.h"
#include "rf25/rf25_model.h"
#include "rf25/rf25_solve.h"
#include "rf25/rf25_static.h"

namespace rf = qucs_s::rf25;
namespace fem = qucs_s::fem;

namespace {

QJsonArray rowsOf(const QList<QStringList>& rows)
{
    QJsonArray out;
    for (const QStringList& r : rows) out.append(QJsonArray::fromStringList(r));
    return out;
}

/// The blank model's stack (a ground, a substrate, ILD1, M1) with ILD2, a
/// via V1 from M1 to M2, M2 and a cover of air; the layer map sending 31/0
/// and 7/2 to M1 and nothing to the others.
rf::Model stackedModel()
{
    rf::Model m = rf::Model::blank();
    rf::Node ild2 = m.make(QStringLiteral("rf_dielectric"));
    ild2.label = QStringLiteral("ILD2");
    ild2.props.insert(QStringLiteral("thickness"), QStringLiteral("2[um]"));
    ild2.props.insert(QStringLiteral("epsr"), QStringLiteral("4.1"));
    ild2.props.insert(QStringLiteral("tand"), QStringLiteral("0.002"));
    rf::Node via = m.make(QStringLiteral("rf_via"));
    via.label = QStringLiteral("V1");
    via.props.insert(QStringLiteral("from"), QStringLiteral("M1"));
    via.props.insert(QStringLiteral("to"), QStringLiteral("M2"));
    rf::Node m2 = m.make(QStringLiteral("rf_metal"));
    m2.label = QStringLiteral("M2");
    m2.props.insert(QStringLiteral("thickness"), QStringLiteral("0.9[um]"));
    rf::Node top = m.make(QStringLiteral("rf_dielectric"));
    top.label = QStringLiteral("Passivation");
    top.props.insert(QStringLiteral("thickness"), QStringLiteral("1[um]"));
    rf::Node cover = m.make(QStringLiteral("rf_cover"));
    cover.label = QStringLiteral("Air");
    cover.props.insert(QStringLiteral("height"), QStringLiteral("50[um]"));
    for (const rf::Node& n : {ild2, via, m2, top, cover}) m.add(QStringLiteral("stack"), n);
    m.layout().child(QStringLiteral("rf_layer_map"))
        ->props.insert(QStringLiteral("rows"), rowsOf({{QStringLiteral("31"), QStringLiteral("0"), QStringLiteral("M1")},
                                                       {QStringLiteral("7"), QStringLiteral("2"), QStringLiteral("M1")}}));
    return m;
}

/// A sanitized build (CI's Linux, build-asan): its solves some 30 to 200
/// times slower.
bool slowBuild()
{
    if (qEnvironmentVariableIsSet("QUCS_TEST_SLOW")) return true;
#if defined(__SANITIZE_ADDRESS__)
    return true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return true;
#endif
#endif
    return false;
}

QPolygonF box(double x0, double y0, double x1, double y1)
{
    return QPolygonF(QRectF(QPointF(x0, y0), QPointF(x1, y1)));
}

/// Shapes as the processing leaves them: two on M1, one each on M2 and V1.
rf::Processed processedShapes()
{
    rf::Processed p;
    p.conductors << rf::Conductor{QStringLiteral("M1"), box(0, 0, 200, 20), false}
                 << rf::Conductor{QStringLiteral("M1"), box(0, 40, 200, 60), false}
                 << rf::Conductor{QStringLiteral("V1"), box(95, 5, 100, 10), false}
                 << rf::Conductor{QStringLiteral("M2"), box(50, 0, 150, 20), false};
    return p;
}

} // namespace

class TestRf25Export : public QObject
{
    Q_OBJECT

private slots:
    // Each layer of the stack on the lowest of the file's layers the map
    // sends there; one it sends none the next number free, said.
    void theShapesTakeTheMapsNumbers()
    {
        const rf::Model m = stackedModel();
        QVERIFY2(m.stack().ok(), qPrintable(m.stack().problems.join(' ')));
        const rf::LayoutExport e = rf::layoutExportOf(m, processedShapes());
        QVERIFY2(e.ok(), qPrintable(e.problems.join(' ')));
        QCOMPARE(e.layers, (QStringList{QStringLiteral("M1"), QStringLiteral("V1"), QStringLiteral("M2")}));
        QCOMPARE(e.numbers.value(QStringLiteral("M1")), std::make_pair(7, 2));
        QCOMPARE(e.numbers.value(QStringLiteral("V1")), std::make_pair(32, 0));
        QCOMPARE(e.numbers.value(QStringLiteral("M2")), std::make_pair(33, 0));
        QCOMPARE(int(e.shapes.size()), 4);
        QCOMPARE(e.bounds(), QRectF(0, 0, 200, 60));
        QVERIFY2(e.notes.join(' ').contains(QStringLiteral("V1 on 32/0")), qPrintable(e.notes.join(' ')));
        // Nothing on the stack: nothing to write, and said.
        const rf::LayoutExport none = rf::layoutExportOf(m, rf::Processed());
        QVERIFY(!none.ok());
    }

    void theGdsIsReadBackOnItsLayers()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const rf::LayoutExport e = rf::layoutExportOf(stackedModel(), processedShapes());
        const QString path = dir.filePath(QStringLiteral("shapes.gds"));
        QString why;
        QVERIFY2(rf::writeLayoutGds(e, path, QStringLiteral("TOP"), &why), qPrintable(why));
        const fem::LayoutShapes read = fem::readLayoutShapes(path);
        QVERIFY2(read.error.isEmpty(), qPrintable(read.error));
        QCOMPARE(read.cell, QStringLiteral("TOP"));
        const auto loops = [&read](int layer, int datatype) {
            const fem::LayoutShapes::Layer* l = read.layer(fem::LayoutLayer{quint32(layer), quint32(datatype)});
            return l != nullptr ? int(l->loops.size()) : 0;
        };
        QCOMPARE(loops(7, 2), 2);
        QCOMPARE(loops(32, 0), 1);
        QCOMPARE(loops(33, 0), 1);
        QCOMPARE(loops(31, 0), 0);
        // In µm, as written: round every loop read.
        double x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
        for (const fem::LayoutShapes::Layer& l : read.layers)
            for (const auto& loop : l.loops)
                for (const QPointF& p : loop) {
                    x0 = std::min(x0, p.x());
                    y0 = std::min(y0, p.y());
                    x1 = std::max(x1, p.x());
                    y1 = std::max(y1, p.y());
                }
        QVERIFY2(std::abs(x0) < 1e-6 && std::abs(y0) < 1e-6 && std::abs(x1 - 200) < 1e-6 && std::abs(y1 - 60) < 1e-6,
                 qPrintable(QStringLiteral("%1, %2 to %3, %4").arg(x0).arg(y0).arg(x1).arg(y1)));
    }

    // A shape of more corners than a GDSII boundary takes - a disc of
    // 20,000, as a spiral's arcs drawn finely are - written in pieces under
    // it, its area whole; one under it written whole. gdstk said a boundary
    // past 8190 corners was past the specification, and the file was
    // refused as not written.
    void aShapeOfManyCornersIsWrittenInPieces()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        for (const int corners : {8000, 8500, 20000}) {
            rf::LayoutExport e;
            rf::ExportedShape disc;
            disc.layer = QStringLiteral("M1");
            disc.number = 1;
            for (int i = 0; i < corners; ++i)
                disc.outline << QPointF(500 * std::cos(2 * M_PI * i / corners), 500 * std::sin(2 * M_PI * i / corners));
            e.shapes << disc;
            e.layers << disc.layer;
            const QString path = dir.filePath(QStringLiteral("disc%1.gds").arg(corners));
            QString why;
            QVERIFY2(rf::writeLayoutGds(e, path, QStringLiteral("TOP"), &why), qPrintable(why));
            const fem::LayoutShapes read = fem::readLayoutShapes(path);
            QVERIFY2(read.error.isEmpty(), qPrintable(read.error));
            const fem::LayoutShapes::Layer* l = read.layer(fem::LayoutLayer{1, 0});
            QVERIFY(l != nullptr);
            double area = 0;
            for (const auto& loop : l->loops) {
                double a = 0;
                for (int k = 0; k < loop.size(); ++k) {
                    const QPointF p = loop.at(k), q = loop.at((k + 1) % loop.size());
                    a += p.x() * q.y() - q.x() * p.y();
                }
                area += std::abs(a) / 2;
            }
            // (Each boundary as the file has it: the reader above joins them.)
            const std::shared_ptr<qucs_s::layout::Layout> file = qucs_s::layout::read(path, &why);
            QVERIFY2(file && file->cells.size() == 1, qPrintable(why));
            const auto& cell = file->cells.first();
            // (8500: past the cut of 8000 and under GDSII's 8190, where a cut
            //  too high would write it whole and refuse the file.)
            QCOMPARE(int(cell.shapes.size()), corners == 8000 ? 1 : corners == 8500 ? 2 : 3);
            for (const auto& shape : cell.shapes) QVERIFY(shape.count < 8190);
            const double disc0 = 0.5 * corners * 500 * 500 * std::sin(2 * M_PI / corners);
            QVERIFY2(std::abs(area / disc0 - 1) < 1e-6, qPrintable(QStringLiteral("%1 against %2").arg(area).arg(disc0)));
        }
    }

    void theDxfIsReadBackLayerByLayerInMicrometres()
    {
        const rf::LayoutExport e = rf::layoutExportOf(stackedModel(), processedShapes());
        const QByteArray dxf = rf::dxfOf(e, {{QStringLiteral("M1"), QColor(255, 0, 0)}}, QStringLiteral("a test"));
        QVERIFY(dxf.startsWith("999\na test\n"));
        QVERIFY(dxf.contains("AC1009"));
        QVERIFY(dxf.trimmed().endsWith("EOF"));
        const fem::ImportedDrawing all = fem::readDxf(dxf);
        QVERIFY2(all.error.isEmpty(), qPrintable(all.error));
        QCOMPARE(all.unit, 1e-6);
        QCOMPARE(int(all.paths.size()), 4);
        for (const fem::ImportedPath& p : all.paths) QVERIFY(p.closed);
        QCOMPARE(int(fem::readDxf(dxf, {QStringLiteral("M1")}).paths.size()), 2);
        QCOMPARE(int(fem::readDxf(dxf, {QStringLiteral("M2")}).paths.size()), 1);
        // A layer coloured as the tab draws it: red, AutoCAD's 1.
        QVERIFY(dxf.contains("2\nM1\n70\n0\n62\n1\n"));
        // A name the DXF cannot take, made one it can.
        QCOMPARE(rf::dxfLayerName(QStringLiteral("Oxide (top)")), QStringLiteral("Oxide__top_"));
    }

    // The 3D model built by Multiphysics 3D's own geometry: every row a
    // solid, every material on solids of its own, a metal's room filled with
    // the dielectric over it, the air framed and a hidden layer hidden.
    void theThreeDModelIsBuiltWithItsMaterials()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        rf::Model m = stackedModel();
        // M2 hidden in the RF 2.5D tab: hidden there too.
        for (rf::Node& n : m.stackNode().children)
            if (rf::nameOf(n) == QLatin1String("M2")) n.visibility = QStringLiteral("hidden");
        const rf::LayoutExport e = rf::layoutExportOf(m, processedShapes());
        QString why;
        QVERIFY2(rf::writeLayoutGds(e, dir.filePath(QStringLiteral("model.gds")), QStringLiteral("TOP"), &why), qPrintable(why));
        const rf::Mp3dExport three = rf::mp3dOf(m, e, QStringLiteral("model.gds"), QStringLiteral("model"), 5e-6);
        QVERIFY2(three.ok(), qPrintable(three.problems.join(' ')));
        const QString path = dir.filePath(QStringLiteral("model.qfem3d"));
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(three.json);
        }
        std::optional<fem::Model> model = fem::Model::fromJson(three.json, &why);
        QVERIFY2(model.has_value(), qPrintable(why));
        model->fileName = path;
        const std::shared_ptr<fem::ParameterScope> ps = fem::evaluateParameters(*model);
        const fem::GeometryBuild3 g = fem::buildGeometry3(*model, *ps);
        QVERIFY2(g.ok(), qPrintable(g.errors.values().join(' ') + g.failedAt));
        QVERIFY2(g.warnings.isEmpty(), qPrintable(QStringList(g.warnings.values()).join(' ')));
        const fem::Topology3& t = *g.topology;
        // The window: the shapes and 5 µm round them; the stack from the
        // ground under nought to the air's top.
        QVERIFY2(std::abs(t.bounds.x0 + 5) < 1e-6 && std::abs(t.bounds.x1 - 205) < 1e-6 && std::abs(t.bounds.y1 - 65) < 1e-6,
                 qPrintable(QStringLiteral("%1 %2 %3").arg(t.bounds.x0).arg(t.bounds.x1).arg(t.bounds.y1)));
        const rf::Stack stack = m.stack();
        QVERIFY(t.bounds.z0 < 0);
        QVERIFY2(std::abs(t.bounds.z1 - stack.height() * 1e6) < 1e-6, qPrintable(QString::number(t.bounds.z1)));
        // Each material on solids, none on nothing.
        const fem::Node* materials = nullptr;
        for (const fem::Node& c : model->component().children)
            if (c.type == QLatin1String("materials")) materials = &c;
        QVERIFY(materials != nullptr);
        QStringList labels;
        for (const fem::Node& mat : materials->children) {
            labels << mat.label;
            QString error;
            const QVector<int> on = fem::resolveSelection3(t, *model, fem::Level::Domain, mat.props.value(QStringLiteral("selection")).toObject(), &error);
            QVERIFY2(error.isEmpty(), qPrintable(mat.label + QStringLiteral(": ") + error));
            QVERIFY2(!on.isEmpty(), qPrintable(mat.label));
        }
        // Each domain under one material alone: a metal's is not its room's
        // too, so that what a dielectric's visibility does stops at it.
        {
            QHash<int, QString> taken;
            for (const fem::Node& mat : materials->children)
                for (const int d : fem::resolveSelection3(t, *model, fem::Level::Domain, mat.props.value(QStringLiteral("selection")).toObject())) {
                    QVERIFY2(!taken.contains(d), qPrintable(QStringLiteral("domain %1: %2 and %3").arg(d).arg(taken.value(d), mat.label)));
                    taken.insert(d, mat.label);
                }
            QCOMPARE(int(taken.size()), int(t.domains.size()));
        }
        for (const char* name : {"Ground", "Substrate", "ILD1", "ILD2", "Passivation", "Air", "M1", "V1", "M2"})
            QVERIFY2(labels.contains(QLatin1String(name)), qPrintable(labels.join(", ")));
        // M1's room filled with ILD2 (the dielectric over it), whose
        // permittivity and loss tangent it has.
        for (const fem::Node& mat : materials->children) {
            const QJsonArray rows = mat.props.value(QStringLiteral("selection")).toObject().value(QStringLiteral("only")).toArray();
            if (mat.label == QLatin1String("ILD2")) {
                QVERIFY(rows.contains(QStringLiteral("M1 fill")));
                QCOMPARE(mat.props.value(QStringLiteral("epsilonr")).toString(), QStringLiteral("4.1"));
                QCOMPARE(mat.props.value(QStringLiteral("tand")).toString(), QStringLiteral("0.002"));
            }
            if (mat.label == QLatin1String("Air")) QCOMPARE(mat.visibility, QStringLiteral("frame"));
            if (mat.label == QLatin1String("M2")) QCOMPARE(mat.visibility, QStringLiteral("hidden"));
            if (mat.label == QLatin1String("M1")) {
                QVERIFY(mat.visibility.isEmpty());
                QVERIFY(mat.props.value(QStringLiteral("sigma")).toString().endsWith(QStringLiteral("[S/m]")));
            }
        }
        // The via through the room between M1 and M2 alone: its top M2's
        // bottom, its bottom M1's top.
        const rf::Layer* m1 = stack.named(QStringLiteral("M1"));
        const rf::Layer* m2 = stack.named(QStringLiteral("M2"));
        const QJsonArray rows = model->geometry().children.front().props.value(QStringLiteral("stack")).toArray();
        bool viaSeen = false;
        for (const QJsonValue& r : rows) {
            const QJsonArray row = r.toArray();
            if (row.at(0).toString() != QLatin1String("V1")) continue;
            viaSeen = true;
            QCOMPARE(row.at(1).toString(), QStringLiteral("32/0"));
            QVERIFY(std::abs(row.at(2).toString().toDouble() - m1->z1 * 1e6) < 1e-9);
            QVERIFY(std::abs(row.at(3).toString().toDouble() - (m2->z0 - m1->z1) * 1e6) < 1e-9);
        }
        QVERIFY(viaSeen);
        // A perfect ground written with its stand-in conductivity, said.
        QVERIFY2(three.notes.join(' ').contains(QStringLiteral("Ground perfect")), qPrintable(three.notes.join(' ')));
    }

    // A dielectric that ends - ILD2 there only inside a box over part of
    // M1's lines, eps_r 2 beyond it - drawn as it is: what is beyond it a
    // slab of its own, the layer its shapes in it, and M1's room, which it
    // fills, what is beyond it with its shapes there too. (Drawn as one
    // slab across the window, its shapes in the GDSII file and no row
    // naming them, the pad on its mesa of
    // aMesaReadsItsCapacitanceInThreeDAsInRf25 read its C 43 % over.) Its
    // loss and magnetism stay inside its shapes: what is beyond them has
    // none.
    void aDielectricThatEndsIsDrawnWhereItIs()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        rf::Model m = stackedModel();
        for (rf::Node& n : m.stackNode().children)
            if (rf::nameOf(n) == QLatin1String("ILD2")) {
                n.props.insert(QStringLiteral("beyond"), QStringLiteral("2"));
                n.props.insert(QStringLiteral("sigma"), QStringLiteral("0.01"));
                n.props.insert(QStringLiteral("mur"), QStringLiteral("1.5"));
            }
        rf::Processed p = processedShapes();
        p.extents.insert(QStringLiteral("ILD2"), {box(-10, -10, 120, 70)});
        const rf::LayoutExport e = rf::layoutExportOf(m, p);
        QVERIFY2(e.numbers.contains(QStringLiteral("ILD2")), qPrintable(e.notes.join(' ')));
        const auto [layer, datatype] = e.numbers.value(QStringLiteral("ILD2"));
        const QString ild2On = QStringLiteral("%1/%2").arg(layer).arg(datatype);
        QString why;
        QVERIFY2(rf::writeLayoutGds(e, dir.filePath(QStringLiteral("ended.gds")), QStringLiteral("TOP"), &why), qPrintable(why));
        const rf::Mp3dExport three = rf::mp3dOf(m, e, QStringLiteral("ended.gds"), QStringLiteral("ended"), 5e-6);
        QVERIFY2(three.ok(), qPrintable(three.problems.join(' ')));
        QVERIFY2(three.notes.join(' ').contains(QStringLiteral("ILD2 there only inside its shapes")), qPrintable(three.notes.join(' ')));
        QVERIFY(!three.notes.join(' ').contains(QStringLiteral("drawn as one slab")));
        std::optional<fem::Model> model = fem::Model::fromJson(three.json, &why);
        QVERIFY2(model.has_value(), qPrintable(why));
        const QString description = QJsonDocument::fromJson(three.json).object().value(QStringLiteral("description")).toString();
        QVERIFY2(description.contains(QStringLiteral("ILD2 there only inside its shapes")), qPrintable(description));
        // Its rows: what is beyond it and M1's room slabs, the layer and its
        // part of the room on its own layer of the file.
        QHash<QString, QString> rowLayer;
        for (const QJsonValue& r : model->geometry().children.front().props.value(QStringLiteral("stack")).toArray())
            rowLayer.insert(r.toArray().at(0).toString(), r.toArray().at(1).toString());
        QCOMPARE(rowLayer.value(QStringLiteral("ILD2 beyond"), QStringLiteral("none")), QString());
        QCOMPARE(rowLayer.value(QStringLiteral("M1 fill"), QStringLiteral("none")), QString());
        QCOMPARE(rowLayer.value(QStringLiteral("ILD2")), ild2On);
        QCOMPARE(rowLayer.value(QStringLiteral("ILD2 beside M1")), ild2On);
        model->fileName = dir.filePath(QStringLiteral("ended.qfem3d"));
        const std::shared_ptr<fem::ParameterScope> ps = fem::evaluateParameters(*model);
        const fem::GeometryBuild3 g = fem::buildGeometry3(*model, *ps);
        QVERIFY2(g.ok(), qPrintable(g.errors.values().join(' ') + g.failedAt));
        QVERIFY2(g.warnings.isEmpty(), qPrintable(QStringList(g.warnings.values()).join(' ')));
        const fem::Topology3& t = *g.topology;
        const fem::Node* materials = nullptr;
        for (const fem::Node& c : model->component().children)
            if (c.type == QLatin1String("materials")) materials = &c;
        QVERIFY(materials != nullptr);
        // Each domain under one material; the layer's eps_r and loss inside
        // its shapes, eps_r 2 and none beyond them; and each as much of the
        // window as it should be.
        QHash<int, QString> taken;
        QHash<QString, double> volume;
        for (const fem::Node& mat : materials->children) {
            const QVector<int> on = fem::resolveSelection3(t, *model, fem::Level::Domain, mat.props.value(QStringLiteral("selection")).toObject());
            QVERIFY2(!on.isEmpty(), qPrintable(mat.label));
            for (const int d : on) {
                QVERIFY2(!taken.contains(d), qPrintable(QStringLiteral("domain %1: %2 and %3").arg(d).arg(taken.value(d), mat.label)));
                taken.insert(d, mat.label);
                volume[mat.label] += t.domains.at(d).volume;
            }
            if (mat.label == QLatin1String("ILD2")) {
                QCOMPARE(mat.props.value(QStringLiteral("epsilonr")).toString(), QStringLiteral("4.1"));
                QCOMPARE(mat.props.value(QStringLiteral("tand")).toString(), QStringLiteral("0.002"));
                QCOMPARE(mat.props.value(QStringLiteral("sigma")).toString(), QStringLiteral("0.01[S/m]"));
                QCOMPARE(mat.props.value(QStringLiteral("mur")).toString(), QStringLiteral("1.5"));
            }
            if (mat.label == QLatin1String("ILD2 beyond")) {
                QCOMPARE(mat.props.value(QStringLiteral("epsilonr")).toString(), QStringLiteral("2"));
                QVERIFY(!mat.props.contains(QStringLiteral("tand")));
                QVERIFY(!mat.props.contains(QStringLiteral("sigma")));
                QVERIFY(!mat.props.contains(QStringLiteral("mur")));
            }
        }
        QCOMPARE(int(taken.size()), int(t.domains.size()));
        const rf::Stack stack = m.stack();
        const double tIld = stack.named(QStringLiteral("ILD2"))->thickness * 1e6, tM1 = stack.named(QStringLiteral("M1"))->thickness * 1e6;
        // (Its box 130 by 80 µm, less the via, 5 by 5, through it and M1's
        //  lines inside it, two of 120 by 20, in the room; the window the
        //  shapes and 5 µm round them, 220 by 90, M1's lines beyond the box
        //  two of 80 by 20.)
        const double inside = (130.0 * 80 - 25) * tIld + (130.0 * 80 - 2 * 120 * 20) * tM1;
        const double outside = (220.0 * 90 - 130 * 80) * (tIld + tM1) - 2 * 80 * 20 * tM1;
        const QString said = QStringLiteral("ILD2 %1 µm³ against %2, beyond %3 against %4")
                                 .arg(volume.value(QStringLiteral("ILD2"))).arg(inside).arg(volume.value(QStringLiteral("ILD2 beyond"))).arg(outside);
        QVERIFY2(std::abs(volume.value(QStringLiteral("ILD2")) / inside - 1) < 1e-6, qPrintable(said));
        QVERIFY2(std::abs(volume.value(QStringLiteral("ILD2 beyond")) / outside - 1) < 1e-6, qPrintable(said));
    }

    // A lid's side walls give the window; a margin of nothing, the shapes'
    // own box; a stack that cannot be read, nothing.
    void theWindowIsTheWallsOrTheShapes()
    {
        rf::Model m = stackedModel();
        const rf::LayoutExport e = rf::layoutExportOf(m, processedShapes());
        const auto windowOf = [](const rf::Mp3dExport& x) {
            const QJsonObject stack = QJsonDocument::fromJson(x.json)
                                          .object()
                                          .value(QStringLiteral("components"))
                                          .toArray()
                                          .first()
                                          .toObject()
                                          .value(QStringLiteral("geometry"))
                                          .toArray()
                                          .first()
                                          .toObject();
            const QJsonArray a = stack.value(QStringLiteral("from")).toArray(), b = stack.value(QStringLiteral("to")).toArray();
            return QRectF(QPointF(a.at(0).toString().toDouble(), a.at(1).toString().toDouble()),
                          QPointF(b.at(0).toString().toDouble(), b.at(1).toString().toDouble()));
        };
        QCOMPARE(windowOf(rf::mp3dOf(m, e, QStringLiteral("x.gds"), QStringLiteral("x"), 0)), QRectF(0, 0, 200, 60));
        // (A tenth of the larger side when none is given, or eight times the
        //  top metal's height where that is more - here M2's, a little over
        //  the blank substrate's.)
        {
            double top = 0;
            for (const rf::Layer& l : m.stack().layers)
                if (l.kind == rf::Layer::Metal) top = std::max(top, l.z1 * 1e6);
            QVERIFY(8 * top > 20);
            const double g = 8 * top;
            const QRectF w = windowOf(rf::mp3dOf(m, e, QStringLiteral("x.gds"), QStringLiteral("x")));
            QVERIFY2(std::abs(w.left() + g) < 1e-6 && std::abs(w.right() - 200 - g) < 1e-6 && std::abs(w.top() + g) < 1e-6
                         && std::abs(w.bottom() - 60 - g) < 1e-6,
                     qPrintable(QStringLiteral("%1 %2 %3 %4 against %5").arg(w.left()).arg(w.top()).arg(w.right()).arg(w.bottom()).arg(g)));
            // (Shapes wide enough that a tenth of them is more.)
            const double wide = std::ceil(100 * top);
            rf::Processed p;
            p.conductors << rf::Conductor{QStringLiteral("M1"), box(0, 0, wide, 20), false};
            const rf::LayoutExport we = rf::layoutExportOf(m, p);
            QVERIFY2(we.ok(), qPrintable(we.problems.join(' ')));
            const rf::Mp3dExport wx = rf::mp3dOf(m, we, QStringLiteral("x.gds"), QStringLiteral("x"));
            QCOMPARE(windowOf(wx), QRectF(-wide / 10, -wide / 10, wide * 1.2, 20 + wide / 5));
            QVERIFY(!wx.notes.join(' ').contains(QStringLiteral("eight times")));
        }
        for (rf::Node& n : m.stackNode().children)
            if (n.type == QLatin1String("rf_cover")) {
                n.props.insert(QStringLiteral("kind"), QStringLiteral("perfect"));
                n.props.insert(QStringLiteral("walls"), true);
                n.props.insert(QStringLiteral("box_x0"), QStringLiteral("-100[um]"));
                n.props.insert(QStringLiteral("box_y0"), QStringLiteral("-50[um]"));
                n.props.insert(QStringLiteral("box_x1"), QStringLiteral("300[um]"));
                n.props.insert(QStringLiteral("box_y1"), QStringLiteral("150[um]"));
            }
        const rf::Stack walled = m.stack();
        QVERIFY2(walled.ok(), qPrintable(walled.problems.join(' ')));
        bool hasWalls = false;
        for (const rf::Layer& l : walled.layers) hasWalls = hasWalls || (l.kind == rf::Layer::Cover && l.walls);
        QVERIFY(hasWalls);
        const rf::Mp3dExport x = rf::mp3dOf(m, e, QStringLiteral("x.gds"), QStringLiteral("x"));
        QVERIFY2(x.ok(), qPrintable(x.problems.join(' ')));
        QCOMPARE(windowOf(x), QRectF(QPointF(-100, -50), QPointF(300, 150)));
        QVERIFY(x.json.contains("Air lid"));
        QVERIFY2(x.notes.join(' ').contains(QStringLiteral("side walls")), qPrintable(x.notes.join(' ')));
        // A cover of no height (a lid on the stack, as a stripline's): no
        // air row - a row of no thickness the Layer Stack refuses -, its lid
        // alone, and the model built.
        {
            rf::Model lidded = stackedModel();
            for (rf::Node& n : lidded.stackNode().children)
                if (n.type == QLatin1String("rf_cover")) {
                    n.props.insert(QStringLiteral("height"), QStringLiteral("0"));
                    n.props.insert(QStringLiteral("kind"), QStringLiteral("perfect"));
                }
            QVERIFY2(lidded.stack().ok(), qPrintable(lidded.stack().problems.join(' ')));
            QTemporaryDir dir;
            QString why;
            QVERIFY(rf::writeLayoutGds(e, dir.filePath(QStringLiteral("x.gds")), QStringLiteral("TOP"), &why));
            const rf::Mp3dExport x = rf::mp3dOf(lidded, e, QStringLiteral("x.gds"), QStringLiteral("x"));
            QVERIFY2(x.ok(), qPrintable(x.problems.join(' ')));
            QVERIFY(x.json.contains("Air lid"));
            std::optional<fem::Model> model = fem::Model::fromJson(x.json, &why);
            QVERIFY2(model.has_value(), qPrintable(why));
            model->fileName = dir.filePath(QStringLiteral("x.qfem3d"));
            const fem::GeometryBuild3 g = fem::buildGeometry3(*model, *fem::evaluateParameters(*model));
            QVERIFY2(g.ok(), qPrintable(QStringList(g.errors.values()).join(' ')));
            bool air = false;
            for (const fem::Node& mat : model->component().child(QStringLiteral("materials"))->children) air = air || mat.label == QLatin1String("Air");
            QVERIFY(!air);
        }
        rf::Model broken = stackedModel();
        for (rf::Node& n : broken.stackNode().children)
            if (n.type == QLatin1String("rf_substrate")) n.props.insert(QStringLiteral("thickness"), QStringLiteral("0"));
        QVERIFY(!rf::mp3dOf(broken, e, QStringLiteral("x.gds"), QStringLiteral("x")).ok());
    }

    // Over an open ground the window's margin is eight times the metals'
    // height from the lowest to the top, not from nought: a 0.1 m
    // substrate drew an 800 mm window round a 200 µm layout, its metals
    // thinner than the 3D union's tolerance there. A window that makes a
    // layer so thin is said - and the geometry, built, refuses as said.
    void anOpenGroundsWindowIsTheMetalsOwnHeight()
    {
        rf::Model m = stackedModel();
        for (rf::Node& n : m.stackNode().children) {
            if (n.type == QLatin1String("rf_ground")) n.props.insert(QStringLiteral("kind"), QStringLiteral("open"));
            if (n.type == QLatin1String("rf_substrate")) n.props.insert(QStringLiteral("thickness"), QStringLiteral("0.1"));
        }
        const rf::Stack s = m.stack();
        QVERIFY2(s.ok(), qPrintable(s.problems.join(' ')));
        double top = 0, bottom = INFINITY;   // µm
        for (const rf::Layer& l : s.layers)
            if (l.kind == rf::Layer::Metal || l.kind == rf::Layer::Via) {
                top = std::max(top, l.z1 * 1e6);
                bottom = std::min(bottom, l.z0 * 1e6);
            }
        QVERIFY(bottom > 99999 && 8 * (top - bottom) > 20);   // (more than a tenth of the 200 µm side)
        const double g = 8 * (top - bottom);
        const rf::LayoutExport e = rf::layoutExportOf(m, processedShapes());
        QVERIFY2(e.ok(), qPrintable(e.problems.join(' ')));
        QTemporaryDir dir;
        QString why;
        QVERIFY(rf::writeLayoutGds(e, dir.filePath(QStringLiteral("x.gds")), QStringLiteral("TOP"), &why));
        const auto built = [&](const rf::Mp3dExport& x) {
            std::optional<fem::Model> model = fem::Model::fromJson(x.json, &why);
            if (!model) return QStringLiteral("unread: ") + why;
            model->fileName = dir.filePath(QStringLiteral("x.qfem3d"));
            const fem::GeometryBuild3 b = fem::buildGeometry3(*model, *fem::evaluateParameters(*model));
            return b.ok() ? QString() : QStringList(b.errors.values()).join(' ');
        };
        const rf::Mp3dExport x = rf::mp3dOf(m, e, QStringLiteral("x.gds"), QStringLiteral("x"));
        QVERIFY2(x.ok(), qPrintable(x.problems.join(' ')));
        const QString notes = x.notes.join(' ');
        const QJsonObject stack = QJsonDocument::fromJson(x.json)
                                      .object()
                                      .value(QStringLiteral("components"))
                                      .toArray()
                                      .first()
                                      .toObject()
                                      .value(QStringLiteral("geometry"))
                                      .toArray()
                                      .first()
                                      .toObject();
        const double left = stack.value(QStringLiteral("from")).toArray().at(0).toString().toDouble();
        const double right = stack.value(QStringLiteral("to")).toArray().at(0).toString().toDouble();
        QVERIFY2(std::abs(left + g) < 1e-3 && std::abs(right - 200 - g) < 1e-3 && notes.contains(QStringLiteral("from the lowest to the top")),
                 qPrintable(QStringLiteral("%1 to %2 against %3: %4").arg(left).arg(right).arg(g).arg(notes)));
        QVERIFY2(!notes.contains(QStringLiteral("Form Union's tolerance")), qPrintable(notes));
        QVERIFY2(built(x).isEmpty(), qPrintable(built(x)));
        // A window of 400 mm asked: M2, 0.9 µm, under the tolerance there.
        const rf::Mp3dExport wide = rf::mp3dOf(m, e, QStringLiteral("x.gds"), QStringLiteral("x"), 0.4);
        QVERIFY2(wide.ok(), qPrintable(wide.problems.join(' ')));
        QVERIFY2(wide.notes.join(' ').contains(QStringLiteral("thinner than Form Union's tolerance at this window"))
                     && wide.notes.join(' ').contains(QStringLiteral("M2")),
                 qPrintable(wide.notes.join(' ')));
        const QString refused = built(wide);
        QVERIFY2(refused.contains(QStringLiteral("union's tolerance")), qPrintable(refused));
        // With a ground plane, as before: from nought.
        for (rf::Node& n : m.stackNode().children)
            if (n.type == QLatin1String("rf_ground")) n.props.insert(QStringLiteral("kind"), QStringLiteral("perfect"));
        const rf::Mp3dExport planed = rf::mp3dOf(m, e, QStringLiteral("x.gds"), QStringLiteral("x"));
        QVERIFY2(planed.notes.join(' ').contains(QStringLiteral("eight times the top metal's height")), qPrintable(planed.notes.join(' ')));
    }

    // Two 60 µm pads, 2 µm thick and 90 µm apart, 130 µm over the ground in
    // air, exported as written and solved there for their capacitances: a
    // boundary-element solve (each pad's six faces in panels with their
    // potentials exact, the ground by an image, panels halved to the limit)
    // gives C11 = C22 = 2.860 fF and C12 = -0.2556 fF. Exported with a
    // window a tenth of the shapes' side round them (21 µm) and the size
    // presets alone, the 3D model read C11 1.43 fF (the box's sides, which
    // hold no charge, taking the fringing field's flux) and, the window
    // wide, 3.12 fF (+9 %: one element across a pad); now the window reaches
    // eight times the pads' height and a Size on the pads keeps six elements
    // across them.
    void twoThinPadsReadTheirCapacitances()
    {
        rf::Model m = rf::Model::blank();
        for (rf::Node& n : m.stackNode().children) {
            if (n.type == QLatin1String("rf_substrate")) {
                n.props.insert(QStringLiteral("thickness"), QStringLiteral("129[um]"));
                n.props.insert(QStringLiteral("epsr"), QStringLiteral("1"));
            } else if (n.type == QLatin1String("rf_dielectric")) {
                n.props.insert(QStringLiteral("thickness"), QStringLiteral("1[um]"));
                n.props.insert(QStringLiteral("epsr"), QStringLiteral("1"));
            } else if (n.type == QLatin1String("rf_metal")) {
                n.props.insert(QStringLiteral("thickness"), QStringLiteral("2[um]"));
            }
        }
        rf::Node cover = m.make(QStringLiteral("rf_cover"));
        cover.label = QStringLiteral("Air");
        cover.props.insert(QStringLiteral("height"), QStringLiteral("600[um]"));
        m.add(QStringLiteral("stack"), cover);
        const rf::Stack st = m.stack();
        QVERIFY2(st.ok(), qPrintable(st.problems.join(' ')));
        const rf::Layer* m1 = st.named(QStringLiteral("M1"));
        QVERIFY(m1 != nullptr);
        QCOMPARE(m1->z0 * 1e6, 130.0);
        rf::Processed p;
        p.conductors << rf::Conductor{QStringLiteral("M1"), box(-30, -105, 30, -45), false}
                     << rf::Conductor{QStringLiteral("M1"), box(-30, 45, 30, 105), false};
        const rf::LayoutExport e = rf::layoutExportOf(m, p);
        QVERIFY2(e.ok(), qPrintable(e.problems.join(' ')));
        QTemporaryDir dir;
        QString why;
        QVERIFY(rf::writeLayoutGds(e, dir.filePath(QStringLiteral("pads.gds")), QStringLiteral("TOP"), &why));
        const rf::Mp3dExport x = rf::mp3dOf(m, e, QStringLiteral("pads.gds"), QStringLiteral("pads"));
        QVERIFY2(x.ok(), qPrintable(x.problems.join(' ')));
        QVERIFY2(x.notes.join(' ').contains(QStringLiteral("eight times the top metal's height")), qPrintable(x.notes.join(' ')));
        QVERIFY2(x.notes.join(' ').contains(QStringLiteral("sized by its smallest shape")), qPrintable(x.notes.join(' ')));
        std::optional<fem::Model> model = fem::Model::fromJson(x.json, &why);
        QVERIFY2(model.has_value(), qPrintable(why));
        model->fileName = dir.filePath(QStringLiteral("pads.qfem3d"));
        {
            const fem::Node* size = nullptr;
            for (const fem::Node& f : model->mesh().children)
                if (f.type == QLatin1String("mesh/size")) size = &f;
            QVERIFY(size != nullptr);
            QCOMPARE(size->text(QStringLiteral("hmax")), QStringLiteral("10"));
        }
        QVERIFY2(!x.notes.join(' ').contains(QStringLiteral("a hundredth of the shapes' extent")), qPrintable(x.notes.join(' ')));
        {
            // A narrow line beside a wide pad: its 3 µm would ask for 0.5 µm
            // elements over a millimetre's layout; a hundredth of the layout
            // instead, and said so - the note said "sized by its smallest
            // shape" of a size the floor had set.
            rf::Processed wide;
            wide.conductors << rf::Conductor{QStringLiteral("M1"), box(-500, -30, 500, 30), false}
                            << rf::Conductor{QStringLiteral("M1"), box(0, 200, 3, 300), false};
            const rf::LayoutExport we = rf::layoutExportOf(m, wide);
            QVERIFY2(we.ok(), qPrintable(we.problems.join(' ')));
            const rf::Mp3dExport wx = rf::mp3dOf(m, we, QStringLiteral("wide.gds"), QStringLiteral("wide"));
            QVERIFY2(wx.ok(), qPrintable(wx.problems.join(' ')));
            QVERIFY2(wx.notes.join(' ').contains(QStringLiteral("M1: no finer than a hundredth of the shapes' extent (10 µm)")), qPrintable(wx.notes.join(' ')));
            std::optional<fem::Model> wm = fem::Model::fromJson(wx.json, &why);
            QVERIFY2(wm.has_value(), qPrintable(why));
            const fem::Node* size = nullptr;
            for (const fem::Node& f : wm->mesh().children)
                if (f.type == QLatin1String("mesh/size")) size = &f;
            QVERIFY(size != nullptr);
            QCOMPARE(size->text(QStringLiteral("hmax")), QStringLiteral("10"));
        }
        // (Some 30 s here, past a sanitized build's time: the export alone
        //  checked there.)
        if (slowBuild()) QSKIP("the 3D solve too slow in a sanitized build");
        // (Electrostatics on it, as a user would add it: the ground slab's
        //  faces at nought, each pad's faces a terminal.)
        fem::Node es = model->make(QStringLiteral("electrostatics"));
        es.props.insert(QStringLiteral("order"), QStringLiteral("2"));
        const QString physics = es.tag;
        model->add(model->component().tag, es);
        const auto boxed = [](double x0, double y0, double z0, double x1, double y1, double z1) {
            return QJsonObject{{QStringLiteral("box"), QJsonArray{x0, y0, z0, x1, y1, z1}}};
        };
        const auto feature = [&](const QString& type, const QJsonObject& selection, const QString& name) {
            fem::Node f = model->make(type);
            f.props.insert(QStringLiteral("selection"), selection);
            if (!name.isEmpty()) f.props.insert(QStringLiteral("name"), name);
            QString why;
            QVERIFY2(model->add(physics, f, -1, &why) != nullptr, qPrintable(why));
        };
        feature(QStringLiteral("electrostatics/ground"), boxed(-1e5, -1e5, -3, 1e5, 1e5, 0.5), QString());
        feature(QStringLiteral("electrostatics/terminal"), boxed(-30.5, -105.5, 129.5, 30.5, -44.5, 132.5), QStringLiteral("1"));
        feature(QStringLiteral("electrostatics/terminal"), boxed(-30.5, 44.5, 129.5, 30.5, 105.5, 132.5), QStringLiteral("2"));
        fem::Node study = model->make(QStringLiteral("study"));
        model->add(QStringLiteral("model"), study);
        const std::shared_ptr<fem::ParameterScope> ps = fem::evaluateParameters(*model);
        const fem::GeometryBuild3 g = fem::buildGeometry3(*model, *ps);
        QVERIFY2(g.ok(), qPrintable(QStringList(g.errors.values()).join(' ')));
        const fem::Mesh3Build mb = fem::buildMesh3(*model, *ps, g.topology);
        QVERIFY2(mb.mesh, qPrintable(mb.error));
        const fem::StudyResult3 r = fem::solveStudy3(*model, ps, mb.mesh);
        QVERIFY2(r.error.isEmpty(), qPrintable(r.error));
        QVERIFY(r.solution);
        const fem::Solution3& s = *r.solution;
        const double c11 = s.global(QStringLiteral("es.C11")).value_or(NAN), c22 = s.global(QStringLiteral("es.C22")).value_or(NAN);
        const double c12 = s.global(QStringLiteral("es.C12")).value_or(NAN);
        qInfo("C11 %.4g fF, C22 %.4g fF, C12 %.4g fF", c11 * 1e15, c22 * 1e15, c12 * 1e15);
        QVERIFY2(std::abs(c11 / 2.860e-15 - 1) < 0.02, qPrintable(QString::number(c11)));
        QVERIFY2(std::abs(c22 / 2.860e-15 - 1) < 0.02, qPrintable(QString::number(c22)));
        QVERIFY2(std::abs(c12 / -0.2556e-15 - 1) < 0.05, qPrintable(QString::number(c12)));
    }

    // A pad 60 µm square on a substrate of eps_r 10 that ends 10 µm past
    // its sides, a mesa, 50 µm over the ground: its 3D model's C11 RF 2.5D's
    // own, 13.28 fF, within 2 % - and the substrate everywhere, as the
    // export drew a layer that ends, some 19 fF in both, 40 % over.
    void aMesaReadsItsCapacitanceInThreeDAsInRf25()
    {
        QMap<bool, double> rf, three;
        for (const bool mesa : {true, false}) {
            const QString json = QStringLiteral(R"({"format": "qucs-s rf 2.5d 1", "tree": {"type": "rf_model", "tag": "model", "label": "Model", "children": [
            {"type": "rf_stack", "tag": "stack", "label": "Stack", "children": [
                {"type": "rf_ground", "tag": "gnd", "label": "Ground", "properties": {"kind": "perfect"}},
                {"type": "rf_substrate", "tag": "sub", "label": "Sub", "properties": {"epsr": "10", "sigma": "0", "tand": "0", "thickness": "50[um]"}},
                {"type": "rf_metal", "tag": "m1", "label": "M1", "properties": {"model": "faces", "sigma": "4.1e7", "thickness": "2[um]"}},
                {"type": "rf_cover", "tag": "cov", "label": "Air", "properties": {"kind": "open", "height": "600[um]"}}]},
            {"type": "rf_layout", "tag": "lay", "label": "Layout", "properties": {"unit": "1[um]"}, "children": [
                {"type": "rf_layer_map", "tag": "map", "label": "Layer map", "properties": {"rows": []}},
                {"type": "rf_processing", "tag": "proc", "label": "Processing"},
                {"type": "rf_shapes", "tag": "shapes", "label": "Shapes", "children": [
                    {"type": "rf_shape", "tag": "pad", "label": "pad", "properties": {"layer": "M1", "shape": "polygon",
                        "points": [["-30", "-30"], ["30", "-30"], ["30", "30"], ["-30", "30"]]}}MESA]},
                {"type": "rf_cutout", "tag": "cutout", "label": "Cutout"}]},
            {"type": "rf_ports", "tag": "ports", "label": "Ports"},
            {"type": "rf_mesh", "tag": "mesh", "label": "Mesh", "properties": {"cells_across": "12"}},
            {"type": "rf_study", "tag": "study", "label": "Study", "properties": {"kind": "quasi_static", "from": "1[GHz]", "to": "1[GHz]", "points": "1"}}]}})")
                                     .replace(QStringLiteral("MESA"), mesa ? QStringLiteral(R"(,
                    {"type": "rf_shape", "tag": "mesa", "label": "mesa", "properties": {"layer": "Sub", "shape": "polygon",
                        "points": [["-40", "-40"], ["40", "-40"], ["40", "40"], ["-40", "40"]]}})") : QString());
            QString why;
            const std::optional<rf::Model> m = rf::Model::fromJson(json.toUtf8(), &why);
            QVERIFY2(m.has_value(), qPrintable(why));
            qucs_s::layout::Layout none;
            qucs_s::layout::Cell top;
            top.name = QStringLiteral("TOP");
            none.cells << top;
            none.topCells << 0;
            none.byName.insert(top.name, 0);
            rf::SolveJob job;
            rf::SolveRequest quasi;
            quasi.solver = QStringLiteral("quasi_static");
            const rf::ModelSolution sol = rf::solveModel(job, *m, none, QString(), QDir::tempPath(), quasi);
            QVERIFY2(sol.ok() && sol.extraction, qPrintable(sol.problem));
            QCOMPARE(sol.processed->extents.contains(QStringLiteral("Sub")), mesa);
            rf[mesa] = sol.extraction->c.at(0).at(0);
            const rf::LayoutExport e = rf::layoutExportOf(*m, *sol.processed);
            QTemporaryDir dir;
            QVERIFY(rf::writeLayoutGds(e, dir.filePath(QStringLiteral("p.gds")), QStringLiteral("TOP"), &why));
            const rf::Mp3dExport x = rf::mp3dOf(*m, e, QStringLiteral("p.gds"), QStringLiteral("p"));
            QVERIFY2(x.ok(), qPrintable(x.problems.join(' ')));
            std::optional<fem::Model> model = fem::Model::fromJson(x.json, &why);
            QVERIFY2(model.has_value(), qPrintable(why));
            model->fileName = dir.filePath(QStringLiteral("p.qfem3d"));
            // (Some 5 s each here: the export alone in a sanitized build.)
            if (slowBuild()) continue;
            fem::Node es = model->make(QStringLiteral("electrostatics"));
            es.props.insert(QStringLiteral("order"), QStringLiteral("2"));
            const QString physics = es.tag;
            model->add(model->component().tag, es);
            const auto boxed = [](double x0, double y0, double z0, double x1, double y1, double z1) {
                return QJsonObject{{QStringLiteral("box"), QJsonArray{x0, y0, z0, x1, y1, z1}}};
            };
            const auto feature = [&](const QString& type, const QJsonObject& selection, const QString& name) {
                fem::Node f = model->make(type);
                f.props.insert(QStringLiteral("selection"), selection);
                if (!name.isEmpty()) f.props.insert(QStringLiteral("name"), name);
                QString why;
                QVERIFY2(model->add(physics, f, -1, &why) != nullptr, qPrintable(why));
            };
            feature(QStringLiteral("electrostatics/ground"), boxed(-1e5, -1e5, -10, 1e5, 1e5, 0.5), QString());
            feature(QStringLiteral("electrostatics/terminal"), boxed(-30.5, -30.5, 49.5, 30.5, 30.5, 52.5), QStringLiteral("1"));
            fem::Node study = model->make(QStringLiteral("study"));
            model->add(QStringLiteral("model"), study);
            const std::shared_ptr<fem::ParameterScope> ps = fem::evaluateParameters(*model);
            const fem::GeometryBuild3 g = fem::buildGeometry3(*model, *ps);
            QVERIFY2(g.ok(), qPrintable(QStringList(g.errors.values()).join(' ')));
            const fem::Mesh3Build mb = fem::buildMesh3(*model, *ps, g.topology);
            QVERIFY2(mb.mesh, qPrintable(mb.error));
            const fem::StudyResult3 r = fem::solveStudy3(*model, ps, mb.mesh);
            QVERIFY2(r.error.isEmpty() && r.solution, qPrintable(r.error));
            three[mesa] = r.solution->global(QStringLiteral("es.C11")).value_or(NAN);
        }
        if (slowBuild()) QSKIP("the 3D solves too slow in a sanitized build");
        const QString said = QStringLiteral("C11 on the mesa %1 fF in 3D, %2 in RF 2.5D; the substrate everywhere %3 and %4")
                                 .arg(three.value(true) * 1e15).arg(rf.value(true) * 1e15).arg(three.value(false) * 1e15).arg(rf.value(false) * 1e15);
        QVERIFY2(std::abs(three.value(true) / rf.value(true) - 1) < 0.02, qPrintable(said));
        QVERIFY2(std::abs(three.value(false) / rf.value(false) - 1) < 0.05, qPrintable(said));
        QVERIFY2(three.value(false) > 1.3 * three.value(true), qPrintable(said));
    }

    // Hidden is no part of what is solved: the model with nothing hidden is
    // written as before, and one with a layer hidden reads back so.
    void aLayersVisibilityIsKeptInTheFile()
    {
        rf::Model m = stackedModel();
        QVERIFY(!m.toJson().contains("visibility"));
        rf::Node* m1 = m.find(QStringLiteral("m1"));
        QVERIFY(m1 != nullptr && rf::canHide(*m1));
        QVERIFY(!rf::canHide(m.layout()));
        m1->visibility = QStringLiteral("frame");
        const QByteArray json = m.toJson();
        QVERIFY(json.contains("\"visibility\": \"frame\""));
        QString why;
        std::optional<rf::Model> read = rf::Model::fromJson(json, &why);
        QVERIFY2(read.has_value(), qPrintable(why));
        QCOMPARE(read->find(QStringLiteral("m1"))->visibility, QStringLiteral("frame"));
        QCOMPARE(rf::layerVisibility(*read).value(QStringLiteral("M1")), QStringLiteral("frame"));
        QVERIFY2(read->problems().filter(QStringLiteral("visibility")).isEmpty(), qPrintable(read->problems().join(' ')));
        QCOMPARE(rf::withoutVisibility(*read).toObject(), stackedModel().toObject());
    }
};

QTEST_GUILESS_MAIN(TestRf25Export)
#include "test_rf25_export.moc"
