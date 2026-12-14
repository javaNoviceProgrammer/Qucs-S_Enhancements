// A data display's page: its markers through its data read again by the
// toolbar's button, and what a pen's stroke on its diagrams is read as.
#include <QtTest>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QToolButton>

#include <cmath>

#include "config.h"
#include "datadisplay.h"
#include "dataset.h"
#include "diagrams/diagram.h"
#include "diagrams/graph.h"
#include "diagrams/marker.h"
#include "isolated_settings.h"
#include "main.h"
#include "misc.h"
#include "module.h"
#include "qucs.h"
#include "qucscontrol.h"
#include "schematic.h"
#include "extsimkernels/spicecompat.h"

class TestDplPage : public QObject
{
    Q_OBJECT
    QTemporaryDir dir;
    QucsApp* app = nullptr;
    QucsControl* control = nullptr;

    QJsonObject call(const QString& tool, const QJsonObject& args = {})
    {
        QJsonObject answer;
        bool done = false;
        control->callToolFor(7, tool, args, [&](const QJsonObject& r) {
            answer = r;
            done = true;
        });
        QElapsedTimer t;
        t.start();
        while (!done && t.elapsed() < 30000) QTest::qWait(5);
        return answer;
    }
    QString write(const QString& name, const QByteArray& text)
    {
        QFile f(dir.filePath("workspace/" + name));
        if (!f.open(QIODevice::WriteOnly)) return {};
        f.write(text);
        return f.fileName();
    }
    // y = x² and z = -10 x over x = 0, 0.25, ... (n samples); with \a w,
    // w over x and p as well.
    static QByteArray dataset(int n, bool withW = true)
    {
        QByteArray s = "<Qucs Dataset " PACKAGE_VERSION ">\n<indep x " + QByteArray::number(n) + ">\n";
        for (int k = 0; k < n; ++k) s += QByteArray::number(k * 0.25) + "\n";
        s += "</indep>\n<dep y x>\n";
        for (int k = 0; k < n; ++k) s += QByteArray::number(k * 0.25 * k * 0.25) + "\n";
        s += "</dep>\n<dep z x>\n";
        for (int k = 0; k < n; ++k) s += QByteArray::number(-2.5 * k) + "\n";
        s += "</dep>\n";
        if (withW) {
            s += "<indep p 3>\n0\n1\n2\n</indep>\n<dep w x p>\n";
            for (int j = 0; j < 3; ++j)
                for (int k = 0; k < n; ++k) s += QByteArray::number(std::sin(k * 0.2) * (j + 1)) + "\n";
            s += "</dep>\n";
        }
        return s;
    }
    static QByteArray emptyPage(const QString& data)
    {
        return ("<Qucs Schematic " PACKAGE_VERSION ">\n<Properties>\n  <DataSet=" + data + ">\n</Properties>\n"
                "<Symbol>\n</Symbol>\n<Components>\n</Components>\n<Wires>\n</Wires>\n<Diagrams>\n</Diagrams>\n<Paintings>\n</Paintings>\n")
            .toUtf8();
    }
    // A line drawn with the pen from \a from through \a to, read.
    QJsonObject line(const QString& file, QPointF from, QPointF to)
    {
        QJsonArray through;
        for (int k = 1; k <= 10; ++k) through.append(QJsonArray{from.x() + (to.x() - from.x()) * k / 10, from.y() + (to.y() - from.y()) * k / 10});
        const QJsonObject r = call("send_input", {{"target", "canvas"}, {"path", file}, {"click", QJsonArray{from.x(), from.y()}}, {"drag_through", through}});
        const QJsonObject text = QJsonDocument::fromJson(r.value("content").toArray().at(0).toObject().value("text").toString().toUtf8()).object();
        return text.value("drawn").toArray().at(0).toObject();
    }

private slots:
    void initTestCase()
    {
        QVERIFY(dir.isValid());
        useIsolatedSettings(dir.filePath("settings"));
        QucsSettings.firstRun = false;
        QucsSettings.NgspiceExecutable = QStandardPaths::findExecutable("false");
        QDir().mkpath(dir.filePath("workspace"));
        QucsSettings.qucsWorkspaceDir.setPath(dir.filePath("workspace"));
        QucsSettings.QucsWorkDir.setPath(dir.filePath("workspace"));
        QucsVersion = VersionTriplet(PACKAGE_VERSION);
        Module::registerModules();
        app = new QucsApp(false);
        QucsMain = app;
        app->resize(1200, 800);
        app->show();
        control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        // (The traces named as the plain datasets written here name them.)
        QucsSettings.DefaultSimulator = spicecompat::simQucsator;
    }

    // A marker read again with data that is shorter for a while - a
    // shorter run, a dataset caught half written - is on its last sample
    // meanwhile, and back where it was put with the data back: it was
    // moved there for good, and saved so. Also a marker of a sweep over
    // two variables, and one whose variable is gone for a while.
    void aMarkerKeepsItsPlaceThroughShorterData()
    {
        write("m.dat", dataset(41));
        const QString file = write("m.dpl", emptyPage("m.dat"));
        QVERIFY(app->gotoPage(file, false, false));
        QVERIFY(!call("add_diagram", {{"path", file}, {"traces", QJsonArray{"y", "w"}}}).value("isError").toBool());
        QVERIFY(!call("add_marker", {{"path", file}, {"diagram", 1}, {"trace", "y"}, {"at", 9.5}}).value("isError").toBool());
        QVERIFY(!call("add_marker", {{"path", file}, {"diagram", 1}, {"trace", "w"}, {"at", 9.0}}).value("isError").toBool());
        Schematic* page = app->currentSchematic();
        QVERIFY(page != nullptr && page->a_DocDiags.size() == 1);
        const Diagram* d = page->a_DocDiags.front();
        QCOMPARE(d->Graphs.size(), 2);
        Marker* my = d->Graphs.at(0)->Markers.value(0);
        Marker* mw = d->Graphs.at(1)->Markers.value(0);
        QVERIFY(my != nullptr && mw != nullptr);
        QCOMPARE(my->varPos().front(), 9.5);
        QCOMPARE(mw->varPos().front(), 9.0);
        auto* reload = page->pageBar()->reloadButton();

        // Five samples, to x = 1: on the last.
        write("m.dat", dataset(5));
        reload->click();
        QCOMPARE(my->varPos().front(), 1.0);
        QVERIFY2(my->Text.contains("1.000"), qPrintable(my->Text));
        QCOMPARE(mw->varPos().front(), 1.0);
        // Its text says it is on the nearest sample, not where it was put.
        QVERIFY2(my->Text.contains("(nearest: put at x 9.500, beyond the data)"), qPrintable(my->Text));
        QVERIFY2(mw->Text.contains("(nearest: put at x 9.000, beyond the data)"), qPrintable(mw->Text));
        // Saved where it was put.
        QVERIFY2(my->save().startsWith("<Mkr 9.5 "), qPrintable(my->save()));
        // w gone for a while.
        write("m.dat", dataset(5, false));
        reload->click();
        QVERIFY(mw->Text.contains("invalid"));
        // All of it back: both where they were put.
        write("m.dat", dataset(41));
        reload->click();
        QCOMPARE(my->varPos().front(), 9.5);
        QVERIFY2(my->Text.contains("9.500") && my->Text.contains("90.250") && !my->Text.contains("nearest"), qPrintable(my->Text));
        QVERIFY2(!mw->Text.contains("nearest"), qPrintable(mw->Text));
        QCOMPARE(mw->varPos().front(), 9.0);
        QCOMPARE(mw->varPos().size(), size_t(2));

        // Moved by the user (a step to the right): put there - the next
        // short reload and back keep the new place.
        QVERIFY(my->moveLeftRight(false));
        QCOMPARE(my->varPos().front(), 9.75);
        write("m.dat", dataset(5));
        reload->click();
        write("m.dat", dataset(41));
        reload->click();
        QCOMPARE(my->varPos().front(), 9.75);
        // Given a place between two samples, inside the data: on the
        // nearest, as ever, and not said to be beyond it.
        my->setPos(9.3);
        my->createText();
        QCOMPARE(my->varPos().front(), 9.25);
        QVERIFY2(!my->Text.contains("nearest"), qPrintable(my->Text));
        page->setChanged(false);
        call("close_document", {{"path", file}, {"unsaved", "discard"}});
    }

