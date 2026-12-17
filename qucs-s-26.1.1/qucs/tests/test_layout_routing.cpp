/*
 * test_layout_routing.cpp - the metal router in the application
 *                           (layoutrouting.h): Claude's route_* tools on a
 *                           GDS written here - with its tab and without,
 *                           and over stdio from qucs-s --mcp-server -, and
 *                           the layout tab's Route panel: nets clicked,
 *                           keep-outs and guides from the pen, a run shown
 *                           over the layout, a failed net marked, a finding
 *                           gone to, the routes committed and read back.
 *                           No time is asserted.
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include <QtTest>
#include <QComboBox>

#include <QFontDatabase>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QProcess>
#include <QPushButton>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QToolButton>
#include <QTreeWidget>

#include <gdstk/gdstk.hpp>

#include <numbers>

#include "config.h"
#include "extsimkernels/spicecompat.h"
#include "isolated_settings.h"
#include "layout.h"
#include "layoutdoc.h"
#include "layoutrouterpanel.h"
#include "layoutrouting.h"
#include "layoutrouter/router.h"
#include "main.h"
#include "markup.h"
#include "misc.h"
#include "module.h"
#include "qucs.h"
#include "qucscontrol.h"

using namespace qucs_s::layout;

namespace {

// TOP: pads (6 µm, on 1/0) for two nets crossing, P1's labelled, a pad of
// no net, and an obstacle on 30/0; a placed cell of metal in the way.
// (With twoP1, the pad of no net labelled P1 too.)
void writeChip(const QString& file, bool withRoutesCell = false, bool twoP1 = false)
{
    gdstk::Library lib = {};
    lib.init("CHIP", 1e-6, 1e-9);
    auto* top = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
    top->init("TOP");
    const auto rect = [](gdstk::Cell* c, double x0, double y0, double x1, double y1, uint32_t layer) {
        auto* p = static_cast<gdstk::Polygon*>(gdstk::allocate_clear(sizeof(gdstk::Polygon)));
        *p = gdstk::rectangle(gdstk::Vec2{x0, y0}, gdstk::Vec2{x1, y1}, gdstk::make_tag(layer, 0));
        c->polygon_array.append(p);
    };
    for (const auto& [x, y] : {std::pair{0.0, 50.0}, {100.0, 50.0}, {50.0, 0.0}, {50.0, 100.0}, {150.0, 50.0}}) rect(top, x - 3, y - 3, x + 3, y + 3, 1);
    rect(top, 70, 20, 80, 30, 30);   // an obstacle
    auto* label = static_cast<gdstk::Label*>(gdstk::allocate_clear(sizeof(gdstk::Label)));
    label->init("P1");
    label->origin = gdstk::Vec2{100, 50};
    label->tag = gdstk::make_tag(1, 0);
    label->magnification = 1;
    top->label_array.append(label);
    if (twoP1) {
        auto* again = static_cast<gdstk::Label*>(gdstk::allocate_clear(sizeof(gdstk::Label)));
        again->init("P1");
        again->origin = gdstk::Vec2{150, 50};
        again->tag = gdstk::make_tag(1, 0);
        again->magnification = 1;
        top->label_array.append(again);
    }
    auto* block = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
    block->init("BLOCK");
    rect(block, 0, 0, 8, 8, 1);
    auto* ref = static_cast<gdstk::Reference*>(gdstk::allocate_clear(sizeof(gdstk::Reference)));
    ref->init(block);
    ref->origin = gdstk::Vec2{20, 70};
    top->reference_array.append(ref);
    lib.cell_array.append(top);
    lib.cell_array.append(block);
    if (withRoutesCell) {
        auto* routes = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
        routes->init("ROUTES");
        rect(routes, -10, 40, 160, 42, 1);   // an old route right across: left out
        auto* r2 = static_cast<gdstk::Reference*>(gdstk::allocate_clear(sizeof(gdstk::Reference)));
        r2->init(routes);
        top->reference_array.append(r2);
        lib.cell_array.append(routes);
    }
    lib.write_gds(QFile::encodeName(file).constData(), 0, nullptr);
    lib.free_all();
}

QJsonObject technology()
{
    return QJsonObject{
        {"name", "two metals"},
        {"grid", 1},
        {"metals", QJsonArray{QJsonObject{{"name", "M1"}, {"layer", "1/0"}, {"direction", "h"}}, QJsonObject{{"name", "M2"}, {"layer", "2/0"}, {"direction", "v"}}}},
        {"vias", QJsonArray{QJsonObject{{"name", "V1"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 2}, {"enclosure", 1}, {"spacing", 2}}}},
        {"classes", QJsonArray{QJsonObject{{"name", "signal"}, {"width", 2}}, QJsonObject{{"name", "power"}, {"width", 4}}}},
        {"spacing", QJsonObject{{"same_layer", 2}, {"to_metal", 2}, {"to_terminal", 3}}},
        {"obstacles", QJsonArray{QJsonObject{{"name", "etch"}, {"layer", "30/0"}, {"clearance", 3}}}},
        {"area", QJsonObject{{"margin", 30}}}};
}

QJsonArray xy(double x, double y)
{
    return QJsonArray{x, y};
}

struct MainGuard {
    explicit MainGuard(QucsApp* app) { QucsMain = app; }
    ~MainGuard() { QucsMain = nullptr; }
};

} // namespace

class TestLayoutRouting : public QObject
{
    Q_OBJECT

    QTemporaryDir dir;
    QucsApp* app = nullptr;
    QucsControl* control = nullptr;

    QString path(const QString& name) const { return dir.filePath("workspace/" + name); }
    QJsonObject call(const QString& tool, const QJsonObject& args = {}, int timeoutMs = 120000) { return control->callNow(tool, args, timeoutMs); }
    static bool failed(const QJsonObject& r) { return r.value("isError").toBool(); }
    static QString text(const QJsonObject& r) { return QucsControl::textOf(r); }
    static QJsonObject json(const QJsonObject& r) { return QJsonDocument::fromJson(text(r).toUtf8()).object(); }

    LayoutDoc* open(const QString& file)
    {
        if (!app->gotoPage(file)) return nullptr;
        auto* doc = qobject_cast<LayoutDoc*>(app->DocumentTab->currentWidget());
        if (doc != nullptr && !doc->waitForLoaded(120000)) return nullptr;
        return doc;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(dir.isValid());
        useIsolatedSettings(dir.filePath("settings"));
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        QucsSettings.firstRun = false;
        QucsSettings.NgspiceExecutable = QStandardPaths::findExecutable("false");
        QucsSettings.S4Qworkdir = dir.filePath("s4q");
        QucsSettings.tempFilesDir.setPath(dir.filePath("s4q"));
        QDir().mkpath(dir.filePath("s4q"));
        QDir().mkpath(dir.filePath("workspace"));
        QucsSettings.qucsWorkspaceDir.setPath(dir.filePath("workspace"));
        QucsSettings.QucsWorkDir.setPath(dir.filePath("workspace"));
        QucsVersion = VersionTriplet(PACKAGE_VERSION);
        QucsSettings.font = QApplication::font();
        QucsSettings.appFont = QApplication::font();
        QucsSettings.textFont = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        Module::registerModules();
        app = new QucsApp(false);
        QucsMain = app;
        app->resize(1400, 900);
        app->show();
        control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
    }

    void cleanupTestCase()
    {
        app->closeAllFiles();
        delete app;
        QucsMain = nullptr;
    }

    void cleanup() { app->closeAllFiles(); }

    // Claude, with no tab open: set up, routed, reported, committed, a
    // change routed alone, committed again in place - the cell replaced.
    void claudeRoutesALayoutWithTheTools()
    {
        const QString chip = path("chip.gds");
        writeChip(chip, true);
        QVERIFY(control->readOnlyTools().contains("route_report"));
        QVERIFY(!control->readOnlyTools().contains("route_commit"));

        // A technology with a key it does not know: refused, by its name.
        QJsonObject bad = technology();
        bad.insert("gird", 1);
        QJsonObject r = call("route_setup", {{"path", chip}, {"technology", bad}});
        QVERIFY(failed(r));
        QVERIFY2(text(r).contains("'gird'"), qPrintable(text(r)));
        // An argument the tool has not: refused before it runs.
        QVERIFY(failed(call("route_setup", {{"path", chip}, {"technolgy", technology()}})));

        QJsonArray crossPads, upPads, nets;
        crossPads.append(QJsonObject{{"text", "P1"}});
        upPads.append(xy(50, 100));
        nets.append(QJsonObject{{"name", "h"}, {"start", xy(0, 50)}, {"pads", crossPads}});
        nets.append(QJsonObject{{"name", "v"}, {"start", xy(50, 0)}, {"pads", upPads}, {"class", "signal"}});
        r = call("route_setup", {{"path", chip}, {"technology", technology()}, {"nets", nets}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QJsonObject o = json(r);
        QCOMPARE(o.value("nets").toInt(), 2);
        QCOMPARE(o.value("metals").toArray(), (QJsonArray{"M1 1/0 (h)", "M2 2/0 (v)"}));
        QCOMPARE(o.value("costs").toString(), QStringLiteral("bend 2, via 10, wrong_way 2"));   // (no 45° lines: not theirs)
        QVERIFY2(o.value("problem").isUndefined(), qPrintable(text(r)));
        const QJsonArray terminals = o.value("terminals").toArray();
        QCOMPARE(terminals.size(), 4);
        // P1 read by its label, at the pad's middle.
        QCOMPARE(terminals.at(1).toObject().value("ends at").toArray(), xy(100, 50));
        // The old ROUTES left out, said; five pads and the placed block read.
        QVERIFY2(QJsonDocument(o.value("warnings").toArray()).toJson().contains("ROUTES"), qPrintable(text(r)));
        QCOMPARE(o.value("shapes read").toObject().value("metal").toInt(), 6);
        QVERIFY(QFileInfo::exists(chip + ".route.json"));

        r = call("route_run", {{"path", chip}, {"timeout", 120}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        o = json(r);
        QCOMPARE(o.value("state").toString(), QStringLiteral("done"));
        QCOMPARE(o.value("routed").toInt(), 2);
        QCOMPARE(o.value("clean").toBool(), true);
        QCOMPARE(o.value("findings count").toInt(), 0);
        QVERIFY(o.value("vias").toInt() >= 2);

        // A route_setup that only reads: the job
        // file's bytes and time unchanged, the routes not old, a commit after
        // it not refused.
        {
            QFile job(chip + ".route.json");
            QVERIFY(job.open(QIODevice::ReadOnly));
            const QByteArray bytes = job.readAll();
            job.close();
            const QDateTime written = QFileInfo(job.fileName()).lastModified();
            QTest::qWait(1100);   // (a rewrite would show in the time)
            r = call("route_setup", {{"path", chip}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            QCOMPARE(json(r).value("job changed").toBool(true), false);
            QVERIFY(job.open(QIODevice::ReadOnly));
            QCOMPARE(job.readAll(), bytes);
            QCOMPARE(QFileInfo(job.fileName()).lastModified(), written);
            QCOMPARE(json(call("route_report", {{"path", chip}})).value("state").toString(), QStringLiteral("done"));
            r = call("route_commit", {{"path", chip}, {"save_as", "chip_read_only.gds"}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
        }
        o = json(call("route_report", {{"path", chip}, {"what", "passes"}}));
        QVERIFY(!o.value("passes").toArray().isEmpty());
        o = json(call("route_report", {{"path", chip}, {"what", "net"}, {"net", "h"}}));
        QVERIFY(!o.value("runs (metal, x0, y0, x1, y1)").toArray().isEmpty());
        QCOMPARE(o.value("status").toString(), QStringLiteral("routed"));
        o = json(call("route_report", {{"path", chip}, {"what", "nets"}}));
        QCOMPARE(o.value("nets").toArray().size(), 2);
        QVERIFY(failed(call("route_report", {{"path", chip}, {"what", "everything"}})));

        // Where to? Asked; then a copy, read back, its job beside it.
        QVERIFY(failed(call("route_commit", {{"path", chip}})));
        r = call("route_commit", {{"path", chip}, {"save_as", "chip_routed.gds"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        o = json(r);
        QVERIFY(o.value("read back").toString().contains("shapes in the cell"));
        QVERIFY(QFileInfo::exists(path("chip_routed.gds.route.json")));
        QString error;
        auto back = read(path("chip_routed.gds"), &error);
        QVERIFY2(back, qPrintable(error));
        const int routes = back->cellIndex("ROUTES");
        QVERIFY(routes >= 0);
        QCOMPARE(back->cells.at(routes).shapes.size(), o.value("polygons").toInt());

        // v's pad moves: route the changes; h is kept.
        QJsonArray moved;
        moved.append(xy(50, 100));
        QJsonArray vAgain;
        vAgain.append(QJsonObject{{"name", "v"}, {"start", xy(50, 0)}, {"pads", moved}, {"class", "power"}});
        r = call("route_setup", {{"path", chip}, {"nets", vAgain}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        // A real change: said, the routes old, a commit refused until routed again.
        QCOMPARE(json(r).value("job changed").toBool(), true);
        QVERIFY(failed(call("route_commit", {{"path", chip}, {"save_as", "chip_stale.gds"}})));
        r = call("route_run", {{"path", chip}, {"mode", "changed"}});
        o = json(r);
        QCOMPARE(o.value("routed").toInt(), 2);
        QCOMPARE(o.value("kept from the last run").toInt(), 1);
        QCOMPARE(o.value("clean").toBool(), true);

        // In place, twice: one ROUTES, placed once, its old route replaced.
        for (int i = 0; i < 2; ++i) {
            r = call("route_commit", {{"path", chip}, {"in_place", true}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            QVERIFY(json(r).value("replaced its earlier contents").toBool());
        }
        back = read(chip, &error);
        QVERIFY(back);
        int placements = 0;
        for (const Instance& in : back->cells.at(back->cellIndex("TOP")).instances) placements += in.cell == back->cellIndex("ROUTES");
        QCOMPARE(placements, 1);
        // Nothing running: route_stop says so.
        QCOMPARE(json(call("route_stop", {{"path", chip}})).value("ended").toBool(), false);

        // A net that cannot be routed: a finding, and commit refused.
        QJsonArray boxed, lostPad;
        lostPad.append(xy(0, 90));
        boxed.append(QJsonObject{{"name", "lost"}, {"start", xy(150, 50)}, {"pads", lostPad}});
        QJsonArray fence;
        fence.append(QJsonObject{{"name", "fence"}, {"outline", QJsonArray{xy(140, 40), xy(160, 40), xy(160, 60), xy(140, 60), xy(140, 42), xy(142, 42),
                                                                         xy(142, 58), xy(158, 58), xy(158, 42), xy(140, 42)}},
                                 {"let_through", "none"}});
        call("route_setup", {{"path", chip}, {"nets", boxed}, {"keep_outs", fence}});
        o = json(call("route_run", {{"path", chip}, {"mode", "all"}}));
        QCOMPARE(o.value("failed").toInt(), 1);
        QCOMPARE(o.value("clean").toBool(), false);
        bool unroutable = false;
        for (const QJsonValue& f : o.value("findings").toArray()) unroutable = unroutable || f.toObject().value("kind").toString() == "unroutable";
        QVERIFY(unroutable);
        // Filtered: by kind (none of another kind), by net.
        QJsonObject filtered = json(call("route_report", {{"path", chip}, {"what", "findings"}, {"kind", "short"}}));
        QCOMPARE(filtered.value("matching").toInt(), 0);
        QVERIFY(filtered.value("findings count").toInt() >= 1);
        QCOMPARE(filtered.value("by kind").toObject().value("unroutable").toInt(), 1);
        filtered = json(call("route_report", {{"path", chip}, {"what", "findings"}, {"kind", "unroutable"}, {"net", "lost"}}));
        QCOMPARE(filtered.value("matching").toInt(), 1);
        QCOMPARE(json(call("route_report", {{"path", chip}, {"what", "nets"}, {"status", "failed"}})).value("nets").toArray().size(), 1);
        r = call("route_commit", {{"path", chip}, {"in_place", true}});
        QVERIFY(failed(r));
        QVERIFY(text(r).contains("unroutable"));
        QVERIFY(!failed(call("route_commit", {{"path", chip}, {"in_place", true}, {"allow_findings", true}})));

        // Pads paired by least distance (a proposal; not applied).
        call("route_setup", {{"path", chip}, {"remove_nets", QJsonArray{"lost"}}, {"remove_keep_outs", QJsonArray{"*"}}});
        o = json(call("route_assign_pads", {{"path", chip}}));
        QVERIFY(o.value("distance after µm").toDouble() <= o.value("distance before µm").toDouble());
        QCOMPARE(o.value("distance is").toString(), QStringLiteral("along x and y"));
        for (const char* wrong : {"45", "far"}) {   // (no metal of it runs at 45°; no such distance)
            r = call("route_assign_pads", {{"path", chip}, {"distance", wrong}});
            QVERIFY(failed(r));
            QVERIFY2(text(r).contains("'distance'"), qPrintable(text(r)));
        }
        QCOMPARE(o.value("applied").toBool(), false);
    }

    // Every argument of the six tools, as Claude would use them (a check that the tools cover the router): the format reference and
    // its example, a technology file and a CSV of nets, a cell and a route
    // cell, options, a keep-out and a guide from the pen of the open tab, the
    // terminals with warnings alone, the job read back, filters on nets and
    // findings, a selected run, a commit of some nets as another cell and its
    // removal, pads paired and applied, a new job, and a run past its timeout
    // stopped.
    void theToolsCoverEveryFeature()
    {
        MainGuard guard(app);
        const QString chip = path("cover.gds");
        writeChip(chip);
        // The format, and its example technology reads as it is.
        QJsonObject f = json(call("route_report", {{"path", chip}, {"what", "format"}}));
        for (const char* key : {"technology", "net", "terminal", "keep_out", "options", "nets_csv", "example technology", "workflow"})
            QVERIFY2(f.contains(key), key);
        {
            QString e;
            qucs_s::router::readTechnology(f.value("example technology").toObject(), &e);
            QVERIFY2(e.isEmpty(), qPrintable(e));
        }
        {
            QFile t(path("cover_tech.json"));
            QVERIFY(t.open(QIODevice::WriteOnly));
            t.write(QJsonDocument(technology()).toJson());
            QFile c(path("cover.csv"));
            QVERIFY(c.open(QIODevice::WriteOnly));
            c.write("net,start_x,start_y,pad_x,pad_y,class\nh,0,50,100,50,signal\nv,50,0,50,100,power\n");
        }
        LayoutDoc* doc = open(chip);
        QVERIFY(doc);
        // Strokes of the pen: a ring round the spare pad, a line up from v's start.
        qucs_s::markup::Stroke ring;
        ring.on = doc->view()->drawingPart();
        ring.width = 0.5;
        for (int k = 0; k <= 24; ++k) ring.points << QPointF(150 + 12 * std::cos(k * std::numbers::pi / 12), 50 + 12 * std::sin(k * std::numbers::pi / 12));
        doc->view()->addStroke(ring);
        qucs_s::markup::Stroke line;
        line.on = ring.on;
        line.width = 0.5;
        line.points = {QPointF(50, 0), QPointF(40, 20), QPointF(40, 80), QPointF(50, 100)};
        doc->view()->addStroke(line);

        QJsonArray hGuide;
        for (const auto& [x, y] : {std::pair{0.0, 50.0}, {0.0, 70.0}, {100.0, 70.0}}) hGuide.append(xy(x, y));
        QJsonArray guides, keeps;
        guides.append(QJsonObject{{"net", "h"}, {"points", hGuide}, {"band", 6}});
        guides.append(QJsonObject{{"net", "v"}, {"from_stroke", 2}});
        keeps.append(QJsonObject{{"from_stroke", 1}, {"box", true}, {"name", "ring"}, {"metals", QJsonArray{"M1", "M2"}}});
        QJsonObject r = call("route_setup", {{"path", chip}, {"technology", "cover_tech.json"}, {"nets_csv", "cover.csv"}, {"cell", "TOP"},
                                             {"route_cell", "WIRES"}, {"options", QJsonObject{{"passes", 12}, {"stall_passes", 4}, {"search_weight", 1}}},
                                             {"keep_outs", keeps}, {"guides", guides}, {"terminals", "warnings"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QJsonObject o = json(r);
        QCOMPARE(o.value("nets").toInt(), 2);
        QCOMPARE(o.value("keep-outs").toInt(), 1);
        QCOMPARE(o.value("terminals read").toInt(), 4);
        QVERIFY(o.value("terminals").toArray().isEmpty());   // none has a warning
        QCOMPARE(o.value("route cell").toString(), QStringLiteral("WIRES"));

        // The job read back: the CSV's nets with their classes, both guides,
        // the keep-out as the stroke's box, the options, the technology read.
        o = json(call("route_report", {{"path", chip}, {"what", "job"}}));
        const QJsonObject job = o.value("job").toObject();
        QCOMPARE(job.value("route_cell").toString(), QStringLiteral("WIRES"));
        QCOMPARE(job.value("cell").toString(), QStringLiteral("TOP"));
        QCOMPARE(job.value("options").toObject().value("passes").toInt(), 12);
        QCOMPARE(job.value("technology").toString(), QStringLiteral("cover_tech.json"));
        const QJsonArray jobNets = job.value("nets").toArray();
        QCOMPARE(jobNets.size(), 2);
        QCOMPARE(jobNets.at(1).toObject().value("class").toString(), QStringLiteral("power"));
        QCOMPARE(jobNets.at(0).toObject().value("guide").toArray().size(), 3);
        QVERIFY(jobNets.at(1).toObject().value("guide").toArray().size() >= 2);
        QCOMPARE(job.value("keep_outs").toArray().at(0).toObject().value("outline").toArray().size(), 4);
        QCOMPARE(o.value("technology read").toObject().value("name").toString(), QStringLiteral("two metals"));
        QCOMPARE(o.value("routes").toString(), QStringLiteral("none yet"));

        r = call("route_run", {{"path", chip}, {"mode", "all"}});
        o = json(r);
        QVERIFY2(o.value("clean").toBool(), qPrintable(text(r)));
        QCOMPARE(json(call("route_report", {{"path", chip}, {"what", "nets"}, {"status", "routed"}})).value("nets").toArray().size(), 2);
        QCOMPARE(json(call("route_report", {{"path", chip}, {"what", "nets"}, {"status", "failed"}})).value("nets").toArray().size(), 0);
        o = json(call("route_report", {{"path", chip}, {"what", "findings"}, {"kind", "short"}, {"net", "h"}}));
        QCOMPARE(o.value("matching").toInt(), 0);
        QVERIFY(o.value("by kind").isObject());
        QCOMPARE(json(call("route_report", {{"path", chip}, {"what", "job"}})).value("routes").toString(), QStringLiteral("of this job"));
        QCOMPARE(json(call("route_report", {{"path", chip}, {"what", "terminals"}, {"terminals", "all"}})).value("terminals").toArray().size(), 4);
        QVERIFY(json(call("route_report", {{"path", chip}, {"what", "crowding"}})).value("crowded").isArray());

        // One net again, the other kept.
        o = json(call("route_run", {{"path", chip}, {"mode", "selected"}, {"nets", QJsonArray{"v"}}}));
        QCOMPARE(o.value("kept from the last run").toInt(), 1);
        QCOMPARE(o.value("clean").toBool(), true);

        // h alone, as the cell WIRES, then that cell taken away.
        r = call("route_commit", {{"path", chip}, {"in_place", true}, {"cell", "WIRES"}, {"nets", QJsonArray{"h"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(json(r).value("nets").toInt(), 1);
        QString error;
        auto back = read(chip, &error);
        QVERIFY2(back && back->cellIndex("WIRES") >= 0, qPrintable(error));
        r = call("route_commit", {{"path", chip}, {"in_place", true}, {"cell", "WIRES"}, {"remove", true}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        back = read(chip, &error);
        QVERIFY(back && back->cellIndex("WIRES") < 0);

        // Pads paired among those given, one kept by hand, applied: the same
        // pads, so nothing changed and the routes stay current.
        QJsonArray pads;
        pads.append(xy(100, 50));
        pads.append(xy(50, 100));
        o = json(call("route_assign_pads", {{"path", chip}, {"nets", QJsonArray{"h", "v"}}, {"pads", pads}, {"fixed", QJsonObject{{"h", xy(100, 50)}}}, {"apply", true}}));
        QCOMPARE(o.value("applied").toBool(), true);
        QCOMPARE(o.value("pairs").toArray().at(0).toObject().value("pad").toArray(), xy(100, 50));
        QCOMPARE(json(call("route_report", {{"path", chip}})).value("state").toString(), QStringLiteral("done"));

        // A new job: the keep-out and guides gone.
        QJsonArray fresh, freshPad;
        freshPad.append(xy(100, 50));
        fresh.append(QJsonObject{{"name", "h"}, {"start", xy(0, 50)}, {"pads", freshPad}});
        o = json(call("route_setup", {{"path", chip}, {"clear", true}, {"technology", technology()}, {"nets", fresh}, {"terminals", "none"}}));
        QCOMPARE(o.value("keep-outs").toInt(), 0);
        QCOMPARE(o.value("nets").toInt(), 1);
        QVERIFY(!o.contains("terminals"));
        QVERIFY(json(call("route_report", {{"path", chip}, {"what", "job"}})).value("job").toObject().value("nets").toArray().at(0).toObject().value("guide").isUndefined());

        // A run past its timeout: said to be running, then stopped. (Whether
        // it is still running after a second depends on the machine: either
        // answer is checked for what it should hold.)
        QJsonArray many;
        for (int i = 0; i < 24; ++i) {
            QJsonArray pad;
            pad.append(xy(120, -60 + 5 * ((i * 7) % 24)));
            many.append(QJsonObject{{"name", QStringLiteral("m%1").arg(i)}, {"start", xy(-20, -60 + 5 * i)}, {"pads", pad}});
        }
        QJsonObject fine = technology();
        fine.insert("grid", 0.25);
        call("route_setup", {{"path", chip}, {"clear", true}, {"technology", fine}, {"nets", many}, {"terminals", "none"}});
        o = json(call("route_run", {{"path", chip}, {"mode", "all"}, {"timeout", 1}}));
        if (o.value("state").toString() == QLatin1String("running")) {
            QVERIFY(o.value("passes so far").isArray());
            QVERIFY(json(call("route_report", {{"path", chip}, {"what", "passes"}})).value("passes").isArray());
            // (What happens while route_stop waits is the user's.)
            bool kept = false;
            QTimer::singleShot(0, this, [&kept] { kept = misc::ErrorCapture::active(); });
            o = json(call("route_stop", {{"path", chip}, {"timeout", 120}}));
            QVERIFY(!kept);
            QCOMPARE(o.value("ended").toBool(), true);
            QVERIFY(!o.value("stopped").toString().isEmpty());
        } else {
            QCOMPARE(o.value("state").toString(), QStringLiteral("done"));
        }
        // No finding is ever wrong, stopped or not: only nets not routed.
        o = json(call("route_report", {{"path", chip}, {"what", "findings"}, {"max", 5000}}));
        for (const QJsonValue& v : o.value("findings").toArray())
            QVERIFY2(v.toObject().value("kind").toString() == QLatin1String("unroutable"), qPrintable(v.toObject().value("text").toString()));
    }

    // Design rules and each net's vias through the tools: a class's via
    // array, a net's own via, a width rule keeping the signal off M2.
    void rulesAndViasThroughTheTools()
    {
        MainGuard guard(app);
        const QString chip = path("rules.gds");
        writeChip(chip);
        QJsonObject t = technology();
        QJsonArray vias = t.value("vias").toArray();
        vias.append(QJsonObject{{"name", "V1x2"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 1}, {"cuts", QJsonArray{2, 2}},
                                {"cut_spacing", 1}, {"enclosure", 1}, {"spacing", 2}});
        t.insert("vias", vias);
        QJsonArray classes = t.value("classes").toArray();
        QJsonObject power = classes[1].toObject();
        QJsonArray array;
        array.append("V1x2");
        power.insert("vias", array);
        classes[1] = power;
        t.insert("classes", classes);
        t.insert("rules", QJsonArray{QJsonObject{{"name", "M2.W.1"}, {"type", "width"}, {"layer", "M2"}, {"min", 3}},
                                     QJsonObject{{"name", "M1.S.1"}, {"type", "spacing"}, {"layer", "M1"}, {"min", 3}}});
        t.insert("costs", QJsonObject{{"via", 1}});   // (v crosses h, not round its end)
        // h a signal; v power, and w power asking for the single cut.
        QJsonArray nets, hPad, vPad, own;
        hPad.append(xy(100, 50));
        vPad.append(xy(50, 100));
        own.append("V1");
        nets.append(QJsonObject{{"name", "h"}, {"start", xy(0, 50)}, {"pads", hPad}});
        nets.append(QJsonObject{{"name", "v"}, {"class", "power"}, {"start", xy(50, 0)}, {"pads", vPad}, {"vias", own}});
        QJsonObject r = call("route_setup", {{"path", chip}, {"clear", true}, {"technology", t}, {"nets", nets}, {"terminals", "none"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QJsonObject o = json(call("route_report", {{"path", chip}, {"what", "job"}}));
        QCOMPARE(o.value("job").toObject().value("nets").toArray().at(1).toObject().value("vias").toArray(), own);
        QCOMPARE(o.value("technology read").toObject().value("rules").toArray().size(), 2);
        r = call("route_run", {{"path", chip}, {"mode", "all"}});
        QVERIFY2(json(r).value("clean").toBool(), qPrintable(text(r)));
        // h stays on M1 (a 2 µm line on M2 is under its width rule); v
        // crosses on M2 through its own single cuts, not its class's array.
        o = json(call("route_report", {{"path", chip}, {"what", "net"}, {"net", "h"}}));
        QVERIFY(!o.value("runs (metal, x0, y0, x1, y1)").toArray().isEmpty());
        for (const QJsonValue& run : o.value("runs (metal, x0, y0, x1, y1)").toArray()) QCOMPARE(run.toArray().at(0).toString(), QStringLiteral("M1"));
        o = json(call("route_report", {{"path", chip}, {"what", "net"}, {"net", "v"}}));
        QVERIFY(!o.value("vias (via, x, y)").toArray().isEmpty());
        for (const QJsonValue& via : o.value("vias (via, x, y)").toArray()) QCOMPARE(via.toArray().at(0).toString(), QStringLiteral("V1"));
        // A via the technology has not: refused by name.
        QJsonArray wrong, lost;
        wrong.append("V9");
        lost.append(QJsonObject{{"name", "v"}, {"class", "power"}, {"start", xy(50, 0)}, {"pads", vPad}, {"vias", wrong}});
        r = call("route_setup", {{"path", chip}, {"nets", lost}});
        QVERIFY2(failed(r) && text(r).contains("V9"), qPrintable(text(r)));
        // ... as a bad technology is: nothing kept, the job as it was.
        o = json(call("route_report", {{"path", chip}, {"what", "job"}}));
        QCOMPARE(o.value("job").toObject().value("nets").toArray().at(1).toObject().value("vias").toArray(), own);
        QCOMPARE(json(call("route_setup", {{"path", chip}, {"terminals", "none"}})).value("job changed").toBool(), false);
        // A net given and removed in one call: gone, and nothing read of it.
        QJsonArray passing;
        passing.append(QJsonObject{{"name", "x"}, {"class", "thick"}, {"start", xy(50, 0)}, {"pads", vPad}});
        r = call("route_setup", {{"path", chip}, {"nets", passing}, {"remove_nets", QJsonArray{"x"}}, {"terminals", "none"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        o = json(call("route_report", {{"path", chip}, {"what", "job"}}));
        QCOMPARE(o.value("job").toObject().value("nets").toArray().size(), 2);
        // So is a class it has not.
        QJsonArray stray;
        stray.append(QJsonObject{{"name", "x"}, {"class", "thick"}, {"start", xy(50, 0)}, {"pads", vPad}});
        r = call("route_setup", {{"path", chip}, {"nets", stray}});
        QVERIFY2(failed(r) && text(r).contains("thick"), qPrintable(text(r)));
        // A spacing rule on V1's cut layer finer than the array's own cuts:
        // it holds between vias, and setup says so.
        QJsonArray rules = t.value("rules").toArray();
        rules.append(QJsonObject{{"name", "V1.S.1"}, {"type", "spacing"}, {"layer", "V1"}, {"min", 3}});
        t.insert("rules", rules);
        r = call("route_setup", {{"path", chip}, {"technology", t}, {"terminals", "none"}});
        QVERIFY2(!failed(r) && text(r).contains("V1.S.1 (3 µm) holds between vias; V1x2's own cuts are 1 µm apart inside it"), qPrintable(text(r)));
        // The format tells of both.
        const QJsonObject f = json(call("route_report", {{"path", chip}, {"what", "format"}}));
        QVERIFY(f.value("technology").toObject().contains("rules"));
        QVERIFY(f.value("net").toObject().contains("vias"));
        QVERIFY(!f.value("example technology").toObject().value("rules").toArray().isEmpty());
    }

    // A net or a class named with a "%2": the next value went into its name -
    // the count of labels in a warning, the width in the panel's list.
    void aWidthByMetalThroughTheTools()
    {
        // A class 2 µm wide on M1 and 4 on M2: route_setup says so, and
        // that its via lands wider than the M1 line; route_report gives the
        // widths by metal and each run's.
        MainGuard guard(app);
        const QString chip = path("widths.gds");
        writeChip(chip);
        QJsonObject t = technology();
        t.insert("classes", QJsonArray{QJsonObject{{"name", "signal"}, {"width", QJsonObject{{"M1", 2}, {"M2", 4}}}}});
        QJsonArray nets, hPad, vPad;
        hPad.append(xy(100, 50));
        vPad.append(xy(50, 100));
        nets.append(QJsonObject{{"name", "h"}, {"start", xy(0, 50)}, {"pads", hPad}});
        nets.append(QJsonObject{{"name", "v"}, {"start", xy(50, 0)}, {"pads", vPad}});
        QJsonObject r = call("route_setup", {{"path", chip}, {"clear", true}, {"technology", t}, {"nets", nets}, {"terminals", "none"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(json(r).value("classes").toArray().first().toString(), QStringLiteral("signal M1 2 µm, M2 4 µm, 2 µm apart"));
        const QString notes = json(r).value("class notes").toArray().first().toString();
        QVERIFY2(notes.contains("signal's via V1 lands wider than its line on M1: 4 µm for 2 µm"), qPrintable(notes));
        r = call("route_run", {{"path", chip}, {"timeout", 120}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        for (const char* name : {"h", "v"}) {
            const QJsonObject n = json(call("route_report", {{"path", chip}, {"what", "net"}, {"net", name}}));
            QCOMPARE(n.value("status").toString(), QStringLiteral("routed"));
            QCOMPARE(n.value("width µm").toObject(), (QJsonObject{{"M1", 2}, {"M2", 4}}));
            const QJsonArray runs = n.value("runs (metal, x0, y0, x1, y1)").toArray(), widths = n.value("run widths µm").toArray();
            QVERIFY(!runs.isEmpty());
            QCOMPARE(widths.size(), runs.size());
            for (int i = 0; i < runs.size(); ++i) QCOMPARE(widths[i].toDouble(), runs[i].toArray().first().toString() == QLatin1String("M1") ? 2.0 : 4.0);
        }
    }

    void aNameWithAPercentIsSaidAsItIs()
    {
        MainGuard guard(app);
        const QString chip = path("percent.gds");
        writeChip(chip, false, true);
        QJsonArray pads;
        pads.append(QJsonObject{{"text", "P1"}});
        const QJsonArray nets{QJsonObject{{"name", "h%2"}, {"start", xy(0, 50)}, {"pads", pads}}};
        QJsonObject tech = technology();
        tech.insert("classes", QJsonArray{QJsonObject{{"name", "sig%2nal"}, {"width", 2}}, QJsonObject{{"name", "power"}, {"width", 4}}});
        const QJsonObject r = call("route_setup", {{"path", chip}, {"technology", tech}, {"nets", nets}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const QByteArray warnings = QJsonDocument(json(r).value("warnings").toArray()).toJson();
        QVERIFY2(warnings.contains("Net h%2: 2 labels read P1"), warnings.constData());
        {
            QFile t(path("percent.json"));
            QVERIFY(t.open(QIODevice::WriteOnly));
            t.write(QJsonDocument(tech).toJson());
        }
        LayoutDoc* doc = open(chip);
        QVERIFY(doc);
        doc->routeButton()->click();
        auto* panel = doc->routerPanel();
        QVERIFY(panel);
        QCOMPARE(panel->setTechnology("percent.json"), QString());
        QVERIFY(panel->netTable()->rowCount() >= 1);
        auto* classes = qobject_cast<QComboBox*>(panel->netTable()->cellWidget(0, 1));
        QVERIFY(classes);
        QCOMPARE(classes->itemText(0), QStringLiteral("sig%2nal (2 µm)"));
    }

    // The tab's Route panel: technology, nets clicked, a pen ring a
    // keep-out and a pen line a guide, a run shown, a failed net marked,
    // a finding gone to, committed.
    void theRoutePanelRoutesAndCommits()
    {
        MainGuard guard(app);
        const QString chip = path("panel.gds");
        writeChip(chip);
        {
            QFile t(path("tech.json"));
            QVERIFY(t.open(QIODevice::WriteOnly));
            t.write(QJsonDocument(technology()).toJson());
        }
        LayoutDoc* doc = open(chip);
        QVERIFY(doc);
        QVERIFY(doc->routeButton());
        QVERIFY(!doc->routerPanel());
        doc->routeButton()->click();
        auto* panel = doc->routerPanel();
        QVERIFY(panel);
        QVERIFY(panel->isVisible());
        QCOMPARE(panel->setTechnology("tech.json"), QString());
        // The field set through set_ui in the document's area, as Return
        // there: the panel takes the file (it goes by editingFinished, which
        // set_ui gave a document's field none of).
        QVERIFY(QFile::copy(path("tech.json"), path("tech2.json")));
        QString field;   // (as get_ui names it)
        const QJsonValue ui = json(call("get_ui", {{"area", "document"}}));
        for (const QJsonValue& c : ui.toObject().value("controls").toArray())
            if (c.toObject().value("value").toString() == QLatin1String("tech.json")) field = c.toObject().value("label").toString();
        QVERIFY2(!field.isEmpty(), QJsonDocument(ui.toObject()).toJson(QJsonDocument::Compact).left(3000).constData());
        const QJsonObject set = call("set_ui", {{"area", "document"}, {"set", QJsonArray{QJsonObject{{"control", field}, {"value", "tech2.json"}}}}});
        QVERIFY2(!failed(set), qPrintable(text(set)));
        QCOMPARE(panel->session()->job.technologyFile, QStringLiteral("tech2.json"));
        QCOMPARE(panel->setTechnology("tech.json"), QString());

        // Two nets, clicked: contact then pad.
        panel->beginNet();
        QCOMPARE(doc->view()->mode(), LayoutView::Mode::PickPoint);
        panel->addPoint({0, 50});
        panel->addPoint({100, 50});
        panel->finishNet();
        QCOMPARE(doc->view()->mode(), LayoutView::Mode::Select);
        panel->beginNet();
        panel->addPoint({50, 0});
        panel->addPoint({50, 100});
        panel->finishNet();
        QCOMPARE(panel->netTable()->rowCount(), 2);
        QCOMPARE(panel->session()->job.nets.size(), 2);

        // The pen: a ring round the left of the obstacle, a line from net2's contact.
        qucs_s::markup::Stroke ring;
        ring.on = doc->view()->drawingPart();
        ring.width = 0.5;
        for (int k = 0; k <= 24; ++k) ring.points << QPointF(120 + 8 * std::cos(k * std::numbers::pi / 12), 80 + 8 * std::sin(k * std::numbers::pi / 12));
        doc->view()->addStroke(ring);
        qucs_s::markup::Stroke line;
        line.on = ring.on;
        line.width = 0.5;
        line.points = {QPointF(50, 0), QPointF(40, 30), QPointF(30, 60)};
        doc->view()->addStroke(line);
        const auto [keeps, guides] = panel->takeStrokes();
        QCOMPARE(keeps, 1);
        QCOMPARE(guides, 1);
        QCOMPARE(panel->keepOutList()->count(), 1);
        QCOMPARE(panel->session()->job.nets.at(1).guide.size() >= 2, true);

        // Run all: each pass shown, then the routes over the layout.
        QSignalSpy shown(panel, &qucs_s::routing::RouterPanel::runShown);
        QCOMPARE(panel->run("all"), QString());
        QVERIFY(panel->cancelButton()->isEnabled());
        QVERIFY(shown.wait(120000));
        QVERIFY2(panel->statusLabel()->text().contains("2 routed"), qPrintable(panel->statusLabel()->text()));
        QVERIFY2(panel->statusLabel()->text().contains("Clean"), qPrintable(panel->statusLabel()->text()));
        QCOMPARE(panel->netTable()->item(0, 3)->text(), QStringLiteral("routed"));
        int drawn = 0;
        for (const LayoutView::Overlay& ov : doc->view()->overlays()) drawn += ov.shapes.size();
        QVERIFY(drawn >= 4);
        QVERIFY(panel->commitButton()->isEnabled());

        // A net boxed in by a keep-out: failed, marked, a finding to go to.
        auto& job = panel->session()->job;
        qucs_s::router::JobKeepOut fence;
        fence.name = "fence";
        fence.letThrough = qucs_s::router::KeepOut::LetThrough::None;
        fence.outline = {{140, 40}, {160, 40}, {160, 60}, {140, 60}, {140, 42}, {142, 42}, {142, 58}, {158, 58}, {158, 42}, {140, 42}};
        job.keepOuts.append(fence);
        qucs_s::router::JobNet lost;
        lost.name = "lost";
        qucs_s::router::JobTerminal a, b;
        a.at = {150, 50};
        a.hasPoint = true;
        b.at = {0, 90};
        b.hasPoint = true;
        lost.terminals = {a, b};
        job.nets.append(lost);
        panel->session()->jobChanged();
        QCOMPARE(panel->run("changed"), QString());
        QVERIFY(shown.wait(120000));
        QCOMPARE(panel->session()->result().failed(), 1);
        QCOMPARE(panel->netTable()->item(2, 3)->text(), QStringLiteral("failed"));
        bool marked = false;
        for (const LayoutView::Overlay& ov : doc->view()->overlays())
            for (const auto& l : ov.labels) marked = marked || l.text.contains("lost failed");
        QVERIFY(marked);
        QVERIFY(panel->findingList()->topLevelItemCount() >= 1);
        QTreeWidgetItem* item = panel->findingList()->topLevelItem(0);
        QCOMPARE(item->text(0), QStringLiteral("unroutable"));
        panel->findingList()->setCurrentItem(item);
        emit panel->findingList()->itemClicked(item, 0);
        // The view shows where it was stopped.
        QVERIFY(panel->statusLabel()->text().contains("lost"));

        // Committed: refused with findings unless allowed; the copy read back.
        QVERIFY(!panel->commit(path("panel_routed.gds"), false).isEmpty());
        QCOMPARE(panel->commit(path("panel_routed.gds"), true), QString());
        QString error;
        auto back = read(path("panel_routed.gds"), &error);
        QVERIFY2(back, qPrintable(error));
        QVERIFY(back->cellIndex("ROUTES") >= 0);

        // Hidden: the overlay goes with it.
        doc->routeButton()->click();
        QVERIFY(!panel->isVisible());
        QVERIFY(doc->view()->overlays().isEmpty());
    }

    // The tab closed with its Route panel up and a net being clicked: the
    // panel goes while its document is still a LayoutDoc, view and all. (Left
    // to ~QWidget's children it went after ~LayoutDoc, and its destructor
    // reached the view through what was no longer a LayoutDoc: UBSan's
    // downcast on Linux, nothing seen on macOS. The cast below fails there on
    // every platform.)
    // route_assign_pads took its pads and 'fixed' as given: 1e300 µm made
    // the router's units out of a double's range, and with 'apply' the job
    // kept a pad its own file then refused. Pads are held to what a job's
    // coordinates may be.
    void padsAreAssignedOnlyWithinRange()
    {
        MainGuard guard(app);
        const QString chip = path("assign.gds");
        writeChip(chip);
        QJsonArray nets, pad;
        pad.append(xy(100, 50));
        nets.append(QJsonObject{{"name", "h"}, {"start", xy(0, 50)}, {"pads", pad}});
        QJsonObject r = call("route_setup", {{"path", chip}, {"technology", technology()}, {"nets", nets}, {"terminals", "none"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        for (const QJsonArray& at : {xy(1e300, 0), xy(0, -2e7), QJsonArray{"a", 0}}) {
            QJsonArray pads;
            pads.append(at);
            r = call("route_assign_pads", {{"path", chip}, {"pads", pads}, {"apply", true}});
            QVERIFY2(failed(r), qPrintable(text(r)));
            r = call("route_assign_pads", {{"path", chip}, {"fixed", QJsonObject{{"h", at}}}, {"apply", true}});
            QVERIFY2(failed(r), qPrintable(text(r)));
        }
        // Two nets given one pad by 'fixed': refused, not the second passed
        // over unsaid.
        {
            QJsonArray two, padH, padV;
            padH.append(xy(100, 50));
            padV.append(xy(50, 100));
            two.append(QJsonObject{{"name", "h"}, {"start", xy(0, 50)}, {"pads", padH}});
            two.append(QJsonObject{{"name", "v"}, {"start", xy(50, 0)}, {"pads", padV}});
            r = call("route_setup", {{"path", chip}, {"technology", technology()}, {"nets", two}, {"terminals", "none"}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            r = call("route_assign_pads", {{"path", chip}, {"fixed", QJsonObject{{"h", xy(100, 50)}, {"v", xy(100, 50)}}}, {"apply", true}});
            QVERIFY(failed(r));
            QVERIFY2(text(r).contains("the same pad"), qPrintable(text(r)));
            r = call("route_setup", {{"path", chip}, {"technology", technology()}, {"nets", nets}, {"terminals", "none"}, {"clear", true}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
        }
        // The job as it was: its pad, and read again from its file.
        r = call("route_report", {{"path", chip}, {"what", "job"}});
        const QJsonObject job = json(r).value("job").toObject();
        QCOMPARE(job.value("nets").toArray().at(0).toObject().value("pads").toArray().at(0).toObject().value("at").toArray(), xy(100, 50));
        QVERIFY2(!failed(call("route_run", {{"path", chip}, {"timeout", 60}})), "the job runs");
    }

    void diagonalsThroughTheTools()
    {
        // M1 taking 45° runs: route_setup reads it back with its costs, a net
        // from (50, 100) to (100, 50) runs one diagonal, route_report says
        // its headings and turns and how many nets use 45°, and the commit
        // writes the octagon pen's shapes - every edge at 0°, 45° or 90°.
        MainGuard guard(app);
        const QString chip = path("diagonal.gds");
        writeChip(chip);
        QJsonObject tech = technology();
        QJsonArray ms = tech.value("metals").toArray();
        QJsonObject m1 = ms.at(0).toObject();
        m1.insert("direction", "any");
        m1.insert("diagonals", true);
        ms[0] = m1;
        tech.insert("metals", ms);
        tech.insert("costs", QJsonObject{{"bend", 2}, {"bend45", 0.5}, {"diagonal", 1}});
        QJsonArray nets, pad;
        pad.append(xy(100, 50));
        nets.append(QJsonObject{{"name", "d"}, {"start", xy(50, 100)}, {"pads", pad}});
        QJsonObject r = call("route_setup", {{"path", chip}, {"technology", tech}, {"nets", nets}, {"terminals", "none"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        // Said before a run: which metals take 45°, and what it costs.
        QCOMPARE(json(r).value("metals").toArray(), (QJsonArray{"M1 1/0 (45°)", "M2 2/0 (v)"}));
        QCOMPARE(json(r).value("costs").toString(), QStringLiteral("bend 2, via 10, wrong_way 2, bend45 0.5, diagonal 1; min_diagonal 1 µm"));
        // Given no bend45, a quarter of a bend: what the run takes for it.
        QJsonObject none = tech;
        none.insert("costs", QJsonObject{{"bend", 3}});
        r = call("route_setup", {{"path", chip}, {"technology", none}, {"nets", nets}, {"terminals", "none"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY2(json(r).value("costs").toString().contains(QLatin1String("bend45 0.75, ")), qPrintable(json(r).value("costs").toString()));
        r = call("route_setup", {{"path", chip}, {"technology", tech}, {"nets", nets}, {"terminals", "none"}});
        // The pairing's distance is along x and y, or where asked such a
        // line's: 50 at 45°.
        QJsonObject paired = json(call("route_assign_pads", {{"path", chip}}));
        QCOMPARE(paired.value("distance before µm").toDouble(), 100.0);
        QCOMPARE(paired.value("distance is").toString(), QStringLiteral("along x and y"));
        paired = json(call("route_assign_pads", {{"path", chip}, {"distance", "45"}}));
        QCOMPARE(paired.value("distance before µm").toDouble(), 70.711);
        QCOMPARE(paired.value("distance after µm").toDouble(), 70.711);
        QVERIFY(paired.value("distance is").toString().contains("45°"));
        // Two nets paired by it: the pads the other way round from x + y's.
        const QString two = path("paired.gds");
        writeChip(two);
        QJsonArray pairNets, padOfA, padOfB;
        padOfA.append(xy(90, 80));
        padOfB.append(xy(80, 30));
        pairNets.append(QJsonObject{{"name", "a"}, {"start", xy(90, 0)}, {"pads", padOfA}});
        pairNets.append(QJsonObject{{"name", "b"}, {"start", xy(20, 0)}, {"pads", padOfB}});
        QVERIFY(!failed(call("route_setup", {{"path", two}, {"technology", tech}, {"nets", pairNets}, {"terminals", "none"}})));
        QJsonArray pairs = json(call("route_assign_pads", {{"path", two}})).value("pairs").toArray();
        QCOMPARE(pairs.size(), 2);
        QCOMPARE(pairs.at(0).toObject().value("pad").toArray(), xy(90, 80));
        pairs = json(call("route_assign_pads", {{"path", two}, {"distance", "45"}})).value("pairs").toArray();
        QCOMPARE(pairs.size(), 2);
        QCOMPARE(pairs.at(0).toObject().value("pad").toArray(), xy(80, 30));
        const QJsonObject techRead = json(call("route_report", {{"path", chip}, {"what", "job"}})).value("technology read").toObject();
        QCOMPARE(techRead.value("metals").toArray().at(0).toObject().value("diagonals").toBool(), true);
        QCOMPARE(techRead.value("costs").toObject().value("bend45").toDouble(), 0.5);
        QVERIFY(techRead.contains("min_diagonal"));
        r = call("route_run", {{"path", chip}, {"timeout", 120}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QJsonObject o = json(r);
        QCOMPARE(o.value("routed").toInt(), 1);
        QCOMPARE(o.value("clean").toBool(), true);
        QCOMPARE(o.value("nets with 45° runs").toString(), QStringLiteral("1 of 1"));
        o = json(call("route_report", {{"path", chip}, {"what", "net"}, {"net", "d"}}));
        QVERIFY2(o.value("run headings (h, v, d+, d-)").toArray().contains(QStringLiteral("d-")), qPrintable(text(call("route_report", {{"path", chip}, {"what", "net"}, {"net", "d"}}))));
        QVERIFY(o.contains("bends at 45°") && o.contains("bends at 90°"));
        // Findings of a 45° run under min_diagonal asked for by their kind,
        // offered as one by the tool's schema (a client keeping to it, and
        // the dock's form, offer only what it lists).
        r = call("route_report", {{"path", chip}, {"what", "findings"}, {"kind", "diagonal"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QStringList kinds;
        for (const QJsonValue& v : control->tools())
            if (v.toObject().value("name").toString() == QLatin1String("route_report"))
                for (const QJsonValue& k : v.toObject().value("inputSchema").toObject().value("properties").toObject().value("kind").toObject().value("enum").toArray())
                    kinds << k.toString();
        QVERIFY2(kinds.contains(QStringLiteral("diagonal")), qPrintable(kinds.join(QLatin1Char(' '))));
        QVERIFY2(std::abs(o.value("length µm").toDouble() - 50 * std::sqrt(2.0)) < 2, qPrintable(QString::number(o.value("length µm").toDouble())));
        r = call("route_commit", {{"path", chip}, {"save_as", "diagonal_routed.gds"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QString error;
        const auto back = read(path("diagonal_routed.gds"), &error);
        QVERIFY2(back, qPrintable(error));
        const int cell = back->cellIndex("ROUTES");
        QVERIFY(cell >= 0);
        bool octagonal = false;
        const auto& routes = back->cells.at(cell);
        for (const auto& shape : routes.shapes) {
            octagonal = octagonal || shape.count > 5;
            for (quint32 i = 0; i + 1 < shape.count; ++i) {
                const QPointF u = routes.points.at(shape.first + i), w = routes.points.at(shape.first + i + 1);
                const double dx = std::abs(w.x() - u.x()), dy = std::abs(w.y() - u.y());
                QVERIFY2(dx < 1e-6 || dy < 1e-6 || std::abs(dx - dy) < 1e-6, qPrintable(QStringLiteral("an edge %1 by %2").arg(dx).arg(dy)));
            }
        }
        QVERIFY(octagonal);
    }

    void thePanelGoesBeforeItsDocument()
    {
        MainGuard guard(app);
        const QString chip = path("closed.gds");
        writeChip(chip);
        LayoutDoc* doc = open(chip);
        QVERIFY(doc);
        doc->routeButton()->click();
        auto* panel = doc->routerPanel();
        QVERIFY(panel);
        panel->beginNet();
        QCOMPARE(doc->view()->mode(), LayoutView::Mode::PickPoint);
        QObject* const whole = doc;
        bool wasLayoutDoc = false, viewThere = false, gone = false;
        connect(panel, &QObject::destroyed, this, [&] {
            gone = true;
            auto* d = qobject_cast<LayoutDoc*>(whole);
            wasLayoutDoc = d != nullptr;
            viewThere = d != nullptr && d->view() != nullptr;
        });
        QSignalSpy docGone(doc, &QObject::destroyed);
        app->slotFileClose(app->DocumentTab->indexOf(doc));   // (its tab's close button)
        QTRY_COMPARE(docGone.count(), 1);
        QVERIFY(gone);
        QVERIFY(wasLayoutDoc);
        QVERIFY(viewThere);
    }

    // Pictures of the panel, where QUCS_ROUTER_PICTURES
    // names a folder (run on the display: QT_QPA_PLATFORM=cocoa). A small
    // chip: three two-metal capacitors, twelve pads, a pen ring made a
    // keep-out, one net with nowhere to go.
    void pictures()
    {
        const QString out = qEnvironmentVariable("QUCS_ROUTER_PICTURES");
        if (out.isEmpty()) QSKIP("QUCS_ROUTER_PICTURES=<folder> to make them");
        MainGuard guard(app);
        const QString chip = path("demo.gds");
        {
            gdstk::Library lib = {};
            lib.init("DEMO", 1e-6, 1e-9);
            auto* top = static_cast<gdstk::Cell*>(gdstk::allocate_clear(sizeof(gdstk::Cell)));
            top->init("TOP");
            const auto rect = [&](double x0, double y0, double x1, double y1, uint32_t layer) {
                auto* p = static_cast<gdstk::Polygon*>(gdstk::allocate_clear(sizeof(gdstk::Polygon)));
                *p = gdstk::rectangle(gdstk::Vec2{x0, y0}, gdstk::Vec2{x1, y1}, gdstk::make_tag(layer, 0));
                top->polygon_array.append(p);
            };
            for (int c = 0; c < 3; ++c) {
                const double x0 = 120 + c * 160, y0 = 140;
                for (int k = 0; k < 9; ++k) {   // the buses' rows of cuts
                    rect(x0 + 2, y0 + 6 + k * 11, x0 + 6, y0 + 10 + k * 11, 3);
                    rect(x0 + 94, y0 + 6 + k * 11, x0 + 98, y0 + 10 + k * 11, 3);
                }
                for (uint32_t m : {1u, 2u}) {
                    rect(x0, y0, x0 + 8, y0 + 100, m);
                    rect(x0 + 92, y0, x0 + 100, y0 + 100, m);
                    for (int f = 0; f < 6; ++f) {
                        rect(x0 + 8, y0 + 4 + f * 16, x0 + 90, y0 + 8 + f * 16, m);
                        rect(x0 + 10, y0 + 12 + f * 16, x0 + 92, y0 + 16 + f * 16, m);
                    }
                }
            }
            for (int i = 0; i < 6; ++i) {
                rect(80 + i * 90 - 20, 0, 80 + i * 90 + 20, 40, 2);
                rect(80 + i * 90 - 20, 340, 80 + i * 90 + 20, 380, 2);
            }
            rect(300, 60, 340, 100, 30);   // an etched area
            lib.cell_array.append(top);
            lib.write_gds(QFile::encodeName(chip).constData(), 0, nullptr);
            lib.free_all();
            QFile t(path("demo_tech.json"));
            QVERIFY(t.open(QIODevice::WriteOnly));
            QJsonObject tech = technology();
            tech.insert("grid", 2);
            tech.insert("classes", QJsonArray{QJsonObject{{"name", "signal"}, {"width", 6}}, QJsonObject{{"name", "power"}, {"width", 10}}});
            tech.insert("vias", QJsonArray{QJsonObject{{"name", "V1"}, {"layer", "3/0"}, {"between", QJsonArray{"M1", "M2"}}, {"size", 4}, {"enclosure", 1}, {"spacing", 4}}});
            tech.insert("spacing", QJsonObject{{"same_layer", 4}, {"to_metal", 4}, {"to_terminal", 6}});
            t.write(QJsonDocument(tech).toJson());
        }
        LayoutDoc* doc = open(chip);
        QVERIFY(doc);
        doc->showRouting();
        auto* panel = doc->routerPanel();
        QCOMPARE(panel->setTechnology("demo_tech.json"), QString());
        auto& job = panel->session()->job;
        const auto net = [&](const QString& name, QPointF a, QPointF b, const QString& cls = QString()) {
            qucs_s::router::JobNet n;
            n.name = name;
            n.netClass = cls;
            qucs_s::router::JobTerminal s, t;
            s.at = a;
            s.hasPoint = true;
            t.at = b;
            t.hasPoint = true;
            n.terminals = {s, t};
            job.nets.append(n);
        };
        for (int c = 0; c < 3; ++c) {
            const double x0 = 120 + c * 160;
            net(QStringLiteral("c%1a").arg(c), {x0 + 4, 190}, {80.0 + (2 * c) * 90, c == 1 ? 360.0 : 20.0});
            net(QStringLiteral("c%1b").arg(c), {x0 + 96, 190}, {80.0 + (2 * c + 1) * 90, c == 1 ? 20.0 : 360.0}, c == 2 ? QStringLiteral("power") : QString());
        }
        net("lost", {320, 80}, {440, 360});   // its start in the etched area
        panel->session()->jobChanged();
        qucs_s::markup::Stroke ring;
        ring.on = doc->view()->drawingPart();
        ring.width = 1;
        ring.color = QColor(220, 30, 30);
        for (int k = 0; k <= 30; ++k) ring.points << QPointF(170 + 70 * std::cos(k * std::numbers::pi / 15), 300 + 22 * std::sin(k * std::numbers::pi / 15));
        doc->view()->addStroke(ring);
        panel->takeStrokes();
        QSignalSpy shown(panel, &qucs_s::routing::RouterPanel::runShown);
        QCOMPARE(panel->run("all"), QString());
        QVERIFY(shown.wait(120000));
        doc->view()->fit();
        QTest::qWait(300);
        QDir().mkpath(out);
        QVERIFY(doc->grab().save(out + "/route-panel.png"));
        if (panel->findingList()->topLevelItemCount() > 0) {
            QTreeWidgetItem* item = panel->findingList()->topLevelItem(0);
            panel->findingList()->setCurrentItem(item);
            emit panel->findingList()->itemClicked(item, 0);
            QTest::qWait(300);
            QVERIFY(doc->grab().save(out + "/route-finding.png"));
        }
    }

    // qucs-s --mcp-server: route_setup, route_run and route_report over
    // stdio, with no window on screen.
    void theToolsServeOverStdio()
    {
        const QString program = QStringLiteral(QUCS_BINARY);
        if (!QFileInfo(program).isExecutable()) QSKIP("qucs-s is not built next to the tests");
        QTemporaryDir home;
        const QString chip = home.filePath("stdio.gds");
        writeChip(chip);
        QProcess p;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("QUCS_CLAUDE", "/nonexistent/claude");
        env.insert("QUCS_NO_SHELL_ENV", "1");
        env.insert("QUCS_SETTINGS_DIR", home.filePath("settings"));
        env.insert("HOME", home.path());
        p.setProcessEnvironment(env);
        p.start(program, {"--mcp-server", "--workspace", home.path()});
        QVERIFY(p.waitForStarted(10000));
        QJsonArray nets, pads1, pads2;
        pads1.append(xy(100, 50));
        pads2.append(xy(50, 100));
        nets.append(QJsonObject{{"name", "h"}, {"start", xy(0, 50)}, {"pads", pads1}});
        nets.append(QJsonObject{{"name", "v"}, {"start", xy(50, 0)}, {"pads", pads2}});
        const QList<QJsonObject> messages{
            {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"}, {"params", QJsonObject{{"protocolVersion", "2025-06-18"}, {"capabilities", QJsonObject()}}}},
            {{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}},
            {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}},
            {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "tools/call"},
             {"params", QJsonObject{{"name", "route_setup"}, {"arguments", QJsonObject{{"path", chip}, {"technology", technology()}, {"nets", nets}}}}}},
            {{"jsonrpc", "2.0"}, {"id", 4}, {"method", "tools/call"}, {"params", QJsonObject{{"name", "route_run"}, {"arguments", QJsonObject{{"path", chip}}}}}},
            {{"jsonrpc", "2.0"}, {"id", 5}, {"method", "tools/call"},
             {"params", QJsonObject{{"name", "route_commit"}, {"arguments", QJsonObject{{"path", chip}, {"save_as", "stdio_routed.gds"}}}}}}};
        QHash<int, QJsonObject> answers;
        for (const QJsonObject& m : messages) {
            p.write(QJsonDocument(m).toJson(QJsonDocument::Compact) + '\n');
            if (!m.contains("id")) continue;
            const int id = m.value("id").toInt();
            QElapsedTimer t;
            t.start();
            while (!answers.contains(id) && t.elapsed() < 120000) {
                p.waitForReadyRead(200);
                while (p.canReadLine()) {
                    const QJsonObject a = QJsonDocument::fromJson(p.readLine()).object();
                    if (a.contains("id")) answers.insert(a.value("id").toInt(), a);
                }
            }
            QVERIFY2(answers.contains(id), qPrintable(QStringLiteral("no answer to %1; stderr: %2").arg(id).arg(QString::fromUtf8(p.readAllStandardError()).right(800))));
        }
        p.closeWriteChannel();
        p.waitForFinished(20000);
        if (p.state() != QProcess::NotRunning) p.kill();
        QStringList listed;
        for (const QJsonValue& t : answers.value(2).value("result").toObject().value("tools").toArray()) listed << t.toObject().value("name").toString();
        for (const char* name : {"route_setup", "route_run", "route_report", "route_commit", "route_stop", "route_assign_pads"}) QVERIFY2(listed.contains(name), name);
        const auto structured = [&](int id) { return answers.value(id).value("result").toObject().value("structuredContent").toObject(); };
        const QJsonObject setup = structured(3);
        QVERIFY2(setup.value("terminals").toArray().size() == 4, qPrintable(QJsonDocument(answers.value(3)).toJson()));
        const QJsonObject run = structured(4);
        QVERIFY2(run.value("routed").toInt() == 2 && run.value("clean").toBool(), qPrintable(QJsonDocument(answers.value(4)).toJson()));
        QVERIFY2(structured(5).value("polygons").toInt() > 0, qPrintable(QJsonDocument(answers.value(5)).toJson()));
        QVERIFY(QFileInfo::exists(home.filePath("stdio_routed.gds")));
    }
};

QTEST_MAIN(TestLayoutRouting)
#include "test_layout_routing.moc"