    // A stroke across a stacked diagram's panes: the y values of each pane
    // it crosses, each on that pane's axis - one span of both panes' values
    // (x² in one, -10 x in the other) said nothing. In one pane, as before.
    void aStrokeAcrossStackedPanesReadsEachPane()
    {
        write("s.dat", dataset(41, false));
        const QString file = write("s.dpl", emptyPage("s.dat"));
        QVERIFY(app->gotoPage(file, false, false));
        const QJsonObject added = call("add_diagram", {{"path", file}, {"type", "stacked"}, {"x", 100}, {"y", 500}, {"width", 400}, {"height", 300},
                                                       {"traces", QJsonArray{QJsonObject{{"variable", "y"}, {"pane", 1}},
                                                                             QJsonObject{{"variable", "z"}, {"pane", 2}}}}});
        QVERIFY2(!added.value("isError").toBool(), qPrintable(QJsonDocument(added).toJson()));
        Schematic* page = app->currentSchematic();
        page->setPenActive(true);
        const Diagram* d = page->a_DocDiags.front();
        const double mid = d->cx + d->x2 / 2.0;
        // Top to bottom, inside the plot.
        QJsonObject stroke = line(file, QPointF(mid, d->cy - d->y2 + 5), QPointF(mid, d->cy - 5));
        QJsonObject in = stroke.value("in diagrams").toArray().at(0).toObject();
        QVERIFY2(!in.contains("y") && in.value("panes").toArray().size() == 2, qPrintable(QJsonDocument(in).toJson()));
        const QJsonArray top = in.value("panes").toArray().at(0).toObject().value("y").toArray();
        const QJsonArray bottom = in.value("panes").toArray().at(1).toObject().value("y").toArray();
        QCOMPARE(in.value("panes").toArray().at(0).toObject().value("pane").toInt(), 1);
        // (Each axis a little beyond its data: x² from 0 to 100, -10 x from -100 to 0.)
        QVERIFY2(top.size() == 2 && top.at(0).toDouble() > -30 && top.at(1).toDouble() > 50, qPrintable(QJsonDocument(in).toJson()));
        QVERIFY2(bottom.size() == 2 && bottom.at(0).toDouble() < -50 && bottom.at(1).toDouble() < 30, qPrintable(QJsonDocument(in).toJson()));
        QVERIFY2(qucs_s::datadisplay::sentencesOf(QJsonArray{stroke}).contains(" in pane 1, y "), qPrintable(qucs_s::datadisplay::sentencesOf(QJsonArray{stroke})));
        // Within the top pane: one y, and its pane.
        stroke = line(file, QPointF(d->cx + 20, d->cy - d->y2 + 40), QPointF(d->cx + 110, d->cy - d->y2 + 60));   // (away from the first: not its arrowhead)
        in = stroke.value("in diagrams").toArray().at(0).toObject();
        QVERIFY2(in.contains("y") && !in.contains("panes") && in.value("pane").toInt() == 1, qPrintable(QJsonDocument(in).toJson()));
        page->setPenActive(false);
        page->setChanged(false);
        call("close_document", {{"path", file}, {"unsaved", "discard"}});
    }

    // A data display saved under another name, or renamed, still shows the
    // data it showed: it was pointed at a dataset of its new name (none),
    // its traces empty from the next reload on, and so saved. A schematic
    // saved so is pointed at its new name's, which its next run writes.
    void aDataDisplaySavedAsKeepsItsData()
    {
        write("data.dat", dataset(41, false));
        QByteArray text = emptyPage("data.dat");
        text.replace("<Diagrams>\n", "<Diagrams>\n  <Rect 100 400 300 200 3 #c0c0c0 1 00 1 0 1 1 1 0 1 1 1 0 1 1 315 0 225 1 0 0 0 -1 \"\" \"\" \"\">\n"
                                     "    <\"y\" #0000ff 2 3 0 0 0>\n  </Rect>\n");
        const QString file = write("view.dpl", text);
        QVERIFY(app->gotoPage(file, false, false));
        Schematic* page = app->currentSchematic();
        QVERIFY(page != nullptr);
        QCOMPARE(page->getDataSet(), QStringLiteral("data.dat"));
        const QString display = page->getDataDisplay();
        const auto drawn = [page] {
            const Graph* g = page->a_DocDiags.front()->Graphs.front();
            return g->cPointsY != nullptr && g->axis(0) != nullptr ? int(g->axis(0)->count) : 0;
        };
        QCOMPARE(drawn(), 41);
        QVERIFY(app->saveDocumentAs(page, dir.filePath("workspace/view_copy.dpl")));
        QCOMPARE(page->getDataSet(), QStringLiteral("data.dat"));
        QCOMPARE(page->getDataDisplay(), display);
        page->pageBar()->reloadButton()->click();
        QCOMPARE(drawn(), 41);
        // Renamed in the file tree.
        QVERIFY(QFile::rename(dir.filePath("workspace/view_copy.dpl"), dir.filePath("workspace/plots.dpl")));
        app->documentsMoved({dir.filePath("workspace/view_copy.dpl")}, {dir.filePath("workspace/plots.dpl")});
        QCOMPARE(page->getDataSet(), QStringLiteral("data.dat"));
        page->setChanged(false);
        call("close_document", {{"path", dir.filePath("workspace/plots.dpl")}, {"unsaved", "discard"}});
        // A schematic saved under another name: its new name's dataset.
        const QString sch = write("amp.sch", emptyPage("amp.dat"));
        QVERIFY(app->gotoPage(sch, false, false));
        Schematic* s = app->currentSchematic();
        QVERIFY(app->saveDocumentAs(s, dir.filePath("workspace/amp2.sch")));
        QCOMPARE(s->getDataSet(), QStringLiteral("amp2.dat"));
        QCOMPARE(s->getDataDisplay(), QStringLiteral("amp2.dpl"));
        s->setChanged(false);
        call("close_document", {{"path", dir.filePath("workspace/amp2.sch")}, {"unsaved", "discard"}});
    }

    // A span ending at an axis' zero reads 0 there, not the arithmetic's
    // -4.857e-17.
    void aSpanToZeroReadsZero()
    {
        write("n.dat", dataset(41, false));
        const QString file = write("n.dpl", emptyPage("n.dat"));
        QVERIFY(app->gotoPage(file, false, false));
        QVERIFY(!call("add_diagram", {{"path", file}, {"x", 100}, {"y", 500}, {"width", 300}, {"height", 200}, {"traces", QJsonArray{"y"}},
                                      {"x_axis", QJsonObject{{"auto", false}, {"from", -1}, {"to", 1}, {"step", 0.5}}},
                                      {"y_axis", QJsonObject{{"auto", false}, {"from", -1}, {"to", 1}, {"step", 0.5}}}})
                     .value("isError")
                     .toBool());
        Schematic* page = app->currentSchematic();
        page->setPenActive(true);
        const Diagram* d = page->a_DocDiags.front();
        const QJsonObject stroke = line(file, QPointF(d->cx - 20, d->cy + 20), QPointF(d->cx + d->x2 / 2.0, d->cy - d->y2 / 2.0));
        const QJsonObject in = stroke.value("in diagrams").toArray().at(0).toObject();
        const QJsonArray x = in.value("x").toArray(), y = in.value("y").toArray();
        QVERIFY2(x.size() == 2 && x.at(1).toDouble() == 0.0 && y.size() == 2 && y.at(1).toDouble() == 0.0, qPrintable(QJsonDocument(in).toJson()));
        page->setPenActive(false);
        page->setChanged(false);
        call("close_document", {{"path", file}, {"unsaved", "discard"}});
    }

    // A dataset caught half written, cut in the middle of a number: the
    // blocks above the cut line read, by the diagram and the tools - it
    // was not read at all (one cut at a line break was), and the tools
    // read the cut number as a value (1.2 of 1.25).
    void aDatasetCutMidNumberReadsItsBlocks()
    {
        // x and y whole, z cut in its fourth value (-7.5 as "-7.").
        QByteArray text = dataset(41, false);
        text.truncate(text.indexOf("<dep z x>\n") + int(strlen("<dep z x>\n0\n-2.5\n-5\n-7.")));
        QVERIFY(text.endsWith("-5\n-7."));
        write("cut.dat", text);
        QByteArray page = emptyPage("cut.dat");
        page.replace("<Diagrams>\n", "<Diagrams>\n  <Rect 100 400 300 200 3 #c0c0c0 1 00 1 0 1 1 1 0 1 1 1 0 1 1 315 0 225 1 0 0 0 -1 \"\" \"\" \"\">\n"
                                     "    <\"y\" #0000ff 2 3 0 0 0>\n    <\"z\" #ff0000 2 3 0 0 0>\n  </Rect>\n");
        const QString file = write("cut.dpl", page);
        QVERIFY(app->gotoPage(file, false, false));
        Schematic* s = app->currentSchematic();
        QVERIFY(s != nullptr && s->a_DocDiags.size() == 1);
        const Graph* y = s->a_DocDiags.front()->Graphs.at(0);
        QVERIFY(y->cPointsY != nullptr && y->axis(0) != nullptr);
        QCOMPARE(int(y->axis(0)->count), 41);
        // The tools: z's three whole values, not -7 read from "-7.".
        qucs_s::dataset::Dataset data;
        QVERIFY(data.read(dir.filePath("workspace/cut.dat")));
        const qucs_s::dataset::Variable* z = data.find("z");
        QVERIFY(z != nullptr);
        QCOMPARE(z->re, (QVector<double>{0, -2.5, -5}));
        QCOMPARE(data.find("y")->re.size(), qsizetype(41));
        // Cut in its one line: not read.
        write("cut.dat", "<Qucs Dataset " PACKAGE_VERSION);
        QVERIFY(!data.read(dir.filePath("workspace/cut.dat")));
        s->setChanged(false);
        call("close_document", {{"path", file}, {"unsaved", "discard"}});
    }

    // A trace added by the tools with ngspice the default simulator, of a
    // variable the page's own name.dat has (qucsator's, or written so) and
    // name.dat.ngspice has not: named so, it shows - it was named
    // ngspice/v(y), read from a name.dat.ngspice that is not there.
    void aTraceOfThePagesPlainDatasetIsNamedSo()
    {
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        const auto restore = qScopeGuard([] { QucsSettings.DefaultSimulator = spicecompat::simQucsator; });
        write("q.dat", dataset(41, false));
        const QString file = write("q.dpl", emptyPage("q.dat"));
        QVERIFY(app->gotoPage(file, false, false));
        QVERIFY(!call("add_diagram", {{"path", file}, {"traces", QJsonArray{"y"}}}).value("isError").toBool());
        Schematic* s = app->currentSchematic();
        QVERIFY(s != nullptr && s->a_DocDiags.size() == 1);
        const Graph* g = s->a_DocDiags.front()->Graphs.at(0);
        QCOMPARE(g->Var, QStringLiteral("y"));
        QVERIFY(g->cPointsY != nullptr && g->axis(0) != nullptr);
        QCOMPARE(int(g->axis(0)->count), 41);
        // With ngspice's dataset beside it that has it: ngspice's.
        QByteArray spice = dataset(41, false);
        spice.replace("<dep y x>", "<dep tran.v(y) x>");
        write("q.dat.ngspice", spice);
        const QJsonObject r = call("add_trace", {{"path", file}, {"diagram", 1}, {"variable", "y"}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        QCOMPARE(s->a_DocDiags.front()->Graphs.size(), 2);
        QCOMPARE(s->a_DocDiags.front()->Graphs.at(1)->Var, QStringLiteral("ngspice/tran.v(y)"));
        // A variable neither has: as before, the simulator's name for it.
        QVERIFY(!call("add_trace", {{"path", file}, {"diagram", 1}, {"variable", "out"}}).value("isError").toBool());
        QVERIFY2(s->a_DocDiags.front()->Graphs.at(2)->Var.startsWith("ngspice/"), qPrintable(s->a_DocDiags.front()->Graphs.at(2)->Var));
        s->setChanged(false);
        call("close_document", {{"path", file}, {"unsaved", "discard"}});
    }

    // The ruler, right of the pen on a data display's toolbar: a drag in a
    // diagram measures between two points of its axes, each end on a
    // trace's point (its values exactly) or line within a few pixels, else
    // where it is in the plot; Shift across or up; kept in the axes'
    // values through a zoom; Escape takes it apart; the pen and it one at
    // a time; show_schematic says the rulers.
    void theRulerMeasuresInADiagram()
    {
        write("r.dat", dataset(41, false));   // y = x², z = -10 x, x 0 to 10
        const QString file = write("r.dpl", emptyPage("r.dat"));
        QVERIFY(app->gotoPage(file, false, false));
        QVERIFY(!call("add_diagram", {{"path", file}, {"traces", QJsonArray{"y"}}, {"width", 960}, {"height", 720}}).value("isError").toBool());
        Schematic* page = app->currentSchematic();
        QVERIFY(page != nullptr && page->isDataDisplayPage() && page->a_DocDiags.size() == 1);
        page->pageBar()->fitButton()->click();
        Diagram* d = page->a_DocDiags.front();
        auto* bar = page->pageBar();
        QToolButton* ruler = bar->rulerButton();
        QVERIFY(ruler != nullptr && ruler->isVisible() && ruler->isCheckable());
        QCOMPARE(ruler->objectName(), QStringLiteral("dplRuler"));
        QVERIFY(ruler->toolTip().startsWith(QStringLiteral("Ruler: drag in a diagram")));
        // Right of nothing but the pen: just before it.
        QVERIFY(ruler->geometry().right() < bar->penButton()->geometry().left());
        QVERIFY(bar->penButton()->geometry().left() - ruler->geometry().right() < 8);

        // Where values are on the canvas, and events at contents points.
        const auto canvasOf = [page, d](double x, double y) {
            Schematic::PlotRuler at;
            at.diagram = d->serial();
            at.x1 = at.x2 = x;
            at.y1 = at.y2 = y;
            return page->plotRulerOnCanvas(at).p1();
        };
        const auto send = [page](QEvent::Type type, QPointF contents, Qt::MouseButton button, Qt::MouseButtons held, Qt::KeyboardModifiers keys) {
            const QPointF at = contents - QPointF(page->contentsX(), page->contentsY());
            QMouseEvent e(type, at, page->viewport()->mapToGlobal(at), button, held, keys);
            QCoreApplication::sendEvent(page->viewport(), &e);
        };
        const auto drag = [&send](QPointF a, QPointF b, Qt::KeyboardModifiers keys = Qt::NoModifier) {
            send(QEvent::MouseButtonPress, a, Qt::LeftButton, Qt::LeftButton, keys);
            for (int i = 1; i <= 4; ++i) send(QEvent::MouseMove, a + (b - a) * i / 4.0, Qt::NoButton, Qt::LeftButton, keys);
            send(QEvent::MouseButtonRelease, b, Qt::LeftButton, Qt::NoButton, keys);
        };
        const auto said = [](const Schematic::PlotRuler& r) {
            return QStringLiteral("%1, %2 to %3, %4").arg(r.x1).arg(r.y1).arg(r.x2).arg(r.y2);
        };
        const auto rulers = [page] { return page->plotRulers(); };

        ruler->click();
        QVERIFY(page->rulerActive());
        QCOMPARE(page->viewport()->cursor().shape(), Qt::CrossCursor);
        // (A pixel of x and of y here: the points are well apart.)
        const QPointF perX = canvasOf(1, 0) - canvasOf(0, 0), perY = canvasOf(0, 1) - canvasOf(0, 0);
        QVERIFY2(perX.x() > 30 && -perY.y() > 2, qPrintable(QStringLiteral("%1 %2").arg(perX.x()).arg(perY.y())));

        // Point to point, each end a few pixels off: the data's values.
        drag(canvasOf(2, 4) + QPointF(3, -2), canvasOf(6, 36) + QPointF(-2, 3));
        QCOMPARE(rulers().size(), 1);
        QVERIFY2(rulers().at(0).x1 == 2 && rulers().at(0).y1 == 4 && rulers().at(0).x2 == 6 && rulers().at(0).y2 == 36, qPrintable(said(rulers().at(0))));
        QVERIFY(!rulers().at(0).right);
        QCOMPARE(page->plotRulerText(rulers().at(0)), QStringLiteral("Δx 4  ·  Δy 32"));

        // Shift: across from the first end (it went further across), its x
        // the point's.
        drag(canvasOf(2, 4) + QPointF(1, 1), canvasOf(8, 64) + QPointF(2, -1), Qt::ShiftModifier);
        QCOMPARE(rulers().size(), 2);
        QVERIFY2(rulers().at(1).x1 == 2 && rulers().at(1).y1 == 4 && rulers().at(1).x2 == 8 && rulers().at(1).y2 == 4, qPrintable(said(rulers().at(1))));
        // ... and up, to where it was let go (off the trace).
        drag(canvasOf(5, 25) + QPointF(-1, 1), canvasOf(5.1, 60), Qt::ShiftModifier);
        QCOMPARE(rulers().size(), 3);
        QVERIFY2(rulers().at(2).x1 == 5 && rulers().at(2).x2 == 5 && std::abs(rulers().at(2).y2 - 60) < 1.0 / -perY.y(), qPrintable(said(rulers().at(2))));

        // Between two points of the trace, off them both: on its line.
        const QPointF between = (canvasOf(7, 49) + canvasOf(7.25, 52.5625)) / 2;
        QVERIFY(QLineF(between, canvasOf(7, 49)).length() > 6.5 && QLineF(between, canvasOf(7.25, 52.5625)).length() > 6.5);
        const QPointF across = QPointF(-(canvasOf(7.25, 52.5625) - canvasOf(7, 49)).y(), (canvasOf(7.25, 52.5625) - canvasOf(7, 49)).x());
        const QPointF off = across / QLineF(QPointF(), across).length() * 3.0;
        drag(canvasOf(9, 10), between + off);
        QCOMPARE(rulers().size(), 4);
        QVERIFY2(std::abs(rulers().at(3).x2 - 7.125) < 0.02 && std::abs(rulers().at(3).y2 - 50.78) < 0.2, qPrintable(said(rulers().at(3))));
        // (Its first end off the trace: where it was, in the plot.)
        QVERIFY2(std::abs(rulers().at(3).x1 - 9) < 1.0 / perX.x() && std::abs(rulers().at(3).y1 - 10) < 1.0 / -perY.y(), qPrintable(said(rulers().at(3))));

        // Off the plot, below it: nothing measured, nothing selected.
        drag(canvasOf(5, d->yAxis.low) + QPointF(0, 40), canvasOf(6, d->yAxis.low) + QPointF(0, 40));
        QCOMPARE(rulers().size(), 4);
        QVERIFY(!d->isSelected);
        // A click alone: nothing.
        drag(canvasOf(3, 60), canvasOf(3, 60));
        QCOMPARE(rulers().size(), 4);
        // The labels apart.
        QList<QRectF> labels = page->plotRulerLabels();
        QCOMPARE(labels.size(), 4);
        for (int i = 0; i < labels.size(); ++i)
            for (int j = 0; j < i; ++j) QVERIFY2(!labels.at(i).intersects(labels.at(j)), qPrintable(QStringLiteral("%1 over %2").arg(i).arg(j)));

        // Drawn: the first ruler's label where nothing else is.
        page->viewport()->repaint();
        QImage with = page->viewport()->grab().toImage();
        const QString pictures = qEnvironmentVariable("QUCS_DPL_PICTURES");
        if (!pictures.isEmpty()) {
            QDir().mkpath(pictures);
            with.save(pictures + QStringLiteral("/dpl-ruler.png"));
        }

        // Kept in the axes' values: a zoom moves them with the diagram.
        const QList<Schematic::PlotRuler> before = rulers();
        const QLineF first = page->plotRulerOnCanvas(before.at(0));
        bar->zoomInButton()->click();
        QCOMPARE(rulers().size(), before.size());
        QVERIFY2(rulers().at(0).x1 == 2 && rulers().at(0).y2 == 36, qPrintable(said(rulers().at(0))));
        QVERIFY(QLineF(page->plotRulerOnCanvas(rulers().at(0)).p1(), first.p1()).length() > 10);
        bar->fitButton()->click();

        // show_schematic says them.
        QJsonObject r = call("show_schematic", {{"path", file}});
        const QJsonObject shown = QJsonDocument::fromJson(r.value("content").toArray().at(0).toObject().value("text").toString().toUtf8()).object();
        QVERIFY2(shown.value("ruler").toString().startsWith(QStringLiteral("taken up")), qPrintable(QJsonDocument(shown).toJson()));
        const QJsonArray told = shown.value("rulers").toArray();
        QCOMPARE(told.size(), 4);
        QCOMPARE(told.at(0).toObject().value("diagram").toInt(), 1);
        QCOMPARE(told.at(0).toObject().value("dx").toDouble(), 4.0);
        QCOMPARE(told.at(0).toObject().value("dy").toDouble(), 32.0);
        QCOMPARE(told.at(0).toObject().value("says").toString(), page->plotRulerText(rulers().at(0)));

        // Escape: the one being drawn taken away...
        send(QEvent::MouseButtonPress, canvasOf(1, 1), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        send(QEvent::MouseMove, canvasOf(4, 16), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QVERIFY(page->measuring());
        QCOMPARE(rulers().size(), 5);
        app->slotEscape();
        QVERIFY(!page->measuring());
        QCOMPARE(rulers().size(), 4);
        send(QEvent::MouseButtonRelease, canvasOf(4, 16), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCOMPARE(rulers().size(), 4);
        // ... then the rulers, drawn no more ...
        app->slotEscape();
        QVERIFY(rulers().isEmpty() && page->rulerActive());
        page->viewport()->repaint();
        const QImage without = page->viewport()->grab().toImage();
        int changed = 0;
        const QRect label = labels.at(0).toAlignedRect().intersected(without.rect());
        for (int y = label.top(); y <= label.bottom(); ++y)
            for (int x = label.left(); x <= label.right(); ++x) changed += with.pixel(x, y) != without.pixel(x, y);
        QVERIFY2(changed > 30, qPrintable(QString::number(changed)));
        // ... then the ruler put down.
        app->slotEscape();
        QVERIFY(!page->rulerActive() && !ruler->isChecked());
        QCOMPARE(page->viewport()->cursor().shape(), Qt::ArrowCursor);

        // The pen and the ruler one at a time.
        ruler->click();
        bar->penButton()->click();
        QVERIFY(page->penActive() && !page->rulerActive() && !ruler->isChecked());
        ruler->click();
        QVERIFY(page->rulerActive() && !page->penActive() && !bar->penButton()->isChecked());

        // A log axis: its ratio said too; a ruler added kept as given.
        Schematic::PlotRuler given;
        given.diagram = d->serial();
        given.x1 = 1;
        given.y1 = 1;
        given.x2 = 3;
        given.y2 = 9;
        page->addPlotRuler(given);
        d->yAxis.log = true;
        QCOMPARE(page->plotRulerText(rulers().at(0)), QStringLiteral("Δx 2  ·  Δy 8 (×9)"));
        d->yAxis.log = false;
        // The same one again: its label moved down past the first's.
        page->addPlotRuler(given);
        labels = page->plotRulerLabels();
        QCOMPARE(labels.size(), 2);
        QVERIFY(!labels.at(0).isEmpty() && !labels.at(0).intersects(labels.at(1)) && labels.at(1).top() >= labels.at(0).bottom());
        page->clearPlotRulers();
        ruler->click();
        QVERIFY(!page->rulerActive());
        page->setChanged(false);
        call("close_document", {{"path", file}, {"unsaved", "discard"}});

        // A schematic's page: no ruler.
        const QString sch = write("plain.sch", "<Qucs Schematic " PACKAGE_VERSION ">\n<Properties>\n</Properties>\n<Symbol>\n</Symbol>\n"
                                               "<Components>\n</Components>\n<Wires>\n</Wires>\n<Diagrams>\n</Diagrams>\n<Paintings>\n</Paintings>\n");
        QVERIFY(app->gotoPage(sch, false, false));
        Schematic* plain = app->currentSchematic();
        QVERIFY(plain != nullptr && !plain->isDataDisplayPage());
        QVERIFY(!plain->pageBar()->rulerButton()->isVisible());
        call("close_document", {{"path", sch}, {"unsaved", "discard"}});
    }

    // The ruler keeps to what is drawn: a trace up the right axis (the
    // ruler up it, said so), another axis' point its x exactly; a complex
    // trace's magnitude; nothing of a hidden trace; no line between points
    // drawn apart (circles); no point outside the plot; a pole-zero map's
    // roots at their real and imaginary parts, none joined; nothing on a
    // stacked diagram. Mid-drag: a second press let go, the ruler put
    // down, the rulers cleared, a tool picked, the page no longer a data
    // display, the diagram deleted. A label's unit no SI one: no prefix.
    void theRulerKeepsToWhatIsDrawn()
    {
        QByteArray data = dataset(41, false);   // y = x², z = -10 x
        data += "<dep c x>\n";   // 3x + j4x: its magnitude 5x
        for (int k = 0; k < 41; ++k) data += QByteArray::number(3 * k * 0.25) + "+j" + QByteArray::number(4 * k * 0.25) + "\n";
        data += "</dep>\n";
        write("k.dat", data);
        const QString file = write("k.dpl", emptyPage("k.dat"));
        QVERIFY(app->gotoPage(file, false, false));
        QVERIFY(!call("add_diagram", {{"path", file}, {"traces", QJsonArray{"y"}}, {"width", 960}, {"height", 720}}).value("isError").toBool());
        QJsonObject r = call("add_trace", {{"path", file}, {"diagram", 1}, {"variable", "z"}, {"axis", "right"}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        QVERIFY(!call("add_trace", {{"path", file}, {"diagram", 1}, {"variable", "c"}}).value("isError").toBool());
        Schematic* page = app->currentSchematic();
        QVERIFY(page != nullptr && page->isDataDisplayPage() && page->a_DocDiags.size() == 1);
        page->pageBar()->fitButton()->click();
        Diagram* d = page->a_DocDiags.front();
        QCOMPARE(d->Graphs.size(), 3);
        QVERIFY(d->Graphs.at(0)->yAxisNo == 0 && d->Graphs.at(1)->yAxisNo != 0 && d->Graphs.at(2)->yAxisNo == 0);
        QToolButton* ruler = page->pageBar()->rulerButton();

        // (Each reads the page in front: the pole-zero map's is another.)
        const auto canvasOn = [&page](const Diagram* on, double x, double y, bool right) {
            Schematic::PlotRuler at;
            at.diagram = on->serial();
            at.right = right;
            at.x1 = at.x2 = x;
            at.y1 = at.y2 = y;
            return page->plotRulerOnCanvas(at).p1();
        };
        const auto canvasOf = [&canvasOn, d](double x, double y) { return canvasOn(d, x, y, false); };
        const auto send = [&page](QEvent::Type type, QPointF contents, Qt::MouseButton button, Qt::MouseButtons held) {
            const QPointF at = contents - QPointF(page->contentsX(), page->contentsY());
            QMouseEvent e(type, at, page->viewport()->mapToGlobal(at), button, held, Qt::NoModifier);
            QCoreApplication::sendEvent(page->viewport(), &e);
        };
        const auto press = [&send](QPointF a) { send(QEvent::MouseButtonPress, a, Qt::LeftButton, Qt::LeftButton); };
        const auto move = [&send](QPointF a) { send(QEvent::MouseMove, a, Qt::NoButton, Qt::LeftButton); };
        const auto release = [&send](QPointF a) { send(QEvent::MouseButtonRelease, a, Qt::LeftButton, Qt::NoButton); };
        const auto drag = [&](QPointF a, QPointF b) {
            press(a);
            for (int i = 1; i <= 4; ++i) move(a + (b - a) * i / 4.0);
            release(b);
        };
        const auto said = [](const Schematic::PlotRuler& one) {
            return QStringLiteral("%1, %2 to %3, %4%5").arg(one.x1).arg(one.y1).arg(one.x2).arg(one.y2).arg(one.right ? " (right)" : "");
        };
        const auto rulers = [&page] { return page->plotRulers(); };
        // (How far \a p is from the line through \a a and \a b; a step
        // \a px across it.)
        const auto offLine = [](QPointF p, QPointF a, QPointF b) {
            const QPointF v = b - a, w = p - a;
            return std::abs(v.x() * w.y() - v.y() * w.x()) / std::hypot(v.x(), v.y());
        };
        const auto across = [](QPointF a, QPointF b, double px) {
            const QPointF v = b - a;
            return QPointF(-v.y(), v.x()) / std::hypot(v.x(), v.y()) * px;
        };
        // (Where no trace is near: the drags' free ends.)
        const QPointF free1 = canvasOf(1, 60);

        ruler->click();
        QVERIFY(page->rulerActive());

        // Begun on the right axis' trace: up that axis, the point's values;
        // let go on the left one's point: its x exactly, y up the right
        // axis where it is drawn.
        drag(canvasOn(d, 3, -30, true) + QPointF(2, -2), canvasOf(7.75, 60.0625) + QPointF(-2, 2));
        QCOMPARE(rulers().size(), 1);
        Schematic::PlotRuler one = rulers().at(0);
        QVERIFY2(one.right && one.x1 == 3 && one.y1 == -30 && one.x2 == 7.75, qPrintable(said(one)));
        QVERIFY2(QLineF(canvasOn(d, one.x2, one.y2, true), canvasOf(7.75, 60.0625)).length() < 1, qPrintable(said(one)));
        r = call("show_schematic", {{"path", file}});
        const QJsonObject shown = QJsonDocument::fromJson(r.value("content").toArray().at(0).toObject().value("text").toString().toUtf8()).object();
        QCOMPARE(shown.value("rulers").toArray().at(0).toObject().value("y axis").toString(), QStringLiteral("right"));

        // A complex trace: its magnitude, as drawn.
        drag(canvasOf(8, 40) + QPointF(2, 2), canvasOf(2, 10) + QPointF(-2, -2));
        QCOMPARE(rulers().size(), 2);
        one = rulers().at(1);
        QVERIFY2(!one.right && one.x1 == 8 && std::abs(one.y1 - 40) < 1e-12 && one.x2 == 2 && std::abs(one.y2 - 10) < 1e-12, qPrintable(said(one)));

        // Hidden: neither its points nor its line.
        d->Graphs[2]->hidden = true;
        const QPointF c1 = canvasOf(9, 45), c2 = canvasOf(9.25, 46.25);
        QVERIFY(QLineF((c1 + c2) / 2, c1).length() > 7);
        drag(canvasOf(8, 40) + QPointF(2, 2), (c1 + c2) / 2 + across(c1, c2, 3));
        one = rulers().last();
        QVERIFY2(!(one.x1 == 8 && std::abs(one.y1 - 40) < 1e-9), qPrintable(said(one)));
        QVERIFY2(offLine(canvasOf(one.x2, one.y2), c1, c2) > 2, qPrintable(said(one)));

        // Circles: no line between them to snap to.
        r = call("edit_trace", {{"path", file}, {"diagram", 1}, {"trace", 1}, {"style", "circles"}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        QCOMPARE(int(d->Graphs.at(0)->Style), int(GRAPHSTYLE_CIRCLE));
        const QPointF y1 = canvasOf(7, 49), y2 = canvasOf(7.25, 52.5625);
        QVERIFY(QLineF((y1 + y2) / 2, y1).length() > 6.5);
        drag(free1, (y1 + y2) / 2 + across(y1, y2, 3));
        one = rulers().last();
        QVERIFY2(offLine(canvasOf(one.x2, one.y2), y1, y2) > 2, qPrintable(said(one)));
        // Long dashes: a line, snapped to.
        QVERIFY(!call("edit_trace", {{"path", file}, {"diagram", 1}, {"trace", 1}, {"style", "long_dash"}}).value("isError").toBool());
        QCOMPARE(int(d->Graphs.at(0)->Style), int(GRAPHSTYLE_LONGDASH));
        drag(free1, (y1 + y2) / 2 + across(y1, y2, 3));
        one = rulers().last();
        QVERIFY2(offLine(canvasOf(one.x2, one.y2), y1, y2) < 0.5, qPrintable(said(one)));
        QVERIFY(!call("edit_trace", {{"path", file}, {"diagram", 1}, {"trace", 1}, {"style", "solid"}}).value("isError").toBool());

        // Limits leaving the point at x 5.25 three pixels right of the
        // plot: not snapped to, within reach as it is.
        const double perUnit = (canvasOf(d->xAxis.up, 0).x() - canvasOf(d->xAxis.low, 0).x()) / d->x2;
        const double up = 5.25 * d->x2 / (d->x2 + 3 / perUnit);
        d->xAxis.autoScale = false;
        d->xAxis.limit_min = 0;
        d->xAxis.limit_max = up;
        d->xAxis.step = 1;
        d->recalcGraphData();
        QVERIFY2(std::abs(d->xAxis.up - up) < 1e-9 && d->xAxis.low == 0, qPrintable(QStringLiteral("%1 %2").arg(d->xAxis.low).arg(d->xAxis.up)));
        const QPointF edge = canvasOf(up, 5.25 * 5.25);
        QVERIFY(QLineF(edge, canvasOf(5.25, 5.25 * 5.25)).length() < 4.5);
        drag(free1, edge);
        one = rulers().last();
        QVERIFY2(one.x2 != 5.25 && one.x2 <= up + 1e-9, qPrintable(said(one)));
        d->xAxis.autoScale = true;
        d->recalcGraphData();

        // A second press while measuring (its release lost): let go; the
        // next release ends the one ruler there.
        int before = int(rulers().size());
        press(free1);
        move(canvasOf(2, 70));
        send(QEvent::MouseMove, canvasOf(3, 77), Qt::NoButton, Qt::NoButton);
        send(QEvent::MouseMove, canvasOf(4, 80), Qt::NoButton, Qt::NoButton);
        press(canvasOf(4, 80));
        QVERIFY(page->measuring());
        QCOMPARE(int(rulers().size()), before + 1);
        release(canvasOf(4, 80));
        QVERIFY(!page->measuring());
        QCOMPARE(int(rulers().size()), before + 1);
        one = rulers().last();
        QVERIFY2(QLineF(canvasOf(one.x2, one.y2), canvasOf(4, 80)).length() < 1, qPrintable(said(one)));

        // Put down mid-drag: the one being drawn kept as it is.
        before = int(rulers().size());
        press(free1);
        move(canvasOf(2, 70));
        ruler->click();
        QVERIFY(!page->rulerActive() && !page->measuring());
        QCOMPARE(int(rulers().size()), before + 1);
        ruler->click();
        QVERIFY(page->rulerActive());
        // Cleared mid-drag: none, the drag over.
        press(free1);
        move(canvasOf(2, 70));
        QVERIFY(page->clearPlotRulers());
        QVERIFY(rulers().isEmpty() && !page->measuring());
        release(canvasOf(2, 70));
        QVERIFY(rulers().isEmpty());
        // A tool picked mid-drag: the ruler put down, the drag over.
        press(free1);
        move(canvasOf(2, 70));
        app->slotSetWire(true);
        QVERIFY(!page->rulerActive() && !page->measuring() && !ruler->isChecked());
        QCOMPARE(rulers().size(), 1);
        app->slotEscape();   // (the rulers)
        app->slotEscape();   // (the tool)
        QVERIFY(rulers().isEmpty() && app->select->isChecked());
        // The page saved as a schematic mid-drag: no ruler there.
        ruler->click();
        press(free1);
        move(canvasOf(2, 70));
        page->setName(QFileInfo(file).absolutePath() + QStringLiteral("/k.sch"));
        QVERIFY(!page->rulerActive() && !page->measuring() && !ruler->isVisible());
        page->setName(file);
        QVERIFY(page->isDataDisplayPage() && ruler->isVisible());
        page->clearPlotRulers();

        // A label's unit that is no SI one: said as it is, no prefix.
        Schematic::PlotRuler given;
        given.diagram = d->serial();
        given.x1 = given.x2 = 1;
        given.y1 = 0;
        given.y2 = 1900;
        page->addPlotRuler(given);
        const QString label = d->yAxis.Label;
        d->yAxis.Label = QStringLiteral("T (degC)");
        QVERIFY2(page->plotRulerText(rulers().at(0)).endsWith(QStringLiteral("Δy 1900 degC")), qPrintable(page->plotRulerText(rulers().at(0))));
        d->yAxis.Label = QStringLiteral("L (m)");
        rulers();
        given.y2 = 0.00402;
        page->clearPlotRulers();
        page->addPlotRuler(given);
        QVERIFY2(page->plotRulerText(rulers().at(0)).endsWith(QStringLiteral("Δy 4.02 mm")), qPrintable(page->plotRulerText(rulers().at(0))));
        d->yAxis.Label = label;

        // Its diagram deleted mid-drag: its rulers gone with it, the drag
        // over; Escape then puts the ruler down.
        ruler->click();
        QVERIFY(page->rulerActive());
        press(free1);
        move(canvasOf(2, 70));
        QCOMPARE(rulers().size(), 2);
        const QPointF lastAt = canvasOf(3, 77);
        r = call("delete", {{"path", file}, {"diagrams", QJsonArray{1}}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        QVERIFY(page->a_DocDiags.empty());
        QVERIFY(rulers().isEmpty() && !page->measuring());
        move(lastAt);
        release(lastAt);
        QVERIFY(rulers().isEmpty() && page->plotRulerLabels().isEmpty());
        app->slotEscape();
        QVERIFY(!page->rulerActive());
        page->setChanged(false);
        call("close_document", {{"path", file}, {"unsaved", "discard"}});

        // A pole-zero map: each root at its real and imaginary parts, none
        // joined; a stacked diagram beside it: nothing measured.
        write("pz.dat", "<Qucs Dataset " PACKAGE_VERSION ">\n<indep pole_number 3>\n1\n2\n3\n</indep>\n"
                        "<dep pole pole_number>\n-1000+j2000\n-1000-j2000\n500+j0\n</dep>\n"
                        "<indep zero_number 1>\n1\n</indep>\n<dep zero zero_number>\n-5000\n</dep>\n"
                        "<indep frequency 3>\n1000\n2000\n3000\n</indep>\n<dep h frequency>\n3+j4\n6+j8\n9+j12\n</dep>\n");
        const QString map = write("pz.dpl", emptyPage("pz.dat"));
        QVERIFY(app->gotoPage(map, false, false));
        r = call("add_diagram", {{"path", map}, {"type", "pole_zero"}, {"traces", QJsonArray{"pole", "zero"}}, {"x", 50}, {"y", 650}, {"width", 600}, {"height", 600}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        r = call("add_diagram", {{"path", map}, {"type", "stacked"}, {"traces", QJsonArray{"pole"}}, {"x", 800}, {"y", 650}, {"width", 400}, {"height", 300}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        r = call("add_diagram", {{"path", map}, {"type", "nichols"}, {"traces", QJsonArray{"h"}}, {"x", 800}, {"y", 1250}, {"width", 400}, {"height", 400}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        page = app->currentSchematic();
        QVERIFY(page != nullptr && page->a_DocDiags.size() == 3);
        page->pageBar()->fitButton()->click();
        Diagram* pz = page->a_DocDiags.front();
        Diagram* stacked = *std::next(page->a_DocDiags.begin());
        Diagram* nichols = page->a_DocDiags.back();
        QVERIFY(nichols->Name == QStringLiteral("Nichols") && nichols->zoomsByRectangle());
        QVERIFY(pz->Name == QStringLiteral("PoleZero") && pz->zoomsByRectangle());
        page->pageBar()->rulerButton()->click();
        QVERIFY(page->rulerActive());
        const auto onMap = [&canvasOn, pz](double re, double im) { return canvasOn(pz, re, im, false); };
        drag(onMap(-1000, 2000) + QPointF(2, -2), onMap(500, 0) + QPointF(-2, 2));
        QCOMPARE(rulers().size(), 1);
        one = rulers().at(0);
        QVERIFY2(one.x1 == -1000 && one.y1 == 2000 && one.x2 == 500 && one.y2 == 0, qPrintable(said(one)));
        // (Where the map draws them.)
        float px = 0, py = 0;
        const double root[2] = {-1000, 2000};
        pz->calcCoordinate(nullptr, root, nullptr, &px, &py, &pz->yAxis);
        const QPointF origin = onMap(pz->xAxis.low, pz->yAxis.low);
        const double scale = (onMap(pz->xAxis.up, 0).x() - origin.x()) / pz->x2;
        QVERIFY(QLineF(page->plotRulerOnCanvas(one).p1(), origin + QPointF(px, -py) * scale).length() < 1);
        // Beside the line between the conjugate poles (none drawn): where
        // let go.
        const QPointF beside = onMap(-1000, 0) + QPointF(3, 0);
        drag(onMap(-3000, 1000), beside);
        QCOMPARE(rulers().size(), 2);
        one = rulers().at(1);
        QVERIFY2(QLineF(page->plotRulerOnCanvas(one).p2(), beside).length() < 1, qPrintable(said(one)));
        // The stacked diagram: nothing.
        const QPointF middle = origin + QPointF(stacked->cx - pz->cx + stacked->x2 / 2.0, stacked->cy - pz->cy - stacked->y2 / 2.0) * scale;
        drag(middle, middle + QPointF(40, 30));
        QCOMPARE(rulers().size(), 2);
        // A Nichols chart draws its points at their phase and gain, not
        // their frequency and value: measured where let go, its values
        // there.
        const double h[2] = {6, 8};
        nichols->calcCoordinate(nullptr, h, nullptr, &px, &py, &nichols->yAxis);
        const QPointF atH = canvasOn(nichols, nichols->xAxis.low, nichols->yAxis.low, false) + QPointF(px, -py) * scale;
        drag(atH + QPointF(2, -2), atH + QPointF(40, 30));
        QCOMPARE(rulers().size(), 3);
        one = rulers().at(2);
        QVERIFY2(QLineF(page->plotRulerOnCanvas(one).p1(), atH + QPointF(2, -2)).length() < 1 && std::abs(one.y1 - 20) < 1, qPrintable(said(one)));
        page->clearPlotRulers();
        page->setRulerActive(false);
        page->setChanged(false);
        call("close_document", {{"path", map}, {"unsaved", "discard"}});
    }
    /// An undo or a redo makes every diagram anew: each ruler kept on its
    /// own, moved or not - dropped only with its diagram. A diagram deleted
    /// takes its rulers alone.
    void theRulerOutlivesUndo()
    {
        const unsigned keep = QucsSettings.maxUndo;
        QucsSettings.maxUndo = 20;
        const auto restore = qScopeGuard([keep] { QucsSettings.maxUndo = keep; });
        write("u.dat", dataset(41, false));
        const QString file = write("u.dpl", emptyPage("u.dat"));
        QVERIFY(app->gotoPage(file, false, false));
        QJsonObject r = call("add_diagram", {{"path", file}, {"traces", QJsonArray{"y"}}, {"x", 50}, {"y", 450}, {"width", 400}, {"height", 300}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        r = call("add_diagram", {{"path", file}, {"traces", QJsonArray{"z"}}, {"x", 550}, {"y", 450}, {"width", 400}, {"height", 300}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        Schematic* page = app->currentSchematic();
        QVERIFY(page != nullptr && page->isDataDisplayPage() && page->a_DocDiags.size() == 2);
        const auto first = [&page] { return page->a_DocDiags.front(); };
        const auto second = [&page] { return page->a_DocDiags.back(); };
        Schematic::PlotRuler on1, on2;
        on1.diagram = first()->serial();
        on1.x1 = 1;
        on1.y1 = 1;
        on1.x2 = 3;
        on1.y2 = 9;
        on2.diagram = second()->serial();
        on2.x1 = 2;
        on2.y1 = -20;
        on2.x2 = 5;
        on2.y2 = -50;
        page->addPlotRuler(on1);
        page->addPlotRuler(on2);
        // (Each ruler's diagram, and its values as put.)
        const auto kept = [&page](int i, Diagram* on, const Schematic::PlotRuler& was) {
            const Schematic::PlotRuler& one = page->plotRulers().at(i);
            return page->plotRulerDiagram(one) == on && one.x1 == was.x1 && one.y1 == was.y1 && one.x2 == was.x2 && one.y2 == was.y2;
        };

        // The second moved, then undone: both kept, each on its own.
        second()->cx += 40;
        page->setChanged(true, true);
        QVERIFY(page->undo());
        QCOMPARE(page->a_DocDiags.size(), std::size_t(2));
        QCOMPARE(second()->cx, 550);
        QCOMPARE(page->plotRulers().size(), 2);
        QVERIFY(kept(0, first(), on1) && kept(1, second(), on2));
        // Redone: the second moved again, still measured.
        QVERIFY(page->redo());
        QCOMPARE(second()->cx, 590);
        QCOMPARE(page->plotRulers().size(), 2);
        QVERIFY(kept(0, first(), on1) && kept(1, second(), on2));
        // The first moved too: it is found in its place, the second by its
        // text.
        first()->cx += 10;
        page->setChanged(true, true);
        QVERIFY(page->undo());
        QCOMPARE(first()->cx, 50);
        QCOMPARE(page->plotRulers().size(), 2);
        QVERIFY(kept(0, first(), on1) && kept(1, second(), on2));

        // Undone back past the second's adding: its ruler alone dropped.
        while (page->a_DocDiags.size() == 2 && page->undo()) {}
        QCOMPARE(page->a_DocDiags.size(), std::size_t(1));
        QCOMPARE(page->plotRulers().size(), 1);
        QVERIFY(kept(0, first(), on1));
        while (page->a_DocDiags.size() == 1 && page->redo()) {}
        QCOMPARE(page->a_DocDiags.size(), std::size_t(2));
        QCOMPARE(page->plotRulers().size(), 1);

        // The first deleted, the second's ruler before its in the list: the
        // second's kept; undone, found again by its text - second, not in
        // its place.
        QVERIFY(page->clearPlotRulers());
        on1.diagram = first()->serial();
        on2.diagram = second()->serial();
        page->addPlotRuler(on2);
        page->addPlotRuler(on1);
        r = call("delete", {{"path", file}, {"diagrams", QJsonArray{1}}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        QCOMPARE(page->a_DocDiags.size(), std::size_t(1));
        QCOMPARE(page->plotRulers().size(), 1);
        QVERIFY(kept(0, first(), on2));
        QVERIFY(page->undo());
        QCOMPARE(page->a_DocDiags.size(), std::size_t(2));
        QCOMPARE(page->plotRulers().size(), 1);
        QVERIFY(kept(0, second(), on2));

        // Back to a state with a diagram of another kind in its place (a
        // histogram, measured too): the ruler dropped, not put on that one
        // nor left naming none.
        QVERIFY(page->clearPlotRulers());
        r = call("delete", {{"path", file}, {"diagrams", QJsonArray{2}}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        r = call("add_diagram", {{"path", file}, {"type", "histogram"}, {"traces", QJsonArray{"y"}}, {"x", 550}, {"y", 450}, {"width", 300}, {"height", 300}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        QCOMPARE(page->a_DocDiags.size(), std::size_t(2));
        QVERIFY(second()->Name != first()->Name && second()->zoomsByRectangle());   // (one a ruler measures)
        const QString withHistogram = page->snapshot();
        r = call("delete", {{"path", file}, {"diagrams", QJsonArray{2}}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        r = call("add_diagram", {{"path", file}, {"traces", QJsonArray{"z"}}, {"x", 550}, {"y", 450}, {"width", 400}, {"height", 300}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        on2.diagram = second()->serial();
        page->addPlotRuler(on2);
        page->restore(withHistogram);
        QCOMPARE(page->a_DocDiags.size(), std::size_t(2));
        QVERIFY(page->plotRulers().isEmpty());

        // Two diagrams saved alike: each ruler on its own one.
        r = call("add_diagram", {{"path", file}, {"traces", QJsonArray{"y"}}, {"x", 50}, {"y", 450}, {"width", 400}, {"height", 300}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        QCOMPARE(page->a_DocDiags.size(), std::size_t(3));
        QCOMPARE(second()->save(), first()->save());   // (the last, the copy)
        on1.diagram = second()->serial();
        page->addPlotRuler(on1);
        page->restore(page->snapshot());
        QCOMPARE(page->plotRulers().size(), 1);
        QVERIFY(kept(0, second(), on1));
        page->setChanged(false);
        call("close_document", {{"path", file}, {"unsaved", "discard"}});
    }

    /// Two ruled diagrams saved alike: an undo keeps each ruler on its own
    /// - one's search anywhere takes not the other's in its place.
    void theRulersOnDiagramsSavedAlike()
    {
        const unsigned keep = QucsSettings.maxUndo;
        QucsSettings.maxUndo = 20;
        const auto restore = qScopeGuard([keep] { QucsSettings.maxUndo = keep; });
        write("a.dat", dataset(41, false));
        const QString file = write("a.dpl", emptyPage("a.dat"));
        QVERIFY(app->gotoPage(file, false, false));
        for (int x : {50, 550}) {
            const QJsonObject r = call("add_diagram", {{"path", file}, {"traces", QJsonArray{"y"}}, {"x", x}, {"y", 450}, {"width", 400}, {"height", 300}});
            QVERIFY2(!r.value("isError").toBool(), qPrintable(QJsonDocument(r).toJson()));
        }
        Schematic* page = app->currentSchematic();
        QVERIFY(page != nullptr && page->a_DocDiags.size() == 2);
        const auto first = [&page] { return page->a_DocDiags.front(); };
        const auto second = [&page] { return page->a_DocDiags.back(); };
        Schematic::PlotRuler on1, on2;
        on1.x1 = 1;
        on1.y1 = 1;
        on1.x2 = 2;
        on1.y2 = 4;
        on2.x1 = 3;
        on2.y1 = 5;
        on2.x2 = 4;
        on2.y2 = 7;
        const auto put = [&] {
            page->clearPlotRulers();
            on1.diagram = first()->serial();
            on2.diagram = second()->serial();
            page->addPlotRuler(on1);
            page->addPlotRuler(on2);
        };
        // (Ruler \a i on \a on, with its values as put.)
        const auto on = [&page](int i, Diagram* d, const Schematic::PlotRuler& was) {
            const Schematic::PlotRuler& one = page->plotRulers().at(i);
            return page->plotRulerDiagram(one) == d && one.x1 == was.x1 && one.y2 == was.y2;
        };
        const auto said = [&page] {
            QStringList out;
            for (const Schematic::PlotRuler& r : page->plotRulers()) {
                const Diagram* d = page->plotRulerDiagram(r);
                out << QStringLiteral("%1,%2 on %3").arg(r.x1).arg(r.y1).arg(d ? QString::number(d->cx) : QStringLiteral("none"));
            }
            return out.join(QStringLiteral("; "));
        };

        // The first moved onto the second (saved alike), undone, redone:
        // each ruler on its own.
        put();
        first()->cx = second()->cx;
        page->setChanged(true, true);
        QCOMPARE(first()->save(), second()->save());
        put();
        QVERIFY(page->undo());
        QCOMPARE(first()->cx, 50);
        QVERIFY2(page->plotRulers().size() == 2 && on(0, first(), on1) && on(1, second(), on2), qPrintable(said()));
        QVERIFY(page->redo());
        QCOMPARE(first()->cx, 550);
        QVERIFY2(page->plotRulers().size() == 2 && on(0, first(), on1) && on(1, second(), on2), qPrintable(said()));
        QVERIFY(page->undo());

        // Back to where the first is saved as the second was, the second
        // elsewhere: the second's ruler on the first (its text), the first's
        // place taken - its ruler dropped, not put there too.
        first()->cx = 550;
        second()->cx = 900;
        const QString shifted = page->snapshot();
        first()->cx = 50;
        second()->cx = 550;
        page->restore(page->snapshot());
        put();
        page->restore(shifted);
        QVERIFY2(page->plotRulers().size() == 1 && on(0, first(), on2), qPrintable(said()));
        page->setChanged(false);
        call("close_document", {{"path", file}, {"unsaved", "discard"}});
    }

};

QTEST_MAIN(TestDplPage)

#include "test_dpl_page.moc"
