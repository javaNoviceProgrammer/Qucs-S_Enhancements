/*
 * test_multiphysics3d_doc.cpp - Multiphysics 3D in the window: its dock tab,
 *                               menu and file kind; a new 3D model and its
 *                               tree; solids added and edited through the
 *                               panel, each a step of Undo; the examples
 *                               opened, their geometry built in the
 *                               background and meshed; the 3D view's camera,
 *                               cut and picture; a selection drawn;
 *                               Claude's fem tools on a 3D model; the
 *                               toolbar's two rows; parts hidden or drawn
 *                               as their frame alone
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include <QtTest>
#include <functional>
#include <QAbstractEventDispatcher>
#include <ctime>
#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFontDatabase>
#include <QJsonArray>
#include <QLabel>
#include <QRegularExpression>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMenuBar>
#include <QProgressBar>
#include <QPointer>
#include <QPushButton>
#include <QSlider>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QToolButton>
#include <QTimer>
#include <QTreeWidget>
#include <QUndoStack>

#include <algorithm>
#include <cmath>
#include <limits>

#include "config.h"
#include "apptheme.h"
#include "fem3_estimate.h"
#include "extsimkernels/spicecompat.h"
#include "isolated_settings.h"
#include "layoutdoc.h"
#include "markup.h"
#include "main.h"
#include "misc.h"
#include "module.h"
#include "multiphysics3ddoc.h"
#include "multiphysics3dpanel.h"
#include "multiphysicsdoc.h"
#include "multiphysicspanel.h"
#include "multiphysicssettings.h"
#include "fem_sparse.h"
#include "settings.h"
#include "qucs.h"
#include "qucscontrol.h"

using namespace qucs_s::fem;
// (The schematic's Node is another: the model's by its whole name.)
using FNode = qucs_s::fem::Node;

namespace {

QString examples()
{
    return QStringLiteral(QUCS_EXAMPLES_DIR "/multiphysics3d/");
}

QTreeWidgetItem* itemOf(QTreeWidget* tree, const QString& tag)
{
    QTreeWidgetItemIterator it(tree);
    while (*it) {
        if ((*it)->data(0, Qt::UserRole + 1).toString() == tag) return *it;
        ++it;
    }
    return nullptr;
}

/// The Add menu's kinds of a panel's node menu.
QStringList addsOf(QMenu* menu)
{
    QStringList adds;
    for (QAction* a : menu->actions())
        if (a->menu())
            for (QAction* b : a->menu()->actions()) adds << b->text();
    delete menu;
    return adds;
}

/// A combo box's values.
QStringList valuesOf(QComboBox* box)
{
    QStringList out;
    for (int i = 0; box && i < box->count(); ++i) out << box->itemData(i).toString();
    return out;
}

QStringList titles(QTreeWidget* tree)
{
    QStringList out;
    QTreeWidgetItemIterator it(tree);
    while (*it) {
        out << (*it)->text(0);
        ++it;
    }
    return out;
}

/// A block of 2 x 1 x 0.5 mm, k 2 W/(m K), its bottom held at 300 K and q
/// (1e4 W/m^2) flowing in through its top, its walls insulated: T = 300 K +
/// q z / k, linear in z - exact on order 1. As a tool takes it, JSON.
/// A cantilever 4 mm long, 1 mm square, of a solid of order 2: its left face
/// fixed, its right pushed down by 10 MPa (10 N).
QJsonObject loadedBeam()
{
    Model m = Model::blank3d();
    m.component().props.insert(QStringLiteral("unit"), QStringLiteral("mm"));
    FNode box = m.make(QStringLiteral("box"));
    box.label = QStringLiteral("beam");
    box.props.insert(QStringLiteral("position"), QJsonArray{QStringLiteral("0"), QStringLiteral("0")});
    box.props.insert(QStringLiteral("size"), QJsonArray{QStringLiteral("4"), QStringLiteral("1")});
    box.props.insert(QStringLiteral("z"), QStringLiteral("0"));
    box.props.insert(QStringLiteral("height"), QStringLiteral("1"));
    m.add(m.geometry().tag, box);
    FNode solid = m.make(QStringLiteral("solid"));
    const QString sm = solid.tag;
    m.add(m.component().tag, solid);
    for (FNode& c : m.find(sm)->children)
        if (c.type == QLatin1String("solid/elastic")) {
            c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
            c.props.insert(QStringLiteral("E"), QStringLiteral("200[GPa]"));
            c.props.insert(QStringLiteral("nu"), QStringLiteral("0.3"));
        }
    auto side = [](const QString& which) { return QJsonObject{{QStringLiteral("of"), QJsonArray{QStringLiteral("beam")}}, {QStringLiteral("side"), which}}; };
    FNode fixed = m.make(QStringLiteral("solid/fixed"));
    fixed.props.insert(QStringLiteral("selection"), side(QStringLiteral("left")));
    m.add(sm, fixed);
    FNode load = m.make(QStringLiteral("solid/load"));
    load.props.insert(QStringLiteral("selection"), side(QStringLiteral("right")));
    load.props.insert(QStringLiteral("Fz"), QStringLiteral("-10[MPa]"));
    m.add(sm, load);
    m.mesh().props.insert(QStringLiteral("custom"), true);
    m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("0.5"));
    return QJsonDocument::fromJson(m.toJson()).object();
}

QJsonObject heatedBlock()
{
    Model m = Model::blank3d();
    m.component().props.insert(QStringLiteral("unit"), QStringLiteral("mm"));
    Model::Parameter q;
    q.name = QStringLiteral("q");
    q.expression = QStringLiteral("1e4[W/m^2]");
    m.setParameters({q});
    FNode box = m.make(QStringLiteral("box"));
    box.label = QStringLiteral("blk");
    box.props.insert(QStringLiteral("position"), QJsonArray{QStringLiteral("0"), QStringLiteral("0")});
    box.props.insert(QStringLiteral("size"), QJsonArray{QStringLiteral("2"), QStringLiteral("1")});
    box.props.insert(QStringLiteral("z"), QStringLiteral("0"));
    box.props.insert(QStringLiteral("height"), QStringLiteral("0.5"));
    m.add(m.geometry().tag, box);
    FNode heat = m.make(QStringLiteral("heat"));
    heat.props.insert(QStringLiteral("order"), QStringLiteral("1"));
    const QString ht = heat.tag;
    m.add(m.component().tag, heat);
    for (FNode& c : m.find(ht)->children)
        if (c.type == QLatin1String("heat/solid")) {
            c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
            c.props.insert(QStringLiteral("k"), QStringLiteral("2[W/(m*K)]"));
        }
    auto side = [](const QString& which) {
        QJsonArray of;
        of.append(QStringLiteral("blk"));
        return QJsonObject{{QStringLiteral("of"), of}, {QStringLiteral("side"), which}};
    };
    FNode bottom = m.make(QStringLiteral("heat/temperature"));
    bottom.props.insert(QStringLiteral("selection"), side(QStringLiteral("bottom")));
    bottom.props.insert(QStringLiteral("T0"), QStringLiteral("300[K]"));
    m.add(ht, bottom);
    FNode top = m.make(QStringLiteral("heat/flux"));
    top.props.insert(QStringLiteral("selection"), side(QStringLiteral("top")));
    top.props.insert(QStringLiteral("kind"), QStringLiteral("general"));
    top.props.insert(QStringLiteral("q0"), QStringLiteral("q"));
    m.add(ht, top);
    m.mesh().props.insert(QStringLiteral("custom"), true);
    m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("0.5"));
    return QJsonDocument::fromJson(m.toJson()).object();
}

/// A block (2 x 1 x 0.5 mm, a corner at the origin) and a post beside it (a
/// cylinder of radius 0.5 mm about 4, 0.5, \a postHeight tall): the
/// geometry alone, for the ruler.
QJsonObject blockAndPost(const QString& postHeight = QStringLiteral("0.5"))
{
    Model m = Model::blank3d();
    m.component().props.insert(QStringLiteral("unit"), QStringLiteral("mm"));
    FNode box = m.make(QStringLiteral("box"));
    box.label = QStringLiteral("blk");
    box.props.insert(QStringLiteral("position"), QJsonArray{QStringLiteral("0"), QStringLiteral("0")});
    box.props.insert(QStringLiteral("size"), QJsonArray{QStringLiteral("2"), QStringLiteral("1")});
    box.props.insert(QStringLiteral("z"), QStringLiteral("0"));
    box.props.insert(QStringLiteral("height"), QStringLiteral("0.5"));
    m.add(m.geometry().tag, box);
    FNode post = m.make(QStringLiteral("cylinder"));
    post.label = QStringLiteral("post");
    post.props.insert(QStringLiteral("center"), QJsonArray{QStringLiteral("4"), QStringLiteral("0.5")});
    post.props.insert(QStringLiteral("radius"), QStringLiteral("0.5"));
    post.props.insert(QStringLiteral("z"), QStringLiteral("0"));
    post.props.insert(QStringLiteral("height"), postHeight);
    m.add(m.geometry().tag, post);
    return QJsonDocument::fromJson(m.toJson()).object();
}

/// A block (2 x 1, 0.5 mm high) with a box beside it, touching (2 to 3
/// by 0 to 1, 1 mm high): a step.
QJsonObject blockAndStep()
{
    Model m = Model::blank3d();
    m.component().props.insert(QStringLiteral("unit"), QStringLiteral("mm"));
    auto box = [&m](const QString& label, double x, double w, double height) {
        FNode b = m.make(QStringLiteral("box"));
        b.label = label;
        b.props.insert(QStringLiteral("position"), QJsonArray{QString::number(x), QStringLiteral("0")});
        b.props.insert(QStringLiteral("size"), QJsonArray{QString::number(w), QStringLiteral("1")});
        b.props.insert(QStringLiteral("z"), QStringLiteral("0"));
        b.props.insert(QStringLiteral("height"), QString::number(height));
        m.add(m.geometry().tag, b);
    };
    box(QStringLiteral("blk"), 0, 2, 0.5);
    box(QStringLiteral("step"), 2, 1, 1);
    return QJsonDocument::fromJson(m.toJson()).object();
}

/// A straight silicon wire (0.5 x 0.22 µm, 6 µm long) in oxide, in µm: an
/// eigenmode expansion along x, its ports' TE0 at both ends, a Wavelength
/// Domain step of three wavelengths, a Touchstone export of its S-matrix.
QJsonObject straightWire()
{
    Model m = Model::blank3d();
    m.component().props.insert(QStringLiteral("unit"), QStringLiteral("um"));
    auto box = [&m](const QString& label, double y, double z, double w, double h) {
        FNode b = m.make(QStringLiteral("box"));
        b.label = label;
        b.props.insert(QStringLiteral("position"), QJsonArray{QStringLiteral("0"), QString::number(y)});
        b.props.insert(QStringLiteral("size"), QJsonArray{QStringLiteral("6"), QString::number(w)});
        b.props.insert(QStringLiteral("z"), QString::number(z));
        b.props.insert(QStringLiteral("height"), QString::number(h));
        m.add(m.geometry().tag, b);
    };
    box(QStringLiteral("oxide"), -1.5, -1, 3, 2.22);
    box(QStringLiteral("core"), -0.25, 0, 0.5, 0.22);
    auto material = [&m](const QString& label, const QString& n, const QString& on) {
        FNode mat = m.make(QStringLiteral("material"));
        mat.label = label;
        mat.props.insert(QStringLiteral("n"), n);
        mat.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("objects"), QJsonArray{on}}});
        m.add(m.materials().tag, mat);
    };
    material(QStringLiteral("oxide"), QStringLiteral("1.444"), QStringLiteral("oxide"));
    material(QStringLiteral("silicon"), QStringLiteral("3.476"), QStringLiteral("core"));
    FNode eme = m.make(QStringLiteral("eme"));
    eme.props.insert(QStringLiteral("modes"), 8);
    eme.props.insert(QStringLiteral("resolution"), QStringLiteral("10"));
    const QString tag = eme.tag;
    m.add(m.component().tag, eme);
    for (const char* end : {"start", "end"}) {
        FNode port = m.make(QStringLiteral("eme/port"));
        port.props.insert(QStringLiteral("name"), QLatin1String(end) == QLatin1String("start") ? QStringLiteral("1") : QStringLiteral("2"));
        port.props.insert(QStringLiteral("end"), QString::fromLatin1(end));
        m.add(tag, port);
    }
    // (A Periodic Section over a piece of the uniform wire: five of it in a
    // row, the light through as before.)
    FNode periodic = m.make(QStringLiteral("eme/periodic"));
    periodic.props.insert(QStringLiteral("from"), QStringLiteral("2"));
    periodic.props.insert(QStringLiteral("to"), QStringLiteral("3"));
    periodic.props.insert(QStringLiteral("periods"), QStringLiteral("5"));
    m.add(tag, periodic);
    for (FNode& c : m.root.children)
        if (c.type == QLatin1String("study")) {
            c.children.clear();
            FNode step = m.make(QStringLiteral("wavelength"));
            step.props.insert(QStringLiteral("wavelengths"), QStringLiteral("linspace(1500[nm], 1600[nm], 3)"));
            c.children.push_back(step);
        }
    FNode ts = m.make(QStringLiteral("touchstone"));
    FNode* exports = m.results().child(QStringLiteral("exports"));
    if (exports) m.add(exports->tag, ts);
    m.mesh().props.insert(QStringLiteral("custom"), true);
    m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("1"));
    return QJsonDocument::fromJson(m.toJson()).object();
}

/// A straight silicon wire (0.5 x 0.22 µm, 2 µm long) in oxide 1.5 µm
/// each side, in µm: Electromagnetic Waves, 2.5D, its ports at both ends, a
/// Wavelength Domain step of two wavelengths.
QJsonObject wire25()
{
    Model m = Model::blank3d();
    m.component().props.insert(QStringLiteral("unit"), QStringLiteral("um"));
    auto box = [&m](const QString& label, double y, double z, double w, double h) {
        FNode b = m.make(QStringLiteral("box"));
        b.label = label;
        b.props.insert(QStringLiteral("position"), QJsonArray{QStringLiteral("0"), QString::number(y)});
        b.props.insert(QStringLiteral("size"), QJsonArray{QStringLiteral("2"), QString::number(w)});
        b.props.insert(QStringLiteral("z"), QString::number(z));
        b.props.insert(QStringLiteral("height"), QString::number(h));
        m.add(m.geometry().tag, b);
    };
    box(QStringLiteral("oxide"), -1.5, -1.2, 3, 2.62);
    box(QStringLiteral("core"), -0.25, 0, 0.5, 0.22);
    auto material = [&m](const QString& label, const QString& n, const QString& on) {
        FNode mat = m.make(QStringLiteral("material"));
        mat.label = label;
        mat.props.insert(QStringLiteral("n"), n);
        mat.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("objects"), QJsonArray{on}}});
        m.add(m.materials().tag, mat);
    };
    material(QStringLiteral("oxide"), QStringLiteral("1.444"), QStringLiteral("oxide"));
    material(QStringLiteral("silicon"), QStringLiteral("3.476"), QStringLiteral("core"));
    FNode ewv = m.make(QStringLiteral("waves25"));
    const QString tag = ewv.tag;
    m.add(m.component().tag, ewv);
    for (int k = 0; k < 2; ++k) {
        FNode port = m.make(QStringLiteral("waves25/port"));
        port.props.insert(QStringLiteral("name"), QString::number(k + 1));
        port.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("plane"), QJsonObject{{QStringLiteral("x"), k == 0 ? 0.0 : 2.0}}}});
        m.add(tag, port);
    }
    for (FNode& c : m.root.children)
        if (c.type == QLatin1String("study")) {
            c.children.clear();
            FNode step = m.make(QStringLiteral("wavelength"));
            step.props.insert(QStringLiteral("wavelengths"), QStringLiteral("1500[nm], 1600[nm]"));
            c.children.push_back(step);
        }
    m.mesh().props.insert(QStringLiteral("custom"), true);
    m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("0.6"));
    return QJsonDocument::fromJson(m.toJson()).object();
}

/// A parallel-plate line 50 mm long (εr 2.2, 1 mm between its plates, 2 mm
/// wide, magnetic walls at its sides) between lumped ports at its ends - an
/// Electromagnetic Waves, RF physics solved at five frequencies.
QJsonObject rfLine()
{
    Model m = Model::blank3d();
    m.component().props.insert(QStringLiteral("unit"), QStringLiteral("mm"));
    FNode b = m.make(QStringLiteral("box"));
    b.label = QStringLiteral("line");
    b.props.insert(QStringLiteral("position"), QJsonArray{QStringLiteral("0"), QStringLiteral("0")});
    b.props.insert(QStringLiteral("size"), QJsonArray{QStringLiteral("50"), QStringLiteral("2")});
    b.props.insert(QStringLiteral("z"), QStringLiteral("0"));
    b.props.insert(QStringLiteral("height"), QStringLiteral("1"));
    m.add(m.geometry().tag, b);
    FNode mat = m.make(QStringLiteral("material"));
    mat.label = QStringLiteral("ptfe");
    mat.props.insert(QStringLiteral("epsilonr"), QStringLiteral("2.2"));
    mat.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("objects"), QJsonArray{QStringLiteral("line")}}});
    m.add(m.materials().tag, mat);
    FNode rf = m.make(QStringLiteral("rf3"));
    const QString tag = rf.tag;
    m.add(m.component().tag, rf);
    for (int k = 0; k < 2; ++k) {
        FNode port = m.make(QStringLiteral("rf3/lumpedport"));
        port.props.insert(QStringLiteral("name"), QString::number(k + 1));
        port.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("plane"), QJsonObject{{QStringLiteral("x"), k == 0 ? 0.0 : 50.0}}}});
        m.add(tag, port);
        FNode pmc = m.make(QStringLiteral("rf3/pmc"));
        pmc.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("plane"), QJsonObject{{QStringLiteral("y"), k == 0 ? 0.0 : 2.0}}}});
        m.add(tag, pmc);
    }
    for (FNode& c : m.root.children)
        if (c.type == QLatin1String("study")) {
            c.children.clear();
            FNode step = m.make(QStringLiteral("frequency"));
            step.props.insert(QStringLiteral("frequencies"), QStringLiteral("linspace(1[GHz], 3[GHz], 5)"));
            c.children.push_back(step);
        }
    FNode ts = m.make(QStringLiteral("touchstone"));
    if (FNode* exports = m.results().child(QStringLiteral("exports"))) m.add(exports->tag, ts);
    m.mesh().props.insert(QStringLiteral("custom"), true);
    m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("2.5"));
    return QJsonDocument::fromJson(m.toJson()).object();
}

/// How many pixels of \a image are not its corner's colour.
int drawn(const QImage& image)
{
    const QRgb background = image.pixel(2, 2);
    int n = 0;
    for (int y = 0; y < image.height(); y += 3)
        for (int x = 0; x < image.width(); x += 3) n += image.pixel(x, y) != background ? 1 : 0;
    return n;
}

} // namespace

namespace {
/// The calling thread's CPU time, ms: what a wait on the GUI thread cost it.
double threadCpuMs()
{
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}
} // namespace

class TestMultiphysics3DDoc : public QObject
{
    Q_OBJECT

    QTemporaryDir dir;
    QucsApp* app = nullptr;

    QString path(const QString& name) const { return dir.filePath("workspace/" + name); }
    Multiphysics3DPanel* panel() const { return app->multiphysics3DPanel(); }
    Multiphysics3DDoc* front() const { return qobject_cast<Multiphysics3DDoc*>(app->DocumentTab->currentWidget()); }
    /// A tool called as Claude calls it, its answer waited for.
    QJsonObject call(const QString& tool, const QJsonObject& args) { return app->findChild<QucsControl*>()->callNow(tool, args, 300000); }
    static bool failed(const QJsonObject& r) { return r.value(QStringLiteral("isError")).toBool(); }
    static QString text(const QJsonObject& r) { return QucsControl::textOf(r); }
    static QJsonObject json(const QJsonObject& r) { return QJsonDocument::fromJson(text(r).toUtf8()).object(); }
    /// An answer's values (fem_evaluate's) in SI, in their order.
    static QList<double> si(const QJsonObject& r)
    {
        QList<double> out;
        for (const QJsonValue& v : json(r).value(QStringLiteral("values")).toArray()) out << v.toObject().value(QStringLiteral("SI")).toDouble(qQNaN());
        return out;
    }
    Multiphysics3DDoc* open(const QString& file)
    {
        if (!app->gotoPage(file)) return nullptr;
        return front();
    }
    /// An example copied into the workspace.
    QString copyOf(const QString& name)
    {
        const QString to = path(name);
        QFile::remove(to);
        QFile::copy(examples() + name, to);
        QFile(to).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        return to;
    }
    /// The chip heater on a finer mesh: a job of some 2 s in Release (its
    /// mesh of 190,000 prisms the most of it), its progress row sure to be
    /// shown while it works. On its own mesh it is done in 0.4 s, the row
    /// shown at 0.3. (A coarser one is no surer: at hmax 4 it took 1 s, at
    /// 3 a quarter of that.)
    Multiphysics3DDoc* slowHeater()
    {
        Multiphysics3DDoc* doc = open(copyOf(QStringLiteral("chip_heater.qfem3d")));
        if (!doc || !doc->waitForIdle()) return nullptr;
        Model m = doc->model();
        m.mesh().props.insert(QStringLiteral("custom"), true);
        m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("1.5"));
        if (!doc->setModel(m, QStringLiteral("a finer mesh")) || !doc->waitForIdle()) return nullptr;
        return doc;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(dir.isValid());
        useIsolatedSettings(dir.filePath("settings"));
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        QucsSettings.firstRun = false;
        QucsSettings.maxUndo = 20;
        QucsSettings.NgspiceExecutable = QStandardPaths::findExecutable("false");
        QucsSettings.S4Qworkdir = dir.filePath("s4q");
        QucsSettings.tempFilesDir.setPath(dir.filePath("s4q"));
        QDir().mkpath(dir.filePath("s4q"));
        QDir().mkpath(dir.filePath("workspace"));
        QucsSettings.qucsWorkspaceDir.setPath(dir.filePath("workspace"));
        QucsSettings.QucsWorkDir.setPath(dir.filePath("workspace"));
        QucsSettings.ExamplesDir = QStringLiteral(QUCS_EXAMPLES_DIR "/");
        QucsVersion = VersionTriplet(PACKAGE_VERSION);
        QucsSettings.font = QApplication::font();
        QucsSettings.appFont = QApplication::font();
        QucsSettings.textFont = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        Module::registerModules();
        app = new QucsApp(false);
        QucsMain = app;
        app->resize(1300, 900);
        app->show();
        QVERIFY(panel() != nullptr);
    }

    void aTabIsNotFreedUnderItsOwnDialogs()
    {
        // Every document closed while one of the tab's dialogs is up (a
        // tool's close_document, quitting): the tab freed under it, and with
        // it the dialog - its call's own, on the stack - freed twice. Freed
        // once the call has returned.
        const auto underADialog = [this](const char* what, const std::function<void(Multiphysics3DDoc*)>& opening) {
            QPointer<Multiphysics3DDoc> doc = open(copyOf(QStringLiteral("chip_heater.qfem3d")));
            QVERIFY2(doc, what);
            QObject waiting;   // (the check dropped with it, were no dialog shown)
            bool closed = false, inside = false;
            QTimer::singleShot(0, &waiting, [this, &closed, &inside, doc] {
                QWidget* dialog = QApplication::activeModalWidget();
                inside = dialog != nullptr && doc && doc->inADialog();
                closed = app->closeAllFiles();
                if (auto* d = qobject_cast<QDialog*>(dialog)) d->reject();
            });
            opening(doc);
            QVERIFY2(inside, what);
            QVERIFY2(closed, what);
            QVERIFY2(doc, what);   // (still there: its call ran on)
            QTRY_VERIFY2(!doc, what);
        };
        const auto otherColour = [](Multiphysics3DDoc* doc) {
            for (QAction* a : doc->penButton()->findChildren<QAction*>())
                if (a->text().startsWith(QStringLiteral("Other Colour"))) return a->trigger();
        };
        underADialog("the pen's colour", otherColour);
        for (const char* name : {"mp3Export_step", "mp3Export_animation"}) {
            if (QTest::currentTestFailed()) return;
            underADialog(name, [name](Multiphysics3DDoc* doc) {
                if (auto* a = doc->findChild<QAction*>(QLatin1String(name))) a->trigger();
            });
        }
    }

    void cleanupTestCase()
    {
        app->closeAllFiles();
        delete app;
        QucsMain = nullptr;
    }

    void cleanup()
    {
        for (QucsDoc* d : app->allDocuments()) {
            if (auto* doc = dynamic_cast<Multiphysics3DDoc*>(d)) {
                doc->cancel();
                doc->waitForIdle(30000);
            }
            d->setDocChanged(false);
        }
        app->closeAllFiles();
    }

    /// Its tab in the dock after Multiphysics, a page of its own name; its
    /// menu after Multiphysics'; its examples on the start page.
    void inTheWindow()
    {
        const int mp = app->sidePage(QucsApp::SidePage::Multiphysics);
        const int mp3 = app->sidePage(QucsApp::SidePage::Multiphysics3D);
        QVERIFY(mp >= 0 && mp3 == mp + 1);
        QCOMPARE(QucsApp::sidePageName(QucsApp::SidePage::Multiphysics3D), QStringLiteral("multiphysics 3d"));
        QVERIFY(app->showSidePage(QucsApp::SidePage::Multiphysics3D));
        QCOMPARE(app->currentSidePageName(), QStringLiteral("multiphysics 3d"));
        QVERIFY(app->showSidePageNamed(QStringLiteral("multiphysics")));
        const QList<QAction*> bar = app->menuBar()->actions();
        const int menu2 = int(bar.indexOf(app->multiphysicsMenu()->menuAction()));
        const int menu3 = int(bar.indexOf(app->multiphysics3DMenu()->menuAction()));
        QVERIFY(menu2 >= 0 && menu3 == menu2 + 1);
        QVERIFY(QucsApp::isMultiphysics3DFile(QStringLiteral("a/b.qfem3d")) && QucsApp::isMultiphysics3DFile(QStringLiteral("B.QFEM3D")));
        QVERIFY(!QucsApp::isMultiphysics3DFile(QStringLiteral("a.qfem")) && !QucsApp::isMultiphysicsFile(QStringLiteral("a.qfem3d")));
        QCOMPARE(panel()->pages()->currentWidget(), panel()->pages()->widget(0));
        QCOMPARE(panel()->exampleList()->count(), 7);
    }

    /// A new 3D model: a tab, the tree a 3D model's - its study, its results'
    /// derived values and exports; the component a 3D one.
    void aNewModel()
    {
        Multiphysics3DDoc* doc = app->newMultiphysics3DModel();
        QVERIFY(doc && front() == doc);
        QVERIFY(doc->model().is3D());
        QCOMPARE(app->currentSidePageName(), QStringLiteral("multiphysics 3d"));
        QCOMPARE(panel()->document(), doc);
        QVERIFY(panel()->pages()->currentIndex() == 1);
        const QStringList shown = titles(panel()->tree());
        QVERIFY2(shown.contains(QStringLiteral("untitled.qfem3d")) && shown.contains(QStringLiteral("Component (3D)"))
                     && shown.contains(QStringLiteral("Geometry")) && shown.contains(QStringLiteral("Form Union"))
                     && shown.contains(QStringLiteral("Materials")) && shown.contains(QStringLiteral("Mesh")),
                 qPrintable(shown.join(QStringLiteral(", "))));
        QVERIFY2(shown.contains(QStringLiteral("Results")) && shown.contains(QStringLiteral("Derived Values")) && shown.contains(QStringLiteral("Study 1"))
                     && shown.contains(QStringLiteral("Stationary")),
                 qPrintable(shown.join(QStringLiteral(", "))));
        // Nothing to build yet: not built.
        QVERIFY(doc->waitForIdle());
        QVERIFY(!doc->geometry().topology);
        QCOMPARE(itemOf(panel()->tree(), doc->model().geometry().tag)->text(1), QStringLiteral("not built"));
        // What may be added to its geometry: solids, not a plan's shapes.
        QMenu* menu = panel()->menuFor(doc->model().geometry().tag);
        QStringList adds;
        for (QAction* a : menu->actions())
            if (a->menu())
                for (QAction* b : a->menu()->actions()) adds << b->text();
        delete menu;
        QVERIFY2(adds.contains(QStringLiteral("Box")) && adds.contains(QStringLiteral("Extrude")) && adds.contains(QStringLiteral("Layer Stack"))
                     && adds.contains(QStringLiteral("Union")) && !adds.contains(QStringLiteral("Rectangle")),
                 qPrintable(adds.join(QStringLiteral(", "))));
        // A named selection's level: edges too, in 3D.
        const QString sel = panel()->addNode(doc->model().component().child(QStringLiteral("selections"))->tag, QStringLiteral("selection"));
        QVERIFY(!sel.isEmpty());
        panel()->selectNode(sel);
        QCOMPARE(valuesOf(qobject_cast<QComboBox*>(panel()->editorFor(QStringLiteral("level")))),
                 (QStringList{QStringLiteral("domain"), QStringLiteral("boundary"), QStringLiteral("point"), QStringLiteral("edge")}));
    }

    /// The 2D panel keeps to a 2D model's kinds: no Box in its geometry's
    /// menu, no edges for its selections.
    void theTwoDPanelKeepsToTwoD()
    {
        MultiphysicsDoc* doc = app->newMultiphysicsModel();
        QVERIFY(doc);
        MultiphysicsPanel* flat = app->multiphysicsPanel();
        const QStringList adds = addsOf(flat->menuFor(doc->model().geometry().tag));
        QVERIFY2(adds.contains(QStringLiteral("Rectangle")) && adds.contains(QStringLiteral("Union")) && !adds.contains(QStringLiteral("Box"))
                     && !adds.contains(QStringLiteral("Extrude")) && !adds.contains(QStringLiteral("Layer Stack")),
                 qPrintable(adds.join(QStringLiteral(", "))));
        const QString sel = flat->addNode(doc->model().component().child(QStringLiteral("selections"))->tag, QStringLiteral("selection"));
        QVERIFY(!sel.isEmpty());
        flat->selectNode(sel);
        QCOMPARE(valuesOf(qobject_cast<QComboBox*>(flat->editorFor(QStringLiteral("level")))),
                 (QStringList{QStringLiteral("domain"), QStringLiteral("boundary"), QStringLiteral("point")}));
    }

    /// Solids added and edited through the panel: the geometry built after
    /// each, each a step of Undo.
    void solidsThroughThePanel()
    {
        Multiphysics3DDoc* doc = app->newMultiphysics3DModel();
        const QString box = panel()->addNode(doc->model().geometry().tag, QStringLiteral("box"));
        QVERIFY(!box.isEmpty());
        QVERIFY(doc->waitForIdle());
        QVERIFY(doc->geometry().ok());
        QCOMPARE(int(doc->geometry().topology->domains.size()), 1);
        QCOMPARE(int(doc->geometry().topology->faces.size()), 6);
        QTreeWidgetItem* geometry = itemOf(panel()->tree(), doc->model().geometry().tag);
        QVERIFY(geometry);
        QTRY_COMPARE(geometry->text(1), QStringLiteral("1 domain"));
        // Its height edited in its settings.
        panel()->selectNode(box);
        auto* height = qobject_cast<QLineEdit*>(panel()->editorFor(QStringLiteral("height")));
        QVERIFY(height);
        height->setText(QStringLiteral("2.5"));
        emit height->editingFinished();
        QCOMPARE(doc->model().find(box)->text(QStringLiteral("height")), QStringLiteral("2.5"));
        QVERIFY(doc->waitForIdle());
        QVERIFY(std::abs(doc->geometry().topology->domains[0].volume - 2.5) < 1e-9);
        // An extrude and its sketch: a solid of the sketch's rectangle.
        const QString ext = panel()->addNode(doc->model().geometry().tag, QStringLiteral("extrude"));
        QVERIFY(!ext.isEmpty());
        QMenu* menu = panel()->menuFor(ext);
        QStringList adds;
        for (QAction* a : menu->actions())
            if (a->menu())
                for (QAction* b : a->menu()->actions()) adds << b->text();
        delete menu;
        QVERIFY2(adds.contains(QStringLiteral("Rectangle")) && !adds.contains(QStringLiteral("Box")), qPrintable(adds.join(QStringLiteral(", "))));
        const QString rect = panel()->addNode(ext, QStringLiteral("rectangle"));
        QVERIFY(!rect.isEmpty());
        doc->editNode(rect, [](FNode& n) { n.props.insert(QStringLiteral("position"), QJsonArray{QStringLiteral("3"), QStringLiteral("0")}); },
                      QStringLiteral("move"));
        QVERIFY(doc->waitForIdle());
        QVERIFY2(doc->geometry().ok(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        QCOMPARE(int(doc->geometry().topology->domains.size()), 2);
        // Undo, redo: the geometry follows. Moved back, the rectangle's solid
        // is in the box: what the two share a domain of its own, under the
        // box's own above it.
        doc->undo();
        QVERIFY(doc->waitForIdle());
        QCOMPARE(doc->model().find(rect)->pair(QStringLiteral("position")), (QStringList{QStringLiteral("0"), QStringLiteral("0")}));
        QCOMPARE(int(doc->geometry().topology->domains.size()), 2);
        QCOMPARE(doc->geometry().topology->domains[0].objects.size(), 2);
        doc->redo();
        QVERIFY(doc->waitForIdle());
        QCOMPARE(int(doc->geometry().topology->domains.size()), 2);
        QCOMPARE(doc->geometry().topology->domains[0].objects.size(), 1);
        // A sketch's object chosen: its solid drawn, the rest as edges.
        panel()->selectNode(rect);
        QCOMPARE(doc->highlightLevel(), Level::Domain);
        QCOMPARE(doc->highlighted().size(), 1);
        // A feature that fails: said, marked in the tree.
        doc->editNode(box, [](FNode& n) { n.props.insert(QStringLiteral("height"), QStringLiteral("0")); }, QStringLiteral("flat"));
        QVERIFY(doc->waitForIdle());
        QVERIFY(!doc->geometry().ok());
        QTRY_COMPARE(itemOf(panel()->tree(), box)->text(1), QStringLiteral("error"));
        QVERIFY(doc->messages().join(QStringLiteral("\n")).contains(QStringLiteral("height must be more than 0")));
    }

    /// The examples: opened in tabs of their own, built and meshed; a
    /// selection drawn; the file written as it was read.
    // The view bar's Draw menu - the geometry's vertices and edges, the
    // mesh's nodes - and the toolbar's Export: the geometry and the mesh as
    // built to files, a mesh asked for before it is built refused.
    void drawingAndExporting()
    {
        Multiphysics3DDoc* doc = open(copyOf(QStringLiteral("chip_heater.qfem3d")));
        QVERIFY(doc && doc->waitForIdle());
        QVERIFY2(doc->geometry().ok(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        doc->showGeometry();
        QVERIFY(doc->drawsVertices() && doc->drawsEdges() && !doc->drawsNodes());
        QVERIFY(!doc->view()->scene().dots.empty() && !doc->view()->scene().lines.empty());
        QMenu* draw = doc->drawButton()->menu();
        QVERIFY(draw);
        QAction* vertices = draw->findChild<QAction*>(QStringLiteral("mp3DrawVertices"));
        QAction* edges = draw->findChild<QAction*>(QStringLiteral("mp3DrawEdges"));
        QAction* nodes = draw->findChild<QAction*>(QStringLiteral("mp3DrawNodes"));
        QVERIFY(vertices && edges && nodes);
        vertices->trigger();
        QVERIFY(!doc->drawsVertices() && doc->view()->scene().dots.empty() && !doc->view()->scene().lines.empty());
        edges->trigger();
        QVERIFY(doc->view()->scene().lines.empty() && !doc->view()->scene().triangles.empty());
        doc->setDrawn(true, true, false);
        QVERIFY(vertices->isChecked() && edges->isChecked() && !nodes->isChecked());
        QVERIFY(!doc->view()->scene().dots.empty());
        // Perspective, its check and the view's camera one: set from either.
        QAction* perspective = draw->findChild<QAction*>(QStringLiteral("mp3Perspective"));
        QVERIFY(perspective && perspective->isCheckable() && !perspective->isChecked() && !doc->view()->perspective());
        perspective->trigger();
        QVERIFY(doc->view()->perspective());
        doc->view()->setPerspective(false);
        QVERIFY(!perspective->isChecked());
        // Export: the mesh not built yet, refused; the geometry written.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY2(doc->exportTo(dir.filePath(QStringLiteral("x.msh")), QStringLiteral("msh")).contains(QStringLiteral("Build the mesh first")),
                 "a mesh not built");
        for (const char* format : {"step", "stl", "stlbinary", "obj"}) {
            const QString path = dir.filePath(QStringLiteral("chip.") + QString::fromLatin1(format));
            const QString why = doc->exportTo(path, QString::fromLatin1(format));
            QVERIFY2(why.isEmpty(), qPrintable(why));
            QVERIFY(QFileInfo(path).size() > 1000);
        }
        QFile step(dir.filePath(QStringLiteral("chip.step")));
        QVERIFY(step.open(QIODevice::ReadOnly));
        const QByteArray text = step.readAll();
        QVERIFY(text.startsWith("ISO-10303-21;"));
        QCOMPARE(int(text.count("=MANIFOLD_SOLID_BREP(")), int(doc->geometry().topology->domains.size()));
        QCOMPARE(doc->exportButton()->menu()->actions().size(), 9);   // (six, the animation, two separators)
        // The mesh: its nodes drawn where asked, then written.
        doc->buildMesh();
        QVERIFY(doc->waitForIdle());
        QVERIFY(doc->mesh() && !doc->meshStale());
        QVERIFY(doc->view()->scene().dots.empty());
        nodes->trigger();
        QVERIFY(doc->drawsNodes() && !doc->view()->scene().dots.empty());
        for (const char* format : {"msh", "inp", "bdf"}) {
            const QString why = doc->exportTo(dir.filePath(QStringLiteral("chip.") + QString::fromLatin1(format)), QString::fromLatin1(format));
            QVERIFY2(why.isEmpty(), qPrintable(why));
        }
        QFile msh(dir.filePath(QStringLiteral("chip.msh")));
        QVERIFY(msh.open(QIODevice::ReadOnly) && msh.readAll().startsWith("$MeshFormat\n4.1"));
        QVERIFY(doc->exportTo(dir.filePath(QStringLiteral("x.dwg")), QStringLiteral("dwg")).contains(QStringLiteral("not a format")));
        // The geometry changed: its mesh no longer the one built, refused.
        QString box;
        for (const FNode& c : doc->model().geometry().children)
            if (c.type == QLatin1String("box") && box.isEmpty()) box = c.tag;
        QVERIFY(!box.isEmpty());
        QVERIFY(doc->editNode(box, [](FNode& n) { n.props.insert(QStringLiteral("height"), QStringLiteral("7")); }, QStringLiteral("taller")));
        QVERIFY(doc->meshStale());
        QVERIFY2(doc->exportTo(dir.filePath(QStringLiteral("y.msh")), QStringLiteral("msh")).contains(QStringLiteral("Build the mesh first")), "a stale mesh");
        QVERIFY(doc->waitForIdle());
    }

    void theExamples()
    {
        Multiphysics3DDoc* doc = open(copyOf(QStringLiteral("chip_heater.qfem3d")));
        QVERIFY(doc);
        QVERIFY(doc->waitForIdle());
        QVERIFY2(doc->geometry().ok(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        const Topology3& t = *doc->geometry().topology;
        // The substrate, the oxide, the via in it, the heater on it.
        QCOMPARE(int(t.domains.size()), 4);
        QCOMPARE(t.objectNames, (QStringList{QStringLiteral("substrate"), QStringLiteral("oxide"), QStringLiteral("heater"), QStringLiteral("via")}));
        doc->buildMesh();
        QVERIFY(doc->waitForIdle());
        QVERIFY2(doc->mesh() && !doc->meshStale(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        QCOMPARE(doc->show(), Multiphysics3DDoc::Show::Mesh);
        QVERIFY(doc->mesh()->prisms.size() > 100);
        QTRY_VERIFY(itemOf(panel()->tree(), doc->model().mesh().tag)->text(1).endsWith(QStringLiteral("prisms")));
        QVERIFY(!doc->view()->scene().triangles.empty());
        QVERIFY(drawn(doc->view()->picture()) > 100);
        // A material's selection (the substrate's layer): its domain drawn.
        doc->showGeometry();
        const FNode* silicon = nullptr;
        for (const FNode& m : doc->model().materials().children)
            if (m.label == QLatin1String("Silicon")) silicon = &m;
        QVERIFY(silicon);
        panel()->selectNode(silicon->tag);
        QCOMPARE(doc->highlightLevel(), Level::Domain);
        QCOMPARE(doc->highlighted(), QVector<int>{0});
        // Written as it was read.
        QFile read(doc->getDocName());
        QVERIFY(read.open(QIODevice::ReadOnly));
        const std::optional<Model> before = Model::fromJson(read.readAll());
        QVERIFY(before);
        QCOMPARE(doc->save(), 0);
        QFile written(doc->getDocName());
        QVERIFY(written.open(QIODevice::ReadOnly));
        const QByteArray bytes = written.readAll();
        QVERIFY(bytes.contains("qucs-s multiphysics 3d 1"));
        QCOMPARE(Model::fromJson(bytes)->toJson(), before->toJson());
        // The other: a sketch's ring on a plate.
        Multiphysics3DDoc* ring = open(copyOf(QStringLiteral("extruded_ring.qfem3d")));
        QVERIFY(ring && ring != doc);
        QVERIFY(ring->waitForIdle());
        QVERIFY2(ring->geometry().ok(), qPrintable(ring->messages().join(QStringLiteral("\n"))));
        QCOMPARE(ring->geometry().topology->objectNames, (QStringList{QStringLiteral("plate"), QStringLiteral("band")}));
        QCOMPARE(int(ring->geometry().topology->domains.size()), 2);
    }

    /// A tab closed while its geometry builds - a build that does not ask
    /// whether to stop, 400 circles on one another - closes at once: the
    /// build told to stop, left to end on its own (the job holds what it
    /// reads), its thread gone after. The tab waited for the job, and one
    /// that never ended - an Array of 2 by 2147483647 copies, its count
    /// made -2 as ints - hung the program.
    void closedWhileItBuilds()
    {
        const auto model = [](const char* nx, const char* ny) {
            return QStringLiteral(R"({"format": "qucs-s multiphysics 3d 1", "components": [{"unit": "mm", "space": "3D", "geometry": [
                {"type": "extrude", "label": "rod", "z": "0", "height": "1", "features": [
                    {"type": "circle", "label": "c", "radius": "1"},
                    {"type": "array", "label": "many", "input": ["c"], "count": ["%1", "%2"], "displacement": ["0", "0"]}]}]}]})")
                .arg(QLatin1String(nx), QLatin1String(ny))
                .toUtf8();
        };
        // The count past its limit refused, said.
        QFile f(path(QStringLiteral("endless.qfem3d")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(model("2", "2147483647"));
        f.close();
        Multiphysics3DDoc* endless = open(f.fileName());
        QVERIFY(endless);
        QVERIFY(endless->waitForIdle(30000));
        QVERIFY(!endless->geometry().ok());
        QVERIFY2(endless->messages().join(QStringLiteral("\n")).contains(QStringLiteral("1 to 10000 copies")),
                 qPrintable(endless->messages().join(QStringLiteral("\n"))));
        app->closeAllFiles();
        // Closed while it builds.
        QFile g(path(QStringLiteral("slow.qfem3d")));
        QVERIFY(g.open(QIODevice::WriteOnly));
        g.write(model("400", "1"));
        g.close();
        Multiphysics3DDoc* slow = open(g.fileName());
        QVERIFY(slow);
        QTRY_VERIFY_WITH_TIMEOUT(slow->jobThread() != nullptr, 10000);
        QPointer<QThread> thread = slow->jobThread();
        QTest::qWait(300);
        QVERIFY2(!thread.isNull() && thread->isRunning(), "still building when it is closed");
        // (One waiting for its job - fem_stop - told whether it ended, after
        // the tab has gone: told it had, of a build left running on, fem_stop
        // said "stopped" of work that went on for its hour.)
        int told = 0;
        bool saidEnded = false;
        slow->whenJobEnds(600000, [&told, &saidEnded](bool ended) {
            ++told;
            saidEnded = ended;
        });
        QElapsedTimer t;
        t.start();
        slow->setDocChanged(false);
        app->closeAllFiles();
        const bool leftRunning = !thread.isNull() && thread->isRunning();
        QVERIFY2(t.elapsed() < 8000, qPrintable(QString::number(t.elapsed())));
        qInfo("closed in %lld ms, its build %s", t.elapsed(), leftRunning ? "left to end" : "ended");
        QTRY_COMPARE_WITH_TIMEOUT(told, 1, 5000);
        QCOMPARE(saidEnded, !leftRunning);
        QTRY_VERIFY_WITH_TIMEOUT(thread.isNull(), 600000);
    }

    /// The chip heater solved through its tab (Compute; F2): the solution
    /// shown, its faces coloured by ht.T under its legend, its heat the
    /// heater's power, its globals said, none colder than its back; another
    /// plot, the cut's slice; an edit leaves it stale, said, and twice the
    /// power a little more than twice the rise - silicon's k falls as it
    /// warms.
    void aModelSolvedInItsTab()
    {
        Multiphysics3DDoc* doc = open(copyOf(QStringLiteral("chip_heater.qfem3d")));
        QVERIFY(doc && doc->waitForIdle());
        auto* compute = doc->findChild<QToolButton*>(QStringLiteral("mp3Compute"));
        QVERIFY(compute);
        compute->click();
        QVERIFY(doc->waitForIdle(300000));
        QVERIFY2(doc->solution() && !doc->solutionStale(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        QCOMPARE(doc->show(), Multiphysics3DDoc::Show::Solution);
        const Solution3& s = *doc->solution();
        const double P = s.global(QStringLiteral("ht.P")).value_or(0);
        QVERIFY2(std::abs(P - 10e-3) < 1e-9, qPrintable(s.globalText(QStringLiteral("ht.P"))));
        const double rise = s.global(QStringLiteral("ht.Tmax")).value_or(0) - 293.15;
        QVERIFY2(rise > 0.1 && rise < 100, qPrintable(s.globalText(QStringLiteral("ht.Tmax"))));
        QVERIFY(s.global(QStringLiteral("ht.Tmin")).value_or(0) >= 293.15 - 1e-9);
        const QString said = doc->messages().join(QStringLiteral("\n"));
        QVERIFY2(said.contains(QStringLiteral("ht.Tmax = ")) && said.contains(QStringLiteral("algebraic multigrid")), qPrintable(said));
        // Its faces coloured by their values, under a legend of ht.T.
        int shaded = 0;
        for (const View3D::Triangle& t : doc->view()->scene().triangles) shaded += t.shaded ? 1 : 0;
        QVERIFY(shaded > 100);
        QVERIFY(doc->view()->legend().shown);
        QVERIFY2(doc->view()->legend().title.startsWith(QStringLiteral("ht.T")), qPrintable(doc->view()->legend().title));
        QVERIFY(std::abs(doc->plotRange().second - s.global(QStringLiteral("ht.Tmax")).value_or(0)) < 1e-9 * 300);
        QVERIFY(drawn(doc->view()->picture()) > 100);
        // Another plot; a bad one said, the last good one's range kept.
        doc->setPlotExpression(QStringLiteral("ht.normq"));
        QVERIFY(doc->view()->legend().title.startsWith(QStringLiteral("ht.normq")));
        QVERIFY(doc->plotRange().second > 1e3);
        doc->setPlotExpression(QStringLiteral("ht.nothing"));
        QVERIFY(doc->messages().last().contains(QStringLiteral("ht.nothing")));
        doc->setPlotExpression(QStringLiteral("ht.T"));
        // Cut across z through the oxide: the slice's triangles too.
        const int before = int(doc->view()->scene().triangles.size());
        auto* clip = doc->findChild<QComboBox*>(QStringLiteral("mp3Clip"));
        auto* at = doc->findChild<QSlider*>(QStringLiteral("mp3ClipAt"));
        QVERIFY(clip && at);
        clip->setCurrentIndex(3);
        emit clip->activated(3);
        at->setValue(90);
        QVERIFY2(int(doc->view()->scene().triangles.size()) > before, qPrintable(QStringLiteral("%1, then %2").arg(before).arg(doc->view()->scene().triangles.size())));
        clip->setCurrentIndex(0);
        emit clip->activated(0);
        // An edit: stale, said beside the bar; twice the power, twice the rise
        // (F2 as Compute).
        Model m = doc->model();
        QList<Model::Parameter> ps = m.parameters();
        for (Model::Parameter& p : ps)
            if (p.name == QLatin1String("P")) p.expression = QStringLiteral("20[mW]");
        m.setParameters(ps);
        QVERIFY(doc->setModel(m, QStringLiteral("power")));
        QVERIFY(doc->solutionStale());
        const QLabel* stage = doc->findChild<QLabel*>(QStringLiteral("mp3Stage"));
        QVERIFY(stage && stage->isVisible() && stage->text().contains(QStringLiteral("Compute again")));
        app->slotSimulate(doc);
        QVERIFY(doc->waitForIdle(300000));
        QVERIFY2(doc->solution() && !doc->solutionStale(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        const double rise2 = doc->solution()->global(QStringLiteral("ht.Tmax")).value_or(0) - 293.15;
        QVERIFY2(rise2 > 2 * rise && rise2 < 2.05 * rise, qPrintable(QStringLiteral("%1, then %2").arg(rise).arg(rise2)));
        QVERIFY(!stage->isVisible());
    }

    /// A step in time computed in the tab: its output times in the Time box,
    /// the last shown; an earlier one chosen, the plot, its range and the
    /// globals are of that time. A model at rest shows no Time box.
    // Waited for while it solves, the GUI goes on and its run loop sleeps
    // between events: the wait once called processEvents in a loop of its
    // own (with a 2 ms nap), which never let it sleep - on Cocoa 312 ms of
    // the GUI thread's 765 - and on macOS a window opened meanwhile (a Save
    // panel) reaches the screen as the run loop goes to sleep. It ends as
    // the solve does.
    void aModelWaitedForLeavesTheGuiThreadIdle()
    {
        Multiphysics3DDoc* doc = open(copyOf(QStringLiteral("chip_heater.qfem3d")));
        QVERIFY(doc && doc->waitForIdle());
        doc->compute();
        QVERIFY(doc->isBusy());
        QElapsedTimer t;
        t.start();
        qint64 ended = -1;
        const QMetaObject::Connection c = connect(doc, &Multiphysics3DDoc::stateChanged, this, [&] {
            if (ended < 0 && !doc->isBusy()) ended = t.elapsed();
        });
        // (How often the run loop went to sleep: never, in a loop of
        //  processEvents - what keeps a new window off macOS's screen.)
        int slept = 0;
        const QMetaObject::Connection s = connect(QAbstractEventDispatcher::instance(), &QAbstractEventDispatcher::aboutToBlock, this,
                                                  [&slept] { ++slept; });
        // (What it is doing, as fem_describe's "at work" says it: the
        //  physics and its phase, not "Solving" alone.)
        QStringList progress;
        QTimer poll;
        connect(&poll, &QTimer::timeout, this, [&] {
            if (const QString p = doc->jobProgress(); !p.isEmpty() && !progress.contains(p)) progress << p;
        });
        poll.start(5);
        const double before = threadCpuMs();
        QVERIFY(doc->waitForIdle(300000));
        const double used = threadCpuMs() - before;
        const qint64 wall = t.elapsed();
        poll.stop();
        disconnect(c);
        disconnect(s);
        const bool told = std::any_of(progress.begin(), progress.end(), [](const QString& p) { return p.startsWith(QStringLiteral("Solving: ")) && p.contains(QStringLiteral(": solving")); });
        QVERIFY2(told, qPrintable(progress.join(QLatin1Char('\n'))));
        qInfo("solved in %lld ms, the GUI thread busy %.0f ms of it, asleep %d times", wall, used, slept);
        QVERIFY2(slept >= wall / 100, qPrintable(QStringLiteral("the run loop slept %1 times in %2 ms").arg(slept).arg(wall)));
        QVERIFY2(ended >= 0 && wall - ended < 500, qPrintable(QStringLiteral("solved at %1 ms, the wait back at %2").arg(ended).arg(wall)));
        QVERIFY2(wall >= 300, qPrintable(QStringLiteral("solved in %1 ms: too quick to tell").arg(wall)));
        // (Its CPU said, not judged: the wait takes in drawing the solution
        //  once solved, 0.1 to 0.3 s on Cocoa; offscreen, a loop of
        //  processEvents napping 2 ms costs as little as a wait that sleeps.)
        QVERIFY(doc->solution() && !doc->solutionStale());
    }

    /// The work going on in its row under the toolbars: a job of
    /// milliseconds never shows it, the view not jumping; a longer one shows
    /// its stage, its bar and Cancel once it has taken a quarter of a second,
    /// and Cancel pressed stops it, the row gone.
    void theProgressRowShowsTheWork()
    {
        // A mesh made in milliseconds: the row never seen.
        const QString file = path(QStringLiteral("quick.qfem3d"));
        QFile::remove(file);
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QJsonDocument(straightWire()).toJson());
        }
        Multiphysics3DDoc* doc = open(file);
        QVERIFY(doc && doc->waitForIdle());
        const QWidget* row = doc->findChild<QWidget*>(QStringLiteral("mp3ProgressRow"));
        QVERIFY(row && !row->isVisible());
        bool seen = false;
        QTimer poll;
        connect(&poll, &QTimer::timeout, this, [&] {
            if (row->isVisible()) seen = true;
        });
        poll.start(5);
        QElapsedTimer t;
        t.start();
        doc->buildMesh();
        QVERIFY(doc->isBusy());
        QVERIFY(doc->waitForIdle());
        const qint64 took = t.elapsed();
        poll.stop();
        QVERIFY2(doc->mesh(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        // (Past 0.2 s - a slow build, a loaded machine - the row may rightly
        // show: not judged.)
        if (took < 200) QVERIFY2(!seen, qPrintable(QStringLiteral("the row shown for a mesh made in %1 ms").arg(took)));
        else qInfo("the mesh took %lld ms: too long to tell whether the row stays hidden", took);

        // A solve of seconds: its stage, its bar and Cancel, shown while it
        // works; Cancel pressed, it stops.
        Multiphysics3DDoc* heater = slowHeater();
        QVERIFY(heater);
        row = heater->findChild<QWidget*>(QStringLiteral("mp3ProgressRow"));
        auto* stage = heater->findChild<QLabel*>(QStringLiteral("mp3Stage"));
        auto* bar = heater->findChild<QProgressBar*>(QStringLiteral("mp3Progress"));
        auto* cancel = heater->findChild<QPushButton*>(QStringLiteral("mp3Cancel"));
        QVERIFY(row && stage && bar && cancel);
        QVERIFY(!row->isVisible());
        t.restart();
        heater->compute();
        QVERIFY(heater->isBusy());
        QTRY_VERIFY_WITH_TIMEOUT(row->isVisible(), 10000);
        QVERIFY2(heater->isBusy(), "the row shown once the solve has ended");
        QVERIFY(t.elapsed() >= 250);
        QVERIFY2(stage->isVisible() && stage->text().startsWith(QStringLiteral("Solving")), qPrintable(stage->text()));
        QVERIFY(bar->isVisible() && cancel->isVisible());
        QTest::mouseClick(cancel, Qt::LeftButton);
        QVERIFY(heater->waitForIdle(60000));
        qInfo("the solve stopped after %lld ms", t.elapsed());
        QVERIFY2(!heater->solution() && heater->messages().last() == QStringLiteral("Stopped"), qPrintable(heater->messages().join(QStringLiteral("\n"))));
        QVERIFY(!row->isVisible());
    }

    // Closed with the focus in the plot's expression: the tab's widgets go
    // after it, and the focus moving off the field as they go (another tab's
    // page taking it) finished its editing - whose slot set the plot on the
    // model being destroyed: a crash on Cocoa, SIGSEGV in
    // Expression::compile (found 12 November). As its widgets go, none of
    // them is connected to it any more.
    void closedWithTheFocusInThePlotField()
    {
        Multiphysics3DDoc* doc = open(copyOf(QStringLiteral("chip_heater.qfem3d")));
        QVERIFY(doc && doc->waitForIdle());
        doc->compute();   // (its plot field is for a solution)
        QVERIFY(doc->waitForIdle(300000) && doc->solution());
        auto* plot = doc->findChild<QComboBox*>(QStringLiteral("mp3Plot"));
        QVERIFY(plot != nullptr && plot->lineEdit() != nullptr);
        const QPointer<QLineEdit> field(plot->lineEdit());
        QList<QPointer<QObject>> children;
        for (QObject* child : doc->findChildren<QObject*>()) children << child;
        int reaching = -1, stillThere = 0;
        // (Its widgets' own destroyed() comes first, in ~QWidget, with its
        //  children all still there and its own part already gone.)
        connect(doc, &QObject::destroyed, this, [&, doc] {
            // (Each child still connected to it told, and let go: the old
            //  model crashed here as the focus left the field.)
            reaching = 0;
            for (const QPointer<QObject>& child : std::as_const(children))
                if (child) {
                    ++stillThere;
                    reaching += QObject::disconnect(child.data(), nullptr, doc, nullptr) ? 1 : 0;
                }
            if (field) emit field->editingFinished();   // (as the focus leaving it: harmless now)
        });
        doc->setDocChanged(false);
        QVERIFY(app->closeAllFiles());
        QVERIFY2(stillThere > 10, qPrintable(QString::number(stillThere)));
        QCOMPARE(reaching, 0);
    }

    void aModelInTime()
    {
        Multiphysics3DDoc* doc = open(copyOf(QStringLiteral("chip_heater.qfem3d")));
        QVERIFY(doc && doc->waitForIdle());
        auto* times = doc->findChild<QComboBox*>(QStringLiteral("mp3Time"));
        QVERIFY(times && !times->isVisibleTo(doc));
        Model m = doc->model();
        for (FNode& c : m.root.children)
            if (c.type == QLatin1String("study")) {
                c.children.clear();
                FNode t = m.make(QStringLiteral("transient"));
                t.props.insert(QStringLiteral("times"), QStringLiteral("range(0, 5[ms], 10[ms])"));
                t.props.insert(QStringLiteral("stepping"), QStringLiteral("fixed"));
                t.props.insert(QStringLiteral("dt"), QStringLiteral("2.5[ms]"));
                c.children.push_back(t);
            }
        QVERIFY(doc->setModel(m, QStringLiteral("in time")));
        doc->compute();
        QVERIFY(doc->waitForIdle(300000));
        const QString said = doc->messages().join(QStringLiteral("\n"));
        QVERIFY2(doc->solution() && !doc->solutionStale(), qPrintable(said));
        QVERIFY2(said.contains(QStringLiteral("output times")) && said.contains(QStringLiteral("At t = 10 ms")), qPrintable(said));
        QVERIFY(times->isVisibleTo(doc));
        QCOMPARE(times->count(), 3);
        QCOMPARE(times->currentIndex(), 2);
        QCOMPARE(doc->shownTime(), 2);
        const double hot = doc->plotRange().second, tmax = doc->solution()->global(QStringLiteral("ht.Tmax")).value_or(0);
        QVERIFY2(hot > 293.15 + 0.1 && std::abs(hot - tmax) < 1e-9 * hot, qPrintable(QStringLiteral("%1, %2").arg(hot).arg(tmax)));
        times->setCurrentIndex(1);
        emit times->activated(1);
        QCOMPARE(doc->shownTime(), 1);
        QVERIFY(std::abs(doc->solution()->time() - 5e-3) < 1e-12);
        const double warm = doc->plotRange().second, tmax1 = doc->solution()->global(QStringLiteral("ht.Tmax")).value_or(0);
        QVERIFY2(warm < hot && warm > 293.15 && std::abs(warm - tmax1) < 1e-9 * warm, qPrintable(QStringLiteral("%1, then %2").arg(hot).arg(warm)));
        // The start: every temperature its initial one.
        doc->setShownTime(0);
        QVERIFY2(std::abs(doc->plotRange().second - 293.15) < 1e-9 && std::abs(doc->plotRange().first - 293.15) < 1e-9,
                 qPrintable(QStringLiteral("%1 to %2").arg(doc->plotRange().first).arg(doc->plotRange().second)));
        QCOMPARE(times->currentIndex(), 0);
        // Animated: its three output times in turn, the range the widest of
        // theirs at each; the tab's time as it was after.
        QCOMPARE(doc->animationKind(), Multiphysics3DDoc::Animation::Snapshots);
        QCOMPARE(doc->animationFrames(), 3);
        QVERIFY(doc->showAnimationFrame(0));
        QVERIFY2(std::abs(doc->plotRange().first - 293.15) < 1e-9 && std::abs(doc->plotRange().second - hot) < 1e-9 * hot,
                 qPrintable(QStringLiteral("%1 to %2").arg(doc->plotRange().first).arg(doc->plotRange().second)));
        QVERIFY(doc->showAnimationFrame(2));
        QVERIFY(std::abs(doc->plotRange().second - hot) < 1e-9 * hot);
        QCOMPARE(doc->shownTime(), 0);
        doc->endAnimation();
        QVERIFY(std::abs(doc->plotRange().second - 293.15) < 1e-9);
    }

    /// A Parametric Sweep computed in the tab: its points in the Point box,
    /// the last shown; the first chosen, its rise half the last's (twice the
    /// power, a little more than twice the rise: silicon's k falls as it
    /// warms).
    void aSweptModel()
    {
        Multiphysics3DDoc* doc = open(copyOf(QStringLiteral("chip_heater.qfem3d")));
        QVERIFY(doc && doc->waitForIdle());
        auto* points = doc->findChild<QComboBox*>(QStringLiteral("mp3Point"));
        QVERIFY(points && !points->isVisibleTo(doc));
        Model m = doc->model();
        for (FNode& c : m.root.children)
            if (c.type == QLatin1String("study")) {
                FNode sw = m.make(QStringLiteral("sweep"));
                QJsonArray rows;
                rows.append(QJsonArray{QStringLiteral("P"), QStringLiteral("10, 20"), QStringLiteral("mW")});
                sw.props.insert(QStringLiteral("parameters"), rows);
                c.children.push_back(sw);
            }
        QVERIFY(doc->setModel(m, QStringLiteral("swept")));
        doc->compute();
        QVERIFY(doc->waitForIdle(300000));
        const QString said = doc->messages().join(QStringLiteral("\n"));
        QVERIFY2(doc->solution() && doc->solutions().size() == 2, qPrintable(said));
        QVERIFY2(said.contains(QStringLiteral("2 points of P")), qPrintable(said));
        QVERIFY(points->isVisibleTo(doc));
        QCOMPARE(points->count(), 2);
        QCOMPARE(points->currentIndex(), 1);
        QCOMPARE(points->itemText(0), QStringLiteral("P = 10 mW"));
        QCOMPARE(doc->shownPoint(), 1);
        const double hot = doc->plotRange().second - 293.15;
        points->setCurrentIndex(0);
        emit points->activated(0);
        QCOMPARE(doc->shownPoint(), 0);
        const double warm = doc->plotRange().second - 293.15;
        QVERIFY2(hot > 2 * warm && hot < 2.05 * warm, qPrintable(QStringLiteral("%1 K, then %2 K").arg(warm).arg(hot)));
        QVERIFY(std::abs(doc->solution()->global(QStringLiteral("ht.P")).value_or(0) - 10e-3) < 1e-12);
    }

    /// Derived values in the tab: the kinds a 3D model evaluates offered
    /// (not the plane's line parameters), one added through the panel and
    /// evaluated by its button - its row in the table, ht.Tmax's value; a
    /// point evaluation's coordinates x, y and z; in time, a row an output
    /// time, each named by it.
    void derivedValuesInTheTab()
    {
        Multiphysics3DDoc* doc = open(copyOf(QStringLiteral("chip_heater.qfem3d")));
        QVERIFY(doc && doc->waitForIdle());
        QString derived;
        for (const FNode& c : doc->model().root.children)
            if (c.type == QLatin1String("results"))
                for (const FNode& g : c.children)
                    if (g.type == QLatin1String("derived")) derived = g.tag;
        QVERIFY(!derived.isEmpty());
        const QStringList kinds = addsOf(panel()->menuFor(derived));
        QVERIFY2(kinds.contains(QStringLiteral("Global Evaluation")) && kinds.contains(QStringLiteral("Integration")) && kinds.contains(QStringLiteral("Maximum"))
                     && kinds.contains(QStringLiteral("Point Evaluation")) && !kinds.contains(QStringLiteral("Line Parameters")),
                 qPrintable(kinds.join(QStringLiteral(", "))));
        const QString mx = panel()->addNode(derived, QStringLiteral("maximum"));
        QVERIFY(!mx.isEmpty());
        doc->editNode(mx, [](FNode& n) {
            n.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("all"), true}});
            n.props.insert(QStringLiteral("expression"), QStringLiteral("ht.T"));
        }, QStringLiteral("max"));
        panel()->selectNode(mx);
        // (Before a solve: said.)
        QVERIFY(doc->evaluate(mx).error.contains(QStringLiteral("not computed yet")));
        doc->compute();
        QVERIFY(doc->waitForIdle(300000));
        QVERIFY2(doc->solution(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        // (A derived value added after the solve: the solution is of the model
        // still - its results alone changed.)
        QVERIFY(!doc->solutionStale());
        QVERIFY(!panel()->addNode(derived, QStringLiteral("global")).isEmpty());
        QVERIFY(!doc->solutionStale());
        panel()->selectNode(mx);
        // (The form made after a turn of the event loop.)
        QTRY_VERIFY(panel()->findChild<QPushButton*>(QStringLiteral("mp3EvaluateButton")) != nullptr);
        // (Over a 3D model's edges too.)
        const QStringList levels = valuesOf(qobject_cast<QComboBox*>(panel()->editorFor(QStringLiteral("level"))));
        QVERIFY2(levels.contains(QStringLiteral("edge")) && levels.contains(QStringLiteral("boundary")), qPrintable(levels.join(QStringLiteral(", "))));
        panel()->findChild<QPushButton*>(QStringLiteral("mp3EvaluateButton"))->click();
        QTableWidget* table = doc->table();
        QVERIFY(table && table->isVisibleTo(doc));
        QCOMPARE(table->rowCount(), 1);
        QCOMPARE(table->item(0, 1)->text(), QStringLiteral("ht.T"));
        const double tmax = doc->solution()->global(QStringLiteral("ht.Tmax")).value_or(0);
        const DerivedResult r = doc->evaluate(mx);
        QVERIFY2(r.values.size() == 1 && std::abs(r.values.front().value - tmax) < 1e-6, qPrintable(r.error));
        QCOMPARE(table->rowCount(), 1);
        // A point evaluation: three columns.
        const QString pe = panel()->addNode(derived, QStringLiteral("pointeval"));
        panel()->selectNode(pe);
        QTRY_VERIFY(panel()->findChild<QTableWidget*>(QStringLiteral("mp3Points")) != nullptr);
        auto* points = panel()->findChild<QTableWidget*>(QStringLiteral("mp3Points"));
        QCOMPARE(points->columnCount(), 3);
        QCOMPARE(points->horizontalHeaderItem(2)->text(), QStringLiteral("z"));
        // In time: a row an output time.
        Model m = doc->model();
        for (FNode& c : m.root.children)
            if (c.type == QLatin1String("study")) {
                c.children.clear();
                FNode t = m.make(QStringLiteral("transient"));
                t.props.insert(QStringLiteral("times"), QStringLiteral("range(0, 5[ms], 10[ms])"));
                t.props.insert(QStringLiteral("stepping"), QStringLiteral("fixed"));
                t.props.insert(QStringLiteral("dt"), QStringLiteral("5[ms]"));
                c.children.push_back(t);
            }
        QVERIFY(doc->setModel(m, QStringLiteral("in time")));
        doc->compute();
        QVERIFY(doc->waitForIdle(300000));
        // (The time shown, the second, shown still after.)
        doc->setShownTime(1);
        const double shownTmax = doc->solution()->global(QStringLiteral("ht.Tmax")).value_or(0);
        const DerivedResult inTime = doc->evaluate(mx);
        QVERIFY2(inTime.values.size() == 3, qPrintable(inTime.error));
        QCOMPARE(inTime.values.front().name, QStringLiteral("t = 0 s: ht.T"));
        QVERIFY(std::abs(inTime.values.front().value - 293.15) < 1e-9);
        QVERIFY(std::abs(inTime.values[1].value - shownTmax) < 1e-6);
        QCOMPARE(table->rowCount(), 3);
        QCOMPARE(doc->shownTime(), 1);
        QCOMPARE(doc->solution()->global(QStringLiteral("ht.Tmax")).value_or(0), shownTmax);
    }

    /// 3D plot groups in the tab: after the first solve two default ones for
    /// its physics - ht.T on its boundaries, and on a slice through the middle
    /// across x alone -, the solution fresh still, each in the Show box; the
    /// first shown by the panel's Plot button, its surface's triangles and
    /// legend; an isosurface and arrows added to the slice's draw more there;
    /// a clip across z cuts the view and draws the cut face; an expression
    /// that does not read said; the group shown removed, the solution shown.
    void plotGroupsInTheTab()
    {
        Multiphysics3DDoc* doc = open(copyOf(QStringLiteral("chip_heater.qfem3d")));
        QVERIFY(doc && doc->waitForIdle());
        doc->compute();
        QVERIFY(doc->waitForIdle(300000));
        QVERIFY2(doc->solution(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        QStringList groups;
        for (const FNode& c : doc->model().results().children)
            if (c.type == QLatin1String("plotgroup3d")) groups << c.tag;
        QCOMPARE(groups.size(), 2);
        const QString group = groups[0], sliced = groups[1];
        const FNode* g = doc->model().find(group);
        QCOMPARE(g->name(), QStringLiteral("Heat Transfer in Solids (ht)"));
        QVERIFY(g->children.size() == 1 && g->children[0].type == QLatin1String("surface"));
        const FNode* g2 = doc->model().find(sliced);
        QCOMPARE(g2->name(), QStringLiteral("Heat Transfer in Solids, slice (ht)"));
        QVERIFY(g2->children.size() == 1 && g2->children[0].type == QLatin1String("slice"));
        QCOMPARE(g2->children[0].text(QStringLiteral("plane")), QStringLiteral("x"));
        const QString sliceTag = g2->children[0].tag;   // (g and g2 go with the next edit)
        QVERIFY(!doc->solutionStale());
        auto* show = doc->findChild<QComboBox*>(QStringLiteral("mp3Show"));
        QVERIFY(show && show->findData(group) == 3 && show->findData(sliced) == 4);
        // What its results and a group offer: the 3D kinds, not the plane's.
        const QStringList groupsOffered = addsOf(panel()->menuFor(doc->model().results().tag));
        QVERIFY2(groupsOffered.contains(QStringLiteral("3D Plot Group")) && !groupsOffered.contains(QStringLiteral("2D Plot Group")),
                 qPrintable(groupsOffered.join(QStringLiteral(", "))));
        const QStringList plots = addsOf(panel()->menuFor(group));
        QVERIFY2(plots.contains(QStringLiteral("Surface")) && plots.contains(QStringLiteral("Slice")) && plots.contains(QStringLiteral("Isosurface"))
                     && plots.contains(QStringLiteral("Arrow Volume")) && plots.contains(QStringLiteral("Mesh")) && !plots.contains(QStringLiteral("Contour")),
                 qPrintable(plots.join(QStringLiteral(", "))));
        // The first shown by its Plot button.
        panel()->selectNode(group);
        QTRY_VERIFY(panel()->findChild<QPushButton*>(QStringLiteral("mp3PlotButton")) != nullptr);
        panel()->findChild<QPushButton*>(QStringLiteral("mp3PlotButton"))->click();
        QCOMPARE(doc->show(), Multiphysics3DDoc::Show::Plot);
        QCOMPARE(show->currentIndex(), 3);
        auto shaded = [doc] {
            int n = 0;
            for (const View3D::Triangle& t : doc->view()->scene().triangles) n += t.shaded ? 1 : 0;
            return n;
        };
        QVERIFY(shaded() > 100);
        QVERIFY(doc->view()->legend().shown && doc->view()->legend().title.startsWith(QStringLiteral("ht.T")));
        // Its surface see-through by its opacity: each of its triangles.
        {
            QString surfaceTag;
            for (const FNode& p : doc->model().find(group)->children)
                if (p.type == QLatin1String("surface")) surfaceTag = p.tag;
            QVERIFY(!surfaceTag.isEmpty());
            doc->editNode(surfaceTag, [](FNode& n) { n.props.insert(QStringLiteral("opacity"), QStringLiteral("0.5")); }, QStringLiteral("see-through"));
            QVERIFY(doc->showPlotGroup(group));
            int halfway = 0;
            for (const View3D::Triangle& t : doc->view()->scene().triangles) halfway += t.shaded && t.opacity == 0.5f;
            QCOMPARE(halfway, shaded());
            doc->editNode(surfaceTag, [](FNode& n) { n.props.remove(QStringLiteral("opacity")); }, QStringLiteral("opaque"));
            QVERIFY(doc->showPlotGroup(group));
        }
        QVERIFY2(doc->plotProblems().isEmpty(), qPrintable(doc->plotProblems().join(QStringLiteral("; "))));
        // The slice's group, then an isosurface and arrows in it.
        QVERIFY(doc->showPlotGroup(sliced));
        const int slice = shaded(), triangles = int(doc->view()->scene().triangles.size()), lines = int(doc->view()->scene().lines.size());
        QVERIFY(slice > 10);
        // (Through the middle across x: each corner there.)
        const Box3 bounds = doc->geometry().topology->bounds;
        const double middle = 0.5 * (bounds.x0 + bounds.x1);
        for (const View3D::Triangle& t : doc->view()->scene().triangles)
            if (t.shaded)
                for (const Vec3& c : t.p) QVERIFY2(std::abs(c.x - middle) < 1e-9 * (bounds.x1 - bounds.x0), qPrintable(QString::number(c.x)));
        Model m = doc->model();
        FNode iso = m.make(QStringLiteral("isosurface"));
        iso.props.insert(QStringLiteral("expression"), QStringLiteral("ht.T"));
        iso.props.insert(QStringLiteral("levels"), 3);
        QVERIFY(m.add(sliced, iso));
        FNode arrows = m.make(QStringLiteral("arrowvolume"));
        arrows.props.insert(QStringLiteral("x"), QStringLiteral("ht.qx"));
        arrows.props.insert(QStringLiteral("y"), QStringLiteral("ht.qy"));
        arrows.props.insert(QStringLiteral("z"), QStringLiteral("ht.qz"));
        QVERIFY(m.add(sliced, arrows));
        QVERIFY(doc->setModel(m, QStringLiteral("more plots")));
        QVERIFY(!doc->solutionStale());
        QCOMPARE(doc->show(), Multiphysics3DDoc::Show::Plot);
        QVERIFY2(int(doc->view()->scene().triangles.size()) > triangles, qPrintable(QStringLiteral("%1, then %2").arg(triangles).arg(doc->view()->scene().triangles.size())));
        QVERIFY2(int(doc->view()->scene().lines.size()) > lines + 100, qPrintable(QStringLiteral("%1, then %2").arg(lines).arg(doc->view()->scene().lines.size())));
        // Streamlines of the heat's flux from every boundary: its lines (2
        // pixels wide), coloured by |q|; alone in a group, its legend; a line
        // of starting points that does not read, said.
        m = doc->model();
        FNode flow = m.make(QStringLiteral("streamline"));
        flow.props.insert(QStringLiteral("x"), QStringLiteral("ht.qx"));
        flow.props.insert(QStringLiteral("y"), QStringLiteral("ht.qy"));
        flow.props.insert(QStringLiteral("z"), QStringLiteral("ht.qz"));
        flow.props.insert(QStringLiteral("count"), 15);
        FNode flowGroup = m.make(QStringLiteral("plotgroup3d"));
        const FNode* flowAdded = m.add(m.results().tag, flowGroup);
        QVERIFY(flowAdded);
        const QString flows = flowAdded->tag;
        QVERIFY(m.add(flows, flow));
        QVERIFY(doc->setModel(m, QStringLiteral("streamlines")));
        QVERIFY(doc->showPlotGroup(flows));
        QVERIFY2(doc->plotProblems().isEmpty(), qPrintable(doc->plotProblems().join(QStringLiteral("; "))));
        int streamed = 0;
        QSet<QRgb> streamColours;
        for (const View3D::Line& l : doc->view()->scene().lines)
            if (l.width == 2) {
                ++streamed;
                streamColours.insert(l.color.rgb());
            }
        QVERIFY2(streamed > 100 && streamColours.size() > 3, qPrintable(QStringLiteral("%1 segments, %2 colours").arg(streamed).arg(streamColours.size())));
        QVERIFY2(doc->view()->legend().shown && doc->view()->legend().title.startsWith(QStringLiteral("|(ht.qx, ht.qy, ht.qz)|")),
                 qPrintable(doc->view()->legend().title));
        if (qEnvironmentVariableIsSet("QUCS_MP3_PICTURES"))   // (a picture to look at)
            QVERIFY(doc->view()->picture(2).save(QDir(qEnvironmentVariable("QUCS_MP3_PICTURES")).filePath(QStringLiteral("streamlines.png"))));
        // After a surface in its group: the surface's legend, and the lines'
        // own under it (by fem_plot too); the Plot box saying what the group
        // colours by.
        auto* plotBox = doc->findChild<QComboBox*>(QStringLiteral("mp3Plot"));
        QVERIFY(plotBox);
        m = doc->model();
        {
            FNode under = m.make(QStringLiteral("surface"));
            under.props.insert(QStringLiteral("expression"), QStringLiteral("ht.T"));
            FNode& fg = *m.find(flows);
            fg.children.insert(fg.children.begin(), under);
        }
        QVERIFY(doc->setModel(m, QStringLiteral("a surface under the streamlines")));
        QVERIFY(doc->showPlotGroup(flows));
        QVERIFY2(doc->view()->legend().title.startsWith(QStringLiteral("ht.T")), qPrintable(doc->view()->legend().title));
        QCOMPARE(int(doc->view()->legend().more.size()), 1);
        QVERIFY2(doc->view()->legend().more[0].title.startsWith(QStringLiteral("|(ht.qx, ht.qy, ht.qz)|")),
                 qPrintable(doc->view()->legend().more[0].title));
        QCOMPARE(plotBox->currentText(), QStringLiteral("ht.T"));
        // (The solution's own expression back where it is shown; another
        // typed with a group shown, the solution shown by it.)
        doc->showSolution();
        doc->setPlotExpression(QStringLiteral("ht.normq"));
        QVERIFY(doc->showPlotGroup(flows));
        QCOMPARE(plotBox->currentText(), QStringLiteral("ht.T"));
        doc->setPlotExpression(QStringLiteral("ht.T"));   // (what it says: nothing changed)
        QCOMPARE(doc->show(), Multiphysics3DDoc::Show::Plot);
        doc->showSolution();
        QCOMPARE(plotBox->currentText(), QStringLiteral("ht.normq"));
        QVERIFY(doc->showPlotGroup(flows));
        // (One that does not read: said, the group shown still.)
        plotBox->setEditText(QStringLiteral("ht.nothing2"));
        emit plotBox->lineEdit()->editingFinished();
        QCOMPARE(doc->show(), Multiphysics3DDoc::Show::Plot);
        QVERIFY2(doc->messages().last().contains(QStringLiteral("ht.nothing2")), qPrintable(doc->messages().last()));
        QCOMPARE(plotBox->currentText(), QStringLiteral("ht.T"));
        plotBox->setEditText(QStringLiteral("ht.T*2"));
        emit plotBox->lineEdit()->editingFinished();
        QCOMPARE(doc->show(), Multiphysics3DDoc::Show::Solution);
        QCOMPARE(doc->plotExpression(), QStringLiteral("ht.T*2"));
        QVERIFY(doc->showPlotGroup(flows));
        m = doc->model();
        {
            FNode& fg = *m.find(flows);
            fg.children.erase(fg.children.begin());
        }
        QVERIFY(doc->setModel(m, QStringLiteral("the streamlines alone")));
        QVERIFY(doc->showPlotGroup(flows));
        QVERIFY(doc->view()->legend().more.empty());
        m = doc->model();
        for (FNode& c : m.find(flows)->children) {
            c.props.insert(QStringLiteral("positioning"), QStringLiteral("line"));
            c.props.insert(QStringLiteral("start"), QStringLiteral("0, nowhere, 0"));
        }
        QVERIFY(doc->setModel(m, QStringLiteral("a bad line")));
        QVERIFY(doc->showPlotGroup(flows));
        QVERIFY2(doc->plotProblems().join(QLatin1Char(' ')).contains(QStringLiteral("line's ends")), qPrintable(doc->plotProblems().join(QStringLiteral("; "))));
        m = doc->model();
        QVERIFY(m.remove(flows));
        QVERIFY(doc->setModel(m, QStringLiteral("no streamlines")));
        QVERIFY(doc->showPlotGroup(sliced));
        // A clip across z of the first, through the oxide: its cut face.
        QVERIFY(doc->showPlotGroup(group));
        const int whole = int(doc->view()->scene().triangles.size());
        const double top = doc->geometry().topology->bounds.z1;
        doc->editNode(group, [top](FNode& n) {
            n.props.insert(QStringLiteral("clip"), QStringLiteral("z"));
            n.props.insert(QStringLiteral("clipat"), QString::number(top - 1, 'g', 12));
        }, QStringLiteral("clip"));
        QCOMPARE(doc->view()->clipAxis(), 2);
        QVERIFY(std::abs(doc->view()->clipValue() - (top - 1)) < 1e-6 * std::max(1.0, top));
        QVERIFY(int(doc->view()->scene().triangles.size()) > whole);
        // (The Cut box saying the group's clip cuts, where its own is none;
        // a group without one, None again.)
        auto* cutBox = doc->findChild<QComboBox*>(QStringLiteral("mp3Clip"));
        QVERIFY(cutBox && cutBox->currentIndex() == 0);
        QCOMPARE(cutBox->itemText(0), QStringLiteral("Plot group's (z)"));
        QVERIFY(doc->showPlotGroup(sliced));
        QCOMPARE(cutBox->itemText(0), QStringLiteral("None"));
        QCOMPARE(doc->view()->clipAxis(), -1);
        QVERIFY(doc->showPlotGroup(group));
        // An expression that does not read: said.
        doc->editNode(sliceTag, [](FNode& n) { n.props.insert(QStringLiteral("expression"), QStringLiteral("ht.nothing")); }, QStringLiteral("bad"));
        QVERIFY(doc->showPlotGroup(sliced));
        QVERIFY2(!doc->plotProblems().isEmpty() && doc->plotProblems().first().contains(QStringLiteral("ht.nothing")),
                 qPrintable(doc->plotProblems().join(QStringLiteral("; "))));
        // The group shown removed: the solution shown.
        m = doc->model();
        QVERIFY(m.remove(sliced));
        QVERIFY(doc->setModel(m, QStringLiteral("no group")));
        QCOMPARE(doc->show(), Multiphysics3DDoc::Show::Solution);
        QCOMPARE(show->count(), 4);
    }

    /// Exports in the tab: a 3D model's Export offers VTU, Field on a Grid and
    /// a Touchstone File (an eigenmode expansion's S-matrix), not the plane's
    /// Mode Profile; a VTU node's Export button writes model_tag.vtu beside
    /// the model, said; a NumPy grid its .npy and its _xy.npy; before a solve,
    /// refused.
    void exportsInTheTab()
    {
        const QString file = copyOf(QStringLiteral("chip_heater.qfem3d"));
        Multiphysics3DDoc* doc = open(file);
        QVERIFY(doc && doc->waitForIdle());
        QString exports;
        for (const FNode& c : doc->model().results().children)
            if (c.type == QLatin1String("exports")) exports = c.tag;
        QVERIFY(!exports.isEmpty());
        const QStringList offered = addsOf(panel()->menuFor(exports));
        QVERIFY2(offered.contains(QStringLiteral("VTU (ParaView)")) && offered.contains(QStringLiteral("Field on a Grid"))
                     && offered.contains(QStringLiteral("Touchstone File")) && !offered.contains(QStringLiteral("Mode Profile")),
                 qPrintable(offered.join(QStringLiteral(", "))));
        const QString vtu = panel()->addNode(exports, QStringLiteral("vtu"));
        QVERIFY(!vtu.isEmpty());
        QVERIFY(doc->runExport(vtu).isEmpty());
        QVERIFY(doc->messages().last().contains(QStringLiteral("not computed yet")));
        doc->compute();
        QVERIFY(doc->waitForIdle(300000));
        QVERIFY2(doc->solution(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        panel()->selectNode(vtu);
        QTRY_VERIFY(panel()->findChild<QPushButton*>(QStringLiteral("mp3ExportButton")) != nullptr);
        panel()->findChild<QPushButton*>(QStringLiteral("mp3ExportButton"))->click();
        const QString written = QFileInfo(file).absoluteDir().filePath(QStringLiteral("%1_%2.vtu").arg(QFileInfo(file).completeBaseName(), vtu));
        QVERIFY2(QFileInfo::exists(written), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        QFile f(written);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVERIFY(f.read(64).startsWith("<?xml"));
        QVERIFY2(doc->messages().last().contains(QStringLiteral("written")), qPrintable(doc->messages().last()));
        // A NumPy grid: its coordinates beside it.
        const QString grid = panel()->addNode(exports, QStringLiteral("fieldexport"));
        doc->editNode(grid, [](FNode& n) {
            n.props.insert(QStringLiteral("expressions"), QStringLiteral("ht.T"));
            n.props.insert(QStringLiteral("format"), QStringLiteral("npy"));
            n.props.insert(QStringLiteral("nx"), 9);
            n.props.insert(QStringLiteral("ny"), 7);
            n.props.insert(QStringLiteral("nz"), 5);
        }, QStringLiteral("grid"));
        const QString npy = doc->runExport(grid);
        QVERIFY2(npy.endsWith(QStringLiteral(".npy")) && QFileInfo::exists(npy), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        QVERIFY(QFileInfo::exists(QFileInfo(npy).absoluteDir().filePath(QFileInfo(npy).completeBaseName() + QStringLiteral("_xy.npy"))));
        QVERIFY(!doc->solutionStale());
    }

    /// A whole model a tool makes without a file is unsaved until it is saved,
    /// as a 2D one: its tab closed, or everything, it is asked about - an edit
    /// of it undone, too. (It went unasked.) A blank one has nothing to save.
    void aModelMadeWithoutAFileIsUnsaved()
    {
        // What is asked while \a act goes on, cancelled.
        const auto asked = [](const std::function<void()>& act) {
            QString what;
            QTimer look;
            connect(&look, &QTimer::timeout, &look, [&what] {
                if (auto* d = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
                    what = QString::fromLatin1(d->metaObject()->className());
                    d->close();   // (as Escape)
                }
            });
            look.start(20);
            act();
            return what;
        };
        const auto closeTabOf = [this](Multiphysics3DDoc* d) { app->slotFileClose(app->DocumentTab->indexOf(QucsApp::documentWidget(d))); };
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", heatedBlock()}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QPointer<Multiphysics3DDoc> doc = front();
        QVERIFY(doc && doc->getDocName().isEmpty() && doc->waitForIdle(60000));
        QVERIFY(doc->getDocChanged() && !doc->undoStack()->canUndo());
        r = call(QStringLiteral("fem_edit"), {{"action", "parameters"}, {"parameters", QJsonArray{QJsonObject{{"name", "q"}, {"expression", "2e4[W/m^2]"}}}}});
        QVERIFY2(!failed(r) && doc->undoStack()->index() == 1, qPrintable(text(r)));
        doc->undoStack()->undo();
        QVERIFY(doc->undoStack()->index() == 0 && doc->getDocChanged());
        QCOMPARE(asked([&] { closeTabOf(doc); }), QStringLiteral("QMessageBox"));
        QVERIFY2(doc, "gone with its tab");
        bool closed = true;
        QCOMPARE(asked([&] { closed = app->closeAllFiles(); }), QStringLiteral("SaveDialog"));
        QVERIFY2(doc && !closed, "gone with everything");
        // Saved: not asked about any more.
        const QString file = path(QStringLiteral("made_then_saved.qfem3d"));
        QFile::remove(file);
        r = call(QStringLiteral("fem_model"), {{"action", "save"}, {"as", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(QFileInfo::exists(file) && !doc->getDocChanged());
        QCOMPARE(asked([&] { closeTabOf(doc); }), QString());
        QTRY_VERIFY(!doc);
        // Blank.
        r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"space", "3D"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QPointer<Multiphysics3DDoc> blank = front();
        QVERIFY(blank && blank->getDocName().isEmpty() && !blank->getDocChanged());
        QCOMPARE(asked([&] { closeTabOf(blank); }), QString());
        QTRY_VERIFY(!blank);
    }

    /// Claude's fem tools on a 3D model: one made whole as JSON (the heated
    /// block, T linear in z), its geometry built - its domain, faces and
    /// edges, a rule's pick -, meshed and solved; its values at points,
    /// along a line, over its domain, a face and an edge, its globals, named
    /// and against a reference, each exact; an edit of its height built and
    /// solved again; its format and variables; saved; what is a 2D model's
    /// refused, said.
    void theToolsOnA3DModel()
    {
        const QString file = path(QStringLiteral("tools3d.qfem3d"));
        QFile::remove(file);
        // A blank one first, by 'space': a 3D tab.
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"space", "3D"}});
        QVERIFY2(!failed(r) && json(r).value(QStringLiteral("space")).toString() == QLatin1String("3D") && front(), qPrintable(text(r)));
        r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", heatedBlock()}, {"path", "tools3d"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(QFileInfo::exists(file));
        Multiphysics3DDoc* doc = front();
        QVERIFY(doc && doc->getDocName() == file);
        // Its geometry: one block's domain, its six faces - two floors - and
        // twelve edges; the rule {of blk, side top} picks its top floor.
        r = call(QStringLiteral("fem_build"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QJsonObject o = json(r);
        QCOMPARE(o.value(QStringLiteral("domains")).toInt(), 1);
        QCOMPARE(o.value(QStringLiteral("faces")).toInt(), 6);
        QCOMPARE(o.value(QStringLiteral("edges")).toInt(), 12);
        QCOMPARE(o.value(QStringLiteral("points")).toInt(), 8);
        QCOMPARE(o.value(QStringLiteral("bounds")).toArray().at(5).toString(), QStringLiteral("0.5"));
        int floors = 0, longEdge = 0;
        for (const QJsonValue& f : o.value(QStringLiteral("face list")).toArray()) floors += f.toObject().value(QStringLiteral("kind")).toString() == QLatin1String("floor");
        QCOMPARE(floors, 2);
        for (const QJsonValue& e : o.value(QStringLiteral("edge list")).toArray())
            if (e.toObject().value(QStringLiteral("length")).toString() == QLatin1String("2") && !longEdge) longEdge = e.toObject().value(QStringLiteral("number")).toInt();
        QVERIFY(longEdge > 0);
        QJsonArray blk;
        blk.append(QStringLiteral("blk"));
        const QJsonObject topRule{{"of", blk}, {"side", "top"}};
        r = call(QStringLiteral("fem_describe"), {{"path", file}, {"what", "geometry"}, {"selection", topRule}, {"level", "boundary"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const QJsonArray picked = json(r).value(QStringLiteral("selection picks")).toObject().value(QStringLiteral("numbers")).toArray();
        QCOMPARE(picked.size(), 1);
        const QJsonObject topFace = json(r).value(QStringLiteral("face list")).toArray().at(picked.at(0).toInt() - 1).toObject();
        QVERIFY2(topFace.value(QStringLiteral("kind")).toString() == QLatin1String("floor")
                     && topFace.value(QStringLiteral("bounds")).toArray().at(2).toString() == QLatin1String("0.5"),
                 qPrintable(QJsonDocument(topFace).toJson()));
        // Its mesh, its prisms in layers.
        r = call(QStringLiteral("fem_build"), {{"path", file}, {"what", "mesh"}});
        QVERIFY2(!failed(r) && json(r).value(QStringLiteral("prisms")).toInt() > 0 && json(r).value(QStringLiteral("layers")).toInt() >= 1, qPrintable(text(r)));
        // Solved: its globals; ht.Tmax 300 K + q h / k = 302.5 K.
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        o = json(r);
        QVERIFY2(o.value(QStringLiteral("globals")).toObject().contains(QStringLiteral("ht.Tmax")) && o.value(QStringLiteral("unknowns")).toInt() > 0, qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "ht.Tmax; dT = ht.Tmax - ht.Tmin"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QList<double> v = si(r);
        QCOMPARE(v.size(), 2);
        QVERIFY2(std::abs(v[0] - 302.5) < 1e-6 && std::abs(v[1] - 2.5) < 1e-6, qPrintable(text(r)));
        QCOMPARE(json(r).value(QStringLiteral("values")).toArray().at(1).toObject().value(QStringLiteral("name")).toString(), QStringLiteral("dT"));
        // At points (x, y, z in mm), along a line, over the domain, its top
        // and an edge.
        QJsonArray at;
        at.append(QJsonArray{1.0, 0.5, 0.25});
        at.append(QJsonArray{0.1, 0.9, 0.5});
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "T"}, {"at", at}});
        v = si(r);
        QVERIFY2(v.size() == 2 && std::abs(v[0] - 301.25) < 1e-6 && std::abs(v[1] - 302.5) < 1e-6, qPrintable(text(r)));
        // Several, split by ';', each named if wanted (the DMG's drive of
        // 4b238d6: they were one expression, refused).
        QJsonArray one;
        one.append(QJsonArray{1.0, 0.5, 0.25});
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "T; rise = T - 300[K]"}, {"at", one}});
        v = si(r);
        QVERIFY2(v.size() == 2 && std::abs(v[0] - 301.25) < 1e-6 && std::abs(v[1] - 1.25) < 1e-6, qPrintable(text(r)));
        QVERIFY2(json(r).value(QStringLiteral("values")).toArray().at(1).toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("rise at (1")),
                 qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "T; 2*T"}, {"over", "boundary"}, {"selection", topRule}, {"kind", "average"}});
        v = si(r);
        QVERIFY2(v.size() == 2 && std::abs(v[0] - 302.5) < 1e-6 && std::abs(v[1] - 605) < 1e-6, qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "T"},
                                                  {"along", QJsonObject{{"from", QJsonArray{1.0, 0.5, 0.0}}, {"to", QJsonArray{1.0, 0.5, 0.5}}, {"points", 5}}}});
        v = si(r);
        QVERIFY2(v.size() == 5, qPrintable(text(r)));
        for (int i = 0; i < 5; ++i) QVERIFY2(std::abs(v[i] - (300 + 2.5 * i / 4)) < 1e-6, qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "1"}, {"over", "domain"}});
        v = si(r);
        QVERIFY2(v.size() == 1 && std::abs(v[0] - 1e-9) < 1e-18, qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "T"}, {"over", "boundary"}, {"selection", topRule}, {"kind", "average"}});
        v = si(r);
        QVERIFY2(v.size() == 1 && std::abs(v[0] - 302.5) < 1e-6, qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "1"}, {"over", "edge"}, {"selection", QJsonObject{{"numbers", QJsonArray{longEdge, longEdge}}}}});
        v = si(r);
        QVERIFY2(v.size() == 1 && std::abs(v[0] - 2e-3) < 1e-12, qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "T"}, {"over", "domain"}, {"kind", "maximum"}});
        v = si(r);
        QVERIFY2(v.size() == 1 && std::abs(v[0] - 302.5) < 1e-6, qPrintable(text(r)));
        // Against a reference: its difference.
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "ht.Tmax"}, {"reference", 302.5}});
        o = json(r);
        QVERIFY2(!failed(r) && o.value(QStringLiteral("against the reference")).toObject().value(QStringLiteral("values measured")).toInt() == 1, qPrintable(text(r)));
        QVERIFY(std::abs(o.value(QStringLiteral("values")).toArray().at(0).toObject().value(QStringLiteral("difference")).toDouble(1)) < 1e-6);
        // A field without a place, a 2D model's arguments, another study:
        // said.
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "T"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("varies over the model")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "T"}, {"frequency", "1[GHz]"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("'frequency' picks a study in frequency's")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "ht.Tmax"}, {"study", "nostudy"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("fem_solve study=nostudy")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_build"), {{"path", file}, {"until", "blk1"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("built whole")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_converge"), {{"path", file}, {"values", QJsonArray{QStringLiteral("ht.Tmax"), QStringLiteral("ht.Tmin")}}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("2D models alone")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_stop"), {{"path", file}});
        QVERIFY2(!failed(r) && !json(r).value(QStringLiteral("stopped")).toBool(), qPrintable(text(r)));
        // The model as the tools describe it: 3D, solved; its variables.
        r = call(QStringLiteral("fem_describe"), {{"path", file}});
        o = json(r);
        QVERIFY2(o.value(QStringLiteral("space")).toString() == QLatin1String("3D") && o.value(QStringLiteral("solved")).isObject()
                     && o.value(QStringLiteral("geometry")).toString() == QLatin1String("1 domains, 6 faces, 12 edges, 8 points"),
                 qPrintable(text(r)));
        r = call(QStringLiteral("fem_describe"), {{"path", file}, {"what", "variables"}});
        QVERIFY2(!failed(r) && text(r).contains(QStringLiteral("\"ht.Tmax\"")), qPrintable(text(r)));
        // Its format: a 3D model's kinds - the solids, an Extrude's sketch -,
        // not the plane's alone; its file's paragraph first.
        r = call(QStringLiteral("fem_describe"), {{"path", file}, {"what", "format"}, {"text", "all"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QStringList types;
        for (const QJsonValue& k : json(r).value(QStringLiteral("kinds")).toArray()) types << k.toObject().value(QStringLiteral("type")).toString();
        QVERIFY2(types.contains(QStringLiteral("box")) && types.contains(QStringLiteral("plotgroup3d")) && types.contains(QStringLiteral("rectangle"))
                     && !types.contains(QStringLiteral("contour")) && !types.contains(QStringLiteral("plotgroup")),
                 qPrintable(types.join(QStringLiteral(", "))));
        QVERIFY(json(r).value(QStringLiteral("format")).toString().startsWith(QStringLiteral("A 3D model (.qfem3d")));
        r = call(QStringLiteral("fem_describe"), {{"path", file}, {"what", "format"}, {"space", "2D"}, {"text", "none"}});
        types.clear();
        for (const QJsonValue& k : json(r).value(QStringLiteral("kinds")).toArray()) types << k.toObject().value(QStringLiteral("type")).toString();
        QVERIFY(types.contains(QStringLiteral("contour")) && types.contains(QStringLiteral("box")));
        // An edit: a block twice as high, built again, 305 K at its top.
        QString blkTag;
        for (const FNode& c : doc->model().geometry().children)
            if (c.label == QLatin1String("blk")) blkTag = c.tag;
        QVERIFY(!blkTag.isEmpty());
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", blkTag}, {"props", QJsonObject{{"height", "1"}}}});
        QVERIFY2(!failed(r) && text(r).contains(QStringLiteral("being built again")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_build"), {{"path", file}});
        QVERIFY2(!failed(r) && json(r).value(QStringLiteral("bounds")).toArray().at(5).toString() == QLatin1String("1"), qPrintable(text(r)));
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        v = si(call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "ht.Tmax"}}));
        QVERIFY2(v.size() == 1 && std::abs(v[0] - 305) < 1e-6, qPrintable(QString::number(v.value(0))));
        // A 2D model's tab stays the 2D tools': a 3D one is not made of it.
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", doc->model().component().tag}, {"props", QJsonObject{{"space", "2D"}}}});
        QVERIFY2(failed(r) && doc->model().is3D(), qPrintable(text(r)));
        // A 2.5D twin: beside a full wave alone - a heat transfer refused,
        // the model unchanged -; beside one its port copied, one Undo step.
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "twin"}, {"tag", "ht"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("unchanged")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", "component"}, {"type", "waves3"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const QString fw = json(r).value(QStringLiteral("added")).toObject().value(QStringLiteral("tag")).toString();
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", fw}, {"type", "waves3/port"}, {"props", QJsonObject{{"name", "7"}}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const int undo = doc->undoStack()->count();
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "twin"}, {"tag", fw}});
        QVERIFY2(!failed(r) && json(r).value(QStringLiteral("twin")).toArray().size() == 1, qPrintable(text(r)));
        const QJsonObject twin = json(r).value(QStringLiteral("added")).toObject();
        QCOMPARE(twin.value(QStringLiteral("type")).toString(), QStringLiteral("waves25"));
        QVERIFY2(text(r).contains(QStringLiteral("\"7\"")), qPrintable(text(r)));
        QCOMPARE(doc->undoStack()->count(), undo + 1);
        QVERIFY(doc->model().find(twin.value(QStringLiteral("tag")).toString()));
        // Saved, as another file.
        r = call(QStringLiteral("fem_model"), {{"path", file}, {"action", "save"}, {"as", "tools3d_copy"}});
        QVERIFY2(!failed(r) && QFileInfo::exists(path(QStringLiteral("tools3d_copy.qfem3d"))), qPrintable(text(r)));
        QFile saved(path(QStringLiteral("tools3d_copy.qfem3d")));
        QVERIFY(saved.open(QIODevice::ReadOnly));
        QVERIFY(saved.readAll().contains("qucs-s multiphysics 3d 1"));
    }

    /// Light through a 3D model by the tools: a straight wire's eigenmode
    /// expansion solved over three wavelengths - fem_solve's optics (its
    /// S-parameter ports, |S21|² 0 dB at each), fem_evaluate at a wavelength
    /// (eme.S21dB, the index there), the Wavelength box of the tab, and the
    /// Touchstone export: an .s2p of three frequencies, rising, its ports
    /// named.
    void theToolsSolveAnEigenmodeExpansion()
    {
        const QString file = path(QStringLiteral("wire_eme.qfem3d"));
        QFile::remove(file);
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", straightWire()}, {"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        Multiphysics3DDoc* doc = front();
        QVERIFY(doc);
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(doc->solution() && doc->solution()->spectral && doc->solution()->snapshotCount() == 3);
        // (Its Periodic Section's periods said.)
        QVERIFY2(text(r).contains(QStringLiteral("periods in all")), qPrintable(text(r)));
        const QJsonArray optics = json(r).value(QStringLiteral("optics")).toArray();
        QCOMPARE(optics.size(), 1);
        const QJsonObject o = optics.at(0).toObject();
        QCOMPARE(o.value(QStringLiteral("S-parameter ports")).toArray().size(), 2);
        QCOMPARE(o.value(QStringLiteral("wavelengths")).toArray().size(), 3);
        const QString s21 = o.value(QStringLiteral("wavelengths")).toArray().at(1).toObject().value(QStringLiteral("fed")).toObject().value(QStringLiteral("1")).toArray().at(1).toString();
        QVERIFY2(s21.startsWith(QStringLiteral("S21 ")) && s21.contains(QStringLiteral(" dB")), qPrintable(s21));
        // (No S-parameter among the globals listed: they are optics'.)
        const QString tag = doc->model().physics().front()->tag;
        QVERIFY(json(r).value(QStringLiteral("globals")).toObject().contains(tag + QStringLiteral(".neff_1_TE0")));
        QVERIFY(!json(r).value(QStringLiteral("globals")).toObject().contains(tag + QStringLiteral(".S21")));
        // At a wavelength: |S21| in dB nought, the index of 1.55 µm.
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", tag + QStringLiteral(".S21dB; ") + tag + QStringLiteral(".lambda0")}, {"frequency", "1550[nm]"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QList<double> v = si(r);
        QVERIFY2(v.size() == 2 && std::abs(v[0]) < 1e-6 && std::abs(v[1] - 1.55e-6) < 1e-12, qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", tag + QStringLiteral(".neff_1_TE0")}, {"all", true}});
        v = si(r);
        QVERIFY2(v.size() == 3 && v[0] > v[1] && v[1] > v[2], qPrintable(text(r)));
        QVERIFY2(text(r).contains(QStringLiteral("λ = ")), qPrintable(text(r)));
        // Its Touchstone file.
        QString exportTag;
        if (const FNode* ex = doc->model().results().child(QStringLiteral("exports")))
            for (const FNode& c : ex->children)
                if (c.type == QLatin1String("touchstone")) exportTag = c.tag;
        QVERIFY(!exportTag.isEmpty());
        r = call(QStringLiteral("fem_export"), {{"path", file}, {"export", exportTag}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const QString written = path(QStringLiteral("wire_eme_%1.s2p").arg(exportTag));
        QFile ts(written);
        QVERIFY2(ts.open(QIODevice::ReadOnly), qPrintable(written));
        const QStringList lines = QString::fromUtf8(ts.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        QStringList data;
        bool option = false;
        for (const QString& l : lines) {
            if (l.startsWith(QLatin1Char('#'))) option = l.trimmed() == QLatin1String("# Hz S RI R 50");
            else if (!l.startsWith(QLatin1Char('!'))) data << l;
        }
        QVERIFY(option);
        QCOMPARE(data.size(), 3);
        QVERIFY(data[0].split(QLatin1Char(' ')).first().toDouble() < data[2].split(QLatin1Char(' ')).first().toDouble());
        QVERIFY(lines.join(QLatin1Char('\n')).contains(QStringLiteral("! Port 2: optical port 2's TE0, at the end")));
        QVERIFY(lines.contains(QStringLiteral("! Optical S-parameters by eigenmode expansion: each port an optical port's mode, normalized to 1 W - the "
                                              "reference impedance below a placeholder, the same at every port")));
        // Its spectrum: written when it was solved, shown by fem_plot - a
        // dataset of S11dB, S21dB... against lambda, a display of them.
        const QString dat = path(QStringLiteral("wire_eme_spectrum.dat"));
        QVERIFY(QFileInfo::exists(dat));
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"spectrum", true}});
        QVERIFY2(!failed(r) && json(r).value(QStringLiteral("spectrum")).toString().endsWith(QStringLiteral("wire_eme_spectrum.dat")), qPrintable(text(r)));
        QFile spectrum(dat);
        QVERIFY(spectrum.open(QIODevice::ReadOnly));
        const QByteArray content = spectrum.readAll();
        QVERIFY(content.contains("<indep lambda 3>") && content.contains("<dep S21dB lambda>") && content.contains("<dep neff_1_TE0 lambda>"));
        QVERIFY(QFileInfo::exists(path(QStringLiteral("wire_eme_spectrum.dpl"))));
    }


    /// An RF structure by the tools: a parallel-plate line between lumped
    /// ports at five frequencies - fem_solve's optics (its ports and their
    /// reference impedance, a row a frequency), fem_evaluate at a frequency
    /// (rf.S21dB, the line's), each labelled f =, its default plots (|E|),
    /// its Touchstone file (# Hz S RI R 50, five rising) and its spectrum
    /// against the frequency.
    void theToolsSolveAnRfStructure()
    {
        const QString file = path(QStringLiteral("rf_line.qfem3d"));
        QFile::remove(file);
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", rfLine()}, {"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        Multiphysics3DDoc* doc = front();
        QVERIFY(doc);
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(doc->solution() && doc->solution()->spectral && doc->solution()->inHertz && doc->solution()->snapshotCount() == 5);
        const QJsonArray optics = json(r).value(QStringLiteral("optics")).toArray();
        QCOMPARE(optics.size(), 1);
        const QJsonObject o = optics.at(0).toObject();
        const QJsonArray ports = o.value(QStringLiteral("S-parameter ports")).toArray();
        QCOMPARE(ports.size(), 2);
        QCOMPARE(ports.at(0).toObject().value(QStringLiteral("reference impedance")).toString(), QStringLiteral("50 Ω"));
        QVERIFY2(ports.at(1).toObject().value(QStringLiteral("selection")).isObject(), qPrintable(text(r)));
        QCOMPARE(o.value(QStringLiteral("frequencies")).toArray().size(), 5);
        QVERIFY(!json(r).value(QStringLiteral("globals")).toObject().contains(QStringLiteral("rf.S21")));
        // At 1.5 GHz: the line's |S21| (Zc 127 Ω between 50).
        const double zc = 376.730313668 / (2 * std::sqrt(2.2)), theta = 2 * M_PI * 1.5e9 * std::sqrt(2.2) / 299792458.0 * 0.05;
        const std::complex<double> d = 2.0 * zc * 50.0 * std::cos(theta) + std::complex<double>(0, 1) * (zc * zc + 2500) * std::sin(theta);
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "rf.S21dB; rf.freq"}, {"frequency", "1.5[GHz]"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QList<double> v = si(r);
        QVERIFY2(v.size() == 2 && std::abs(v[0] - 20 * std::log10(std::abs(2 * zc * 50 / d))) < 0.02 && std::abs(v[1] - 1.5e9) < 1, qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "rf.VSWR1"}, {"all", true}});
        QVERIFY2(!failed(r) && si(r).size() == 5 && text(r).contains(QStringLiteral("f = ")), qPrintable(text(r)));
        // Its default plots: |E| (rf).
        bool normE = false;
        for (const FNode& g : doc->model().results().children)
            for (const FNode& p : g.children) normE = normE || p.text(QStringLiteral("expression")) == QLatin1String("rf.normE");
        QVERIFY(normE);
        // Its Touchstone file.
        QString exportTag;
        if (const FNode* ex = doc->model().results().child(QStringLiteral("exports")))
            for (const FNode& c : ex->children)
                if (c.type == QLatin1String("touchstone")) exportTag = c.tag;
        QVERIFY(!exportTag.isEmpty());
        r = call(QStringLiteral("fem_export"), {{"path", file}, {"export", exportTag}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QFile ts(path(QStringLiteral("rf_line_%1.s2p").arg(exportTag)));
        QVERIFY(ts.open(QIODevice::ReadOnly));
        const QString content = QString::fromUtf8(ts.readAll());
        QVERIFY2(content.contains(QStringLiteral("\n# Hz S RI R 50\n")) && content.contains(QStringLiteral("! Port 1: lumped port 1, 50 ohms")), qPrintable(content));
        QStringList data;
        for (const QString& l : content.split(QLatin1Char('\n'), Qt::SkipEmptyParts))
            if (!l.startsWith(QLatin1Char('!')) && !l.startsWith(QLatin1Char('#'))) data << l;
        QCOMPARE(data.size(), 5);
        QVERIFY(data[0].split(QLatin1Char(' ')).first().toDouble() < data[4].split(QLatin1Char(' ')).first().toDouble());
        // Its spectrum: against the frequency.
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"spectrum", true}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QFile spectrum(path(QStringLiteral("rf_line_spectrum.dat")));
        QVERIFY(spectrum.open(QIODevice::ReadOnly));
        const QByteArray sp = spectrum.readAll();
        QVERIFY2(sp.contains("<indep frequency 5>") && sp.contains("<dep S21dB frequency>"), sp.constData());
    }

    /// Claude's plots and exports of a 3D model: a 3D Plot Group made of an
    /// expression - its surface, a slice, an isosurface and a clip - and
    /// shown, its legend the field's range; the camera; the mesh shown; a
    /// VTU export added and written; a sweep solved, each point's value.
    void theToolsPlotAndExportA3DModel()
    {
        const QString file = path(QStringLiteral("tools3d_plot.qfem3d"));
        QFile::remove(file);
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", heatedBlock()}, {"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        Multiphysics3DDoc* doc = front();
        QVERIFY(doc);
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"expression", "T"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("fem_solve first")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QJsonArray slices;
        slices.append(QJsonObject{{"z", 0.25}});
        QJsonArray levels;
        levels.append(301.0);
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"expression", "T"}, {"title", "The block's T"}, {"slices", slices},
                                              {"isosurfaces", levels}, {"clip", QJsonObject{{"x", 1.5}}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QJsonObject o = json(r);
        QCOMPARE(o.value(QStringLiteral("shown")).toString(), QStringLiteral("The block's T"));
        QVERIFY2(!o.contains(QStringLiteral("problems")), qPrintable(text(r)));
        const QJsonArray range = o.value(QStringLiteral("legend")).toObject().value(QStringLiteral("SI")).toArray();
        QVERIFY2(range.size() == 2 && std::abs(range.at(0).toDouble() - 300) < 1e-6 && std::abs(range.at(1).toDouble() - 302.5) < 1e-6, qPrintable(text(r)));
        const QString group = o.value(QStringLiteral("plot group")).toString();
        const FNode* g = doc->model().find(group);
        QVERIFY(g && g->type == QLatin1String("plotgroup3d") && g->text(QStringLiteral("clip")) == QLatin1String("x")
                && g->text(QStringLiteral("clipat")) == QLatin1String("1.5"));
        QStringList kinds;
        for (const FNode& c : g->children) kinds << c.type;
        QCOMPARE(kinds, QStringList({QStringLiteral("surface"), QStringLiteral("slice"), QStringLiteral("isosurface")}));
        QVERIFY(g->children[1].text(QStringLiteral("plane")) == QLatin1String("z") && g->children[1].text(QStringLiteral("at")) == QLatin1String("0.25"));
        QVERIFY(g->children[2].text(QStringLiteral("entry")) == QLatin1String("values") && g->children[2].text(QStringLiteral("values")) == QLatin1String("301"));
        QCOMPARE(doc->show(), Multiphysics3DDoc::Show::Plot);
        QCOMPARE(doc->view()->clipAxis(), 0);
        // One step of Undo.
        QVERIFY(doc->undoStack()->undoText().contains(QStringLiteral("Plot T")));
        // Asked again: that group shown, not another made; another title, another group.
        {
            auto groups = [doc] {
                int n = 0;
                for (const FNode& c : doc->model().results().children) n += c.type == QLatin1String("plotgroup3d");
                return n;
            };
            const int had = groups(), steps = doc->undoStack()->index();
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"expression", "T"}, {"title", "The block's T"}, {"slices", slices},
                                                  {"isosurfaces", levels}, {"clip", QJsonObject{{"x", 1.5}}}});
            QVERIFY2(!failed(r) && json(r).value(QStringLiteral("plot group")).toString() == group && json(r).contains(QStringLiteral("reused")),
                     qPrintable(text(r)));
            QCOMPARE(groups(), had);
            QCOMPARE(doc->undoStack()->index(), steps);
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"expression", "T"}, {"title", "Another T"}});
            QVERIFY2(!failed(r) && json(r).value(QStringLiteral("plot group")).toString() != group && !json(r).contains(QStringLiteral("reused")),
                     qPrintable(text(r)));
            QCOMPARE(groups(), had + 1);
        }
        // Without its surface: a slice alone, two planes across x - the
        // rise above 300 K, its legend 0 to 2.5 K.
        QJsonArray across;
        across.append(QJsonObject{{"x", QJsonArray{0.5, 1.5}}});
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"expression", "T - 300[K]"}, {"surface", false}, {"slices", across}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const QJsonArray rise = json(r).value(QStringLiteral("legend")).toObject().value(QStringLiteral("SI")).toArray();
        QVERIFY2(rise.size() == 2 && std::abs(rise.at(0).toDouble()) < 1e-6 && std::abs(rise.at(1).toDouble() - 2.5) < 1e-6, qPrintable(text(r)));
        const FNode* alone = doc->model().find(json(r).value(QStringLiteral("plot group")).toString());
        QVERIFY(alone && alone->children.size() == 1 && alone->children[0].type == QLatin1String("slice"));
        QCOMPARE(alone->children[0].text(QStringLiteral("plane")), QStringLiteral("x"));
        QCOMPARE(alone->children[0].text(QStringLiteral("at")), QStringLiteral("0.5, 1.5"));
        // The camera from above; the mesh.
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"camera", "top"}});
        QVERIFY2(!failed(r) && json(r).value(QStringLiteral("camera")).toObject().value(QStringLiteral("elevation")).toDouble() == 90, qPrintable(text(r)));
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"show", "mesh"}, {"azimuth", 30}, {"elevation", 20}, {"zoom", 2}});
        QVERIFY2(!failed(r) && doc->show() == Multiphysics3DDoc::Show::Mesh, qPrintable(text(r)));
        QCOMPARE(doc->view()->azimuth(), 30.0);
        QVERIFY(!json(r).value(QStringLiteral("camera")).toObject().value(QStringLiteral("perspective")).toBool());
        // In perspective, said; refused as a word; orthographic again.
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"perspective", true}});
        QVERIFY2(!failed(r) && doc->view()->perspective() && json(r).value(QStringLiteral("camera")).toObject().value(QStringLiteral("perspective")).toBool(),
                 qPrintable(text(r)));
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"perspective", "yes"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("true or false")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"perspective", false}});
        QVERIFY2(!failed(r) && !doc->view()->perspective(), qPrintable(text(r)));
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"plot", group}});
        QVERIFY2(!failed(r) && doc->show() == Multiphysics3DDoc::Show::Plot && doc->plotGroup() == group, qPrintable(text(r)));
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"expression", "T"}, {"contours", true}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("'contours' is a 2D model's")), qPrintable(text(r)));
        // A VTU export added by fem_edit and written.
        r = call(QStringLiteral("fem_export"), {{"path", file}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("none yet")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", "exports"}, {"type", "vtu"}, {"props", QJsonObject{{"expressions", "T"}}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QString vtu;
        for (const FNode& c : doc->model().results().child(QStringLiteral("exports"))->children)
            if (c.type == QLatin1String("vtu")) vtu = c.tag;
        QVERIFY(!vtu.isEmpty());
        r = call(QStringLiteral("fem_export"), {{"path", file}, {"export", vtu}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const QString written = json(r).value(QStringLiteral("written")).toString();
        QVERIFY2(written.endsWith(QStringLiteral(".vtu")) && QFileInfo::exists(written), qPrintable(text(r)));
        QVERIFY2(json(r).value(QStringLiteral("begins")).toString().contains(QStringLiteral("<VTKFile")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_export"), {{"path", file}, {"export", vtu}, {"copy", true}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("'copy'")), qPrintable(text(r)));
        // A sweep of q: each point's ht.Tmax, 302.5 and 305 K.
        QString study;
        for (const FNode& c : doc->model().root.children)
            if (c.type == QLatin1String("study")) study = c.tag;
        QJsonArray rows;
        rows.append(QJsonArray{QStringLiteral("q"), QStringLiteral("1e4, 2e4"), QStringLiteral("W/m^2")});
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", study}, {"type", "sweep"}, {"props", QJsonObject{{"parameters", rows}}}});
        QVERIFY2(!failed(r) && !json(r).contains(QStringLiteral("check")), qPrintable(text(r)));
        // Its row without q's unit: said as it is written, not first at the
        // solve; put back.
        QString sweep;
        for (const FNode& c : doc->model().root.children)
            if (c.type == QLatin1String("study"))
                for (const FNode& st : c.children)
                    if (st.type == QLatin1String("sweep")) sweep = st.tag;
        QJsonArray bare;
        bare.append(QJsonArray{QStringLiteral("q"), QStringLiteral("1e4, 2e4"), QString()});
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", sweep}, {"props", QJsonObject{{"parameters", bare}}}});
        QVERIFY2(!failed(r) && QJsonDocument(json(r).value(QStringLiteral("check")).toArray()).toJson().contains("give its values a unit"), qPrintable(text(r)));
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", sweep}, {"props", QJsonObject{{"parameters", rows}}}});
        QVERIFY2(!failed(r) && !json(r).contains(QStringLiteral("check")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r) && json(r).value(QStringLiteral("sweep")).toArray().size() == 2, qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "ht.Tmax"}, {"all", true}});
        QList<double> v = si(r);
        QVERIFY2(v.size() == 2 && std::abs(v[0] - 302.5) < 1e-6 && std::abs(v[1] - 305) < 1e-6, qPrintable(text(r)));
        QVERIFY2(json(r).value(QStringLiteral("values")).toArray().at(0).toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("q = ")),
                 qPrintable(text(r)));
        v = si(call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "ht.Tmax"}, {"point", 1}}));
        QVERIFY(v.size() == 1 && std::abs(v[0] - 302.5) < 1e-6);
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "ht.Tmax"}, {"point", 3}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("the sweep has 2 points")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"plot", group}, {"point", 1}});
        QVERIFY2(!failed(r) && std::abs(json(r).value(QStringLiteral("legend")).toObject().value(QStringLiteral("SI")).toArray().at(1).toDouble() - 302.5) < 1e-6,
                 qPrintable(text(r)));
    }

    /// What a solve will hold and take, said before it: Build Mesh says each
    /// physics' estimate and the limit; fem_build gives them; Multiphysics 3D
    /// > Settings keeps the limit (half of this machine's by default); a
    /// solve past it is not solved - an earlier solution not taken for it -
    /// and forced, solved; a solver for this solve alone; a 2D model's
    /// fem_solve refuses both, said.
    void estimatesAndTheLimit()
    {
        Multiphysics3DDoc::setMemoryLimitGB(-1);
        QVERIFY(std::abs(Multiphysics3DDoc::memoryLimit() - physicalMemory() / 2) < 1);
        const QString file = path(QStringLiteral("limits3d.qfem3d"));
        QFile::remove(file);
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", heatedBlock()}, {"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        Multiphysics3DDoc* doc = front();
        QVERIFY(doc && doc->waitForIdle());
        // Build Mesh (the menu's): its estimate said, within the limit.
        QAction* mesh = app->findChild<QAction*>(QStringLiteral("mp3BuildMeshAction"));
        QVERIFY(mesh);
        mesh->trigger();
        QVERIFY(doc->waitForIdle(60000));
        const QString said = doc->messages().join(QStringLiteral("\n"));
        QVERIFY2(said.contains(QStringLiteral("Estimated: ht (order 1): ")) && said.contains(QStringLiteral("Within the memory limit of")), qPrintable(said));
        QCOMPARE(int(doc->estimates().size()), 1);
        QVERIFY(doc->estimates().front().unknowns == qint64(doc->mesh()->nodes.size()));
        // fem_build's: the same, with the limit.
        r = call(QStringLiteral("fem_build"), {{"path", file}, {"what", "mesh"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const QJsonObject estimate = json(r).value(QStringLiteral("estimates")).toArray().at(0).toObject();
        QCOMPARE(estimate.value(QStringLiteral("physics")).toString(), QStringLiteral("ht"));
        QCOMPARE(estimate.value(QStringLiteral("unknowns")).toDouble(), double(doc->estimates().front().unknowns));
        QCOMPARE(estimate.value(QStringLiteral("nonzeros")).toDouble(), double(doc->estimates().front().nonzeros));
        QVERIFY2(json(r).value(QStringLiteral("memory limit")).toString().contains(QStringLiteral("Multiphysics 3D > Settings")), qPrintable(text(r)));
        QVERIFY(!json(r).contains(QStringLiteral("past the limit")));
        // The Settings: its value the limit; OK keeps another; the button
        // half of this machine's again.
        QAction* settings = app->findChild<QAction*>(QStringLiteral("mp3SettingsAction"));
        QVERIFY(settings);
        // (No role, as the Multiphysics menu's: on macOS "Settings…" would be
        // taken out of the Multiphysics 3D menu into the application's.)
        QCOMPARE(settings->menuRole(), QAction::NoRole);
        auto* menu3d = app->findChild<QMenu*>(QStringLiteral("multiphysics3DMenu"));
        QVERIFY(menu3d && menu3d->actions().contains(settings));
        settings->trigger();
        QDialog* dialog = nullptr;
        QTRY_VERIFY((dialog = app->findChild<QDialog*>(QStringLiteral("multiphysics3DSettings"))) != nullptr);
        auto* limit = dialog->findChild<QDoubleSpinBox*>(QStringLiteral("mp3MemoryLimit"));
        QVERIFY(limit);
        QVERIFY(std::abs(limit->value() - physicalMemory() / 2 / 1073741824.0) < 0.06);
        limit->setValue(3.5);
        dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
        QVERIFY(std::abs(Multiphysics3DDoc::memoryLimit() - 3.5 * 1073741824.0) < 1);
        settings->trigger();
        QTRY_VERIFY((dialog = app->findChild<QDialog*>(QStringLiteral("multiphysics3DSettings"))) != nullptr && dialog->isVisible());
        dialog->findChild<QPushButton*>(QStringLiteral("mp3MemoryDefault"))->click();
        QVERIFY(std::abs(dialog->findChild<QDoubleSpinBox*>(QStringLiteral("mp3MemoryLimit"))->value() - physicalMemory() / 2 / 1073741824.0) < 0.06);
        dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Cancel)->click();
        QVERIFY(std::abs(Multiphysics3DDoc::memoryLimit() - 3.5 * 1073741824.0) < 1);
        // Its solver: the Multiphysics menu's setting, shown and kept on OK.
        settings->trigger();
        QTRY_VERIFY((dialog = app->findChild<QDialog*>(QStringLiteral("multiphysics3DSettings"))) != nullptr && dialog->isVisible());
        auto* solverBox = dialog->findChild<QComboBox*>(QStringLiteral("mp3SolverBox"));
        QVERIFY(solverBox && solverBox->currentIndex() == qucs_s::fem::MultiphysicsSettingsDialog::solverWanted());
        // (The Multiphysics menu's choices, the same five.)
        QCOMPARE(solverBox->count(), 5);
        QCOMPARE(solverBox->itemData(3).toString(), QStringLiteral("mumps"));
        QCOMPARE(solverBox->itemData(4).toString(), QStringLiteral("strumpack"));
        QVERIFY(!dialog->findChild<QLabel*>(QStringLiteral("mp3SolverStatus"))->text().isEmpty());
        const int solverBefore = qucs_s::fem::MultiphysicsSettingsDialog::solverWanted();
        solverBox->setCurrentIndex(1);
        dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
        QCOMPARE(qucs_s::fem::MultiphysicsSettingsDialog::solverWanted(), 1);
        QCOMPARE(qucs_s::fem::directSolver(), qucs_s::fem::DirectSolver::Eigen);
        {
            // (Put back.)
            const char* const values[] = {"auto", "eigen", "accelerate", "mumps", "strumpack"};
            QucsSettingsFile().setValue(QStringLiteral("Multiphysics/solver"), QString::fromLatin1(values[solverBefore]));
            qucs_s::fem::MultiphysicsSettingsDialog::applySolverSetting();
        }
        // Solved within it, then refused past a limit under its estimate -
        // its earlier solution not taken for it -, then forced.
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r) && json(r).value(QStringLiteral("estimates")).toArray().size() == 1, qPrintable(text(r)));
        Multiphysics3DDoc::setMemoryLimitGB(doc->estimates().front().bytes() / 2 / 1073741824.0);
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("past the limit of")) && text(r).contains(QStringLiteral("a coarser mesh")), qPrintable(text(r)));
        QVERIFY(doc->messages().join(QStringLiteral("\n")).contains(QStringLiteral("Not solved: it would take some")));
        r = call(QStringLiteral("fem_solve"), {{"path", file}, {"force", true}});
        QVERIFY2(!failed(r) && text(r).contains(QStringLiteral("Solved past the limit, as asked (force)")), qPrintable(text(r)));
        Multiphysics3DDoc::setMemoryLimitGB(-1);
        // A direct solve for this solve alone: the model left as it is.
        r = call(QStringLiteral("fem_solve"), {{"path", file}, {"solver", "direct"}});
        QVERIFY2(!failed(r) && text(r).contains(QStringLiteral("Cholesky (METIS order)")), qPrintable(text(r)));
        QVERIFY(!doc->model().toJson().contains("\"direct\""));
        r = call(QStringLiteral("fem_solve"), {{"path", file}, {"solver", "lu"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("'solver' is auto, direct or iterative")), qPrintable(text(r)));
        // A 2D model's fem_solve: neither taken.
        QVERIFY(!failed(call(QStringLiteral("fem_model"), {{"action", "new"}})));
        r = call(QStringLiteral("fem_solve"), {{"solver", "direct"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("'solver' is a 3D model's")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_solve"), {{"force", true}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("'force' is a 3D model's")), qPrintable(text(r)));
    }

    /// A face on the view's cut is drawn whole: each of its pixels kept, not
    /// each by its rounding (a clipped view's cut face was speckled). Its
    /// plane at odd heights between odd bounds, its share of them as a plot
    /// group's clip has it.
    void aFaceOnTheCutIsWhole()
    {
        // (Its red pixels: the cut's own words drawn over it are not.)
        auto red = [](const QImage& image) {
            int n = 0;
            for (int y = 0; y < image.height(); ++y)
                for (int x = 0; x < image.width(); ++x) {
                    const QColor c = image.pixelColor(x, y);
                    n += c.red() > 80 && c.green() < 60 && c.blue() < 60 ? 1 : 0;
                }
            return n;
        };
        const double z0 = 0.1234567, z1 = 2.3456789;
        int lost = 0;
        QString said;
        for (double z : {0.3, 1.0 / 3, 0.7071067811865476, 1.0987654321, 2.0001}) {
            View3D view;
            view.resize(400, 300);
            View3D::Scene scene;
            // (A fine grid of triangles on it: many pixels, each its own sum.)
            const int n = 20;
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j) {
                    const double a = double(i) / n, b = double(j) / n, d = 1.0 / n;
                    scene.triangles.push_back({{Vec3{a, b, z}, Vec3{a + d, b, z}, Vec3{a, b + d, z}}, QColor(200, 30, 30), 0});
                    scene.triangles.push_back({{Vec3{a + d, b, z}, Vec3{a + d, b + d, z}, Vec3{a, b + d, z}}, QColor(200, 30, 30), 0});
                }
            Box3 b;
            b.add(Vec3{0, 0, z0});
            b.add(Vec3{1, 1, z1});
            scene.bounds = b;
            view.setScene(scene, true);
            view.viewFrom(View3D::Preset::Iso);
            const int whole = red(view.picture());
            view.setClip(2, (z - z0) / (z1 - z0));
            const int cut = red(view.picture());
            lost += whole - cut;
            said += QStringLiteral(" z %1: %2 pixels, cut %3;").arg(z).arg(whole).arg(cut);
            QVERIFY(whole > 1000);
        }
        QVERIFY2(lost == 0, qPrintable(said));
    }

    /// A 3D solid through Claude's tools and its file: made, saved as a
    /// .qfem3d and read back with its z components, solved - its reaction
    /// the load, its tip down -, its displacement at a point, and its tab's
    /// Plot offering its von Mises stress.
    void aSolidThroughTheTools()
    {
        const QString file = path(QStringLiteral("beam3d.qfem3d"));
        QFile::remove(file);
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", loadedBeam()}, {"path", "beam3d"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(QFileInfo::exists(file));
        QFile f(file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const std::optional<Model> read = Model::fromJson(f.readAll());
        QVERIFY(read && read->is3D());
        QString sm;
        for (const FNode& c : read->component().children)
            if (c.type == QLatin1String("solid")) sm = c.tag;
        QVERIFY(!sm.isEmpty());
        QCOMPARE(read->find(sm)->text(QStringLiteral("order")), QStringLiteral("2"));
        bool fz = false;
        for (const FNode& c : read->find(sm)->children) fz = fz || c.text(QStringLiteral("Fz")) == QLatin1String("-10[MPa]");
        QVERIFY(fz);
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "solid.Rz; solid.dmax"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QList<double> v = si(r);
        QCOMPARE(v.size(), 2);
        QVERIFY2(std::abs(v[0] - 10) < 1e-6 && v[1] > 0, qPrintable(text(r)));
        QJsonArray at;
        at.append(QJsonArray{4.0, 0.5, 0.5});
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "solid.w"}, {"at", at}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        v = si(r);
        QVERIFY2(!v.isEmpty() && v[0] < 0, qPrintable(text(r)));
        Multiphysics3DDoc* doc = front();
        QVERIFY(doc);
        auto* plot = doc->findChild<QComboBox*>(QStringLiteral("mp3Plot"));
        QVERIFY(plot);
        QTRY_VERIFY(plot->findText(QStringLiteral("solid.mises")) >= 0);
        QVERIFY(plot->findText(QStringLiteral("solid.disp")) >= 0);
        // Its default plots: its stress and its displacement, each drawn
        // where it has moved - the tip down nearly a tenth of the beam's
        // 4 mm, automatic (the largest of its corners' moves, a little
        // along x too) -, the legend saying how much; the deformation turned
        // off, drawn at rest.
        QTRY_VERIFY(doc->solution() && !doc->solutionStale());
        QStringList groups;
        QString deformation;
        for (const FNode& c : doc->model().results().children)
            if (c.type == QLatin1String("plotgroup3d")) {
                groups << c.name();
                if (c.name() == QStringLiteral("Displacement (%1)").arg(sm)) {
                    QVERIFY(c.children.size() == 2 && c.children[0].type == QLatin1String("surface") && c.children[1].type == QLatin1String("deformation"));
                    QCOMPARE(c.children[1].text(QStringLiteral("z")), sm + QStringLiteral(".w"));
                    deformation = c.children[1].tag;
                    QVERIFY(doc->showPlotGroup(c.tag));
                }
            }
        QVERIFY2(groups == QStringList({QStringLiteral("Stress (%1)").arg(sm), QStringLiteral("Displacement (%1)").arg(sm)}), qPrintable(groups.join(", ")));
        QVERIFY2(doc->view()->legend().title.contains(QStringLiteral("deformed")), qPrintable(doc->view()->legend().title));
        auto lowest = [doc] {
            double z = 1e300;
            for (const View3D::Triangle& t : doc->view()->scene().triangles)
                for (const Vec3& v : t.p) z = std::min(z, v.z);
            return z;
        };
        QVERIFY2(lowest() < -0.35 && lowest() > -0.4 - 1e-9, qPrintable(QString::number(lowest())));
        // (Every triangle at the tip moved: its top, at rest 1 mm up, now
        // some 0.6.)
        double tipTop = -1e300;
        for (const View3D::Triangle& t : doc->view()->scene().triangles)
            for (const Vec3& v : t.p)
                if (v.x > 3.9) tipTop = std::max(tipTop, v.z);
        QVERIFY2(tipTop < 0.7, qPrintable(QString::number(tipTop)));
        QVERIFY(doc->view()->scene().bounds.z0 <= lowest() + 1e-12);
        // A slice of the deformed beam: its outline (the ruler's) where its
        // triangles are drawn, moved with them.
        {
            const Model before = doc->model();
            Model sliced = before;
            for (FNode& c : sliced.results().children)
                if (c.name() == QStringLiteral("Displacement (%1)").arg(sm)) {
                    FNode cut = sliced.make(QStringLiteral("slice"));
                    cut.props.insert(QStringLiteral("expression"), sm + QStringLiteral(".disp"));
                    cut.props.insert(QStringLiteral("plane"), QStringLiteral("x"));
                    cut.props.insert(QStringLiteral("entry"), QStringLiteral("values"));
                    cut.props.insert(QStringLiteral("at"), QStringLiteral("3.5"));
                    c.children.push_back(cut);
                }
            QVERIFY(doc->setModel(sliced, QStringLiteral("a slice")));
            QTRY_VERIFY(!doc->view()->scene().outlines.empty());
            const View3D::Scene& scene = doc->view()->scene();
            for (const auto& o : scene.outlines)
                for (const Vec3& q : o) {
                    bool drawn = false;
                    for (const View3D::Triangle& t : scene.triangles)
                        for (const Vec3& v : t.p) drawn = drawn || (v - q).norm() < 1e-9;
                    QVERIFY2(drawn, qPrintable(QStringLiteral("%1, %2, %3").arg(q.x).arg(q.y).arg(q.z)));
                }
            // (Moved: the tip's slice well below where it was.)
            double top = -1e300;
            for (const auto& o : scene.outlines) top = std::max({top, o[0].z, o[1].z});
            QVERIFY2(top < 0.95, qPrintable(QString::number(top)));
            QVERIFY(doc->setModel(before, QStringLiteral("no slice")));
            QTRY_VERIFY(doc->view()->scene().outlines.empty());
        }
        // A manual scale of 0: at rest. A second Deformation (the model adds
        // one a group; a file edited by hand may hold two): the first left
        // out, said.
        Model m = doc->model();
        m.find(deformation)->props.insert(QStringLiteral("scaling"), QStringLiteral("manual"));
        m.find(deformation)->props.insert(QStringLiteral("scale"), QStringLiteral("0"));
        QVERIFY(doc->setModel(m, QStringLiteral("scale 0")));
        QTRY_VERIFY(std::abs(lowest()) < 1e-12);
        QVERIFY(!doc->view()->legend().title.contains(QStringLiteral("deformed")));
        m = doc->model();
        FNode twice = m.make(QStringLiteral("deformation"));
        twice.label = QStringLiteral("Again");
        const QString group = [&] {
            for (const FNode& c : m.results().children)
                for (const FNode& p : c.children)
                    if (p.tag == deformation) return c.tag;
            return QString();
        }();
        QVERIFY(!m.add(group, twice));
        for (FNode& c : m.results().children)
            if (c.tag == group) c.children.push_back(twice);
        QVERIFY(doc->setModel(m, QStringLiteral("two deformations")));
        QTRY_VERIFY2(doc->plotProblems().join(QLatin1Char(' ')).contains(QStringLiteral("only one Deformation a group")),
                     qPrintable(doc->plotProblems().join(QStringLiteral("; "))));
        QVERIFY(lowest() < -0.35);
        m = doc->model();
        for (FNode& c : m.results().children)
            for (FNode& p : c.children)
                if (p.type == QLatin1String("deformation")) p.enabled = false;
        QVERIFY(doc->setModel(m, QStringLiteral("at rest")));
        QTRY_VERIFY(std::abs(lowest()) < 1e-12);
        QVERIFY(!doc->view()->legend().title.contains(QStringLiteral("deformed")));
    }

    /// A solid's harmonic response through the tools (the beam, a loss
    /// factor, a Frequency Domain step): its default plots the peak of its
    /// von Mises over a cycle and its amplitude, each group drawn where it
    /// moves most - the legend saying the phase.
    void aSolidsHarmonicPlots()
    {
        std::optional<Model> m = Model::fromJson(QJsonDocument(loadedBeam()).toJson());
        QVERIFY(m);
        QString sm;
        for (const FNode& c : m->component().children)
            if (c.type == QLatin1String("solid")) sm = c.tag;
        FNode damping = m->make(QStringLiteral("solid/damping"));
        damping.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("all"), true}});
        QVERIFY(m->add(sm, damping));
        for (FNode& st : m->root.children)
            if (st.type == QLatin1String("study")) {
                for (FNode& step : st.children) step.enabled = false;
                FNode fr = m->make(QStringLiteral("frequency"));
                fr.props.insert(QStringLiteral("frequencies"), QStringLiteral("20[kHz]"));
                st.children.push_back(fr);
            }
        const QString file = path(QStringLiteral("beam3dharmonic.qfem3d"));
        QFile::remove(file);
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", QJsonDocument::fromJson(m->toJson()).object()}, {"path", "beam3dharmonic"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        // A plot of its field added before a solve: nothing said of it (no
        // solution yet to read it by); taken away again.
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", m->results().tag}, {"type", "plotgroup3d"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const QString early = json(r).value(QStringLiteral("added")).toObject().value(QStringLiteral("tag")).toString();
        QVERIFY(!early.isEmpty());
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", early}, {"type", "surface"},
                                              {"props", QJsonObject{{"expression", sm + ".w"}}}});
        QVERIFY2(!failed(r) && !json(r).contains(QStringLiteral("check")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "delete"}, {"tag", early}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        Multiphysics3DDoc* doc = front();
        QVERIFY(doc);
        QTRY_VERIFY(doc->solution() && !doc->solutionStale());
        // (Its unknowns complex, counted once: three a node, as its log and
        // the estimate count them.)
        {
            const Field3& f = doc->solution()->fields().front();
            QVERIFY(f.space && f.count() == 3);
            QCOMPARE(json(r).value(QStringLiteral("unknowns")).toInt(), 3 * f.space->size());
        }
        // Its frequency asked by 'frequency', the answer saying it; 'time'
        // refused - its solution is no time's.
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"show", "solution"}, {"frequency", "20[kHz]"}});
        QVERIFY2(!failed(r) && json(r).value(QStringLiteral("frequency")).toString() == QStringLiteral("20 kHz") && !json(r).contains(QStringLiteral("time")),
                 qPrintable(text(r)));
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"time", "20[kHz]"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("'frequency'")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", sm + ".dmax"}, {"frequency", "20[kHz]"}});
        QVERIFY2(!failed(r) && si(r).size() == 1 && si(r)[0] > 0, qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", sm + ".dmax"}, {"frequency", "nothing[kHz]"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("'frequency' nothing[kHz]")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", sm + ".dmax"}, {"time", "1[ms]"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("'frequency'")), qPrintable(text(r)));
        QString stress;
        for (const FNode& c : doc->model().results().children)
            if (c.type == QLatin1String("plotgroup3d")) {
                QCOMPARE(c.text(QStringLiteral("phasemode")), QStringLiteral("largest"));
                if (c.name() == QStringLiteral("Stress (%1)").arg(sm)) {
                    QCOMPARE(c.children[0].text(QStringLiteral("expression")), sm + QStringLiteral(".misespeak"));
                    stress = c.tag;
                }
            }
        QVERIFY(!stress.isEmpty());
        QVERIFY(doc->showPlotGroup(stress));
        QVERIFY2(doc->view()->legend().title.contains(QStringLiteral("at φ")), qPrintable(doc->view()->legend().title));
        QVERIFY(doc->plotRange().second > 0);
        // A group's phase reaching its plots: w at 20 kHz, far below the
        // beam's first mode, nearly in phase with its load - at φ = 90° a
        // loss factor's share of it, where it moves most all of it.
        Model mm = doc->model();
        FNode g = mm.make(QStringLiteral("plotgroup3d"));
        g.props.insert(QStringLiteral("phasemode"), QStringLiteral("fixed"));
        g.props.insert(QStringLiteral("phase"), QStringLiteral("90"));
        const FNode* added = mm.add(mm.results().tag, g);
        QVERIFY(added);
        const QString tag = added->tag;
        FNode w = mm.make(QStringLiteral("surface"));
        w.props.insert(QStringLiteral("expression"), sm + QStringLiteral(".w"));
        QVERIFY(mm.add(tag, w));
        QVERIFY(doc->setModel(mm, QStringLiteral("w at 90°")));
        QVERIFY(doc->showPlotGroup(tag));
        const double quarter = std::max(std::abs(doc->plotRange().first), std::abs(doc->plotRange().second));
        mm = doc->model();
        mm.find(tag)->props.insert(QStringLiteral("phasemode"), QStringLiteral("largest"));
        QVERIFY(doc->setModel(mm, QStringLiteral("w where it moves most")));
        QVERIFY(doc->showPlotGroup(tag));
        const double most = std::max(std::abs(doc->plotRange().first), std::abs(doc->plotRange().second));
        QVERIFY2(most > 20 * quarter && most > 0, qPrintable(QStringLiteral("%1 at 90°, %2 where it moves most").arg(quarter).arg(most)));
        // Animated through its cycle: 24 frames, each at its phase (the
        // legend says it), w's colours swinging, its range the widest of its
        // frames' - the same at each -, Play playing them; stopped, drawn as
        // before.
        QCOMPARE(doc->animationKind(), Multiphysics3DDoc::Animation::Phase);
        QCOMPARE(doc->animationFrames(), 24);
        QVERIFY(doc->playButton()->isEnabled());
        QVERIFY(doc->showAnimationFrame(0));
        const auto range0 = doc->plotRange();
        const std::vector<View3D::Triangle> frame0 = doc->view()->scene().triangles;
        QVERIFY(doc->showAnimationFrame(6));
        QVERIFY2(doc->view()->legend().title.contains(QStringLiteral("at φ = 90°")), qPrintable(doc->view()->legend().title));
        if (qEnvironmentVariableIsSet("QUCS_MP3_PICTURES"))   // (a picture to look at)
            QVERIFY(doc->view()->picture(2).save(QDir(qEnvironmentVariable("QUCS_MP3_PICTURES")).filePath(QStringLiteral("harmonic-frame6.png"))));
        QCOMPARE(doc->plotRange(), range0);
        QVERIFY2(std::abs(range0.second) >= 0.999 * most || std::abs(range0.first) >= 0.999 * most,
                 qPrintable(QStringLiteral("%1 to %2, %3 at most").arg(range0.first).arg(range0.second).arg(most)));
        int changed = 0;
        for (std::size_t i = 0; i < frame0.size() && i < doc->view()->scene().triangles.size(); ++i)
            changed += frame0[i].colors[0] != doc->view()->scene().triangles[i].colors[0];
        QVERIFY2(changed > 10, qPrintable(QString::number(changed)));
        doc->endAnimation();
        QCOMPARE(doc->animationFrame(), -1);
        QVERIFY(doc->view()->legend().title.contains(QStringLiteral("at φ")) && !doc->view()->legend().title.contains(QStringLiteral("φ = 90°")));
        doc->play(true);
        QVERIFY(doc->playing() && doc->playButton()->isChecked());
        QTRY_VERIFY(doc->animationFrame() >= 2);
        doc->play(false);
        QVERIFY(!doc->playing() && !doc->playButton()->isChecked() && doc->animationFrame() == -1);
        // Written as an animated PNG: 8 frames, each its fcTL, the first the
        // image a viewer without animation shows; by fem_plot too.
        const QString apng = path(QStringLiteral("beam3dharmonic.png"));
        QFile::remove(apng);
        QVERIFY2(doc->exportAnimation(apng, 8).isEmpty(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        {
            QFile f(apng);
            QVERIFY(f.open(QIODevice::ReadOnly));
            const QByteArray bytes = f.readAll();
            QVERIFY(bytes.startsWith("\x89PNG\r\n\x1a\n"));
            const qsizetype actl = bytes.indexOf("acTL");
            QVERIFY(actl > 0 && actl < bytes.indexOf("IDAT"));
            QCOMPARE(quint8(bytes[actl + 7]), quint8(8));
            QCOMPARE(int(bytes.count("fcTL")), 8);
            QCOMPARE(int(bytes.count("fdAT")) >= 7, true);
            // Each chunk's CRC its type's and data's; the fcTL and fdAT
            // numbered 0, 1, 2... in turn across both (a viewer refuses it
            // otherwise).
            auto u32 = [&bytes](qsizetype at) {
                return (quint32(quint8(bytes[at])) << 24) | (quint32(quint8(bytes[at + 1])) << 16) | (quint32(quint8(bytes[at + 2])) << 8)
                       | quint32(quint8(bytes[at + 3]));
            };
            auto crc = [](const QByteArray& b) {
                quint32 c = 0xFFFFFFFFu;
                for (char ch : b) {
                    c ^= quint8(ch);
                    for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
                }
                return c ^ 0xFFFFFFFFu;
            };
            quint32 expected = 0;
            int chunks = 0;
            for (qsizetype at = 8; at + 12 <= bytes.size();) {
                const quint32 n = u32(at);
                const QByteArray body = bytes.mid(at + 4, qsizetype(n) + 4);
                QCOMPARE(u32(at + 8 + qsizetype(n)), crc(body));
                if (body.startsWith("fcTL") || body.startsWith("fdAT")) QCOMPARE(u32(at + 8), expected++);
                ++chunks;
                at += 12 + qsizetype(n);
            }
            QVERIFY(chunks > 16 && expected >= 15);
            const QImage first(apng);
            QCOMPARE(first.size(), doc->view()->size());
        }
        QCOMPARE(doc->animationFrame(), -1);
        // The Stress group's Deformation, scaled automatically, animated: one
        // scale over the cycle - at φ = 90° the beam near rest, a loss
        // factor's share of its swing, not fitted to the view again.
        QVERIFY(doc->showPlotGroup(stress));
        auto sum = [doc] {
            double s = 0;
            for (const View3D::Triangle& t : doc->view()->scene().triangles)
                for (const Vec3& v : t.p) s += v.x + v.y + v.z;
            return s;
        };
        auto scaleSaid = [doc] {
            const QString title = doc->view()->legend().title;
            const qsizetype at = title.indexOf(QStringLiteral("deformed "));
            return at < 0 ? QString() : title.mid(at, title.indexOf(QLatin1Char(')'), at) - at);
        };
        QVERIFY(doc->showAnimationFrame(0));
        const double s0 = sum();
        const QString scale0 = scaleSaid();
        QVERIFY(doc->showAnimationFrame(6));
        const double s6 = sum();
        const QString scale6 = scaleSaid();
        QVERIFY(doc->showAnimationFrame(12));
        const double s12 = sum(), still = 0.5 * (s0 + s12);
        doc->endAnimation();
        qInfo("harmonic: %g at 0°, %g at 90° from rest; %s, %s", s0 - still, s6 - still, qPrintable(scale0), qPrintable(scale6));
        QVERIFY(std::abs(s0 - still) > 1e-3);
        QVERIFY2(std::abs(s6 - still) < 0.05 * std::abs(s0 - still), qPrintable(QStringLiteral("%1 at 0°, %2 at 90°").arg(s0 - still).arg(s6 - still)));
        QVERIFY2(!scale0.isEmpty() && scale0 == scale6, qPrintable(QStringLiteral("%1; %2").arg(scale0, scale6)));
        // What is being typed in the Plot box kept over the frames, not
        // written over by each.
        {
            auto* plotBox = doc->findChild<QComboBox*>(QStringLiteral("mp3Plot"));
            QVERIFY(plotBox && plotBox->lineEdit());
            QVERIFY(doc->showAnimationFrame(0));
            plotBox->lineEdit()->setText(sm + QStringLiteral(".disp*2"));
            plotBox->lineEdit()->setModified(true);
            QVERIFY(doc->showAnimationFrame(1));
            QVERIFY(doc->showAnimationFrame(2));
            QCOMPARE(plotBox->currentText(), sm + QStringLiteral(".disp*2"));
            doc->endAnimation();
            plotBox->lineEdit()->setModified(false);
            QVERIFY(doc->showPlotGroup(stress));
            QCOMPARE(plotBox->currentText(), sm + QStringLiteral(".misespeak"));
        }
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"plot", tag}, {"animation", "beam3dharmonic_tool.png"}, {"frames", 6}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const QJsonObject animation = json(r).value(QStringLiteral("animation")).toObject();
        QCOMPARE(animation.value(QStringLiteral("frames")).toInt(), 6);
        QVERIFY(QFileInfo(animation.value(QStringLiteral("file")).toString()).size() > 1000);
        QVERIFY(QFileInfo::exists(path(QStringLiteral("beam3dharmonic_tool.png"))));
        // Two frequencies solved: 'frequency' shows the one nearest it, the
        // answer saying it.
        QString step;
        for (const FNode& st : doc->model().root.children)
            if (st.type == QLatin1String("study"))
                for (const FNode& c : st.children)
                    if (c.type == QLatin1String("frequency") && c.enabled) step = c.tag;
        QVERIFY(!step.isEmpty());
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", step}, {"props", QJsonObject{{"frequencies", "20[kHz], 40[kHz]"}}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QTRY_VERIFY(doc->solution() && !doc->solutionStale() && doc->solution()->snapshotCount() == 2);
        for (const auto& [asked, shown, said] : {std::tuple{"41[kHz]", 1, "40 kHz"}, std::tuple{"19[kHz]", 0, "20 kHz"}}) {
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"show", "solution"}, {"frequency", asked}});
            QVERIFY2(!failed(r) && json(r).value(QStringLiteral("frequency")).toString() == QLatin1String(said), qPrintable(text(r)));
            QCOMPARE(doc->shownTime(), shown);
        }
    }

    /// A solid's eigenmode animated: its Deformation swung through the
    /// cycle - a quarter round at rest, half round the other way, as far -
    /// and its colours with it, the mode's times cos φ.
    void aSolidsModeAnimated()
    {
        std::optional<Model> m = Model::fromJson(QJsonDocument(loadedBeam()).toJson());
        QVERIFY(m);
        for (FNode& st : m->root.children)
            if (st.type == QLatin1String("study")) {
                for (FNode& step : st.children) step.enabled = false;
                FNode e = m->make(QStringLiteral("eigenfrequency"));
                e.props.insert(QStringLiteral("count"), 2);
                st.children.push_back(e);
            }
        const QString file = path(QStringLiteral("beam3dmodes.qfem3d"));
        QFile::remove(file);
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", QJsonDocument::fromJson(m->toJson()).object()}, {"path", "beam3dmodes"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        Multiphysics3DDoc* doc = front();
        QVERIFY(doc);
        QTRY_VERIFY(doc->solution() && !doc->solutionStale() && doc->solution()->eigen);
        // (Its unknowns as solved: the displacement's three a node, not the
        // mesh's nodes.)
        {
            const Field3& f = doc->solution()->fields().front();
            QVERIFY(f.space && f.count() == 3);
            QCOMPARE(json(r).value(QStringLiteral("unknowns")).toInt(), 3 * f.space->size());
        }
        QString moving;
        for (const FNode& c : doc->model().results().children)
            if (c.type == QLatin1String("plotgroup3d"))
                for (const FNode& p : c.children)
                    if (p.type == QLatin1String("deformation")) moving = c.tag;
        QVERIFY(!moving.isEmpty());
        QVERIFY(doc->showPlotGroup(moving));
        QCOMPARE(doc->animationKind(), Multiphysics3DDoc::Animation::Phase);
        auto sum = [doc] {
            double s = 0;
            for (const View3D::Triangle& t : doc->view()->scene().triangles)
                for (const Vec3& v : t.p) s += v.x + v.y + v.z;
            return s;
        };
        QVERIFY(doc->showAnimationFrame(0));
        const double s0 = sum();
        // (Its colours the mode's times cos φ: many at φ = 0.)
        auto colours = [doc] {
            QSet<QRgb> seen;
            for (const View3D::Triangle& t : doc->view()->scene().triangles)
                if (t.shaded)
                    for (const QColor& c : t.colors) seen.insert(c.rgb());
            return seen.size();
        };
        const int colours0 = colours();
        QVERIFY(doc->showAnimationFrame(6));
        const double rest = sum();
        // At φ = 90°: at rest, its colours all nought's - one -, the legend
        // not saying a scale of nearly nothing.
        QVERIFY2(colours0 > 10 && colours() == 1, qPrintable(QStringLiteral("%1 colours, then %2").arg(colours0).arg(colours())));
        QVERIFY2(!doc->view()->legend().title.contains(QStringLiteral("deformed")), qPrintable(doc->view()->legend().title));
        QVERIFY(doc->showAnimationFrame(12));
        const double s12 = sum();
        // A field's own part (its w, read at the nodes as it is, not by the
        // evaluator): swung too - one colour at φ = 90°.
        doc->endAnimation();
        QString sm, surface;
        for (const FNode& c : doc->model().component().children)
            if (c.type == QLatin1String("solid")) sm = c.tag;
        for (const FNode& p : doc->model().find(moving)->children)
            if (p.type == QLatin1String("surface")) surface = p.tag;
        QVERIFY(!sm.isEmpty() && !surface.isEmpty());
        doc->editNode(surface, [sm](FNode& n) { n.props.insert(QStringLiteral("expression"), sm + QStringLiteral(".w")); }, QStringLiteral("w"));
        QVERIFY(doc->showPlotGroup(moving));
        QVERIFY(doc->showAnimationFrame(0));
        const int w0 = colours();
        QVERIFY(doc->showAnimationFrame(6));
        QVERIFY2(w0 > 10 && colours() == 1, qPrintable(QStringLiteral("w: %1 colours, then %2").arg(w0).arg(colours())));
        doc->endAnimation();
        qInfo("moved %g, then %g from rest", s0 - rest, s12 - rest);
        QVERIFY(std::abs(s0 - rest) > 1e-3);
        QVERIFY2(std::abs((s0 - rest) + (s12 - rest)) < 1e-6 * std::abs(s0 - rest), qPrintable(QStringLiteral("%1, %2").arg(s0 - rest).arg(s12 - rest)));
        // The stress's legend, animated, its ends as read: the least - its
        // von Mises at 90°, cos φ's rounding of nought - nought, neither end
        // written as a power of ten.
        QString stress;
        for (const FNode& c : doc->model().results().children)
            if (c.type == QLatin1String("plotgroup3d") && c.name() == QStringLiteral("Stress (%1)").arg(sm)) stress = c.tag;
        QVERIFY(!stress.isEmpty());
        QVERIFY(doc->showPlotGroup(stress));
        QVERIFY(doc->showAnimationFrame(6));
        const View3D::Legend ends = doc->view()->legend();
        doc->endAnimation();
        qInfo("stress animated: %s to %s", qPrintable(ends.low), qPrintable(ends.high));
        QVERIFY2(ends.low == QStringLiteral("0 Pa"), qPrintable(ends.low));
        QVERIFY2(!ends.high.contains(QLatin1Char('e')), qPrintable(ends.high));
        // (The ends in the SI unit's prefixes, the title's unit that unit.)
        QVERIFY2(ends.title.contains(QStringLiteral("(Pa)")) && !ends.title.contains(QStringLiteral("MPa")), qPrintable(ends.title));

        // Through the tools: the mode shown and evaluated by 'mode', the
        // answer saying it; one past the last, or a point with no sweep,
        // refused - not the first shown without a word.
        const auto sol = doc->solution();
        QCOMPARE(sol->snapshotCount(), 2);
        const double f1 = sol->snapshotFrequency(0), f2 = sol->snapshotFrequency(1);
        QVERIFY(f2 > f1 && f1 > 0);
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"plot", moving}, {"mode", 2}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(doc->shownTime(), 1);
        QCOMPARE(json(r).value(QStringLiteral("mode")).toObject().value(QStringLiteral("mode")).toInt(), 2);
        QVERIFY2(!json(r).contains(QStringLiteral("time")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"frequency", "1[kHz]"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("'mode'")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"time", "1[ms]"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("'mode'")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"mode", 3}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("2 modes")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"point", 2}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("not swept")) && text(r).contains(QStringLiteral("'mode'")), qPrintable(text(r)));
        QCOMPARE(doc->shownTime(), 1);
        auto freq = [this, &file, &sm](const QJsonObject& more) {
            QJsonObject args{{"path", file}, {"expression", sm + QStringLiteral(".freq")}};
            for (auto it = more.begin(); it != more.end(); ++it) args.insert(it.key(), it.value());
            return call(QStringLiteral("fem_evaluate"), args);
        };
        for (const auto& [mode, f] : {std::pair{1, f1}, std::pair{2, f2}}) {
            r = freq({{"mode", mode}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            const double v = json(r).value(QStringLiteral("values")).toArray().first().toObject().value(QStringLiteral("SI")).toDouble();
            QVERIFY2(std::abs(v - f) < 1e-9 * f, qPrintable(text(r)));
        }
        r = freq({{"mode", 3}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("2 modes")), qPrintable(text(r)));
        r = freq({{"all", true}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        {
            const QJsonArray each = json(r).value(QStringLiteral("values")).toArray();
            QCOMPARE(each.size(), 2);
            QVERIFY2(each[0].toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("mode 1 (")), qPrintable(text(r)));
            QVERIFY2(each[1].toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("mode 2 (")), qPrintable(text(r)));
        }
        r = freq({{"all", true}, {"mode", 2}});
        QVERIFY2(!failed(r) && json(r).value(QStringLiteral("values")).toArray().size() == 1, qPrintable(text(r)));
        QVERIFY2(json(r).value(QStringLiteral("values")).toArray().first().toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("mode 2")),
                 qPrintable(text(r)));
        QCOMPARE(doc->shownTime(), 1);
        // A plot group's own time in a study of modes alone: the snapshot
        // nearest it, the first mode - not the last for want of an output
        // time.
        {
            doc->setShownTime(0);
            QVERIFY(doc->showPlotGroup(moving));
            const double mode1 = sum();
            doc->setShownTime(1);
            QVERIFY(doc->showPlotGroup(moving));
            const double mode2 = sum();
            QVERIFY2(std::abs(mode1 - mode2) > 1e-9 * std::abs(mode1), qPrintable(QStringLiteral("%1, %2").arg(mode1).arg(mode2)));
            QVERIFY(doc->editNode(moving, [](FNode& n) { n.props.insert(QStringLiteral("time"), QStringLiteral("0[s]")); }, QStringLiteral("time")));
            QVERIFY(doc->showPlotGroup(moving));
            QCOMPARE(sum(), mode1);
            QVERIFY(doc->editNode(moving, [](FNode& n) { n.props.remove(QStringLiteral("time")); }, QStringLiteral("time")));
        }
        // A plot of the solved fields added: read by them, nothing said; one
        // that does not read, said.
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", moving}, {"type", "streamline"},
                                              {"props", QJsonObject{{"x", sm + ".u"}, {"y", sm + ".v"}, {"z", sm + ".w"}}}});
        QVERIFY2(!failed(r) && !json(r).contains(QStringLiteral("check")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", moving}, {"type", "surface"},
                                              {"props", QJsonObject{{"expression", sm + ".nothing"}}}});
        QVERIFY2(!failed(r) && QJsonDocument(json(r).value(QStringLiteral("check")).toArray()).toJson().contains("does not read"), qPrintable(text(r)));
    }

    /// A study of modes and other steps, through the doc and the tools:
    /// each snapshot as its own step kept it - the time box's items, the
    /// animation's kind on the one shown, 'mode' among the last step's
    /// modes, 'frequency' a Frequency Domain step's snapshot and 'time' an
    /// output time's, neither a mode nor a step at rest's.
    void aMixedStudysModesThroughTheTools()
    {
        QString sm;
        {
            std::optional<Model> beam = Model::fromJson(QJsonDocument(loadedBeam()).toJson());
            QVERIFY(beam);
            for (const FNode& c : beam->component().children)
                if (c.type == QLatin1String("solid")) sm = c.tag;
        }
        QVERIFY(!sm.isEmpty());
        // (The beam's modes first, then steps of their own: at rest; at
        // rest, a Frequency Domain step's 1 kHz - far below its first mode -
        // and modes again, those nearest 1 MHz; or in time. Or no modes: a
        // Frequency Domain step's 1 kHz, a step in time, 2 kHz; or 1 kHz,
        // then at rest. Or in time first, then modes - and at rest; or swept
        // over E.)
        enum Then { AtRest, AtRestFrequencyModes, InTime, FrequenciesAroundTime, TimeThenModes, TimeModesRest, FrequencyThenRest, SweptTimeThenModes };
        QJsonObject solved;   // (fem_solve's answer, the last made's)
        auto made = [this, &solved](const QString& name, Then then) -> Multiphysics3DDoc* {
            std::optional<Model> m = Model::fromJson(QJsonDocument(loadedBeam()).toJson());
            if (!m) return nullptr;
            if (then == SweptTimeThenModes) {
                Model::Parameter e0;
                e0.name = QStringLiteral("E0");
                e0.expression = QStringLiteral("200[GPa]");
                m->setParameters({e0});
                for (FNode& c : m->component().children)
                    if (c.type == QLatin1String("solid"))
                        for (FNode& e : c.children)
                            if (e.type == QLatin1String("solid/elastic")) e.props.insert(QStringLiteral("E"), QStringLiteral("E0"));
            }
            for (FNode& st : m->root.children)
                if (st.type == QLatin1String("study")) {
                    for (FNode& step : st.children) step.enabled = then == AtRest || then == AtRestFrequencyModes || then == FrequencyThenRest;
                    auto frequency = [&m](const QString& f) {
                        FNode fr = m->make(QStringLiteral("frequency"));
                        fr.props.insert(QStringLiteral("frequencies"), f);
                        return fr;
                    };
                    auto inTime = [&m] {
                        FNode t = m->make(QStringLiteral("transient"));
                        t.props.insert(QStringLiteral("times"), QStringLiteral("range(0, 1[ms], 2[ms])"));
                        t.props.insert(QStringLiteral("stepping"), QStringLiteral("fixed"));
                        t.props.insert(QStringLiteral("dt"), QStringLiteral("0.5[ms]"));
                        return t;
                    };
                    if (then == FrequenciesAroundTime) {
                        st.children.push_back(frequency(QStringLiteral("1[kHz]")));
                        st.children.push_back(inTime());
                        st.children.push_back(frequency(QStringLiteral("2[kHz]")));
                        continue;
                    }
                    if (then == FrequencyThenRest) {
                        st.children.insert(st.children.begin(), frequency(QStringLiteral("1[kHz]")));
                        continue;
                    }
                    FNode e = m->make(QStringLiteral("eigenfrequency"));
                    e.props.insert(QStringLiteral("count"), 2);
                    if (then == SweptTimeThenModes) {
                        FNode sweep = m->make(QStringLiteral("sweep"));
                        QJsonArray rows;
                        rows.append(QJsonArray{QStringLiteral("E0"), QStringLiteral("200, 210"), QStringLiteral("GPa")});
                        sweep.props.insert(QStringLiteral("parameters"), rows);
                        st.children.push_back(sweep);
                    }
                    if (then == TimeThenModes || then == TimeModesRest || then == SweptTimeThenModes) {
                        st.children.push_back(inTime());
                        st.children.push_back(e);
                        if (then == TimeModesRest) st.children.push_back(m->make(QStringLiteral("stationary")));
                        continue;
                    }
                    st.children.insert(st.children.begin(), e);
                    if (then == AtRestFrequencyModes) {
                        st.children.push_back(frequency(QStringLiteral("1[kHz]")));
                        FNode again = m->make(QStringLiteral("eigenfrequency"));
                        again.props.insert(QStringLiteral("count"), 2);
                        again.props.insert(QStringLiteral("fshift"), QStringLiteral("1[MHz]"));
                        st.children.push_back(again);
                    } else if (then == InTime) {
                        st.children.push_back(inTime());
                    }
                }
            QFile::remove(path(name + QStringLiteral(".qfem3d")));
            QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", QJsonDocument::fromJson(m->toJson()).object()}, {"path", name}});
            if (failed(r)) return nullptr;
            r = call(QStringLiteral("fem_solve"), {{"path", path(name + QStringLiteral(".qfem3d"))}});
            if (failed(r)) return nullptr;
            solved = json(r);
            return front();
        };
        auto items = [](Multiphysics3DDoc* doc) {
            QStringList out;
            auto* box = doc->findChild<QComboBox*>(QStringLiteral("mp3Time"));
            for (int i = 0; box && i < box->count(); ++i) out << box->itemText(i);
            return out;
        };
        auto label = [](Multiphysics3DDoc* doc) {
            const auto* l = doc->findChild<QLabel*>(QStringLiteral("mp3TimeLabel"));
            return l ? l->text() : QString();
        };
        auto freq = [this, &sm](const QString& file, const QJsonObject& more) {
            QJsonObject args{{"path", file}, {"expression", sm + QStringLiteral(".freq")}};
            for (auto it = more.begin(); it != more.end(); ++it) args.insert(it.key(), it.value());
            return call(QStringLiteral("fem_evaluate"), args);
        };
        auto first = [](const QJsonObject& r) { return r.value(QStringLiteral("values")).toArray().first().toObject().value(QStringLiteral("SI")).toDouble(); };
        auto sum = [](Multiphysics3DDoc* doc) {
            double out = 0;
            for (const View3D::Triangle& t : doc->view()->scene().triangles)
                for (const Vec3& v : t.p) out += v.x + v.y + v.z;
            return out;
        };
        // (A VTU export of every solution, written: its data sets' timestep
        // @ part, in turn.)
        auto exportedSteps = [this](Multiphysics3DDoc* doc, const QString& file, const QString& expression) {
            QStringList steps;
            QJsonObject r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", "exports"}, {"type", "vtu"},
                                                              {"props", QJsonObject{{"expressions", expression}, {"solutions", "all"}}}});
            if (failed(r)) return QStringList{text(r)};
            QString vtu;
            for (const FNode& c : doc->model().results().child(QStringLiteral("exports"))->children)
                if (c.type == QLatin1String("vtu")) vtu = c.tag;
            r = call(QStringLiteral("fem_export"), {{"path", file}, {"export", vtu}});
            QFile pvd(json(r).value(QStringLiteral("written")).toString());
            if (failed(r) || !pvd.fileName().endsWith(QStringLiteral(".pvd")) || !pvd.open(QIODevice::ReadOnly)) return QStringList{text(r)};
            const QRegularExpression set(QStringLiteral("timestep=\"([^\"]*)\" group=\"\" part=\"(\\d+)\""));
            for (auto it = set.globalMatch(QString::fromUtf8(pvd.readAll())); it.hasNext();) {
                const QRegularExpressionMatch one = it.next();
                steps << one.captured(1) + QLatin1Char('@') + one.captured(2);
            }
            return steps;
        };
        auto deformationOf = [](Multiphysics3DDoc* doc) {
            for (const FNode& c : doc->model().results().children)
                if (c.type == QLatin1String("plotgroup3d"))
                    for (const FNode& p : c.children)
                        if (p.type == QLatin1String("deformation")) return c.tag;
            return QString();
        };

        // Modes, then at rest: the one at rest shown, said so, its
        // Deformation animated as snapshots, not swung.
        {
            Multiphysics3DDoc* doc = made(QStringLiteral("beam3dmodesrest"), AtRest);
            QVERIFY(doc);
            const QString file = path(QStringLiteral("beam3dmodesrest.qfem3d"));
            QTRY_VERIFY(doc->solution() && !doc->solutionStale());
            const auto sol = doc->solution();
            QCOMPARE(sol->snapshotCount(), 3);
            QCOMPARE(doc->shownTime(), 2);
            const double f1 = sol->snapshotFrequency(0), f2 = sol->snapshotFrequency(1);
            QVERIFY(f2 > f1 && f1 > 0);
            const QStringList got = items(doc);
            QVERIFY2(got.size() == 3 && got[0].startsWith(QStringLiteral("mode 1: ")) && got[1].startsWith(QStringLiteral("mode 2: "))
                         && got[2] == QStringLiteral("at rest") && label(doc) == QStringLiteral("Solution:"),
                     qPrintable(label(doc) + QLatin1Char(' ') + got.join(QStringLiteral(" | "))));
            QString moving;
            for (const FNode& c : doc->model().results().children)
                if (c.type == QLatin1String("plotgroup3d"))
                    for (const FNode& p : c.children)
                        if (p.type == QLatin1String("deformation")) moving = c.tag;
            QVERIFY(!moving.isEmpty());
            QVERIFY(doc->showPlotGroup(moving));
            QCOMPARE(doc->animationKind(), Multiphysics3DDoc::Animation::Snapshots);
            // 'mode' 1: the first, swung; one past the last refused.
            QJsonObject r = call(QStringLiteral("fem_plot"), {{"path", file}, {"plot", moving}, {"mode", 1}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            QCOMPARE(doc->shownTime(), 0);
            QCOMPARE(json(r).value(QStringLiteral("mode")).toObject().value(QStringLiteral("mode")).toInt(), 1);
            QCOMPARE(doc->animationKind(), Multiphysics3DDoc::Animation::Phase);
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"mode", 3}});
            QVERIFY2(failed(r) && text(r).contains(QStringLiteral("2 modes")), qPrintable(text(r)));
            QCOMPARE(doc->shownTime(), 0);
            for (const auto& [mode, f] : {std::pair{1, f1}, std::pair{2, f2}}) {
                r = freq(file, {{"mode", mode}});
                QVERIFY2(!failed(r) && std::abs(first(json(r)) - f) < 1e-9 * f, qPrintable(text(r)));
            }
            r = freq(file, {{"mode", 3}});
            QVERIFY2(failed(r) && text(r).contains(QStringLiteral("2 modes")), qPrintable(text(r)));
            // (Exported, a study not in time: its snapshots a series by their
            // order, stepped through - not parts at one step, drawn over one
            // another.)
            {
                const QStringList steps = exportedSteps(doc, file, sm + QStringLiteral(".w"));
                QVERIFY2(steps == (QStringList{QStringLiteral("0@0"), QStringLiteral("1@0"), QStringLiteral("2@0")}), qPrintable(steps.join(QStringLiteral(", "))));
            }
            // (The step at rest's shown again: said at rest - no mode, no
            // time.)
            doc->setShownTime(2);
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"plot", moving}});
            QVERIFY2(!failed(r) && !json(r).contains(QStringLiteral("mode")) && json(r).value(QStringLiteral("at rest")).toBool() && !json(r).contains(QStringLiteral("time")),
                     qPrintable(text(r)));
            QCOMPARE(doc->animationKind(), Multiphysics3DDoc::Animation::Snapshots);
        }
        // Modes, at rest, a Frequency Domain step, modes again: the last
        // step's lowest shown, 'mode' among them - not the first step's,
        // which found others -; 'frequency' finds the Frequency Domain
        // step's snapshot, neither a mode nor the step at rest's (at 0 Hz);
        // its own label "f = ".
        {
            Multiphysics3DDoc* doc = made(QStringLiteral("beam3dmodesfreq"), AtRestFrequencyModes);
            QVERIFY(doc);
            const QString file = path(QStringLiteral("beam3dmodesfreq.qfem3d"));
            QTRY_VERIFY(doc->solution() && !doc->solutionStale());
            const auto sol = doc->solution();
            QCOMPARE(sol->snapshotCount(), 6);
            QCOMPARE(doc->shownTime(), 4);
            const double f1 = sol->snapshotFrequency(0), g1 = sol->snapshotFrequency(4);
            QVERIFY2(g1 > 2 * f1 && f1 > 0, qPrintable(QStringLiteral("%1 Hz, then %2 Hz").arg(f1).arg(g1)));
            const QStringList got = items(doc);
            QVERIFY2(got.size() == 6 && got[0].startsWith(QStringLiteral("mode 1: ")) && got[2] == QStringLiteral("at rest") && got[3] == QStringLiteral("1 kHz")
                         && got[4].startsWith(QStringLiteral("mode 1: ")) && got[5].startsWith(QStringLiteral("mode 2: ")) && label(doc) == QStringLiteral("Solution:"),
                     qPrintable(label(doc) + QLatin1Char(' ') + got.join(QStringLiteral(" | "))));
            QJsonObject r = call(QStringLiteral("fem_plot"), {{"path", file}, {"mode", 2}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            QCOMPARE(doc->shownTime(), 5);
            QCOMPARE(json(r).value(QStringLiteral("mode")).toObject().value(QStringLiteral("mode")).toInt(), 2);
            r = freq(file, {{"mode", 1}});
            QVERIFY2(!failed(r) && std::abs(first(json(r)) - g1) < 1e-9 * g1, qPrintable(text(r)));
            // (Nothing asked: the one the study ends on, the last step's
            // lowest mode.)
            r = freq(file, {});
            QVERIFY2(!failed(r) && std::abs(first(json(r)) - g1) < 1e-9 * g1, qPrintable(text(r)));
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"mode", 3}});
            QVERIFY2(failed(r) && text(r).contains(QStringLiteral("last Eigenfrequency step has 2 modes")), qPrintable(text(r)));
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"frequency", "1[kHz]"}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            QCOMPARE(doc->shownTime(), 3);
            QVERIFY2(!json(r).contains(QStringLiteral("mode")) && json(r).value(QStringLiteral("frequency")).toString() == QStringLiteral("1 kHz"), qPrintable(text(r)));
            // (Nearer the step at rest's 0 Hz, or none given: the Frequency
            // Domain step's still, not the step at rest's nor the last mode.)
            for (const QString& f : {QStringLiteral("1[Hz]"), QString()}) {
                doc->setShownTime(0);
                r = call(QStringLiteral("fem_plot"), {{"path", file}, {"frequency", f}});
                QVERIFY2(!failed(r) && doc->shownTime() == 3, qPrintable(QStringLiteral("'%1': %2 shown, %3").arg(f).arg(doc->shownTime()).arg(text(r))));
            }
            // (A Frequency Domain step's frequency: the study's freq.)
            auto at = [this, &file](const QString& f) {
                return call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "freq"}, {"frequency", f}});
            };
            r = at(QStringLiteral("1[kHz]"));
            QVERIFY2(!failed(r) && std::abs(first(json(r)) - 1e3) < 1e-9, qPrintable(text(r)));
            // (Near the first mode's frequency: still the Frequency Domain
            // step's, the only one in frequency.)
            r = at(QString::number(f1, 'g', 15));
            QVERIFY2(!failed(r) && std::abs(first(json(r)) - 1e3) < 1e-9, qPrintable(text(r)));
            // (None given: the last frequency's, not the last snapshot - a
            // mode, its freq the step's before it still: told by the largest
            // displacement, the one at 1 kHz.)
            auto dmax = [this, &file, &sm](const QString& f) {
                return call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", sm + QStringLiteral(".dmax")}, {"frequency", f}});
            };
            r = dmax(QStringLiteral("1[kHz]"));
            QVERIFY2(!failed(r) && first(json(r)) > 0, qPrintable(text(r)));
            const double d1k = first(json(r));
            r = dmax(QString());
            QVERIFY2(!failed(r) && first(json(r)) == d1k, qPrintable(QStringLiteral("%1 at 1 kHz: %2").arg(d1k).arg(text(r))));
            // An export of the solution selected, no time given: the one the
            // study ends on, the last step's lowest mode.
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", "exports"}, {"type", "fieldexport"},
                                                  {"props", QJsonObject{{"expressions", sm + ".freq"}, {"solutions", "selected"}, {"where", "grid"},
                                                                        {"nx", 1}, {"ny", 1}, {"nz", 1}, {"format", "csv"}}}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            QString grid;
            for (const FNode& c : doc->model().results().child(QStringLiteral("exports"))->children)
                if (c.type == QLatin1String("fieldexport")) grid = c.tag;
            QVERIFY(!grid.isEmpty());
            r = call(QStringLiteral("fem_export"), {{"path", file}, {"export", grid}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            {
                QFile out(json(r).value(QStringLiteral("written")).toString());
                QVERIFY2(out.open(QIODevice::ReadOnly), qPrintable(text(r)));
                const QStringList rows = QString::fromUtf8(out.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
                const double v = rows.isEmpty() ? 0 : rows.last().split(QLatin1Char(',')).last().trimmed().toDouble();
                QVERIFY2(std::abs(v - g1) < 1e-6 * g1, qPrintable(rows.join(QLatin1Char('|'))));
            }
            r = freq(file, {{"all", true}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            const QJsonArray each = json(r).value(QStringLiteral("values")).toArray();
            QVERIFY2(each.size() == 6 && each[0].toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("mode 1 ("))
                         && each[2].toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("at rest"))
                         && each[3].toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("f = 1 kHz"))
                         && each[4].toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("mode 1 (")),
                     qPrintable(text(r)));
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"time", "1[ms]"}});
            QVERIFY2(failed(r) && text(r).contains(QStringLiteral("no step in time")) && text(r).contains(QStringLiteral("'mode'"))
                         && text(r).contains(QStringLiteral("'frequency'")),
                     qPrintable(text(r)));
        }
        // Modes, then in time: 'time' an output time's snapshot, not a mode
        // kept at the same time; a mode's label no "t = ", an output time's
        // its own.
        {
            Multiphysics3DDoc* doc = made(QStringLiteral("beam3dmodestime"), InTime);
            QVERIFY(doc);
            const QString file = path(QStringLiteral("beam3dmodestime.qfem3d"));
            QTRY_VERIFY(doc->solution() && !doc->solutionStale());
            const auto sol = doc->solution();
            QCOMPARE(sol->snapshotCount(), 5);
            QCOMPARE(doc->shownTime(), 4);
            const QStringList got = items(doc);
            QVERIFY2(got.size() == 5 && got[0].startsWith(QStringLiteral("mode 1: ")) && got[1].startsWith(QStringLiteral("mode 2: ")) && got[2] == QStringLiteral("0 s")
                         && got[4] == QStringLiteral("2 ms") && label(doc) == QStringLiteral("Solution:"),
                     qPrintable(label(doc) + QLatin1Char(' ') + got.join(QStringLiteral(" | "))));
            // (The doc's message: its own output times, three - not the five
            // snapshots.)
            const QString said = doc->messages().join(QLatin1Char('\n'));
            QVERIFY2(said.contains(QStringLiteral("At t = 2 ms, the last of 3 output times:")), qPrintable(said));
            // (No step at rest of its own: 'rest' refused, said why.)
            const QJsonObject none = call(QStringLiteral("fem_plot"), {{"path", file}, {"rest", true}});
            QVERIFY2(failed(none) && text(none).contains(QStringLiteral("has none")) && text(none).contains(QStringLiteral("is its last output time"))
                         && doc->shownTime() == 4,
                     qPrintable(text(none)));
            QJsonObject r = call(QStringLiteral("fem_plot"), {{"path", file}, {"time", "0[s]"}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            QCOMPARE(doc->shownTime(), 2);
            QVERIFY2(!json(r).contains(QStringLiteral("mode")), qPrintable(text(r)));
            r = freq(file, {{"all", true}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            const QJsonArray each = json(r).value(QStringLiteral("values")).toArray();
            auto name = [&each](int i) { return each[i].toObject().value(QStringLiteral("name")).toString(); };
            QVERIFY2(each.size() == 5 && name(0).startsWith(QStringLiteral("mode 1 (")) && !name(0).contains(QStringLiteral("t = "))
                         && name(2).startsWith(QStringLiteral("t = 0 s")) && name(4).startsWith(QStringLiteral("t = 2 ms")),
                     qPrintable(text(r)));
            r = freq(file, {{"mode", 1}});
            QVERIFY2(!failed(r) && std::abs(first(json(r)) - sol->snapshotFrequency(0)) < 1e-9 * sol->snapshotFrequency(0), qPrintable(text(r)));
            // A plot group's own time an output time's while mode 1 is shown:
            // animated through the cycle, not swung - what it draws is no
            // mode.
            const QString moving = deformationOf(doc);
            QVERIFY(!moving.isEmpty());
            QVERIFY(doc->editNode(moving, [](FNode& n) { n.props.insert(QStringLiteral("time"), QStringLiteral("1[ms]")); }, QStringLiteral("time")));
            doc->setShownTime(0);
            QVERIFY(doc->showPlotGroup(moving));
            QCOMPARE(doc->animationKind(), Multiphysics3DDoc::Animation::Phase);
            QVERIFY(doc->showAnimationFrame(0));
            const double s0 = sum(doc);
            QVERIFY(doc->showAnimationFrame(6));
            const double s6 = sum(doc);
            doc->endAnimation();
            QVERIFY2(s0 == s6, qPrintable(QStringLiteral("%1, then %2 at 90°").arg(s0, 0, 'g', 17).arg(s6, 0, 'g', 17)));
        }
        // No modes: Frequency Domain steps either side of a step in time -
        // the label "Solution:", 'time' an output time's (not the Frequency
        // Domain step's kept at t = 0), 'time' empty the last output time,
        // the shown one's report its time.
        {
            Multiphysics3DDoc* doc = made(QStringLiteral("beam3dfreqtime"), FrequenciesAroundTime);
            QVERIFY(doc);
            const QString file = path(QStringLiteral("beam3dfreqtime.qfem3d"));
            QTRY_VERIFY(doc->solution() && !doc->solutionStale());
            // (Its output times three, its globals the Frequency Domain
            // step's at its end - the solve's answer and the doc's alike.)
            {
                const QJsonObject times = solved.value(QStringLiteral("output times")).toObject();
                QVERIFY2(times.value(QStringLiteral("count")).toInt() == 3
                             && times.value(QStringLiteral("globals at")).toString().contains(QStringLiteral("Frequency Domain step's 2 kHz")),
                         qPrintable(QJsonDocument(solved).toJson(QJsonDocument::Compact)));
                const QString said = doc->messages().join(QLatin1Char('\n'));
                QVERIFY2(said.contains(QStringLiteral("3 output times, 0 s to 2 ms; at the study's end, its Frequency Domain step's 2 kHz")), qPrintable(said));
            }
            QCOMPARE(doc->solution()->snapshotCount(), 5);
            QCOMPARE(doc->shownTime(), 4);
            const QStringList got = items(doc);
            QVERIFY2(got == (QStringList{QStringLiteral("1 kHz"), QStringLiteral("0 s"), QStringLiteral("1 ms"), QStringLiteral("2 ms"), QStringLiteral("2 kHz")})
                         && label(doc) == QStringLiteral("Solution:"),
                     qPrintable(label(doc) + QLatin1Char(' ') + got.join(QStringLiteral(" | "))));
            QJsonObject r = call(QStringLiteral("fem_plot"), {{"path", file}, {"time", "0[s]"}});
            QVERIFY2(!failed(r) && doc->shownTime() == 1, qPrintable(QStringLiteral("%1 shown: %2").arg(doc->shownTime()).arg(text(r))));
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"time", ""}});
            QVERIFY2(!failed(r) && doc->shownTime() == 3, qPrintable(QStringLiteral("%1 shown: %2").arg(doc->shownTime()).arg(text(r))));
            QVERIFY2(json(r).value(QStringLiteral("time")).toString() == QStringLiteral("2 ms") && !json(r).contains(QStringLiteral("frequency")), qPrintable(text(r)));
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"frequency", ""}});
            QVERIFY2(!failed(r) && doc->shownTime() == 4, qPrintable(QStringLiteral("%1 shown: %2").arg(doc->shownTime()).arg(text(r))));
            // (Evaluated: 'time' empty at the last output time - its freq not
            // the 2 kHz kept after it; nothing asked, the last, 2 kHz.)
            auto at = [this, &file](const QJsonObject& more) {
                QJsonObject args{{"path", file}, {"expression", "freq"}};
                for (auto it = more.begin(); it != more.end(); ++it) args.insert(it.key(), it.value());
                return call(QStringLiteral("fem_evaluate"), args);
            };
            r = at({{"time", ""}});
            QVERIFY2(!failed(r) && std::abs(first(json(r)) - 2e3) > 1, qPrintable(text(r)));
            r = at({});
            QVERIFY2(!failed(r) && std::abs(first(json(r)) - 2e3) < 1e-9, qPrintable(text(r)));
            r = at({{"frequency", ""}});
            QVERIFY2(!failed(r) && std::abs(first(json(r)) - 2e3) < 1e-9, qPrintable(text(r)));
            // (Exported: the output times a series, each Frequency Domain
            // step's a part of its own.)
            const QStringList steps = exportedSteps(doc, file, sm + QStringLiteral(".w"));
            QVERIFY2(steps
                         == (QStringList{QStringLiteral("0@1"), QStringLiteral("0@0"), QStringLiteral("0.001@0"), QStringLiteral("0.002@0"), QStringLiteral("0.002@2")}),
                     qPrintable(steps.join(QStringLiteral(", "))));
        }
        // In time, then modes: 'time' empty the last output time, not the
        // modes after it; the solve's answer counting its output times
        // alone, its globals at the study's end - mode 1.
        {
            Multiphysics3DDoc* doc = made(QStringLiteral("beam3dtimemodes"), TimeThenModes);
            QVERIFY(doc);
            const QString file = path(QStringLiteral("beam3dtimemodes.qfem3d"));
            QTRY_VERIFY(doc->solution() && !doc->solutionStale());
            QCOMPARE(doc->solution()->snapshotCount(), 5);
            QCOMPARE(doc->shownTime(), 3);
            const QJsonObject times = solved.value(QStringLiteral("output times")).toObject();
            QVERIFY2(times.value(QStringLiteral("count")).toInt() == 3 && times.value(QStringLiteral("last")).toString() == QStringLiteral("2 ms")
                         && times.value(QStringLiteral("globals at")).toString().contains(QStringLiteral("mode 1")),
                     qPrintable(QJsonDocument(solved).toJson(QJsonDocument::Compact)));
            QJsonObject r = call(QStringLiteral("fem_plot"), {{"path", file}, {"time", ""}});
            QVERIFY2(!failed(r) && doc->shownTime() == 2, qPrintable(QStringLiteral("%1 shown: %2").arg(doc->shownTime()).arg(text(r))));
            const QString said = doc->messages().join(QLatin1Char('\n'));
            QVERIFY2(said.contains(QStringLiteral("3 output times, 0 s to 2 ms; at the study's end, mode 1 of its last Eigenfrequency step")) && !said.contains(QStringLiteral("of 5 output times")),
                     qPrintable(said));
            r = call(QStringLiteral("fem_describe"), {{"path", file}});
            QVERIFY2(!failed(r) && json(r).value(QStringLiteral("solved")).toObject().value(QStringLiteral("output times")).toInt() == 3, qPrintable(text(r)));
        }
        // In time, modes, then at rest: the step at rest's snapshot its own
        // (kept at 2 ms) - "at rest", not an output time; 'time' empty the
        // last output time before it.
        {
            Multiphysics3DDoc* doc = made(QStringLiteral("beam3dtimemodesrest"), TimeModesRest);
            QVERIFY(doc);
            const QString file = path(QStringLiteral("beam3dtimemodesrest.qfem3d"));
            QTRY_VERIFY(doc->solution() && !doc->solutionStale());
            QCOMPARE(doc->solution()->snapshotCount(), 6);
            QCOMPARE(doc->shownTime(), 5);
            const QStringList got = items(doc);
            QVERIFY2(got.size() == 6 && got[2] == QStringLiteral("2 ms") && got[3].startsWith(QStringLiteral("mode 1: ")) && got[5] == QStringLiteral("at rest")
                         && label(doc) == QStringLiteral("Solution:"),
                     qPrintable(label(doc) + QLatin1Char(' ') + got.join(QStringLiteral(" | "))));
            const QJsonObject times = solved.value(QStringLiteral("output times")).toObject();
            QVERIFY2(times.value(QStringLiteral("count")).toInt() == 3 && times.value(QStringLiteral("globals at")).toString().contains(QStringLiteral("step at rest")),
                     qPrintable(QJsonDocument(solved).toJson(QJsonDocument::Compact)));
            // (Its end shown: said at rest, not at 2 ms.)
            QJsonObject r = call(QStringLiteral("fem_plot"), {{"path", file}, {"show", "solution"}});
            QVERIFY2(!failed(r) && json(r).value(QStringLiteral("at rest")).toBool() && !json(r).contains(QStringLiteral("time")), qPrintable(text(r)));
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"time", ""}});
            QVERIFY2(!failed(r) && doc->shownTime() == 2, qPrintable(QStringLiteral("%1 shown: %2").arg(doc->shownTime()).arg(text(r))));
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"time", "2[ms]"}});
            QVERIFY2(!failed(r) && doc->shownTime() == 2, qPrintable(QStringLiteral("%1 shown: %2").arg(doc->shownTime()).arg(text(r))));
            // (Another shown: the step at rest's reached again by 'rest' -
            // neither 'time' nor 'mode' reaches it -, not with another pick.)
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"rest", true}});
            QVERIFY2(!failed(r) && doc->shownTime() == 5 && json(r).value(QStringLiteral("at rest")).toBool(),
                     qPrintable(QStringLiteral("%1 shown: %2").arg(doc->shownTime()).arg(text(r))));
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"rest", true}, {"time", "1[ms]"}});
            QVERIFY2(failed(r) && text(r).contains(QStringLiteral("'time'")) && doc->shownTime() == 5, qPrintable(text(r)));
            // (Refused before its mode is shown: the view kept - with 'rest',
            // a frequency it has none of, or a time that does not read.)
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"rest", true}, {"mode", 2}});
            QVERIFY2(failed(r) && text(r).contains(QStringLiteral("'mode'")) && doc->shownTime() == 5,
                     qPrintable(QStringLiteral("%1 shown: %2").arg(doc->shownTime()).arg(text(r))));
            for (const QJsonObject& more : {QJsonObject{{"mode", 2}, {"frequency", "1[kHz]"}}, QJsonObject{{"mode", 2}, {"time", "abc"}}}) {
                QJsonObject args{{"path", file}};
                for (auto it = more.begin(); it != more.end(); ++it) args.insert(it.key(), it.value());
                r = call(QStringLiteral("fem_plot"), args);
                QVERIFY2(failed(r) && doc->shownTime() == 5, qPrintable(QStringLiteral("%1 shown: %2").arg(doc->shownTime()).arg(text(r))));
            }
            r = freq(file, {{"rest", true}, {"all", true}});
            QVERIFY2(!failed(r) && json(r).value(QStringLiteral("values")).toArray().size() == 1
                         && json(r).value(QStringLiteral("values")).toArray()[0].toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("at rest")),
                     qPrintable(text(r)));
            r = freq(file, {{"all", true}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            const QJsonArray each = json(r).value(QStringLiteral("values")).toArray();
            QVERIFY2(each.size() == 6 && each[5].toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("at rest"))
                         && each[2].toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("t = 2 ms")),
                     qPrintable(text(r)));
            // A VTU export of them all: its output times a series in one
            // part, the modes and the step at rest's each a part of its own -
            // not three more steps at 2 ms.
            const QStringList steps = exportedSteps(doc, file, sm + QStringLiteral(".w"));
            QVERIFY2(steps.size() == 6 && steps.mid(0, 3) == (QStringList{QStringLiteral("0@0"), QStringLiteral("0.001@0"), QStringLiteral("0.002@0")})
                         && steps[3].endsWith(QStringLiteral("@1")) && steps[4].endsWith(QStringLiteral("@2")) && steps[5].endsWith(QStringLiteral("@3")),
                     qPrintable(steps.join(QStringLiteral(", "))));
        }
        // Swept over E, in time then modes: exported, each point's output
        // times a series in its own part, each mode a part past them all;
        // after an Export and a Derived Value, the point not shown put back
        // at the study's end - its lowest mode -, not its last snapshot.
        {
            Multiphysics3DDoc* doc = made(QStringLiteral("beam3dsweptmodes"), SweptTimeThenModes);
            QVERIFY(doc);
            const QString file = path(QStringLiteral("beam3dsweptmodes.qfem3d"));
            QTRY_VERIFY(doc->solution() && !doc->solutionStale());
            QCOMPARE(int(doc->solutions().size()), 2);
            QCOMPARE(doc->solution()->snapshotCount(), 5);
            Solution3& other = *doc->solutions().front();
            QCOMPARE(other.selected(), 3);
            other.select(0);
            const QStringList steps = exportedSteps(doc, file, sm + QStringLiteral(".w"));
            QVERIFY2(steps
                         == (QStringList{QStringLiteral("0@0"), QStringLiteral("0.001@0"), QStringLiteral("0.002@0"), QStringLiteral("0.002@2"), QStringLiteral("0.002@3"),
                                         QStringLiteral("0@1"), QStringLiteral("0.001@1"), QStringLiteral("0.002@1"), QStringLiteral("0.002@4"), QStringLiteral("0.002@5")}),
                     qPrintable(steps.join(QStringLiteral(", "))));
            QCOMPARE(other.selected(), 3);
            QJsonObject r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", "derived"}, {"type", "global"},
                                                              {"props", QJsonObject{{"expression", sm + QStringLiteral(".freq")}}}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            const QString global = json(r).value(QStringLiteral("added")).toObject().value(QStringLiteral("tag")).toString();
            QVERIFY(!global.isEmpty());
            other.select(0);
            const DerivedResult values = doc->evaluate(global);
            QVERIFY2(values.error.isEmpty() && !values.values.isEmpty(), qPrintable(values.error));
            QCOMPARE(other.selected(), 3);
            // (A pick refused - or what is shown, or how -: the point and the
            // snapshot not moved first.)
            const int point = doc->shownPoint(), time = doc->shownTime();
            for (const QJsonObject& more : {QJsonObject{{"point", 1}, {"time", "abc"}}, QJsonObject{{"point", 1}, {"mode", 9}},
                                            QJsonObject{{"point", 1}, {"show", "nonsense"}}, QJsonObject{{"point", 1}, {"mode", 1}, {"expression", "(("}},
                                            QJsonObject{{"point", 1}, {"mode", 2}, {"plot", "pg3d99"}},
                                            QJsonObject{{"point", 1}, {"show", "solution"}, {"plot", "pg3d99"}},
                                            QJsonObject{{"point", 1}, {"camera", "below"}}, QJsonObject{{"point", 1}, {"zoom", 0}},
                                            QJsonObject{{"point", 1}, {"animation", ""}}, QJsonObject{{"point", 1}, {"mode", 1}, {"animation", " "}},
                                            // (A folder, and a file in a folder that cannot be made -
                                            // the model's file is where it would be.)
                                            QJsonObject{{"point", 1}, {"mode", 2}, {"animation", "."}},
                                            QJsonObject{{"point", 1}, {"mode", 1}, {"animation", QFileInfo(file).fileName() + QStringLiteral("/beam.png")}}}) {
                QJsonObject args{{"path", file}};
                for (auto it = more.begin(); it != more.end(); ++it) args.insert(it.key(), it.value());
                r = call(QStringLiteral("fem_plot"), args);
                QVERIFY2(failed(r) && doc->shownPoint() == point && doc->shownTime() == time,
                         qPrintable(QStringLiteral("%1, %2 shown: %3").arg(doc->shownPoint()).arg(doc->shownTime()).arg(text(r))));
            }
            // (A folder not there made, as a model's is: the animation
            // written in it.)
            const QString folder = QDir(QFileInfo(file).absolutePath()).filePath(QStringLiteral("made_3d"));
            QDir(folder).removeRecursively();
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"point", 1}, {"mode", 2}, {"animation", "made_3d/a/beam.png"}});
            QVERIFY2(!failed(r) && QFileInfo(QDir(folder).filePath(QStringLiteral("a/beam.png"))).size() > 0, qPrintable(text(r)));
            // (In a folder it may not write in - the folder itself, or one
            // to be made in it -: refused with nothing moved or made, each
            // said as it is, the read-only folder named. Asked while what is
            // shown animates, so that past the check the file would be
            // written. Where a read-only folder is written in all the same -
            // as root -, not asked: not skipped, the rest of this test still
            // to run.)
            const QString beside = QFileInfo(file).absolutePath();
            const QString ro = QDir(beside).filePath(QStringLiteral("ro_3d"));
            QDir(ro).removeRecursively();
            QVERIFY(QDir().mkpath(ro));
            QFile::setPermissions(ro, QFileDevice::ReadOwner | QFileDevice::ExeOwner);
            const bool readOnly = !QFileInfo(ro).isWritable();
            const int pointNow = doc->shownPoint(), timeNow = doc->shownTime();
            const QFileDevice::Permissions all = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
            const QString notWritten = QDir::toNativeSeparators(ro) + QStringLiteral(" is not a folder it may write in - the animation is not written.");
            if (readOnly) {
                for (const auto& [name, said] :
                     {std::pair{QStringLiteral("ro_3d/x.png"), notWritten},
                      std::pair{QStringLiteral("ro_3d/sub/x.png"),
                                QStringLiteral("The folder %1 cannot be made: %2").arg(QDir::toNativeSeparators(QDir(ro).filePath(QStringLiteral("sub"))), notWritten)}}) {
                    r = call(QStringLiteral("fem_plot"), {{"path", file}, {"point", 1}, {"mode", 1}, {"animation", name}});
                    const bool kept = failed(r) && text(r).contains(said) && (name.contains(QStringLiteral("sub")) || !text(r).contains(QStringLiteral("cannot be made")))
                                      && doc->shownPoint() == pointNow && doc->shownTime() == timeNow && QDir(ro).isEmpty();
                    if (!kept) QFile::setPermissions(ro, all);
                    QVERIFY2(kept, qPrintable(QStringLiteral("%1: %2, %3 shown: %4").arg(name).arg(doc->shownPoint()).arg(doc->shownTime()).arg(text(r))));
                }
            }
            QFile::setPermissions(ro, all);
            QDir(ro).removeRecursively();
            // (A link to nothing as its folder: refused as one it may not
            // write in, before the view moves - not passed for the folder
            // above it. Where no such link is made, not asked.)
            const QString dangle = QDir(beside).filePath(QStringLiteral("dangle_3d"));
            const QString nowhere = QDir(beside).filePath(QStringLiteral("nowhere_3d"));
            QFile::remove(dangle);
            QDir(nowhere).removeRecursively();
            if (QFile::link(nowhere, dangle) && QFileInfo(dangle).isSymLink()) {
                r = call(QStringLiteral("fem_plot"), {{"path", file}, {"point", 1}, {"mode", 1}, {"animation", "dangle_3d/z.png"}});
                const bool kept = failed(r) && text(r).contains(QDir::toNativeSeparators(dangle) + QStringLiteral(" is not a folder it may write in"))
                                  && doc->shownPoint() == pointNow && doc->shownTime() == timeNow && !QFileInfo::exists(nowhere);
                QFile::remove(dangle);
                QDir(nowhere).removeRecursively();
                QVERIFY2(kept, qPrintable(QStringLiteral("%1, %2 shown: %3").arg(doc->shownPoint()).arg(doc->shownTime()).arg(text(r))));
            }
            // (Refused by the animation itself - the geometry shown, nothing
            // to animate -: no folder left behind.)
            const QString left = QDir(beside).filePath(QStringLiteral("left_3d"));
            QDir(left).removeRecursively();
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"point", 1}, {"show", "geometry"}, {"animation", "left_3d/b/beam.png"}});
            QVERIFY2(failed(r) && text(r).contains(QStringLiteral("Nothing to animate")) && !QFileInfo::exists(left), qPrintable(text(r)));
        }
        // A Frequency Domain step, then at rest: 'time' refused as a study
        // in frequency's, no modes named.
        {
            Multiphysics3DDoc* doc = made(QStringLiteral("beam3dfreqrest"), FrequencyThenRest);
            QVERIFY(doc);
            const QString file = path(QStringLiteral("beam3dfreqrest.qfem3d"));
            QTRY_VERIFY(doc->solution() && !doc->solutionStale());
            QCOMPARE(items(doc), (QStringList{QStringLiteral("1 kHz"), QStringLiteral("at rest")}));
            QJsonObject r = call(QStringLiteral("fem_plot"), {{"path", file}, {"time", "1[ms]"}});
            QVERIFY2(failed(r) && text(r).contains(QStringLiteral("in frequency")) && !text(r).contains(QStringLiteral("'mode'")), qPrintable(text(r)));
            // (Its frequency, then its step at rest's again - no frequency
            // reaches that one.)
            for (const QString& f : {QString(), QStringLiteral("10[Hz]")}) {
                r = call(QStringLiteral("fem_plot"), {{"path", file}, {"frequency", f}});
                QVERIFY2(!failed(r) && doc->shownTime() == 0, qPrintable(QStringLiteral("%1 shown: %2").arg(doc->shownTime()).arg(text(r))));
            }
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"rest", true}});
            QVERIFY2(!failed(r) && doc->shownTime() == 1, qPrintable(QStringLiteral("%1 shown: %2").arg(doc->shownTime()).arg(text(r))));
            // (A Frequency Domain step's frequency alone: a unit of another
            // kind refused, not read as Hz - nor 0 or less.)
            for (const auto& [f, said] : {std::pair{QStringLiteral("1[V]"), QStringLiteral("not a frequency's")},
                                          std::pair{QStringLiteral("1550[nm]"), QStringLiteral("not a frequency's")},
                                          std::pair{QStringLiteral("0[Hz]"), QStringLiteral("more than 0")}}) {
                r = call(QStringLiteral("fem_plot"), {{"path", file}, {"frequency", f}});
                QVERIFY2(failed(r) && text(r).contains(said) && doc->shownTime() == 1, qPrintable(f + QStringLiteral(": ") + text(r)));
                r = freq(file, {{"frequency", f}});
                QVERIFY2(failed(r) && text(r).contains(said), qPrintable(f + QStringLiteral(": ") + text(r)));
            }
        }
    }

    /// A spectrum - an eigenmode expansion's wavelengths, an RF solve's
    /// frequencies -, then a step at rest of another physics: the step at
    /// rest's snapshot said at rest - in the time box, by fem_plot and by
    /// 'all' -, not at the 0 Hz the step leaves its frequency at; no
    /// frequency asked reaches it, 'rest' does; the doc's message after the
    /// solve counts the spectrum alone and says its last. Over wavelengths a
    /// wavelength or a frequency read by its unit, each nearest its own.
    void aSpectrumThenAtRest_data()
    {
        QTest::addColumn<bool>("rf");
        QTest::newRow("wavelengths") << false;
        QTest::newRow("RF") << true;
    }
    void aSpectrumThenAtRest()
    {
        QFETCH(bool, rf);
        std::optional<Model> m = Model::fromJson(QJsonDocument(rf ? rfLine() : straightWire()).toJson());
        QVERIFY(m);
        const int spectra = rf ? 5 : 3;
        if (rf) {
            // (A parameter nothing uses: swept at the end.)
            Model::Parameter pz;
            pz.name = QStringLiteral("pz");
            pz.expression = QStringLiteral("1");
            m->setParameters({pz});
        }
        FNode heat = m->make(QStringLiteral("heat"));
        heat.props.insert(QStringLiteral("order"), QStringLiteral("1"));
        const QString ht = heat.tag;
        m->add(m->component().tag, heat);
        for (FNode& c : m->find(ht)->children)
            if (c.type == QLatin1String("heat/solid")) {
                c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                c.props.insert(QStringLiteral("k"), QStringLiteral("1[W/(m*K)]"));
            }
        FNode bottom = m->make(QStringLiteral("heat/temperature"));
        bottom.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("of"), QJsonArray{rf ? QStringLiteral("line") : QStringLiteral("oxide")}},
                                                                     {QStringLiteral("side"), QStringLiteral("bottom")}});
        bottom.props.insert(QStringLiteral("T0"), QStringLiteral("300[K]"));
        m->add(ht, bottom);
        FNode source = m->make(QStringLiteral("heat/source"));
        source.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("objects"), QJsonArray{rf ? QStringLiteral("line") : QStringLiteral("core")}}});
        source.props.insert(QStringLiteral("Q0"), rf ? QStringLiteral("1e5[W/m^3]") : QStringLiteral("1e14[W/m^3]"));
        m->add(ht, source);
        // (Each step its own physics: an RF solve's frequencies the line's
        // alone.)
        QString wave;
        for (const FNode& c : m->component().children)
            if (c.type == QLatin1String("rf3") || c.type == QLatin1String("eme")) wave = c.tag;
        for (FNode& st : m->root.children)
            if (st.type == QLatin1String("study")) {
                for (FNode& step : st.children) step.props.insert(QStringLiteral("physics"), QJsonArray{wave});
                FNode rest = m->make(QStringLiteral("stationary"));
                rest.props.insert(QStringLiteral("physics"), QJsonArray{ht});
                st.children.push_back(rest);
            }
        const QString file = path(rf ? QStringLiteral("rf_line_rest.qfem3d") : QStringLiteral("wire_eme_rest.qfem3d"));
        QFile::remove(file);
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", QJsonDocument::fromJson(m->toJson()).object()}, {"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        Multiphysics3DDoc* doc = front();
        QVERIFY(doc);
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QTRY_VERIFY(doc->solution() && !doc->solutionStale());
        const auto sol = doc->solution();
        QVERIFY(sol->spectral && sol->inHertz == rf);
        QCOMPARE(sol->snapshotCount(), spectra + 1);
        QVERIFY(sol->snapshotAtRest(spectra) && !sol->snapshotAtRest(spectra - 1));
        QCOMPARE(doc->shownTime(), spectra);
        // (The message: the spectrum's last and its count - not the step at
        // rest's 0 Hz among them -, and the study's end said.)
        const QString said = doc->messages().join(QLatin1Char('\n'));
        QVERIFY2(said.contains(rf ? QStringLiteral("At 3 GHz, the last of 5 frequencies - the study ends on its step at rest:")
                                  : QStringLiteral("the last of 3 wavelengths - the study ends on its step at rest:"))
                     && (rf || said.contains(QStringLiteral("At λ = 1.6 µm,"))),
                 qPrintable(said));
        QStringList got;
        auto* box = doc->findChild<QComboBox*>(QStringLiteral("mp3Time"));
        for (int i = 0; box && i < box->count(); ++i) got << box->itemText(i);
        const auto* label = doc->findChild<QLabel*>(QStringLiteral("mp3TimeLabel"));
        QVERIFY2(got.size() == spectra + 1 && got[0].endsWith(rf ? QStringLiteral("Hz") : QStringLiteral("m")) && got[spectra] == QStringLiteral("at rest")
                     && label && label->text() == QStringLiteral("Solution:"),
                 qPrintable((label ? label->text() : QString()) + QLatin1Char(' ') + got.join(QStringLiteral(" | "))));
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"show", "solution"}});
        QVERIFY2(!failed(r) && json(r).value(QStringLiteral("at rest")).toBool() && !json(r).contains(QStringLiteral("wavelength"))
                     && !json(r).contains(QStringLiteral("frequency")),
                 qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", ht + QStringLiteral(".Tmax")}, {"all", true}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const QJsonArray each = json(r).value(QStringLiteral("values")).toArray();
        QVERIFY2(!each.isEmpty() && each.last().toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("at rest"))
                     && !text(r).contains(QStringLiteral("f = 0")) && !text(r).contains(QStringLiteral("inf")),
                 qPrintable(text(r)));
        // fem_plot's 'frequency': the nearest of the spectrum's - never the
        // step at rest's, whose 0 Hz is below them all -; then 'rest' shows
        // that one again.
        auto shows = [this, &file, doc](const QString& f, int expected) {
            const QJsonObject r = call(QStringLiteral("fem_plot"), {{"path", file}, {"frequency", f}});
            return !failed(r) && doc->shownTime() == expected ? QString() : QStringLiteral("'%1': %2 shown: %3").arg(f).arg(doc->shownTime()).arg(text(r));
        };
        // (By wavelength the first is the highest frequency: 1500 nm.)
        const QList<std::pair<QString, int>> asked =
            rf ? QList<std::pair<QString, int>>{{QString(), 4},
                                                {QStringLiteral("0.4[GHz]"), 0},
                                                {QStringLiteral("3e9"), 4},
                                                {QStringLiteral("1.4[GHz]"), 1},
                                                // (Within the spectrum the nearest in hertz: 1.23 GHz
                                                // nearer 1.5 GHz by ratio, 2.74 GHz nearer 3 GHz.)
                                                {QStringLiteral("1.23[GHz]"), 0},
                                                {QStringLiteral("2.74[GHz]"), 3},
                                                {QStringLiteral("0.1"), 4},
                                                {QStringLiteral("0.3"), 0},
                                                {QStringLiteral("100"), 0}}
               : QList<std::pair<QString, int>>{{QString(), 2},
                                                {QStringLiteral("1500[nm]"), 0},
                                                {QStringLiteral("10[um]"), 2},
                                                {QStringLiteral("200[THz]"), 0},
                                                {QStringLiteral("1.55[um]"), 1},
                                                {QStringLiteral("1.6e-6"), 2},
                                                {QStringLiteral("193.4[THz]"), 1},
                                                {QStringLiteral("200e12"), 0},
                                                {QStringLiteral("193.4e12"), 1}};
        for (const auto& [f, expected] : asked) {
            const QString why = shows(f, expected);
            QVERIFY2(why.isEmpty(), qPrintable(why));
        }
        // (Refused, the view kept: a unit of neither kind; 0 or less; a plain
        // number far from the spectrum either way - its unit asked for, not
        // the nearest taken without a word.)
        const int before = doc->shownTime();
        for (const auto& [f, said] : {std::pair{QStringLiteral("1[V]"), QStringLiteral("not a wavelength's nor a frequency's")},
                                      std::pair{rf ? QStringLiteral("0[GHz]") : QStringLiteral("0[nm]"), QStringLiteral("more than 0")},
                                      std::pair{rf ? QStringLiteral("-2[GHz]") : QStringLiteral("-1550[nm]"), QStringLiteral("more than 0")},
                                      std::pair{QStringLiteral("0"), QStringLiteral("more than 0")},
                                      std::pair{rf ? QStringLiteral("1.55e-6") : QStringLiteral("1550"), QStringLiteral("write its unit")}}) {
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"frequency", f}});
            QVERIFY2(failed(r) && text(r).contains(said) && doc->shownTime() == before, qPrintable(f + QStringLiteral(": ") + text(r)));
            r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", ht + QStringLiteral(".Tmax")}, {"frequency", f}});
            QVERIFY2(failed(r) && text(r).contains(said), qPrintable(f + QStringLiteral(": ") + text(r)));
        }
        r = call(QStringLiteral("fem_plot"), {{"path", file}, {"rest", true}});
        QVERIFY2(!failed(r) && doc->shownTime() == spectra && json(r).value(QStringLiteral("at rest")).toBool(),
                 qPrintable(QStringLiteral("%1 shown: %2").arg(doc->shownTime()).arg(text(r))));
        // fem_evaluate the same: its frequency global at the one asked, the
        // heat's at its step at rest by 'rest'.
        auto at = [this, &file](const QString& expression, const QJsonObject& more) {
            QJsonObject args{{"path", file}, {"expression", expression}};
            for (auto it = more.begin(); it != more.end(); ++it) args.insert(it.key(), it.value());
            const QJsonObject r = call(QStringLiteral("fem_evaluate"), args);
            const QJsonArray v = json(r).value(QStringLiteral("values")).toArray();
            return failed(r) || v.isEmpty() ? std::numeric_limits<double>::quiet_NaN() : v.first().toObject().value(QStringLiteral("SI")).toDouble();
        };
        // (A wavelength study's frequency global as its wavelength, lambda0.)
        const QString global = wave + (rf ? QStringLiteral(".freq") : QStringLiteral(".lambda0"));
        auto near = [](double v, double expected) { return std::abs(v - expected) < 1e-6 * expected; };
        const QList<std::pair<QString, double>> evaluated =
            rf ? QList<std::pair<QString, double>>{{QString(), 3e9}, {QStringLiteral("0.4[GHz]"), 1e9}, {QStringLiteral("3e9"), 3e9}}
               : QList<std::pair<QString, double>>{{QString(), 1.6e-6},
                                                   {QStringLiteral("10[um]"), 1.6e-6},
                                                   {QStringLiteral("200[THz]"), 1.5e-6},
                                                   {QStringLiteral("193.4[THz]"), 1.55e-6},
                                                   {QStringLiteral("1500[nm]"), 1.5e-6},
                                                   {QStringLiteral("1.55e-6"), 1.55e-6}};
        for (const auto& [f, expected] : evaluated) {
            const double v = at(global, {{"frequency", f}});
            QVERIFY2(near(v, expected), qPrintable(QStringLiteral("'%1': %2").arg(f).arg(v)));
        }
        const double rest = at(ht + QStringLiteral(".Tmax"), {{"rest", true}});
        QVERIFY2(rest > 300.001 && near(rest, at(ht + QStringLiteral(".Tmax"), {})), qPrintable(QString::number(rest)));
        // (Its heat at the spectrum's last - 'frequency' empty - not the step
        // at rest's, the study's end; with 'all', 'rest' the step at rest's
        // alone, at its value.)
        const double last = at(ht + QStringLiteral(".Tmax"), {{"frequency", ""}});
        QVERIFY2(!near(last, rest), qPrintable(QStringLiteral("%1 at the last frequency, %2 at rest").arg(last).arg(rest)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", ht + QStringLiteral(".Tmax")}, {"rest", true}, {"all", true}});
        const QJsonArray restAll = json(r).value(QStringLiteral("values")).toArray();
        QVERIFY2(!failed(r) && restAll.size() == 1 && restAll[0].toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("at rest"))
                     && near(restAll[0].toObject().value(QStringLiteral("SI")).toDouble(), rest),
                 qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", ht + QStringLiteral(".Tmax")}, {"rest", true}, {"frequency", ""}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("'frequency'")), qPrintable(text(r)));
        // With 'all', 'frequency' the one asked alone - not every snapshot,
        // the step at rest's among them -, said by its own kind.
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", global}, {"all", true}, {"frequency", rf ? "2[GHz]" : "1550[nm]"}});
        const QJsonArray one = json(r).value(QStringLiteral("values")).toArray();
        QVERIFY2(!failed(r) && one.size() == 1
                     && one[0].toObject().value(QStringLiteral("name")).toString().startsWith(rf ? QStringLiteral("f = 2 GHz") : QStringLiteral("λ = 1.55 µm"))
                     && near(one[0].toObject().value(QStringLiteral("SI")).toDouble(), rf ? 2e9 : 1.55e-6),
                 qPrintable(text(r)));
        // One frequency or wavelength alone, then the step at rest: said as
        // its one, not "the last of 1".
        QString step;
        for (const FNode& st : doc->model().root.children)
            if (st.type == QLatin1String("study"))
                for (const FNode& c : st.children)
                    if (c.type == QLatin1String(rf ? "frequency" : "wavelength")) step = c.tag;
        QVERIFY(!step.isEmpty());
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", step},
                                               {"props", QJsonObject{{rf ? QStringLiteral("frequencies") : QStringLiteral("wavelengths"),
                                                                      rf ? QStringLiteral("2[GHz]") : QStringLiteral("1550[nm]")}}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QTRY_VERIFY(doc->solution() && !doc->solutionStale() && doc->solution()->snapshotCount() == 2);
        const QString again = doc->messages().join(QLatin1Char('\n'));
        QVERIFY2(again.contains(rf ? QStringLiteral("At 2 GHz, its one frequency - the study ends on its step at rest:")
                                   : QStringLiteral("At λ = 1.55 µm, its one wavelength - the study ends on its step at rest:")),
                 qPrintable(again));
        // An export of one solution at a plain number far from the spectrum:
        // refused in instances3's own words, not "its the wavelength".
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", "exports"}, {"type", "vtu"},
                                               {"props", QJsonObject{{"expressions", ht + QStringLiteral(".T")}, {"solutions", "selected"},
                                                                     {"time", rf ? "1.55e-6" : "1550"}}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const QString vtu = json(r).value(QStringLiteral("added")).toObject().value(QStringLiteral("tag")).toString();
        r = call(QStringLiteral("fem_export"), {{"path", file}, {"export", vtu}});
        QVERIFY2(failed(r) && text(r).contains(rf ? QStringLiteral("the frequency 1.55e-6: ") : QStringLiteral("the wavelength 1550: "))
                     && !text(r).contains(QStringLiteral("its the")),
                 qPrintable(text(r)));
        QString study;
        for (const FNode& st : doc->model().root.children)
            if (st.type == QLatin1String("study")) study = st.tag;
        if (rf) {
            // Swept over a parameter nothing uses: 'all' with a frequency, the
            // one asked at each point, each said by its point.
            QJsonArray rows;
            rows.append(QJsonArray{QStringLiteral("pz"), QStringLiteral("1, 2"), QString()});
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", study}, {"type", "sweep"}, {"props", QJsonObject{{"parameters", rows}}}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            r = call(QStringLiteral("fem_solve"), {{"path", file}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            QTRY_VERIFY(doc->solutions().size() == 2 && !doc->solutionStale());
            r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", global}, {"all", true}, {"frequency", "2[GHz]"}});
            const QJsonArray swept = json(r).value(QStringLiteral("values")).toArray();
            QVERIFY2(!failed(r) && swept.size() == 2 && swept[0].toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("pz = 1, f = 2 GHz"))
                         && swept[1].toObject().value(QStringLiteral("name")).toString().startsWith(QStringLiteral("pz = 2, f = 2 GHz")),
                     qPrintable(text(r)));
        }
        // A step in time beside the spectrum: refused, not solved with its
        // output times among the frequencies at 0 Hz.
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", study}, {"type", "transient"},
                                               {"props", QJsonObject{{"physics", QJsonArray{ht}}}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("a spectrum and a step in time in one study")), qPrintable(text(r)));
        QString transient;
        for (const FNode& st : doc->model().root.children)
            if (st.type == QLatin1String("study"))
                for (const FNode& c : st.children)
                    if (c.type == QLatin1String("transient")) transient = c.tag;
        QVERIFY(!transient.isEmpty());
        // (Disabled, it is no step: solved.)
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", transient}, {"enabled", false}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QTRY_VERIFY(doc->solution() && !doc->solutionStale());
        // An Eigenfrequency step beside the spectrum: refused as well - its
        // modes were taken for the spectrum's.
        for (const auto& [type, said] : {std::pair{QStringLiteral("eigenfrequency"), QStringLiteral("a spectrum and an Eigenfrequency step in one study")}}) {
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", study}, {"type", type},
                                                   {"props", QJsonObject{{"physics", QJsonArray{ht}}}}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            const QString added = json(r).value(QStringLiteral("added")).toObject().value(QStringLiteral("tag")).toString();
            r = call(QStringLiteral("fem_solve"), {{"path", file}});
            QVERIFY2(failed(r) && text(r).contains(said), qPrintable(type + QStringLiteral(": ") + text(r)));
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "delete"}, {"tag", added}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
        }
        // A Frequency Domain step of another physics - a solid's, 1 to 3 kHz -
        // beside the spectrum: solved (a photodiode lit, then its small
        // signal, is one), its snapshots said by their own frequencies - in
        // the box, by fem_plot and in 'all' -, not as the spectrum's
        // wavelengths of kilometres; 'frequency' empty the spectrum's last; a
        // plain number judged against the spectrum alone.
        {
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", "component"}, {"type", "solid"}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            const QString sm = json(r).value(QStringLiteral("added")).toObject().value(QStringLiteral("tag")).toString();
            QString elastic;
            if (const FNode* solid = doc->model().find(sm))
                for (const FNode& c : solid->children)
                    if (c.type == QLatin1String("solid/elastic")) elastic = c.tag;
            QVERIFY(!elastic.isEmpty());
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", elastic},
                                                   {"props", QJsonObject{{"source", "user"}, {"E", "200[GPa]"}, {"nu", "0.3"}}}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            const QString body = rf ? QStringLiteral("line") : QStringLiteral("oxide");
            for (const auto& [type, which, props] : {std::tuple{QStringLiteral("fixed"), QStringLiteral("left"), QJsonObject{}},
                                                     std::tuple{QStringLiteral("load"), QStringLiteral("right"), QJsonObject{{"Fz", "-10[MPa]"}}}}) {
                QJsonObject all = props;
                all.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("of"), QJsonArray{body}}, {QStringLiteral("side"), which}});
                r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", sm}, {"type", type}, {"props", all}});
                QVERIFY2(!failed(r), qPrintable(text(r)));
            }
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", study}, {"type", "frequency"},
                                                   {"props", QJsonObject{{"physics", QJsonArray{sm}}, {"frequencies", "1[kHz], 2[kHz], 3[kHz]"}}}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            const QString harmonic = json(r).value(QStringLiteral("added")).toObject().value(QStringLiteral("tag")).toString();
            r = call(QStringLiteral("fem_solve"), {{"path", file}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            QTRY_VERIFY(doc->solution() && !doc->solutionStale() && doc->solution()->snapshotCount() == 5);
            const QString said = doc->messages().join(QLatin1Char('\n'));
            QVERIFY2(said.contains(rf ? QStringLiteral("At 2 GHz, its one frequency - the study ends on its Frequency Domain step's 3 kHz:")
                                      : QStringLiteral("At λ = 1.55 µm, its one wavelength - the study ends on its Frequency Domain step's 3 kHz:")),
                     qPrintable(said));
            QStringList items;
            for (int i = 0; box && i < box->count(); ++i) items << box->itemText(i);
            QVERIFY2(items.size() == 5 && items[1] == QStringLiteral("at rest") && items[2] == QStringLiteral("1 kHz") && items[4] == QStringLiteral("3 kHz")
                         && label->text() == QStringLiteral("Solution:"),
                     qPrintable(label->text() + QLatin1Char(' ') + items.join(QStringLiteral(" | "))));
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"frequency", ""}});
            QVERIFY2(!failed(r) && doc->shownTime() == 0, qPrintable(QStringLiteral("%1 shown: %2").arg(doc->shownTime()).arg(text(r))));
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"frequency", "2[kHz]"}});
            QVERIFY2(!failed(r) && doc->shownTime() == 3 && json(r).value(QStringLiteral("frequency")).toString() == QStringLiteral("2 kHz")
                         && !json(r).contains(QStringLiteral("wavelength")),
                     qPrintable(QStringLiteral("%1 shown: %2").arg(doc->shownTime()).arg(text(r))));
            r = call(QStringLiteral("fem_plot"), {{"path", file}, {"frequency", rf ? "2000" : "1550"}});
            QVERIFY2(failed(r) && text(r).contains(QStringLiteral("write its unit")) && doc->shownTime() == 3, qPrintable(text(r)));
            // (Nearest by its kind and by ratio: a plain number or a
            // wavelength among the spectrum's alone, a value in Hz among all,
            // the nearer by ratio - not the solid's 3 kHz, nearer in absolute
            // hertz to 400 MHz than 2 GHz is.)
            const QList<std::pair<QString, int>> nearest =
                rf ? QList<std::pair<QString, int>>{{QStringLiteral("100"), 0},
                                                    {QStringLiteral("400[MHz]"), 0},
                                                    {QStringLiteral("100[kHz]"), 4},
                                                    {QStringLiteral("2[kHz]"), 3},
                                                    // (Nearer the solid's by ratio, yet a plain number and a
                                                    // wavelength: the spectrum's.)
                                                    {QStringLiteral("2e6"), 0},
                                                    {QStringLiteral("140[m]"), 0},
                                                    // (The solid's by ratio, then within its own the
                                                    // nearest in hertz - 2.45 kHz nearer 3 kHz by ratio.)
                                                    {QStringLiteral("1[MHz]"), 4},
                                                    {QStringLiteral("2.45[kHz]"), 3}}
                   : QList<std::pair<QString, int>>{{QStringLiteral("1e-3"), 0}, {QStringLiteral("6[um]"), 0}, {QStringLiteral("50[THz]"), 0},
                                                    {QStringLiteral("100[kHz]"), 4}, {QStringLiteral("2[kHz]"), 3},
                                                    {QStringLiteral("1[MHz]"), 4}, {QStringLiteral("2.45[kHz]"), 3}};
            for (const auto& [f, expected] : nearest) {
                r = call(QStringLiteral("fem_plot"), {{"path", file}, {"frequency", f}});
                QVERIFY2(!failed(r) && doc->shownTime() == expected, qPrintable(QStringLiteral("'%1': %2 shown: %3").arg(f).arg(doc->shownTime()).arg(text(r))));
                // (instances3's, an export of one solution's, the same.)
                QString why;
                const std::vector<Instance3> one = instances3(doc->solutions(), false, 1, f, &why);
                QVERIFY2(one.size() == 1 && one[0].snapshot == expected, qPrintable(QStringLiteral("'%1': %2 %3").arg(f).arg(one.empty() ? -1 : one[0].snapshot).arg(why)));
            }
            r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "freq"}, {"all", true}, {"frequency", rf ? "400[MHz]" : "6[um]"}});
            QVERIFY2(!failed(r) && text(r).contains(rf ? QStringLiteral("f = 2 GHz") : QStringLiteral("λ = 1.55 µm")), qPrintable(text(r)));
            // An Eigenfrequency step of the solid beside the spectrum: refused
            // by the study - not by the step, which has modes to find.
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", study}, {"type", "eigenfrequency"},
                                                   {"props", QJsonObject{{"physics", QJsonArray{sm}}, {"count", 2}}}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            const QString modal = json(r).value(QStringLiteral("added")).toObject().value(QStringLiteral("tag")).toString();
            r = call(QStringLiteral("fem_solve"), {{"path", file}});
            QVERIFY2(failed(r) && text(r).contains(QStringLiteral("a spectrum and an Eigenfrequency step in one study")), qPrintable(text(r)));
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "delete"}, {"tag", modal}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "freq"}, {"all", true}, {"frequency", "3[kHz]"}});
            QVERIFY2(!failed(r) && text(r).contains(QStringLiteral("f = 3 kHz")) && !text(r).contains(QStringLiteral(" km")), qPrintable(text(r)));
            r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", ht + QStringLiteral(".Tmax")}, {"all", true}});
            QVERIFY2(!failed(r) && text(r).contains(QStringLiteral("f = 1 kHz")) && !text(r).contains(QStringLiteral(" km")), qPrintable(text(r)));
            // (The step at rest off: the spectrum and the solid's frequencies
            // alone - the box's label mixed by them, not by a rest.)
            QString stationary;
            for (const FNode& st : doc->model().root.children)
                if (st.type == QLatin1String("study"))
                    for (const FNode& c : st.children)
                        if (c.type == QLatin1String("stationary")) stationary = c.tag;
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", stationary}, {"enabled", false}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            r = call(QStringLiteral("fem_solve"), {{"path", file}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            QTRY_VERIFY(doc->solution() && !doc->solutionStale() && doc->solution()->snapshotCount() == 4);
            items.clear();
            for (int i = 0; box && i < box->count(); ++i) items << box->itemText(i);
            QVERIFY2(items.size() == 4 && items[1] == QStringLiteral("1 kHz") && label->text() == QStringLiteral("Solution:"),
                     qPrintable(label->text() + QLatin1Char(' ') + items.join(QStringLiteral(" | "))));
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", stationary}, {"enabled", true}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "delete"}, {"tag", harmonic}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
        }
        if (rf) {
            // The RF step off, its physics still in the model: a Frequency
            // Domain step of the heat and a step in time are no spectrum -
            // not refused as one, but past that, by the Frequency Domain
            // step's own words (a heat has no harmonic response).
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", step}, {"enabled", false}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", transient}, {"enabled", true}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", study}, {"type", "frequency"},
                                                   {"props", QJsonObject{{"physics", QJsonArray{ht}}}}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            r = call(QStringLiteral("fem_solve"), {{"path", file}});
            QVERIFY2(failed(r) && !text(r).contains(QStringLiteral("a spectrum and")) && text(r).contains(QStringLiteral("its physics have none of them")),
                     qPrintable(text(r)));
        }
    }

    /// A spectrum beside a step of a kind not solved in 3D (a model given
    /// whole takes one): refused by that step's own words, its kind named
    /// as the tree names it - not as "a spectrum and a mode step", nor "a
    /// Eigenvalue step".
    void aSpectrumBesideAStepNot3D()
    {
        for (const auto& [type, title] : {std::pair{QStringLiteral("mode"), QStringLiteral("Mode Analysis")}, std::pair{QStringLiteral("eigenvalue"), QStringLiteral("Eigenvalue")}}) {
            std::optional<Model> m = Model::fromJson(QJsonDocument(straightWire()).toJson());
            QVERIFY(m);
            for (FNode& st : m->root.children)
                if (st.type == QLatin1String("study")) {
                    for (FNode& c : st.children)
                        if (c.type == QLatin1String("wavelength")) c.props.insert(QStringLiteral("wavelengths"), QStringLiteral("1550[nm]"));
                    st.children.push_back(m->make(type));
                }
            const QString file = path(QStringLiteral("wire_not3d_%1.qfem3d").arg(type));
            QFile::remove(file);
            QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", QJsonDocument::fromJson(m->toJson()).object()}, {"path", file}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            r = call(QStringLiteral("fem_solve"), {{"path", file}});
            QVERIFY2(failed(r) && text(r).contains(title + QStringLiteral(" steps are not solved in 3D yet")) && !text(r).contains(QStringLiteral("a spectrum and"))
                         && !text(r).contains(QStringLiteral("a Eigenvalue")),
                     qPrintable(text(r)));
            // (A step in time as well, refused beside a spectrum: the kind
            // not solved in 3D said first, as no study splits it off.)
            QString study;
            for (const FNode& st : front()->model().root.children)
                if (st.type == QLatin1String("study")) study = st.tag;
            r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", study}, {"type", "transient"}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            r = call(QStringLiteral("fem_solve"), {{"path", file}});
            QVERIFY2(failed(r) && text(r).contains(title + QStringLiteral(" steps are not solved in 3D yet")) && !text(r).contains(QStringLiteral("a spectrum and")),
                     qPrintable(text(r)));
        }
    }

    /// A 3D magnetic field through Claude's tools: a bar of 1e8 A/m² along z
    /// in an insulated air box, made, solved and read - its energy positive,
    /// B round the bar, Plot offering mf.normB.
    void aMagneticFieldThroughTheTools()
    {
        Model m = Model::blank3d();
        m.component().props.insert(QStringLiteral("unit"), QStringLiteral("mm"));
        for (const auto& [label, x, w] : {std::tuple{QStringLiteral("air"), 0.0, 3.0}, std::tuple{QStringLiteral("bar"), 1.25, 0.5}}) {
            FNode box = m.make(QStringLiteral("box"));
            box.label = label;
            box.props.insert(QStringLiteral("position"), QJsonArray{QString::number(x), QString::number(x)});
            box.props.insert(QStringLiteral("size"), QJsonArray{QString::number(w), QString::number(w)});
            box.props.insert(QStringLiteral("z"), QStringLiteral("0"));
            box.props.insert(QStringLiteral("height"), QStringLiteral("0.5"));
            m.add(m.geometry().tag, box);
        }
        FNode mf = m.make(QStringLiteral("magnetic"));
        const QString tag = mf.tag;
        m.add(m.component().tag, mf);
        for (FNode& c : m.find(tag)->children)
            if (c.type == QLatin1String("magnetic/ampere")) {
                c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                c.props.insert(QStringLiteral("mur"), QStringLiteral("1"));
            }
        FNode cur = m.make(QStringLiteral("magnetic/current"));
        cur.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("objects"), QJsonArray{QStringLiteral("bar")}}});
        cur.props.insert(QStringLiteral("Jez"), QStringLiteral("1e8[A/m^2]"));
        m.add(tag, cur);
        m.mesh().props.insert(QStringLiteral("custom"), true);
        m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("0.3"));
        const QString file = path(QStringLiteral("magnetic3d.qfem3d"));
        QFile::remove(file);
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", QJsonDocument::fromJson(m.toJson()).object()}, {"path", "magnetic3d"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "mf.W"}});
        QList<double> v = si(r);
        QVERIFY2(v.size() == 1 && v[0] > 0, qPrintable(text(r)));
        // Beside the bar, B goes round it: +y on its right, -y on its left.
        QJsonArray at;
        at.append(QJsonArray{2.0, 1.5, 0.25});
        at.append(QJsonArray{1.0, 1.5, 0.25});
        r = call(QStringLiteral("fem_evaluate"), {{"path", file}, {"expression", "mf.By"}, {"at", at}});
        v = si(r);
        QVERIFY2(v.size() == 2 && v[0] > 0 && v[1] < 0, qPrintable(text(r)));
        auto* plot = front()->findChild<QComboBox*>(QStringLiteral("mp3Plot"));
        QVERIFY(plot);
        QTRY_VERIFY(plot->findText(QStringLiteral("mf.normB")) >= 0);
        // Its default plots and the solution shown by |B|, not by A - a
        // vector, no value of its own -: each drawn, nothing said; its
        // unknowns A's on the edges and the gauge's, more than the nodes.
        Multiphysics3DDoc* doc = front();
        QCOMPARE(doc->plotExpression(), QStringLiteral("mf.normB"));
        int groups = 0;
        for (const FNode& c : doc->model().results().children)
            if (c.type == QLatin1String("plotgroup3d")) {
                ++groups;
                QCOMPARE(c.children.front().text(QStringLiteral("expression")), QStringLiteral("mf.normB"));
                QVERIFY(doc->showPlotGroup(c.tag));
                QVERIFY2(doc->plotProblems().isEmpty(), qPrintable(doc->plotProblems().join(QStringLiteral("; "))));
            }
        QCOMPARE(groups, 2);
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY2(json(r).value(QStringLiteral("unknowns")).toInt() > int(doc->solution()->mesh().nodes.size()), qPrintable(text(r)));
    }

    /// A 3D model's physics through the panel: heat, electrostatics,
    /// currents, solid mechanics, magnetic fields, semiconductors and rays
    /// offered on its component (not the plane's alone: quantum wells) - a solid of order 2, its z components shown and
    /// the plane's approximation not; its study's step without the plane's
    /// adaptive refinement, its nonlinear methods Newton's and Picard's.
    void physicsThroughThePanel()
    {
        Multiphysics3DDoc* doc = app->newMultiphysics3DModel();
        const QStringList adds = addsOf(panel()->menuFor(doc->model().component().tag));
        QVERIFY2(adds.contains(QStringLiteral("Heat Transfer in Solids")) && adds.contains(QStringLiteral("Electrostatics"))
                     && adds.contains(QStringLiteral("Electric Currents")) && adds.contains(QStringLiteral("Solid Mechanics"))
                     && adds.contains(QStringLiteral("Magnetic Fields")) && adds.contains(QStringLiteral("Semiconductor"))
                     && adds.contains(QStringLiteral("Geometrical Optics")) && !adds.contains(QStringLiteral("Quantum Wells (Schrödinger)")),
                 qPrintable(adds.join(QStringLiteral(", "))));
        {
            const QString sm = panel()->addNode(doc->model().component().tag, QStringLiteral("solid"));
            QVERIFY(!sm.isEmpty());
            QCOMPARE(doc->model().find(sm)->text(QStringLiteral("order")), QStringLiteral("2"));
            panel()->selectNode(sm);
            QVERIFY(panel()->editorFor(QStringLiteral("model")) == nullptr);
            const QStringList solidFeatures = addsOf(panel()->menuFor(sm));
            QVERIFY2(solidFeatures.contains(QStringLiteral("Prescribed Displacement")) && solidFeatures.contains(QStringLiteral("Boundary Load")),
                     qPrintable(solidFeatures.join(QStringLiteral(", "))));
            const QString disp = panel()->addNode(sm, QStringLiteral("solid/displacement"));
            panel()->selectNode(disp);
            QTRY_VERIFY(panel()->editorFor(QStringLiteral("w0")) != nullptr);
            QVERIFY(panel()->editorFor(QStringLiteral("z")) != nullptr);
            QVERIFY(panel()->removeNode(sm));
            QVERIFY(!doc->model().find(sm));
            // A semiconductor's features in 3D: those 3D takes (impact
            // ionization among them), not the plane's alone (lasing).
            const QString semi = panel()->addNode(doc->model().component().tag, QStringLiteral("semiconductor"));
            QVERIFY(!semi.isEmpty());
            const QStringList semiFeatures = addsOf(panel()->menuFor(semi));
            QVERIFY2(semiFeatures.contains(QStringLiteral("Metal Contact")) && semiFeatures.contains(QStringLiteral("Gate Contact"))
                         && semiFeatures.contains(QStringLiteral("Analytic Doping Model")) && semiFeatures.contains(QStringLiteral("Impact Ionization"))
                         && !semiFeatures.contains(QStringLiteral("Lasing (Cavity Mode)")),
                     qPrintable(semiFeatures.join(QStringLiteral(", "))));
            panel()->selectNode(semi);
            QVERIFY(panel()->editorFor(QStringLiteral("space")) == nullptr);
            QVERIFY(panel()->removeNode(semi));
            // Pressure acoustics in 3D: its boundaries, the one to a solid
            // among them (its solid's tag given), a spherical radiation's
            // centre's z.
            QVERIFY2(adds.contains(QStringLiteral("Pressure Acoustics, Frequency Domain")), qPrintable(adds.join(QStringLiteral(", "))));
            const QString acpr = panel()->addNode(doc->model().component().tag, QStringLiteral("acoustics"));
            QVERIFY(!acpr.isEmpty());
            const QStringList acprFeatures = addsOf(panel()->menuFor(acpr));
            QVERIFY2(acprFeatures.contains(QStringLiteral("Radiation")) && acprFeatures.contains(QStringLiteral("Impedance"))
                         && acprFeatures.contains(QStringLiteral("Normal Velocity")) && acprFeatures.contains(QStringLiteral("Acoustic-Structure Boundary")),
                     qPrintable(acprFeatures.join(QStringLiteral(", "))));
            const QString asb = panel()->addNode(acpr, QStringLiteral("acoustics/structure"));
            QVERIFY(!asb.isEmpty());
            panel()->selectNode(asb);
            QTRY_VERIFY(panel()->editorFor(QStringLiteral("solid")) != nullptr);
            const QString rad = panel()->addNode(acpr, QStringLiteral("acoustics/radiation"));
            QVERIFY(!rad.isEmpty());
            doc->editNode(rad, [](FNode& n) { n.props.insert(QStringLiteral("wave"), QStringLiteral("spherical")); }, QStringLiteral("spherical"));
            panel()->selectNode(rad);
            QTRY_VERIFY(panel()->editorFor(QStringLiteral("cz")) != nullptr);
            QVERIFY(panel()->removeNode(acpr));
        }
        const QString ht = panel()->addNode(doc->model().component().tag, QStringLiteral("heat"));
        QVERIFY(!ht.isEmpty());
        QCOMPARE(doc->model().find(ht)->text(QStringLiteral("order")), QStringLiteral("1"));
        const QStringList features = addsOf(panel()->menuFor(ht));
        QVERIFY2(features.contains(QStringLiteral("Temperature")) && features.contains(QStringLiteral("Heat Flux")), qPrintable(features.join(QStringLiteral(", "))));
        QString step, study;
        for (const FNode& c : doc->model().root.children)
            if (c.type == QLatin1String("study")) {
                study = c.tag;
                for (const FNode& st : c.children) step = st.tag;
            }
        QVERIFY(!step.isEmpty());
        // Its study's steps: at rest, in time, eigenfrequencies and the
        // frequency domain (a semiconductor's small signal), not the plane's
        // others.
        const QStringList steps = addsOf(panel()->menuFor(study));
        QVERIFY2(steps.contains(QStringLiteral("Stationary")) && steps.contains(QStringLiteral("Time Dependent"))
                     && steps.contains(QStringLiteral("Eigenfrequency")) && steps.contains(QStringLiteral("Frequency Domain"))
                     && !steps.contains(QStringLiteral("Mode Analysis")),
                 qPrintable(steps.join(QStringLiteral(", "))));
        const QString inTime = panel()->addNode(study, QStringLiteral("transient"));
        QVERIFY(!inTime.isEmpty());
        panel()->selectNode(inTime);
        QVERIFY(panel()->editorFor(QStringLiteral("times")) != nullptr);
        // (Newton's method in 3D too: a field that reads itself.)
        const QStringList timeMethods = valuesOf(qobject_cast<QComboBox*>(panel()->editorFor(QStringLiteral("nonlinear"))));
        QVERIFY2(timeMethods.contains(QStringLiteral("newton")) && timeMethods.contains(QStringLiteral("picard")), qPrintable(timeMethods.join(QStringLiteral(", "))));
        panel()->selectNode(step);
        QVERIFY(panel()->editorFor(QStringLiteral("solver")) != nullptr);
        QVERIFY(panel()->editorFor(QStringLiteral("adaptive")) == nullptr);
        QVERIFY(panel()->editorFor(QStringLiteral("lightloop")) == nullptr);
        const QStringList methods = valuesOf(qobject_cast<QComboBox*>(panel()->editorFor(QStringLiteral("nonlinear"))));
        QVERIFY2(methods.contains(QStringLiteral("picard")) && methods.contains(QStringLiteral("newton")), qPrintable(methods.join(QStringLiteral(", "))));
        QVERIFY(qobject_cast<QListWidget*>(panel()->editorFor(QStringLiteral("physics"))) != nullptr);
        // A heat model's solid of the user's k: a tensor in the model's
        // axes offered, its zz and (symmetric) xz and yz a 3D model's.
        QString solid;
        for (const FNode& c : doc->model().find(ht)->children)
            if (c.type == QLatin1String("heat/solid")) solid = c.tag;
        doc->editNode(solid, [](FNode& n) { n.props.insert(QStringLiteral("source"), QStringLiteral("user")); }, QStringLiteral("user"));
        panel()->selectNode(solid);
        QCOMPARE(valuesOf(qobject_cast<QComboBox*>(panel()->editorFor(QStringLiteral("anisotropy")))),
                 QStringList({QStringLiteral("isotropic"), QStringLiteral("diagonal"), QStringLiteral("symmetric")}));
        doc->editNode(solid, [](FNode& n) { n.props.insert(QStringLiteral("anisotropy"), QStringLiteral("symmetric")); }, QStringLiteral("tensor"));
        panel()->selectNode(solid);
        QTRY_VERIFY(panel()->editorFor(QStringLiteral("kzz")) != nullptr);
        QVERIFY(panel()->editorFor(QStringLiteral("kxz")) != nullptr && panel()->editorFor(QStringLiteral("kyz")) != nullptr);
    }

    /// A 2D model is not opened as a 3D one, nor a 3D one as a 2D one.
    void eachItsOwn()
    {
        QFile f(path(QStringLiteral("flat.qfem3d")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(Model::blank().toJson());
        f.close();
        {
            misc::ErrorCapture capture;
            QVERIFY(!app->gotoPage(path(QStringLiteral("flat.qfem3d"))));
            QVERIFY2(capture.errors().join(QStringLiteral("\n")).contains(QStringLiteral("2D model")), qPrintable(capture.errors().join(QStringLiteral("\n"))));
        }
        QFile g(path(QStringLiteral("solid.qfem")));
        QVERIFY(g.open(QIODevice::WriteOnly));
        g.write(Model::blank3d().toJson());
        g.close();
        {
            misc::ErrorCapture capture;
            QVERIFY(!app->gotoPage(path(QStringLiteral("solid.qfem"))));
            QVERIFY2(capture.errors().join(QStringLiteral("\n")).contains(QStringLiteral("3D model")), qPrintable(capture.errors().join(QStringLiteral("\n"))));
        }
    }

    /// The toolbar on two rows: what is built, solved and shown above; where
    /// the view looks from, its cut and what it draws of each part below -
    /// narrow enough for a narrow window. The work going on in a third row
    /// under them, as the 2D tab has it: its stage, cut to the room it has,
    /// never widening the window; shown once a job has taken a quarter of a
    /// second, and gone when it ends.
    void theToolbarsTwoRows()
    {
        Multiphysics3DDoc* doc = app->newMultiphysics3DModel();
        QVERIFY(doc);
        auto* first = doc->findChild<QWidget*>(QStringLiteral("multiphysics3dToolbar"));
        auto* second = doc->findChild<QWidget*>(QStringLiteral("multiphysics3dViewBar"));
        QVERIFY(first && second);
        for (const char* name : {"mp3BuildGeometry", "mp3BuildMesh", "mp3Compute", "mp3Show", "mp3Plot", "mp3Time", "mp3Point"}) {
            auto* w = doc->findChild<QWidget*>(QString::fromLatin1(name));
            QVERIFY2(w && first->isAncestorOf(w), name);
        }
        for (const char* name : {"mp3Top", "mp3Front", "mp3Side", "mp3Iso", "mp3Fit", "mp3Clip", "mp3ClipAt", "mp3Visibility", "mp3Pen"}) {
            auto* w = doc->findChild<QWidget*>(QString::fromLatin1(name));
            QVERIFY2(w && second->isAncestorOf(w), name);
        }
        auto* third = doc->findChild<QWidget*>(QStringLiteral("mp3ProgressRow"));
        QVERIFY(third);
        for (const char* name : {"mp3Stage", "mp3Progress", "mp3Cancel"}) {
            auto* w = doc->findChild<QWidget*>(QString::fromLatin1(name));
            QVERIFY2(w && third->isAncestorOf(w) && !second->isAncestorOf(w), name);
        }
        QVERIFY(third->isHidden());
        // Under the first, over the view.
        QTRY_VERIFY(second->isVisible());
        QVERIFY(second->geometry().top() >= first->geometry().bottom());
        QVERIFY(doc->view()->mapTo(doc, QPoint(0, 0)).y() >= second->geometry().bottom());
        // Each row narrower than the one row was, the second narrow.
        QVERIFY2(second->minimumSizeHint().width() < 640, qPrintable(QString::number(second->minimumSizeHint().width())));
        QVERIFY2(first->minimumSizeHint().width() < 900, qPrintable(QString::number(first->minimumSizeHint().width())));
        // The third, shown with a stage longer than any window: under the
        // second, over the view, no wider for it; the stage whole in text().
        auto* stage = doc->findChild<QLabel*>(QStringLiteral("mp3Stage"));
        const QString longStage = QStringLiteral("Solving: ") + QString(400, QLatin1Char('x'));
        stage->setText(longStage);
        const int docWidth = doc->width();
        third->show();
        QTRY_VERIFY(third->isVisible());
        QVERIFY(third->geometry().top() >= second->geometry().bottom());
        QTRY_VERIFY(doc->view()->mapTo(doc, QPoint(0, 0)).y() >= third->geometry().bottom());
        QVERIFY2(third->minimumSizeHint().width() < 640, qPrintable(QString::number(third->minimumSizeHint().width())));
        QCOMPARE(doc->width(), docWidth);
        QCOMPARE(stage->text(), longStage);
        third->hide();
        stage->clear();
        // The Visibility drop-down: Show, Hide, Frame Only, Transparent, Show All.
        QToolButton* vis = doc->visibilityButton();
        QVERIFY(vis && vis->menu());
        QCOMPARE(vis->popupMode(), QToolButton::InstantPopup);
        QStringList items;
        for (QAction* a : vis->menu()->actions())
            if (!a->isSeparator() && a->objectName() != QLatin1String("mp3VisibilityHint")) items << a->text();
        QCOMPARE(items, (QStringList{QStringLiteral("Show"), QStringLiteral("Hide"), QStringLiteral("Frame Only"), QStringLiteral("Transparent"),
                                     QStringLiteral("Show All")}));
        // (No part chosen, none hidden: open still, saying to choose one
        // first - not greyed as if broken.)
        QAction* hint = doc->findChild<QAction*>(QStringLiteral("mp3VisibilityHint"));
        QVERIFY(hint && hint->isVisible() && !hint->isEnabled());
        QVERIFY(vis->isEnabled() && !doc->findChild<QAction*>(QStringLiteral("mp3VisibilityHide"))->isEnabled());
        QVERIFY2(vis->toolTip().startsWith(QStringLiteral("Choose a part first")), qPrintable(vis->toolTip()));
    }

    /// What the view draws of each part: a feature or a material shown,
    /// hidden or its frame alone - from the tree's menu or the view's
    /// drop-down, the two as one; each a step of Undo, kept in the file; the
    /// geometry, the mesh and a solution as they were.
    void hiddenAndFramedParts()
    {
        Multiphysics3DDoc* doc = app->newMultiphysics3DModel();
        const std::optional<Model> wire = Model::fromJson(QJsonDocument(straightWire()).toJson());
        QVERIFY(wire);
        doc->setModel(*wire, QStringLiteral("wire"));
        QVERIFY(doc->waitForIdle());
        QVERIFY2(doc->geometry().ok(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        const Topology3& t = *doc->geometry().topology;
        QString oxide, core, fin, oxideMaterial;
        for (const FNode& g : doc->model().geometry().children) {
            if (g.label == QLatin1String("oxide")) oxide = g.tag;
            if (g.label == QLatin1String("core")) core = g.tag;
            if (g.type == QLatin1String("form union")) fin = g.tag;
        }
        for (const FNode& m : doc->model().materials().children)
            if (m.label == QLatin1String("oxide")) oxideMaterial = m.tag;
        QVERIFY(!oxide.isEmpty() && !core.isEmpty() && !fin.isEmpty() && !oxideMaterial.isEmpty());
        // What may be hidden: a solid's feature, a material - not Form Union,
        // the geometry, the mesh.
        QVERIFY(doc->canHide(oxide) && doc->canHide(core) && doc->canHide(oxideMaterial));
        QVERIFY(!doc->canHide(fin) && !doc->canHide(doc->model().geometry().tag) && !doc->canHide(doc->model().mesh().tag));
        QCOMPARE(doc->visibility(oxide), Multiphysics3DDoc::Visibility::Shown);
        // The core in its cladding: a domain of the core's own.
        auto domainsOf = [&t](const QString& name) {
            QList<int> out;
            for (int d = 0; d < int(t.domains.size()); ++d)
                if (t.domains[std::size_t(d)].owner >= 0 && t.objectNames.at(t.domains[std::size_t(d)].owner) == name) out << d;
            return out;
        };
        const QList<int> cladding = domainsOf(QStringLiteral("oxide")), wireCore = domainsOf(QStringLiteral("core"));
        QVERIFY(!cladding.isEmpty() && wireCore.size() == 1);
        doc->buildMesh();
        QVERIFY(doc->waitForIdle());
        QVERIFY(doc->mesh() && !doc->meshStale());
        doc->showGeometry();
        const auto mesh = doc->mesh();
        const auto topology = doc->geometry().topology;
        const std::size_t allTriangles = doc->view()->scene().triangles.size();
        const std::size_t allLines = doc->view()->scene().lines.size();
        const int steps = doc->undoStack()->count();

        // The tree's menu: Hide and Frame Only after Disable, Show not (it is
        // shown); none on Form Union.
        auto texts = [](QMenu* menu) {
            QStringList out;
            for (QAction* a : menu->actions())
                if (!a->isSeparator() && !a->menu()) out << a->text();
            return out;
        };
        {
            QMenu* menu = panel()->menuFor(oxide);
            const QStringList items = texts(menu);
            QVERIFY2(items.contains(QStringLiteral("Hide")) && items.contains(QStringLiteral("Frame Only")) && !items.contains(QStringLiteral("Show")),
                     qPrintable(items.join(QStringLiteral(", "))));
            QCOMPARE(items.indexOf(QStringLiteral("Hide")), items.indexOf(QStringLiteral("Disable")) + 1);
            QAction* hide = menu->findChild<QAction*>(QStringLiteral("mp3Hide"));
            QVERIFY(hide);
            hide->trigger();
            delete menu;
            QMenu* union_ = panel()->menuFor(fin);
            QVERIFY(!texts(union_).contains(QStringLiteral("Hide")));
            delete union_;
        }
        QCOMPARE(doc->visibility(oxide), Multiphysics3DDoc::Visibility::Hidden);
        QCOMPARE(doc->undoStack()->count(), steps + 1);
        QCOMPARE(doc->undoStack()->undoText(), QStringLiteral("Hide oxide"));
        QVERIFY(doc->model().find(oxide)->enabled);
        // The geometry and the mesh as they were: not built again.
        QVERIFY(!doc->isBusy() && !doc->geometryStale() && !doc->meshStale());
        QCOMPARE(doc->geometry().topology, topology);
        QCOMPARE(doc->mesh(), mesh);
        // The cladding's domains hidden, the core's drawn; no face drawn but
        // the core's.
        std::vector<Multiphysics3DDoc::Visibility> dv = doc->domainVisibilities(t);
        for (int d : cladding) QCOMPARE(dv[std::size_t(d)], Multiphysics3DDoc::Visibility::Hidden);
        QCOMPARE(dv[std::size_t(wireCore.first())], Multiphysics3DDoc::Visibility::Shown);
        const View3D::Scene hidden = doc->view()->scene();   // (a copy: the view's own changes)
        QVERIFY(!hidden.triangles.empty() && hidden.triangles.size() < allTriangles);
        for (const View3D::Triangle& x : hidden.triangles) {
            const Topology3::Face& f = t.faces[std::size_t(x.id)];
            QVERIFY2(f.back == wireCore.first() || f.front == wireCore.first(), qPrintable(QString::number(x.id)));
        }
        QVERIFY(hidden.lines.size() < allLines);
        // Marked in the tree: dimmed, "hidden".
        QTreeWidgetItem* item = itemOf(panel()->tree(), oxide);
        QVERIFY(item);
        QCOMPARE(item->text(1), QStringLiteral("hidden"));
        QCOMPARE(item->foreground(0).color(), QApplication::palette().color(QPalette::Disabled, QPalette::Text));
        QVERIFY(!item->font(0).italic());

        // The view's drop-down, for the node chosen in the tree: as the menu
        // has it.
        panel()->selectNode(oxide);
        QCOMPARE(doc->focus(), oxide);
        QToolButton* vis = doc->visibilityButton();
        auto action = [doc](const char* name) { return doc->findChild<QAction*>(QString::fromLatin1(name)); };
        QVERIFY(vis->isEnabled() && action("mp3VisibilityHide")->isEnabled() && !action("mp3VisibilityHint")->isVisible());
        QVERIFY(action("mp3VisibilityHide")->isChecked() && !action("mp3VisibilityShow")->isChecked());
        action("mp3VisibilityFrame")->trigger();
        QCOMPARE(doc->visibility(oxide), Multiphysics3DDoc::Visibility::Frame);
        QVERIFY(action("mp3VisibilityFrame")->isChecked() && !action("mp3VisibilityHide")->isChecked());
        QTRY_COMPARE(itemOf(panel()->tree(), oxide)->text(1), QStringLiteral("frame only"));
        // Its frame: the cladding's edges drawn, none of its faces.
        const View3D::Scene& framed = doc->view()->scene();
        for (const View3D::Triangle& x : framed.triangles) {
            const Topology3::Face& f = t.faces[std::size_t(x.id)];
            QVERIFY(f.back == wireCore.first() || f.front == wireCore.first());
        }
        QVERIFY(framed.lines.size() > hidden.lines.size());
        QCOMPARE(framed.lines.size(), allLines);
        {
            // (Its menu: Show and Hide, not Frame Only.)
            QMenu* menu = panel()->menuFor(oxide);
            const QStringList items = texts(menu);
            QVERIFY(items.contains(QStringLiteral("Show")) && items.contains(QStringLiteral("Hide")) && !items.contains(QStringLiteral("Frame Only")));
            delete menu;
        }
        // The mesh shown: the core's prisms' faces filled, the cladding's
        // mesh lines alone.
        doc->showMesh();
        for (const View3D::Triangle& x : doc->view()->scene().triangles) {
            const Topology3::Face& f = t.faces[std::size_t(x.id)];
            QVERIFY(f.back == wireCore.first() || f.front == wireCore.first());
        }
        doc->showGeometry();
        // Transparent: the cladding's faces see-through, the core's opaque
        // (a face between them the core's), its edges all drawn; the tree
        // saying so, its menu Show, Hide and Frame Only; the mesh's faces
        // alike; kept in the file.
        action("mp3VisibilityTransparent")->trigger();
        QCOMPARE(doc->visibility(oxide), Multiphysics3DDoc::Visibility::Transparent);
        QVERIFY(action("mp3VisibilityTransparent")->isChecked() && !action("mp3VisibilityFrame")->isChecked());
        QTRY_COMPARE(itemOf(panel()->tree(), oxide)->text(1), QStringLiteral("transparent"));
        auto seeThroughAsCladding = [&](const View3D::Scene& scene) {
            int seeThrough = 0;
            for (const View3D::Triangle& x : scene.triangles) {
                if (x.id < 0) continue;
                const Topology3::Face& f = t.faces[std::size_t(x.id)];
                const bool core = f.back == wireCore.first() || f.front == wireCore.first();
                if (core ? x.opacity != 1 : x.opacity != Multiphysics3DDoc::kTransparentOpacity) return -1;
                seeThrough += x.opacity < 1;
            }
            return seeThrough;
        };
        QVERIFY(seeThroughAsCladding(doc->view()->scene()) > 0);
        QCOMPARE(doc->view()->scene().lines.size(), allLines);
        {
            QMenu* menu = panel()->menuFor(oxide);
            const QStringList items = texts(menu);
            QVERIFY(items.contains(QStringLiteral("Show")) && items.contains(QStringLiteral("Hide")) && items.contains(QStringLiteral("Frame Only"))
                    && !items.contains(QStringLiteral("Transparent")));
            delete menu;
        }
        doc->showMesh();
        QVERIFY(seeThroughAsCladding(doc->view()->scene()) > 0);
        doc->showGeometry();
        {
            const QString seeThroughFile = path(QStringLiteral("transparent_wire.qfem3d"));
            QVERIFY(doc->writeTo(seeThroughFile));
            QFile f(seeThroughFile);
            QVERIFY(f.open(QIODevice::ReadOnly));
            const std::optional<Model> back = Model::fromJson(f.readAll());
            QVERIFY(back && back->find(oxide));
            QCOMPARE(back->find(oxide)->visibility, QStringLiteral("transparent"));
        }
        doc->undo();   // (its frame again, the steps after as they were)
        QCOMPARE(doc->visibility(oxide), Multiphysics3DDoc::Visibility::Frame);

        // Kept in the file; a file without it read as it was.
        const QString file = path(QStringLiteral("hidden_wire.qfem3d"));
        QVERIFY(doc->writeTo(file));
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::ReadOnly));
            const QByteArray bytes = f.readAll();
            QVERIFY(bytes.contains("\"visibility\": \"frame\""));
            const std::optional<Model> back = Model::fromJson(bytes);
            QVERIFY(back && back->find(oxide));
            QCOMPARE(back->find(oxide)->visibility, QStringLiteral("frame"));
            QCOMPARE(back->find(core)->visibility, QString());
            QCOMPARE(back->toJson(), doc->model().toJson());
        }
        QVERIFY(!wire->toJson().contains("visibility"));

        // A material: its domains hidden, the least drawn of it and its
        // feature's.
        QVERIFY(doc->setVisibility(oxideMaterial, Multiphysics3DDoc::Visibility::Hidden));
        dv = doc->domainVisibilities(t);
        for (int d : cladding) QCOMPARE(dv[std::size_t(d)], Multiphysics3DDoc::Visibility::Hidden);
        QCOMPARE(itemOf(panel()->tree(), oxideMaterial)->text(1), QStringLiteral("hidden"));
        QVERIFY(!doc->setVisibility(oxideMaterial, Multiphysics3DDoc::Visibility::Hidden));   // (so already)
        QVERIFY(!doc->setVisibility(fin, Multiphysics3DDoc::Visibility::Hidden));

        // A node that is not a part chosen: the three not offered, Show All
        // still.
        panel()->selectNode(doc->model().mesh().tag);
        QVERIFY(!action("mp3VisibilityShow")->isEnabled() && !action("mp3VisibilityHide")->isEnabled());
        QVERIFY(!action("mp3VisibilityShow")->isChecked() && !action("mp3VisibilityHide")->isChecked());
        QVERIFY(vis->isEnabled() && action("mp3VisibilityShowAll")->isEnabled());

        // Everything hidden: said in the view.
        QVERIFY(doc->setVisibility(core, Multiphysics3DDoc::Visibility::Hidden));
        QVERIFY(doc->view()->scene().triangles.empty());
        QVERIFY(doc->view()->scene().lines.empty());

        // Undo: hidden again, then shown; Show All, one step.
        doc->undo();   // the core shown
        doc->undo();   // the material shown
        QCOMPARE(doc->visibility(core), Multiphysics3DDoc::Visibility::Shown);
        QCOMPARE(doc->visibility(oxideMaterial), Multiphysics3DDoc::Visibility::Shown);
        doc->undo();
        QCOMPARE(doc->visibility(oxide), Multiphysics3DDoc::Visibility::Hidden);
        const int before = doc->undoStack()->index();
        QVERIFY(doc->showAllParts());
        QCOMPARE(doc->undoStack()->index(), before + 1);
        QVERIFY(!doc->anyHidden() && !doc->showAllParts());
        QCOMPARE(doc->view()->scene().triangles.size(), allTriangles);
        QVERIFY(itemOf(panel()->tree(), oxide)->text(1).isEmpty());
        QVERIFY(!doc->isBusy() && !doc->meshStale());
        QCOMPARE(doc->mesh(), mesh);
        // A duplicate drawn, where the first is hidden.
        QVERIFY(doc->setVisibility(core, Multiphysics3DDoc::Visibility::Hidden));
        QVERIFY(panel()->duplicateNode(core));
        const QString copy = panel()->currentTag();
        QVERIFY(copy != core && doc->model().find(copy));
        QCOMPARE(doc->visibility(copy), Multiphysics3DDoc::Visibility::Shown);
        QVERIFY(doc->waitForIdle());

        // A solution: as it was, hidden - not stale -, its faces left out of
        // the view.
        Multiphysics3DDoc* block = app->newMultiphysics3DModel();
        const std::optional<Model> heated = Model::fromJson(QJsonDocument(heatedBlock()).toJson());
        QVERIFY(heated);
        block->setModel(*heated, QStringLiteral("block"));
        block->compute();
        QVERIFY(block->waitForIdle(300000));
        QVERIFY2(block->solution() && !block->solutionStale(), qPrintable(block->messages().join(QStringLiteral("\n"))));
        QCOMPARE(block->show(), Multiphysics3DDoc::Show::Solution);
        QVERIFY(!block->view()->scene().triangles.empty());
        QString blk;
        for (const FNode& g : block->model().geometry().children)
            if (g.label == QLatin1String("blk")) blk = g.tag;
        const auto solved = block->solution();
        QVERIFY(block->setVisibility(blk, Multiphysics3DDoc::Visibility::Frame));
        QVERIFY(!block->solutionStale() && !block->isBusy());
        QCOMPARE(block->solution(), solved);
        QCOMPARE(block->show(), Multiphysics3DDoc::Show::Solution);
        QVERIFY(block->view()->scene().triangles.empty());
        QVERIFY(!block->view()->scene().lines.empty());
    }

    /// The default plots after a solve: a pair a physics, of its first field -
    /// not one a field (a full-wave solve's normE, Ex, Ey and Ez were four
    /// pairs of one name); none where the model
    /// has a 3D Plot Group.
    void defaultPlotsOneAPhysics()
    {
        Model m = Model::blank3d();
        std::vector<qucs_s::fem::Field3> fields;
        for (const char* v : {"normE", "Ex", "Ey", "Ez"}) {
            qucs_s::fem::Field3 f;
            f.tag = QStringLiteral("ewfd");
            f.type = QStringLiteral("ewfd");
            f.variable = QString::fromLatin1(v);
            fields.push_back(f);
        }
        qucs_s::fem::Field3 heat;
        heat.tag = QStringLiteral("ht");
        heat.type = QStringLiteral("heat");
        heat.variable = QStringLiteral("T");
        fields.push_back(heat);
        QVERIFY(Multiphysics3DDoc::addDefaultPlots(m, fields));
        QStringList labels, expressions;
        for (const FNode& g : m.results().children) {
            if (g.type != QLatin1String("plotgroup3d")) continue;
            labels << g.label;
            QCOMPARE(g.children.size(), std::size_t(1));
            expressions << g.children.front().text(QStringLiteral("expression"));
        }
        QCOMPARE(labels.size(), 4);
        QCOMPARE(QSet<QString>(labels.begin(), labels.end()).size(), 4);
        QCOMPARE(expressions, (QStringList{"ewfd.normE", "ewfd.normE", "ht.T", "ht.T"}));
        QVERIFY(!Multiphysics3DDoc::addDefaultPlots(m, fields));
    }

    /// A 2.5D solve computed in the tab: the summary as it finishes says
    /// each fed port's row and the power out of it, as an eigenmode
    /// expansion's. (The 2.5D solver kept no balance, and the summary read
    /// past its empty list: the app crashed as the solve finished.)
    void aWave25SolveSaysItsBalance()
    {
        Multiphysics3DDoc* doc = app->newMultiphysics3DModel();
        const std::optional<Model> m = Model::fromJson(QJsonDocument(wire25()).toJson());
        QVERIFY(m);
        doc->setModel(*m, QStringLiteral("wire25"));
        doc->compute();
        QVERIFY(doc->waitForIdle(300000));
        const QString said = doc->messages().join(QLatin1Char('\n'));
        QVERIFY2(doc->solution() && !doc->solutionStale(), qPrintable(said));
        const auto sol = doc->solution();
        QCOMPARE(int(sol->optics.size()), 1);
        const Solution3::Optics& o = sol->optics.front();
        QCOMPARE(int(o.results.size()), 2);
        for (const EmeResult& r : o.results) {
            QCOMPARE(int(r.balance.size()), 2);
            QVERIFY(std::abs(r.balance[0] - 1) < 2e-3 && std::abs(r.balance[1] - 1) < 2e-3);
        }
        const EmeResult& last = o.results.back();
        QVERIFY2(said.contains(QStringLiteral("At λ = 1.6 µm, the last of 2 wavelengths:")), qPrintable(said));
        for (int j = 0; j < 2; ++j) {
            const QString out = QStringLiteral("; out %1 %").arg(formatNumber(100 * last.balance[std::size_t(j)], 5));
            const QRegularExpression row(QStringLiteral("\n  fed %1: S1%1 [^\n]* dB, S2%1 [^\n]* dB").arg(j + 1) + QRegularExpression::escape(out) + QStringLiteral("\n"));
            QVERIFY2(row.match(said).hasMatch(), qPrintable(said));
        }
    }

    /// The summary's optics rows where a solver gives no balance: the row
    /// without its power out - not read past the end of an empty list.
    void opticsSummaryWithoutABalance()
    {
        Solution3::Optics o;
        o.physics = QStringLiteral("ewv");
        for (int k = 0; k < 2; ++k) {
            EmePort p;
            p.name = QString::number(k + 1);
            p.excite = k == 0;
            o.device.ports.push_back(p);
        }
        EmeResult r;
        r.frequency = 299792458.0 / 1.55e-6;
        for (int k = 0; k < 2; ++k) r.portModes.push_back({k, QStringLiteral("TE0"), {2.4, 0}, 1});
        r.S = Eigen::MatrixXcd::Zero(2, 2);
        r.S(0, 0) = 0.1;
        r.S(1, 0) = 0.9;
        o.results.push_back(r);
        const QStringList none = Multiphysics3DDoc::opticsSummary(o);
        QCOMPARE(none.size(), 2);
        QVERIFY2(none.front().startsWith(QStringLiteral("ewv, its S-parameter ports - 1: port 1 TE0 (neff 2.4); 2: port 2 TE0")), qPrintable(none.front()));
        QCOMPARE(none.back(), QStringLiteral("  fed 1: S11 -20 dB, S21 -0.9151 dB"));
        o.results.back().balance = {0.82, 0};
        const QStringList given = Multiphysics3DDoc::opticsSummary(o);
        QCOMPARE(given.size(), 2);
        QCOMPARE(given.back(), QStringLiteral("  fed 1: S11 -20 dB, S21 -0.9151 dB; out 82 %"));
        QVERIFY(Multiphysics3DDoc::opticsSummary(Solution3::Optics()).isEmpty());
    }

    /// A 2.5D solve's default plots: |E| on the boundaries, a slice across
    /// x, and its field in the plan - across z at the height its solve gave
    /// (where its reference slab mode is largest), else through the middle.
    void wave25DefaultPlots()
    {
        for (bool known : {true, false}) {
            Model m = Model::blank3d();
            qucs_s::fem::Field3 f;
            f.tag = QStringLiteral("ewv");
            f.type = QStringLiteral("waves25");
            f.variable = QStringLiteral("normE");
            std::map<QString, double> heights;
            if (known) heights[QStringLiteral("ewv")] = 0.11;
            QVERIFY(Multiphysics3DDoc::addDefaultPlots(m, {f}, heights));
            const FNode* plan = nullptr;
            int groups = 0;
            for (const FNode& g : m.results().children)
                if (g.type == QLatin1String("plotgroup3d")) {
                    ++groups;
                    if (g.label.contains(QLatin1String("in the plan"))) plan = &g;
                }
            QCOMPARE(groups, 3);
            QVERIFY(plan && plan->children.size() == 1);
            const FNode& slice = plan->children.front();
            QCOMPARE(slice.type, QStringLiteral("slice"));
            QCOMPARE(slice.text(QStringLiteral("plane")), QStringLiteral("z"));
            QCOMPARE(slice.text(QStringLiteral("expression")), QStringLiteral("ewv.normE"));
            QCOMPARE(slice.text(QStringLiteral("entry")), known ? QStringLiteral("values") : QStringLiteral("count"));
            if (known) QCOMPARE(slice.text(QStringLiteral("at")), QStringLiteral("0.11"));
        }
    }

    /// Pressure acoustics' default plots: its pressure, then its sound
    /// pressure level, each on its boundaries and a slice across x - a field
    /// not solved in a frequency domain at no phase of its own.
    void acousticsDefaultPlots()
    {
        Model m = Model::blank3d();
        qucs_s::fem::Field3 acpr;
        acpr.tag = QStringLiteral("acpr");
        acpr.type = QStringLiteral("acoustics");
        acpr.variable = QStringLiteral("p");
        QVERIFY(Multiphysics3DDoc::addDefaultPlots(m, {acpr}));
        QStringList labels, kinds;
        for (const FNode& g : m.results().children) {
            if (g.type != QLatin1String("plotgroup3d")) continue;
            labels << g.label;
            QVERIFY(g.text(QStringLiteral("phasemode")) != QLatin1String("largest"));
            for (const FNode& p : g.children) kinds << p.type + QLatin1Char(':') + p.text(QStringLiteral("expression"));
        }
        QCOMPARE(labels, (QStringList{"Acoustic Pressure (acpr)", "Sound Pressure Level (acpr)"}));
        QCOMPARE(kinds, (QStringList{"surface:acpr.p", "slice:acpr.p", "surface:acpr.Lp", "slice:acpr.Lp"}));
    }

    /// A fluid's harmonic response through the tools (a duct 100 x 20 x 20 mm,
    /// a loss factor of 0.01, pushed at its left, its right end hard, at
    /// 1 kHz): its plot box offering its pressure's variables; its pressure's
    /// default group drawn where it is largest over a cycle, the legend
    /// saying the phase, its level's at none; the fluid's own phase reaching
    /// a group - its pressure nearly a quarter cycle from its push, small at
    /// φ = 0 -; animated through its cycle.
    void aFluidsHarmonicPlots()
    {
        Model m = Model::blank3d();
        m.component().props.insert(QStringLiteral("unit"), QStringLiteral("mm"));
        FNode box = m.make(QStringLiteral("box"));
        box.label = QStringLiteral("duct");
        box.props.insert(QStringLiteral("position"), QJsonArray{QStringLiteral("0"), QStringLiteral("0")});
        box.props.insert(QStringLiteral("size"), QJsonArray{QStringLiteral("100"), QStringLiteral("20")});
        box.props.insert(QStringLiteral("z"), QStringLiteral("0"));
        box.props.insert(QStringLiteral("height"), QStringLiteral("20"));
        m.add(m.geometry().tag, box);
        FNode fluid = m.make(QStringLiteral("acoustics"));
        fluid.props.insert(QStringLiteral("order"), QStringLiteral("1"));
        const QString ac = fluid.tag;
        QVERIFY(m.add(m.component().tag, fluid));
        for (FNode& c : m.find(ac)->children)
            if (c.type == QLatin1String("acoustics/model")) {
                c.props.insert(QStringLiteral("source"), QStringLiteral("user"));
                c.props.insert(QStringLiteral("rho"), QStringLiteral("1.204[kg/m^3]"));
                c.props.insert(QStringLiteral("cs"), QStringLiteral("343.2[m/s]"));
                c.props.insert(QStringLiteral("eta"), QStringLiteral("0.01"));
            }
        FNode push = m.make(QStringLiteral("acoustics/velocity"));
        push.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("of"), QJsonArray{QStringLiteral("duct")}}, {QStringLiteral("side"), QStringLiteral("left")}});
        push.props.insert(QStringLiteral("vn"), QStringLiteral("1[mm/s]"));
        QVERIFY(m.add(ac, push));
        m.mesh().props.insert(QStringLiteral("custom"), true);
        m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("10"));
        for (FNode& st : m.root.children)
            if (st.type == QLatin1String("study")) {
                for (FNode& step : st.children) step.enabled = false;
                FNode fr = m.make(QStringLiteral("frequency"));
                fr.props.insert(QStringLiteral("frequencies"), QStringLiteral("1[kHz]"));
                st.children.push_back(fr);
            }
        const QString file = path(QStringLiteral("duct3dharmonic.qfem3d"));
        QFile::remove(file);
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", QJsonDocument::fromJson(m.toJson()).object()}, {"path", "duct3dharmonic"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        Multiphysics3DDoc* doc = front();
        QVERIFY(doc);
        QTRY_VERIFY(doc->solution() && !doc->solutionStale());
        auto* plot = doc->findChild<QComboBox*>(QStringLiteral("mp3Plot"));
        QVERIFY(plot);
        QStringList offered;
        for (int i = 0; i < plot->count(); ++i) offered << plot->itemText(i);
        const QString p = ac + QLatin1Char('.');
        QCOMPARE(offered, (QStringList{p + "p", p + "pabs", p + "Lp", p + "p_im", p + "vabs", p + "normI"}));
        QString pressure, level;
        for (const FNode& c : doc->model().results().children) {
            if (c.type != QLatin1String("plotgroup3d")) continue;
            if (c.name() == QStringLiteral("Acoustic Pressure (%1)").arg(ac)) pressure = c.tag;
            if (c.name() == QStringLiteral("Sound Pressure Level (%1)").arg(ac)) level = c.tag;
            QCOMPARE(c.text(QStringLiteral("phasemode")) == QLatin1String("largest"), c.name().startsWith(QLatin1String("Acoustic Pressure")));
        }
        QVERIFY(!pressure.isEmpty() && !level.isEmpty());
        QVERIFY(doc->showPlotGroup(pressure));
        QVERIFY2(doc->view()->legend().title.contains(QStringLiteral("at φ")), qPrintable(doc->view()->legend().title));
        // (At φ = 0 its pressure's loss factor's share; where it is largest
        // all of it.)
        Model mm = doc->model();
        FNode g = mm.make(QStringLiteral("plotgroup3d"));
        g.props.insert(QStringLiteral("phasemode"), QStringLiteral("fixed"));
        g.props.insert(QStringLiteral("phase"), QStringLiteral("0"));
        const FNode* added = mm.add(mm.results().tag, g);
        QVERIFY(added);
        const QString tag = added->tag;
        FNode surface = mm.make(QStringLiteral("surface"));
        surface.props.insert(QStringLiteral("expression"), p + QStringLiteral("p"));
        QVERIFY(mm.add(tag, surface));
        QVERIFY(doc->setModel(mm, QStringLiteral("p at 0°")));
        QVERIFY(doc->showPlotGroup(tag));
        const double atNought = std::max(std::abs(doc->plotRange().first), std::abs(doc->plotRange().second));
        mm = doc->model();
        mm.find(tag)->props.insert(QStringLiteral("phasemode"), QStringLiteral("largest"));
        QVERIFY(doc->setModel(mm, QStringLiteral("p where it is largest")));
        QVERIFY(doc->showPlotGroup(tag));
        const double most = std::max(std::abs(doc->plotRange().first), std::abs(doc->plotRange().second));
        QVERIFY2(most > 10 * atNought && most > 0, qPrintable(QStringLiteral("%1 at 0°, %2 where it is largest").arg(atNought).arg(most)));
        QCOMPARE(doc->animationKind(), Multiphysics3DDoc::Animation::Phase);
        QCOMPARE(doc->animationFrames(), 24);
        QVERIFY(doc->showAnimationFrame(6));
        QVERIFY2(doc->view()->legend().title.contains(QStringLiteral("at φ = 90°")), qPrintable(doc->view()->legend().title));
        doc->endAnimation();
    }

    /// A laminar flow's default plots: its speed on a slice with streamlines
    /// of its velocity, its pressure on its boundaries.
    void aFlowsDefaultPlots()
    {
        Model m = Model::blank3d();
        qucs_s::fem::Field3 flow;
        flow.tag = QStringLiteral("spf");
        flow.type = QStringLiteral("flow");
        flow.variable = QStringLiteral("u");
        flow.components = {QStringLiteral("u"), QStringLiteral("v"), QStringLiteral("w"), QStringLiteral("p")};
        QVERIFY(Multiphysics3DDoc::addDefaultPlots(m, {flow}));
        QStringList labels, kinds;
        for (const FNode& g : m.results().children) {
            if (g.type != QLatin1String("plotgroup3d")) continue;
            labels << g.label;
            for (const FNode& p : g.children)
                kinds << p.type + QLatin1Char(':')
                             + (p.type == QLatin1String("streamline") ? p.text(QStringLiteral("x")) + QLatin1Char(',') + p.text(QStringLiteral("y")) + QLatin1Char(',')
                                                                            + p.text(QStringLiteral("z"))
                                                                      : p.text(QStringLiteral("expression")));
        }
        QCOMPARE(labels, (QStringList{"Velocity (spf)", "Pressure (spf)"}));
        QCOMPARE(kinds, (QStringList{"slice:spf.U", "streamline:spf.u,spf.v,spf.w", "surface:spf.p"}));
    }

    /// Geometrical optics' default plots: its rays; where the media absorbed
    /// some, that power's density with the rays over it - not where none did.
    void raysDefaultPlots()
    {
        for (int absorbing = 0; absorbing < 2; ++absorbing) {
            Model m = Model::blank3d();
            qucs_s::fem::Field3 rays;
            rays.tag = QStringLiteral("gop");
            rays.type = QStringLiteral("rays");
            rays.variable = QStringLiteral("Q");
            rays.values = {0, absorbing ? 2.0 : 0.0, 0};
            QVERIFY(Multiphysics3DDoc::addDefaultPlots(m, {rays}));
            QStringList labels, kinds;
            for (const FNode& g : m.results().children) {
                if (g.type != QLatin1String("plotgroup3d")) continue;
                labels << g.label;
                for (const FNode& p : g.children)
                    kinds << p.type + QLatin1Char(':')
                                 + (p.type == QLatin1String("rayplot") ? p.text(QStringLiteral("physics")) + QLatin1Char(',') + p.text(QStringLiteral("by"))
                                                                       : p.text(QStringLiteral("expression")));
            }
            if (!absorbing) {
                QCOMPARE(labels, (QStringList{"Ray Trajectories (gop)"}));
                QCOMPARE(kinds, (QStringList{"rayplot:gop,wavelength"}));
            } else {
                QCOMPARE(labels, (QStringList{"Ray Trajectories (gop)", "Absorbed Power (gop)"}));
                QCOMPARE(kinds, (QStringList{"rayplot:gop,wavelength", "surface:gop.Q", "rayplot:gop,single"}));
            }
        }
    }

    /// Rays traced in a 3D model through the tools (a beam at two wavelengths
    /// through an absorbing glass block): its default groups; its rays drawn
    /// as lines two pixels wide, each wavelength its colour, along the beam;
    /// by power, a legend of its own; the absorbed power's surface under
    /// them.
    void raysTracedAndDrawn()
    {
        Model m = Model::blank3d();
        m.component().props.insert(QStringLiteral("unit"), QStringLiteral("mm"));
        auto box = [&m](const QString& label, double x0, double x1) {
            FNode b = m.make(QStringLiteral("box"));
            b.label = label;
            b.props.insert(QStringLiteral("position"), QJsonArray{QString::number(x0), QStringLiteral("-5")});
            b.props.insert(QStringLiteral("size"), QJsonArray{QString::number(x1 - x0), QStringLiteral("10")});
            b.props.insert(QStringLiteral("z"), QStringLiteral("-5"));
            b.props.insert(QStringLiteral("height"), QStringLiteral("10"));
            m.add(m.geometry().tag, b);
        };
        box(QStringLiteral("air"), 0, 20);
        box(QStringLiteral("block"), 8, 12);
        FNode air = m.make(QStringLiteral("material"));
        air.props.insert(QStringLiteral("n"), QStringLiteral("1"));
        air.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("objects"), QJsonArray{QStringLiteral("air")}}});
        m.add(m.materials().tag, air);
        FNode rays = m.make(QStringLiteral("rays"));
        const QString gop = rays.tag;
        QVERIFY(m.add(m.component().tag, rays));
        FNode medium = m.make(QStringLiteral("rays/medium"));
        medium.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("objects"), QJsonArray{QStringLiteral("block")}}});
        medium.props.insert(QStringLiteral("source"), QStringLiteral("user"));
        medium.props.insert(QStringLiteral("n"), QStringLiteral("1.5"));
        medium.props.insert(QStringLiteral("kappa"), QStringLiteral("1e-5"));
        QVERIFY(m.add(gop, medium));
        FNode beam = m.make(QStringLiteral("rays/beam"));
        beam.props.insert(QStringLiteral("origin"), QStringLiteral("1, 0, 0"));
        beam.props.insert(QStringLiteral("direction"), QStringLiteral("1, 0, 0.2"));
        beam.props.insert(QStringLiteral("radius"), QStringLiteral("2[mm]"));
        beam.props.insert(QStringLiteral("count"), 7);
        beam.props.insert(QStringLiteral("lambda0"), QStringLiteral("450[nm], 650[nm]"));
        QVERIFY(m.add(gop, beam));
        m.mesh().props.insert(QStringLiteral("custom"), true);
        m.mesh().props.insert(QStringLiteral("hmax"), QStringLiteral("3"));
        const QString file = path(QStringLiteral("rays3d.qfem3d"));
        QFile::remove(file);
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", QJsonDocument::fromJson(m.toJson()).object()}, {"path", "rays3d"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        r = call(QStringLiteral("fem_solve"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        Multiphysics3DDoc* doc = front();
        QVERIFY(doc);
        QTRY_VERIFY(doc->solution() && !doc->solutionStale());
        QString trajectories, absorbed;
        for (const FNode& c : doc->model().results().children) {
            if (c.type != QLatin1String("plotgroup3d")) continue;
            if (c.name() == QStringLiteral("Ray Trajectories (%1)").arg(gop)) trajectories = c.tag;
            if (c.name() == QStringLiteral("Absorbed Power (%1)").arg(gop)) absorbed = c.tag;
        }
        QVERIFY(!trajectories.isEmpty() && !absorbed.isEmpty());
        QVERIFY(doc->showPlotGroup(trajectories));
        QVERIFY2(doc->plotProblems().isEmpty(), qPrintable(doc->plotProblems().join(QStringLiteral("; "))));
        auto rayLines = [doc] {
            std::vector<View3D::Line> out;
            for (const View3D::Line& l : doc->view()->scene().lines)
                if (l.width == 2 && l.id < 0) out.push_back(l);
            return out;
        };
        QSet<QRgb> colours;
        double reach = 0;
        for (const View3D::Line& l : rayLines()) {
            colours.insert(l.color.rgb());
            reach = std::max({reach, l.a.x, l.b.x});
        }
        // (Each of the 14 rays at least three pieces: to the block, through
        // it, beyond; each wavelength its colour; to the far face.)
        QVERIFY2(rayLines().size() >= 42 && colours.size() == 2, qPrintable(QStringLiteral("%1 pieces, %2 colours").arg(rayLines().size()).arg(colours.size())));
        QVERIFY2(std::abs(reach - 20) < 1e-9, qPrintable(QString::number(reach)));
        QVERIFY(!doc->view()->legend().shown);
        if (qEnvironmentVariableIsSet("QUCS_MP3_PICTURES"))   // (a picture to look at)
            QVERIFY(doc->view()->picture(2).save(QDir(qEnvironmentVariable("QUCS_MP3_PICTURES")).filePath(QStringLiteral("rays.png"))));
        // By power: its own legend.
        Model byPower = doc->model();
        for (FNode& p : byPower.find(trajectories)->children)
            if (p.type == QLatin1String("rayplot")) p.props.insert(QStringLiteral("by"), QStringLiteral("power"));
        QVERIFY(doc->setModel(byPower, QStringLiteral("rays by power")));
        QVERIFY(doc->showPlotGroup(trajectories));
        QVERIFY2(doc->view()->legend().shown && doc->view()->legend().title == QStringLiteral("power (W)"), qPrintable(doc->view()->legend().title));
        // The absorbed power's group: its surface coloured, the rays white over
        // it, the surface's legend.
        QVERIFY(doc->showPlotGroup(absorbed));
        QVERIFY2(doc->plotProblems().isEmpty(), qPrintable(doc->plotProblems().join(QStringLiteral("; "))));
        QSet<QRgb> over;
        for (const View3D::Line& l : rayLines()) over.insert(l.color.rgb());
        QCOMPARE(over, (QSet<QRgb>{QColor(Qt::white).rgb()}));
        QVERIFY2(doc->view()->legend().shown && doc->view()->legend().title.startsWith(gop + QStringLiteral(".Q")), qPrintable(doc->view()->legend().title));
    }

    /// A part's visibility by the tools - fem_edit set 'visibility', fem_describe
    /// giving it, undo_history naming the step, undo 'to' it - and a part
    /// chosen lighting what it owns, never what is hidden or framed.
    void visibilityByTheToolsAndTheHighlight()
    {
        const QString file = path(QStringLiteral("visible_wire.qfem3d"));
        QFile::remove(file);
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", straightWire()}, {"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        Multiphysics3DDoc* doc = front();
        QVERIFY(doc && doc->waitForIdle());
        QVERIFY2(doc->geometry().ok(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        const Topology3& t = *doc->geometry().topology;
        QString oxide, core, fin;
        for (const FNode& g : doc->model().geometry().children) {
            if (g.label == QLatin1String("oxide")) oxide = g.tag;
            if (g.label == QLatin1String("core")) core = g.tag;
            if (g.type == QLatin1String("form union")) fin = g.tag;
        }
        QVERIFY(!oxide.isEmpty() && !core.isEmpty() && !fin.isEmpty());
        int wireCore = -1;
        QList<int> cladding;
        for (int d = 0; d < int(t.domains.size()); ++d) {
            const int owner = t.domains[std::size_t(d)].owner;
            if (owner >= 0 && t.objectNames.at(owner) == QLatin1String("core")) wireCore = d;
            else if (owner >= 0 && t.objectNames.at(owner) == QLatin1String("oxide")) cladding << d;
        }
        QVERIFY(wireCore >= 0 && !cladding.isEmpty());
        // (The core's ends on the oxide's: faces of the core alone, the
        // outside beyond them.)
        auto coreAlone = [&](int f) {
            const Topology3::Face& face = t.faces[std::size_t(f)];
            return (face.back == wireCore && face.front < 0) || (face.front == wireCore && face.back < 0);
        };
        bool anyEnd = false;
        for (int f = 0; f < int(t.faces.size()); ++f) anyEnd = anyEnd || coreAlone(f);
        QVERIFY(anyEnd);
        const QColor highlight(31, 111, 235);

        // The oxide chosen: its cladding lit, not the core in it - its ends
        // not drawn, every face drawn lit and one of the cladding's.
        doc->showGeometry();
        panel()->selectNode(oxide);
        const QVector<int> lit = doc->highlighted();
        QCOMPARE(QSet<int>(lit.begin(), lit.end()), QSet<int>(cladding.begin(), cladding.end()));
        QVERIFY(!doc->view()->scene().triangles.empty());
        for (const View3D::Triangle& x : doc->view()->scene().triangles) {
            QVERIFY2(!coreAlone(x.id), qPrintable(QString::number(x.id)));
            QCOMPARE(x.color, highlight);
        }
        // The core chosen: its own domain.
        panel()->selectNode(core);
        QCOMPARE(doc->highlighted(), QVector<int>{wireCore});

        // fem_edit: the oxide hidden, one step named as the tree's Hide; the
        // geometry not built again.
        const auto topology = doc->geometry().topology;
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", oxide}, {"visibility", "hidden"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(doc->visibility(oxide), Multiphysics3DDoc::Visibility::Hidden);
        QCOMPARE(doc->undoStack()->undoText(), QStringLiteral("Hide oxide"));
        QCOMPARE(json(r).value(QStringLiteral("set")).toObject().value(QStringLiteral("visibility")).toString(), QStringLiteral("hidden"));
        QVERIFY(!doc->geometryStale() && !doc->isBusy());
        QCOMPARE(doc->geometry().topology, topology);
        QVERIFY2(!text(r).contains(QStringLiteral("being built again")), qPrintable(text(r)));
        // Chosen and hidden: nothing of it lit - not the core's faces on it.
        panel()->selectNode(oxide);
        QVERIFY(doc->view()->scene().triangles.empty());
        for (const View3D::Line& l : doc->view()->scene().lines) QVERIFY(l.color != highlight);
        // Its frame, given among its props (where it was looked for first):
        // its edges drawn lit, no face.
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", oxide}, {"props", QJsonObject{{"visibility", "frame"}}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(doc->visibility(oxide), Multiphysics3DDoc::Visibility::Frame);
        QCOMPARE(doc->undoStack()->undoText(), QStringLiteral("Frame Only oxide"));
        QVERIFY(doc->view()->scene().triangles.empty());
        int litLines = 0;
        for (const View3D::Line& l : doc->view()->scene().lines) litLines += l.color == highlight;
        QVERIFY(litLines > 0);
        // The mesh's view alike: the cladding's mesh lines, none filled.
        doc->buildMesh();
        QVERIFY(doc->waitForIdle());
        doc->showMesh();
        QVERIFY(doc->view()->scene().triangles.empty());
        QVERIFY(!doc->view()->scene().lines.empty());
        doc->showGeometry();
        // Refused: a value it has not, Form Union, a 2D model's node.
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", oxide}, {"visibility", "ghost"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("shown, hidden, frame")) && text(r).contains(QStringLiteral("transparent")),
                 qPrintable(text(r)));
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", fin}, {"visibility", "hidden"}});
        QVERIFY2(failed(r) && text(r).contains(QStringLiteral("Form Union not")), qPrintable(text(r)));
        QCOMPARE(doc->undoStack()->undoText(), QStringLiteral("Frame Only oxide"));
        // fem_describe: the oxide's, the core's not.
        r = call(QStringLiteral("fem_describe"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY2(text(r).count(QStringLiteral("\"visibility\"")) == 1, qPrintable(text(r)));
        {
            QHash<QString, QString> shownAs;
            const std::function<void(const QJsonObject&)> walk = [&](const QJsonObject& n) {
                if (n.contains(QStringLiteral("visibility"))) shownAs.insert(n.value(QStringLiteral("tag")).toString(), n.value(QStringLiteral("visibility")).toString());
                for (const QJsonValue& c : n.value(QStringLiteral("children")).toArray()) walk(c.toObject());
            };
            walk(json(r).value(QStringLiteral("tree")).toObject());
            QCOMPARE(shownAs, (QHash<QString, QString>{{oxide, QStringLiteral("frame")}}));
        }

        // undo_history: the steps by their names; undo 'to' one of them.
        r = call(QStringLiteral("undo_history"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const QJsonArray steps = json(r).value(QStringLiteral("steps")).toArray();
        QVERIFY(steps.size() >= 2);
        QCOMPARE(steps.at(steps.size() - 1).toObject().value(QStringLiteral("change")).toString(), QStringLiteral("Frame Only oxide"));
        QCOMPARE(steps.at(steps.size() - 2).toObject().value(QStringLiteral("change")).toString(), QStringLiteral("Hide oxide"));
        const int hideStep = steps.at(steps.size() - 2).toObject().value(QStringLiteral("step")).toInt();
        QCOMPARE(json(r).value(QStringLiteral("at")).toInt(), hideStep + 1);
        r = call(QStringLiteral("undo"), {{"path", file}, {"to", hideStep - 1}});
        QVERIFY2(!failed(r) && text(r).contains(QStringLiteral("Frame Only oxide")) && text(r).contains(QStringLiteral("Hide oxide")), qPrintable(text(r)));
        QCOMPARE(doc->visibility(oxide), Multiphysics3DDoc::Visibility::Shown);
        r = call(QStringLiteral("redo"), {{"path", file}, {"to", hideStep}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(doc->visibility(oxide), Multiphysics3DDoc::Visibility::Hidden);
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", oxide}, {"visibility", "shown"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(doc->undoStack()->undoText(), QStringLiteral("Show oxide"));
        QVERIFY(!doc->anyHidden());
        // See-through: one step named as the tree's Transparent; its faces'
        // opacity the view's; fem_describe giving it.
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", oxide}, {"visibility", "transparent"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(doc->visibility(oxide), Multiphysics3DDoc::Visibility::Transparent);
        QCOMPARE(doc->undoStack()->undoText(), QStringLiteral("Transparent oxide"));
        panel()->selectNode(doc->model().mesh().tag);   // (no part chosen: all drawn, none lit)
        int seeThrough = 0;
        for (const View3D::Triangle& x : doc->view()->scene().triangles) seeThrough += x.opacity < 1;
        QVERIFY(seeThrough > 0);
        // A face between the core and the cladding opaque, in the core's
        // colour; the cladding's own faces see-through, in the cladding's.
        int between = 0;
        for (const View3D::Triangle& x : doc->view()->scene().triangles) {
            if (x.id < 0) continue;
            const Topology3::Face& f = t.faces[std::size_t(x.id)];
            if (f.back == wireCore || f.front == wireCore) {
                QCOMPARE(x.opacity, 1.0f);
                QCOMPARE(x.color, Multiphysics3DDoc::domainColor(wireCore));
                between += cladding.contains(f.back) || cladding.contains(f.front);
            } else {
                QCOMPARE(x.opacity, Multiphysics3DDoc::kTransparentOpacity);
                QCOMPARE(x.color, Multiphysics3DDoc::domainColor(cladding.contains(f.back) ? f.back : f.front));
            }
        }
        QVERIFY(between > 0);
        // Chosen, see-through: each face with the cladding on either side
        // lit and drawn, those it owns alone still see-through.
        panel()->selectNode(oxide);
        int litSeeThrough = 0;
        QSet<int> litFaces, claddingFaces;
        for (const View3D::Triangle& x : doc->view()->scene().triangles) {
            litSeeThrough += x.color == highlight && x.opacity < 1;
            if (x.id >= 0 && x.color == highlight) litFaces.insert(x.id);
        }
        for (int f = 0; f < int(t.faces.size()); ++f)
            if (cladding.contains(t.faces[std::size_t(f)].back) || cladding.contains(t.faces[std::size_t(f)].front)) claddingFaces.insert(f);
        QVERIFY(litSeeThrough > 0);
        QCOMPARE(litFaces, claddingFaces);
        r = call(QStringLiteral("fem_describe"), {{"path", file}});
        QVERIFY2(!failed(r) && text(r).contains(QStringLiteral("\"transparent\"")), qPrintable(text(r)));
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "set"}, {"tag", oxide}, {"visibility", "shown"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        // A part added hidden.
        r = call(QStringLiteral("fem_edit"), {{"path", file}, {"action", "add"}, {"parent", "geometry"}, {"type", "box"}, {"label", "spare"}, {"index", 0}, {"visibility", "hidden"}});
        QVERIFY2(!failed(r) && json(r).value(QStringLiteral("added")).toObject().value(QStringLiteral("visibility")).toString() == QLatin1String("hidden"),
                 qPrintable(text(r)));
        QVERIFY(doc->waitForIdle());
    }

    // A 3D model's domains in their own colours, as a 2D model's: a box's, a
    // material's (an object's first), an Extrude's for its sketch's solids
    // (a shape's own over it); a chosen domain keeping its colour, its edges
    // lit; the settings' row and the tree's menu, a step of Undo each; and how
    // it is drawn alone - nothing built or meshed again.
    void domainsInTheirOwnColors()
    {
        Model m = Model::blank3d();
        m.component().props.insert(QStringLiteral("unit"), QStringLiteral("mm"));
        auto box = [&m](const QString& label, const QString& x) {
            FNode b = m.make(QStringLiteral("box"));
            b.label = label;
            b.props.insert(QStringLiteral("position"), QJsonArray{x, QStringLiteral("0")});
            b.props.insert(QStringLiteral("size"), QJsonArray{QStringLiteral("1"), QStringLiteral("1")});
            b.props.insert(QStringLiteral("z"), QStringLiteral("0"));
            b.props.insert(QStringLiteral("height"), QStringLiteral("1"));
            m.add(m.geometry().tag, b);
        };
        box(QStringLiteral("a"), QStringLiteral("0"));
        box(QStringLiteral("b"), QStringLiteral("2"));
        box(QStringLiteral("c"), QStringLiteral("3"));   // (against b: a face between them)
        // An Extrude of one rectangle, its solid named as the rectangle is.
        FNode ext = m.make(QStringLiteral("extrude"));
        ext.label = QStringLiteral("e");
        ext.props.insert(QStringLiteral("z"), QStringLiteral("0"));
        ext.props.insert(QStringLiteral("height"), QStringLiteral("1"));
        const QString extTag = ext.tag;
        m.add(m.geometry().tag, ext);
        FNode sketch = m.make(QStringLiteral("rectangle"));
        sketch.label = QStringLiteral("s");
        sketch.props.insert(QStringLiteral("position"), QJsonArray{QStringLiteral("6"), QStringLiteral("0")});
        const QString sketchTag = sketch.tag;
        m.add(extTag, sketch);
        FNode mat = m.make(QStringLiteral("material"));
        mat.label = QStringLiteral("glass");
        mat.props.insert(QStringLiteral("selection"), QJsonObject{{QStringLiteral("objects"), QJsonArray{QStringLiteral("b"), QStringLiteral("c")}}});
        const QString glass = mat.tag;
        m.add(m.materials().tag, mat);
        const QString file = QDir(QucsSettings.qucsWorkspaceDir.absolutePath()).filePath(QStringLiteral("colors3d.qfem3d"));
        QJsonObject r = call(QStringLiteral("fem_model"), {{"action", "new"}, {"model", QJsonDocument::fromJson(m.toJson()).object()}, {"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        r = call(QStringLiteral("fem_build"), {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        Multiphysics3DDoc* doc = front();
        QVERIFY(doc != nullptr);
        panel()->setDocument(doc);
        panel()->selectNode(doc->model().mesh().tag);   // (no part chosen: none lit)
        QApplication::processEvents();
        QVERIFY(!doc->geometryStale());
        const Model& model = doc->model();
        auto tagOf = [&model](const QString& label) {
            for (const FNode& n : model.geometry().children)
                if (n.label == label) return n.tag;
            return QString();
        };
        const QString a = tagOf(QStringLiteral("a"));
        QVERIFY(!a.isEmpty());
        // Each domain's faces of its own alone (the other side none): their colour.
        auto colorOf = [doc](const QString& object) -> QColor {
            const std::shared_ptr<const Topology3> t = doc->geometry().topology;
            if (!t) return {};
            const int o = int(t->objectNames.indexOf(object));
            int domain = -1;
            for (int d = 0; d < int(t->domains.size()); ++d)
                if (t->domains[std::size_t(d)].objects.contains(o)) domain = d;
            for (const View3D::Triangle& x : doc->view()->scene().triangles) {
                if (x.id < 0 || x.id >= int(t->faces.size())) continue;
                const Topology3::Face& f = t->faces[std::size_t(x.id)];
                if ((f.back == domain && f.front < 0) || (f.front == domain && f.back < 0)) return x.color;
            }
            return {};
        };
        const QColor aBefore = colorOf(QStringLiteral("a"));
        QVERIFY(aBefore.isValid());
        const int undoAt = doc->undoStack()->index();

        // A material's colour: its domain's faces in it, nothing built or
        // meshed again, a step of Undo.
        QVERIFY(panel()->setNodeColor(glass, QStringLiteral("#d02020")));
        QCOMPARE(colorOf(QStringLiteral("b")), QColor(QStringLiteral("#d02020")));
        QCOMPARE(colorOf(QStringLiteral("a")), aBefore);
        QVERIFY(!doc->geometryStale());
        QCOMPARE(doc->undoStack()->index(), undoAt + 1);
        // A box's own colour.
        QVERIFY(panel()->setNodeColor(a, QStringLiteral("#20a040")));
        QCOMPARE(colorOf(QStringLiteral("a")), QColor(QStringLiteral("#20a040")));
        // An Extrude's for its sketch's solid, then the shape's own over it.
        QVERIFY(panel()->setNodeColor(extTag, QStringLiteral("#2060d0")));
        QCOMPARE(colorOf(QStringLiteral("s")), QColor(QStringLiteral("#2060d0")));
        QVERIFY(panel()->setNodeColor(sketchTag, QStringLiteral("#e0a000")));
        QCOMPARE(colorOf(QStringLiteral("s")), QColor(QStringLiteral("#e0a000")));
        QVERIFY(!doc->geometryStale());
        QVERIFY(!doc->meshStale() || !doc->mesh());
        // Undo, a step a change.
        doc->undoStack()->undo();
        QCOMPARE(colorOf(QStringLiteral("s")), QColor(QStringLiteral("#2060d0")));
        doc->undoStack()->redo();

        // Chosen, the material's domain keeps its colour; its edges lit.
        const QColor highlight(31, 111, 235);
        auto litEdges = [doc, &highlight] {
            int n = 0;
            for (const View3D::Line& l : doc->view()->scene().lines) n += l.color == highlight;
            return n;
        };
        QCOMPARE(litEdges(), 0);
        panel()->selectNode(glass);
        QApplication::processEvents();
        QCOMPARE(colorOf(QStringLiteral("b")), QColor(QStringLiteral("#d02020")));
        QVERIFY2(litEdges() > 0, "a chosen domain of its own colour: no edge lit");

        // The settings' row: Automatic takes it away, the palette back.
        QWidget* row = panel()->editorFor(QStringLiteral("color"));
        QVERIFY(row != nullptr);
        auto* automatic = row->findChild<QToolButton*>(QStringLiteral("mp3Edit_color_automatic"));
        QVERIFY(automatic && automatic->isEnabled());
        automatic->click();
        QVERIFY(!doc->model().find(glass)->props.contains(QStringLiteral("color")));
        // Chosen, with none of its own: lit as before.
        QCOMPARE(colorOf(QStringLiteral("b")), highlight);
        // c, also the material's, given a colour of its own: its faces keep it;
        // the face between it and b, both chosen, b with none, lit.
        QVERIFY(panel()->setNodeColor(tagOf(QStringLiteral("c")), QStringLiteral("#00a0a0")));
        QCOMPARE(colorOf(QStringLiteral("c")), QColor(QStringLiteral("#00a0a0")));
        QCOMPARE(colorOf(QStringLiteral("b")), highlight);
        {
            const std::shared_ptr<const Topology3> t = doc->geometry().topology;
            auto domainOf = [&t](const QString& object) {
                const int o = int(t->objectNames.indexOf(object));
                for (int d = 0; d < int(t->domains.size()); ++d)
                    if (t->domains[std::size_t(d)].objects.contains(o)) return d;
                return -1;
            };
            const int db = domainOf(QStringLiteral("b")), dc = domainOf(QStringLiteral("c"));
            int between = 0;
            for (const View3D::Triangle& x : doc->view()->scene().triangles) {
                if (x.id < 0 || x.id >= int(t->faces.size())) continue;
                const Topology3::Face& f = t->faces[std::size_t(x.id)];
                if ((f.back == db && f.front == dc) || (f.back == dc && f.front == db)) {
                    QCOMPARE(x.color, highlight);
                    ++between;
                }
            }
            QVERIFY(between > 0);
        }
        QVERIFY(panel()->setNodeColor(tagOf(QStringLiteral("c")), QString()));
        // The tree's menu: Color… sets it through the chooser, Automatic Color
        // once one is set; a cancelled chooser changes nothing.
        panel()->setColorChooser([](const QColor&) { return QColor(QStringLiteral("purple")); });
        {
            std::unique_ptr<QMenu> menu(panel()->menuFor(glass));
            QVERIFY(menu->findChild<QAction*>(QStringLiteral("mp3NodeColorAutomatic")) == nullptr);
            QAction* color = menu->findChild<QAction*>(QStringLiteral("mp3NodeColor"));
            QVERIFY(color != nullptr);
            color->trigger();
        }
        QCOMPARE(colorOf(QStringLiteral("b")), QColor(QStringLiteral("purple")));
        {
            std::unique_ptr<QMenu> menu(panel()->menuFor(glass));
            QVERIFY(menu->findChild<QAction*>(QStringLiteral("mp3NodeColorAutomatic")) != nullptr);
        }
        panel()->setColorChooser([](const QColor&) { return QColor(); });
        const int before = doc->undoStack()->index();
        {
            std::unique_ptr<QMenu> menu(panel()->menuFor(glass));
            menu->findChild<QAction*>(QStringLiteral("mp3NodeColor"))->trigger();
        }
        QCOMPARE(doc->undoStack()->index(), before);
        panel()->setColorChooser({});
        // Its tree icon with the colour's dot.
        {
            QTreeWidgetItem* item = nullptr;
            for (QTreeWidgetItemIterator it(panel()->tree()); *it; ++it)
                if ((*it)->data(0, Qt::UserRole + 1).toString() == glass) item = *it;
            QVERIFY(item != nullptr);
            QCOMPARE(item->icon(0).pixmap(QSize(16, 16), 2.0).toImage().pixelColor(23, 23), QColor(QStringLiteral("purple")));
        }
        QVERIFY(!doc->geometryStale());
        doc->setDocChanged(false);
    }

    /// Opt in (QUCS_MP3_PICTURES=<folder>; QUCS_MP3_PICTURES_MODEL=<a
    /// .qfem3d>, copied first - the wire in its oxide when not given): the
    /// window in the light and the dark theme, the model shown, its oxide
    /// hidden, framed and see-through (and so in perspective), the tree's menu and the view's Visibility
    /// drop-down, and the toolbar's two rows in a narrow window - pictures to
    /// look at.
    void pictures()
    {
        const QString folder = qEnvironmentVariable("QUCS_MP3_PICTURES");
        if (folder.isEmpty()) QSKIP("QUCS_MP3_PICTURES names a folder for the pictures");
        QDir().mkpath(folder);
        const QString given = qEnvironmentVariable("QUCS_MP3_PICTURES_MODEL");
        const QString file = path(QStringLiteral("pictured.qfem3d"));
        QFile::remove(file);
        if (!given.isEmpty()) QVERIFY(QFile::copy(given, file));
        else {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QJsonDocument(straightWire()).toJson());
        }
        QFile(file).setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        Multiphysics3DDoc* doc = open(file);
        QVERIFY(doc && doc->waitForIdle());
        QVERIFY2(doc->geometry().ok(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        QString oxide;
        for (const FNode& g : doc->model().geometry().children)
            if (g.label == QLatin1String("oxide")) oxide = g.tag;
        QVERIFY(!oxide.isEmpty());
        const auto settle = [] {
            for (int i = 0; i < 4; ++i) {
                QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
                QCoreApplication::processEvents();
            }
        };
        const auto save = [&folder](QWidget* w, const QString& name) { QVERIFY(w->grab().save(QDir(folder).filePath(name + QStringLiteral(".png")))); };
        const int before = qucs_s::apptheme::current();
        for (const auto& [theme, name] : {std::pair{int(qucs_s::apptheme::Light), "light"}, std::pair{int(qucs_s::apptheme::Dark), "dark"}}) {
            qucs_s::apptheme::apply(theme);
            app->resize(1300, 900);
            doc->showAllParts();
            panel()->selectNode(oxide);
            doc->view()->viewFrom(View3D::Preset::Iso);
            settle();
            save(app, QStringLiteral("%1-shown").arg(QLatin1String(name)));
            // The tree's menu on the oxide.
            QMenu* menu = panel()->menuFor(oxide);
            menu->popup(panel()->tree()->viewport()->mapToGlobal(panel()->tree()->visualItemRect(itemOf(panel()->tree(), oxide)).center()));
            settle();
            save(menu, QStringLiteral("%1-tree-menu").arg(QLatin1String(name)));
            menu->close();
            delete menu;
            QVERIFY(doc->setVisibility(oxide, Multiphysics3DDoc::Visibility::Hidden));
            settle();
            save(app, QStringLiteral("%1-oxide-hidden").arg(QLatin1String(name)));
            QVERIFY(doc->setVisibility(oxide, Multiphysics3DDoc::Visibility::Frame));
            settle();
            save(app, QStringLiteral("%1-oxide-frame").arg(QLatin1String(name)));
            // See-through, and in perspective.
            QVERIFY(doc->setVisibility(oxide, Multiphysics3DDoc::Visibility::Transparent));
            panel()->selectNode(doc->model().geometry().tag);
            settle();
            save(doc, QStringLiteral("%1-oxide-transparent").arg(QLatin1String(name)));
            doc->view()->setPerspective(true);
            doc->view()->fit();
            settle();
            save(doc, QStringLiteral("%1-oxide-transparent-perspective").arg(QLatin1String(name)));
            doc->view()->setPerspective(false);
            panel()->selectNode(oxide);
            QVERIFY(doc->setVisibility(oxide, Multiphysics3DDoc::Visibility::Frame));
            // (The geometry chosen, not the oxide: no part lit.)
            panel()->selectNode(doc->model().geometry().tag);
            settle();
            save(doc, QStringLiteral("%1-oxide-frame-unchosen").arg(QLatin1String(name)));
            panel()->selectNode(oxide);
            // The drop-down, open.
            QMenu* drop = doc->visibilityButton()->menu();
            drop->popup(doc->visibilityButton()->mapToGlobal(QPoint(0, doc->visibilityButton()->height())));
            settle();
            save(drop, QStringLiteral("%1-visibility-menu").arg(QLatin1String(name)));
            save(doc->findChild<QWidget*>(QStringLiteral("multiphysics3dViewBar")), QStringLiteral("%1-view-bar").arg(QLatin1String(name)));
            drop->close();
            // Narrow: the two rows.
            app->resize(900, 700);
            settle();
            save(app, QStringLiteral("%1-narrow").arg(QLatin1String(name)));
            qInfo("%s: the first row %d wide at least, the second %d; the document %d", name,
                  doc->findChild<QWidget*>(QStringLiteral("multiphysics3dToolbar"))->minimumSizeHint().width(),
                  doc->findChild<QWidget*>(QStringLiteral("multiphysics3dViewBar"))->minimumSizeHint().width(), doc->width());
        }
        // A solve: its stage, its bar and Cancel in the third row, shown once
        // it has taken a quarter of a second - a heater's on a finer mesh,
        // cancelled once pictured (a mesh and the model's own solve take milliseconds: the
        // row never shown).
        Multiphysics3DDoc* heater = slowHeater();
        QVERIFY(heater);
        for (const auto& [theme, name] : {std::pair{int(qucs_s::apptheme::Light), "light"}, std::pair{int(qucs_s::apptheme::Dark), "dark"}}) {
            qucs_s::apptheme::apply(theme);
            app->resize(1300, 900);
            heater->compute();
            for (int i = 0; i < 300 && heater->isBusy() && !heater->findChild<QProgressBar*>(QStringLiteral("mp3Progress"))->isVisible(); ++i)
                QTest::qWait(10);
            settle();
            save(app, QStringLiteral("%1-solving").arg(QLatin1String(name)));
            save(heater->findChild<QWidget*>(QStringLiteral("mp3ProgressRow")), QStringLiteral("%1-progress-row").arg(QLatin1String(name)));
            heater->cancel();
            QVERIFY(heater->waitForIdle());
        }
        qucs_s::apptheme::apply(before);
        app->resize(1300, 900);
    }

    /// The view: presets, fit, the cut, a picture, what is under a point; a
    /// shaded triangle its corners' colours blended across it.
    /// The pen in the view bar, as the other viewers have it: taken up, a
    /// left drag draws on the model instead of turning it, each stroke laid
    /// on the faces under it - turning and zooming with them -, read for
    /// Claude by the boundaries its points lay on; the eraser, Undo, Escape;
    /// fem_plot's pen, drawings and addressed; read_drawings; the prompt's
    /// sentences.
    void thePenDrawsOnTheModel()
    {
        Multiphysics3DDoc* doc = open(copyOf(QStringLiteral("extruded_ring.qfem3d")));
        QVERIFY(doc && doc->waitForIdle());
        View3D* view = doc->view();
        // (Run at a scale of 2 too, by its own ctest entry: its ratio that.)
        if (qEnvironmentVariable("QT_SCALE_FACTOR") == QLatin1String("2")) QCOMPARE(view->devicePixelRatioF(), 2.0);
        view->viewFrom(View3D::Preset::Top);
        qucs_s::markup::setCurrentPen(qucs_s::markup::Pen());
        auto* pen = doc->findChild<qucs_s::markup::PenButton*>(QStringLiteral("mp3Pen"));
        QVERIFY(pen && pen == doc->penButton() && pen->isCheckable());
        QVERIFY(doc->findChild<QWidget*>(QStringLiteral("multiphysics3dViewBar"))->isAncestorOf(pen));
        // Drawn as the 2D tab's pen: the layout tab's sheet, its icon in the
        // middle of the room its arrow leaves (test_menu_buttons looks).
        QVERIFY(pen->property("layoutTool").toBool());
        QCOMPARE(pen->styleSheet(), LayoutDoc::toolButtonRules(doc->palette()));
        {
            // And again in a theme switched to with the tab open: its hover
            // and checked colours the new palette's.
            // (The first theme put back however the test returns: a failure
            //  here would leave the others in another.)
            struct ThemeBack {
                QucsApp* app;
                int theme = qucs_s::apptheme::current();
                ~ThemeBack()
                {
                    if (qucs_s::apptheme::current() != theme) app->applyTheme(theme);
                }
            } back{app};
            const int before = back.theme;
            const QString was = pen->styleSheet();
            app->applyTheme(before == int(qucs_s::apptheme::Nord) ? qucs_s::apptheme::Dracula : qucs_s::apptheme::Nord);
            QTRY_COMPARE(pen->styleSheet(), LayoutDoc::toolButtonRules(doc->palette()));
            QVERIFY(pen->styleSheet() != was);
            app->applyTheme(before);
            QTRY_COMPARE(pen->styleSheet(), was);
        }
        pen->setChecked(true);
        QVERIFY(view->penActive());
        const auto send = [view](QEvent::Type type, QPointF at, Qt::MouseButton button, Qt::MouseButtons buttons) {
            QMouseEvent e(type, at, view->mapToGlobal(at), button, buttons, Qt::NoModifier);
            QApplication::sendEvent(view, &e);
        };
        const auto drag = [&](const QList<QPointF>& through) {
            send(QEvent::MouseButtonPress, through.first(), Qt::LeftButton, Qt::LeftButton);
            for (int i = 1; i < through.size(); ++i) send(QEvent::MouseMove, through.at(i), Qt::NoButton, Qt::LeftButton);
            send(QEvent::MouseButtonRelease, through.last(), Qt::LeftButton, Qt::NoButton);
        };
        // A dot in the middle: on the plate's top under the ring's hole.
        const QPointF middle(view->width() / 2.0, view->height() / 2.0);
        const int under = view->idAt(middle.toPoint());
        QVERIFY(under >= 0);
        const double azimuth = view->azimuth(), elevation = view->elevation();
        drag({middle});
        QCOMPARE(view->azimuth(), azimuth);   // (drawn on, not turned)
        QCOMPARE(view->elevation(), elevation);
        QCOMPARE(int(view->drawing().strokes().size()), 1);
        const View3D::Ink* dot = view->inkOf(view->drawing().strokes().last().id);
        QVERIFY(dot && dot->points.size() == 1);
        QCOMPARE(dot->faces.front(), under);
        const Topology3::Face& face = doc->geometry().topology->faces[std::size_t(under)];
        QVERIFY2(std::abs(dot->points.front().z - face.bounds.z1) < 1e-4 * std::max(1.0, face.bounds.diagonal()),
                 qPrintable(QString::number(dot->points.front().z)));
        // A ring round it.
        QList<QPointF> ring;
        for (int k = 0; k <= 48; ++k) ring << middle + 30.0 * QPointF(std::cos(2 * M_PI * k / 48), std::sin(2 * M_PI * k / 48));
        drag(ring);
        QCOMPARE(int(view->drawing().strokes().size()), 2);
        // Turned and zoomed, each stays where it lies on the model: the dot
        // drawn where its point now shows.
        view->viewFrom(View3D::Preset::Iso);
        doc->zoomBy(1.5);
        const QPointF now = view->pixelOf(dot->points.front());
        QVERIFY(QLineF(now, middle).length() > 3);
        const QColor ink = view->picture().pixelColor(now.toPoint());
        QVERIFY2(ink.red() > 150 && ink.green() < 110 && ink.blue() < 110, qPrintable(ink.name()));
        // Read by the boundaries its points lay on as it was drawn.
        const QString boundary = QStringLiteral("boundary %1").arg(under + 1);
        QJsonArray read = doc->readDrawing(true);
        QCOMPARE(read.size(), 2);
        QCOMPARE(read.at(0).toObject().value(QStringLiteral("drawn as")).toString(), QStringLiteral("dot"));
        QVERIFY2(read.at(0).toObject().value(QStringLiteral("on")).toString().startsWith(boundary + QStringLiteral(" (")),
                 qPrintable(QJsonDocument(read.at(0).toObject()).toJson()));
        QCOMPARE(read.at(0).toObject().value(QStringLiteral("point")).toArray().size(), 3);
        const QJsonObject r = read.at(1).toObject();
        QCOMPARE(r.value(QStringLiteral("drawn as")).toString(), QStringLiteral("ring"));
        const QString round = QJsonDocument(QJsonArray{r.value(QStringLiteral("around")), r.value(QStringLiteral("around part of"))}).toJson();
        QVERIFY2(round.contains(boundary + QStringLiteral(" (")), qPrintable(QJsonDocument(r).toJson()));
        QCOMPARE(r.value(QStringLiteral("box")).toArray().size(), 6);
        QVERIFY(r.value(QStringLiteral("points")).toArray().size() >= 3);
        QVERIFY(r.value(QStringLiteral("points")).toArray().at(0).toArray().size() == 3);
        const QString said = doc->drawingSentences();
        QVERIFY2(said.contains(QStringLiteral("the 3D model, stroke 1")) && said.contains(boundary), qPrintable(said));
        // The prompt's note: those sentences, once, the pen said still up.
        const auto [revision, told] = app->drawingsOf(doc->getDocName(), 0);
        QVERIFY(revision > 0);
        QVERIFY2(told.startsWith(said) && told.contains(QStringLiteral("fem_plot's pen: false puts it down")), qPrintable(told));
        QVERIFY(app->drawingsOf(doc->getDocName(), revision).second.isEmpty());
        // The eraser takes the dot where it shows now; Undo gives it back.
        qucs_s::markup::Pen eraser;
        eraser.tool = qucs_s::markup::Tool::Eraser;
        QVERIFY(view->drawThrough({now}, eraser));
        QCOMPARE(int(view->drawing().strokes().size()), 1);
        QVERIFY(view->undoDrawing());
        QCOMPARE(int(view->drawing().strokes().size()), 2);
        QVERIFY(app->drawingsOf(doc->getDocName(), revision).second.contains(QStringLiteral("the 3D model, stroke 1")));
        // Escape puts the pen down, the button with it; a drag turns again.
        QTest::keyClick(view, Qt::Key_Escape);
        QVERIFY(!view->penActive() && !pen->isChecked());
        drag({middle, middle + QPointF(20, 0), middle + QPointF(40, 0)});
        QVERIFY(view->azimuth() != azimuth || view->elevation() != elevation);
        QCOMPARE(int(view->drawing().strokes().size()), 2);
        // The tools: fem_plot's pen, its strokes, addressed and cleared.
        QJsonObject o = json(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), doc->getDocName()}, {QStringLiteral("pen"), true}}));
        QVERIFY2(o.value(QStringLiteral("pen")).toString().startsWith(QStringLiteral("taken up")), qPrintable(QJsonDocument(o).toJson()));
        QVERIFY(view->penActive() && pen->isChecked());
        QCOMPARE(o.value(QStringLiteral("drawings")).toArray().size(), 2);
        QVERIFY(o.value(QStringLiteral("measures")).toString().contains(QStringLiteral("x y z")));
        QVERIFY(failed(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), doc->getDocName()}, {QStringLiteral("addressed"), QJsonArray{7}}})));
        o = json(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), doc->getDocName()}, {QStringLiteral("addressed"), QJsonArray{1}}}));
        QVERIFY(view->drawing().find(View3D::penPart(), 1)->addressed);
        QVERIFY(!doc->drawingSentences().contains(QStringLiteral("stroke 1:")));
        // (What else it shows, then the strokes.)
        o = json(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), doc->getDocName()}, {QStringLiteral("show"), QStringLiteral("geometry")}}));
        QCOMPARE(o.value(QStringLiteral("drawings")).toArray().size(), 2);
        // read_drawings: this model's strokes in x y z.
        o = json(call(QStringLiteral("read_drawings"), {{QStringLiteral("path"), doc->getDocName()}}));
        const QJsonObject one = o.value(QStringLiteral("documents")).toArray().at(0).toObject();
        QVERIFY2(one.value(QStringLiteral("measures")).toString().contains(QStringLiteral("x y z")), qPrintable(QJsonDocument(o).toJson()));
        QCOMPARE(one.value(QStringLiteral("strokes")).toArray().size(), 2);
        o = json(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), doc->getDocName()}, {QStringLiteral("drawings"), QStringLiteral("clear")},
                                                   {QStringLiteral("pen"), false}}));
        QVERIFY(view->drawing().isEmpty() && !view->penActive() && !pen->isChecked());
        QCOMPARE(o.value(QStringLiteral("drawings")).toString(), QStringLiteral("nothing is drawn on the model"));
        // (Its rulers, none drawn: nothing to take away.)
        o = json(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), doc->getDocName()}, {QStringLiteral("rulers"), QStringLiteral("clear")}}));
        QVERIFY2(o.value(QStringLiteral("done")).toString().contains(QStringLiteral("there were no rulers to take away")), qPrintable(QJsonDocument(o).toJson()));
    }

    /// The pen's readings on a solved block (300 K below, a flux in at its
    /// top: T = 300 K + 5 K/mm z) from any side: a dot on each face that
    /// shows - in Iso, from the front, in perspective - laid on that face
    /// and the value there the solution's; on the corner the faces meet
    /// at, that point; a line along an edge between two faces, that edge;
    /// a ring round it, its domain whole and the least and greatest value
    /// inside; on the geometry, no values.
    void thePenReadsWhatItMarks()
    {
        Multiphysics3DDoc* block = app->newMultiphysics3DModel();
        const std::optional<Model> heated = Model::fromJson(QJsonDocument(heatedBlock()).toJson());
        QVERIFY(heated);
        block->setModel(*heated, QStringLiteral("block"));
        block->compute();
        QVERIFY(block->waitForIdle(300000));
        QVERIFY2(block->solution() && !block->solutionStale(), qPrintable(block->messages().join(QStringLiteral("\n"))));
        QCOMPARE(block->show(), Multiphysics3DDoc::Show::Solution);
        View3D* view = block->view();
        if (qEnvironmentVariable("QT_SCALE_FACTOR") == QLatin1String("2")) QCOMPARE(view->devicePixelRatioF(), 2.0);
        const Topology3& t = *block->geometry().topology;
        const double size = t.bounds.diagonal();
        const qucs_s::markup::Pen pen;
        const auto lastRead = [&] { return block->readDrawing(true).last().toObject(); };
        const auto text = [](const QJsonObject& o) { return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact)); };
        // (A value said "ht.T = 302.5 K": its number.)
        const auto valueOf = [](const QString& said) {
            bool ok = false;
            const double v = said.section(QStringLiteral(" = "), 1).section(QLatin1Char(' '), 0, 0).toDouble(&ok);
            return ok && said.startsWith(QStringLiteral("ht.T = ")) ? v : std::numeric_limits<double>::quiet_NaN();
        };
        // A dot on each face whose middle shows: on it, and its value.
        const auto dotsOnFaces = [&](int least) -> QString {
            int checked = 0;
            for (int f = 0; f < int(t.faces.size()); ++f) {
                const QPointF at = view->pixelOf(t.faces[std::size_t(f)].middle);
                if (view->idAt(at.toPoint()) != f) continue;
                if (!view->drawThrough({at}, pen)) return QStringLiteral("not drawn");
                const QJsonObject r = lastRead();
                const View3D::Ink* ink = view->inkOf(view->drawing().strokes().last().id);
                if (!ink || ink->faces.front() != f) return QStringLiteral("face %1 not under it: %2").arg(f + 1).arg(text(r));
                const Vec3 p = ink->points.front();
                const Box3& b = t.faces[std::size_t(f)].bounds;
                const double e = 1e-3 * size;
                if (p.x < b.x0 - e || p.x > b.x1 + e || p.y < b.y0 - e || p.y > b.y1 + e || p.z < b.z0 - e || p.z > b.z1 + e)
                    return QStringLiteral("off face %1 at (%2, %3, %4)").arg(f + 1).arg(p.x).arg(p.y).arg(p.z);
                const Topology3::Face& on = t.faces[std::size_t(f)];
                if (on.planar && std::abs((p - on.middle).dot(on.normal.normalized())) > 1e-5 * size)
                    return QStringLiteral("off face %1's plane by %2").arg(f + 1).arg((p - on.middle).dot(on.normal.normalized()));
                if (!r.value(QStringLiteral("on")).toString().startsWith(QStringLiteral("boundary %1 (").arg(f + 1))) return text(r);
                const double v = valueOf(r.value(QStringLiteral("value at")).toString());
                // (Said to 4 figures.)
                if (!(std::abs(v - (300 + 5 * p.z)) < 0.06)) return QStringLiteral("value %1 at z = %2: %3").arg(v).arg(p.z).arg(text(r));
                ++checked;
            }
            return checked >= least ? QString() : QStringLiteral("%1 faces shown").arg(checked);
        };
        view->viewFrom(View3D::Preset::Iso);
        QString why = dotsOnFaces(3);
        QVERIFY2(why.isEmpty(), qPrintable(why));
        view->viewFrom(View3D::Preset::Front);
        QVERIFY2((why = dotsOnFaces(1)).isEmpty(), qPrintable(why));
        view->setPerspective(true);
        QVERIFY2((why = dotsOnFaces(1)).isEmpty(), qPrintable(why));
        view->viewFrom(View3D::Preset::Iso);
        QVERIFY2((why = dotsOnFaces(3)).isEmpty(), qPrintable(why));
        view->setPerspective(false);
        // (Where the model shows all round a pixel: not on its outline.)
        const auto inside = [&](QPointF at) {
            for (const QPointF d : {QPointF(4, 0), QPointF(-4, 0), QPointF(0, 4), QPointF(0, -4)})
                if (view->idAt((at + d).toPoint()) < 0) return false;
            return true;
        };
        // The corner the three faces meet at: that point (the one behind
        // them, hidden, left).
        int corners = 0;
        for (int q = 0; q < int(t.points.size()); ++q) {
            const QPointF at = view->pixelOf(t.points[std::size_t(q)].position);
            QSet<int> its;
            for (const int e : t.points[std::size_t(q)].edges)
                for (const int f : t.edges[std::size_t(e)].faces) its << f;
            if (!inside(at) || !its.contains(view->idAt(at.toPoint()))) continue;
            QVERIFY(view->drawThrough({at}, pen));
            const QJsonObject r = lastRead();
            QVERIFY2(r.value(QStringLiteral("on")).toString().startsWith(QStringLiteral("point %1 at (").arg(q + 1)), qPrintable(text(r)));
            ++corners;
        }
        QCOMPARE(corners, 1);
        // A line along each edge between two faces that show: that edge.
        int edges = 0;
        for (int e = 0; e < int(t.edges.size()); ++e) {
            const std::vector<Vec3> line = t.edgePolyline(e);
            const QPointF a = view->pixelOf(line.front()), b = view->pixelOf(line.back());
            const std::vector<int>& its = t.edges[std::size_t(e)].faces;
            if (QLineF(a, b).length() < 60 || !inside((a + b) / 2) || std::find(its.begin(), its.end(), view->idAt(((a + b) / 2).toPoint())) == its.end())
                continue;
            QList<QPointF> through;
            for (int k = 0; k <= 12; ++k) through << a + (b - a) * (0.2 + 0.6 * k / 12);
            QVERIFY(view->drawThrough(through, pen));
            const QJsonObject r = lastRead();
            QCOMPARE(r.value(QStringLiteral("drawn as")).toString(), QStringLiteral("line"));
            const QJsonArray along = r.value(QStringLiteral("along")).toArray();
            QVERIFY2(!along.isEmpty() && along.at(0).toString().startsWith(QStringLiteral("edge %1 (of boundaries ").arg(e + 1)), qPrintable(text(r)));
            QVERIFY2(r.value(QStringLiteral("from")).toString().startsWith(QStringLiteral("edge %1 (").arg(e + 1)), qPrintable(text(r)));
            QVERIFY(r.contains(QStringLiteral("value at its start")) && r.contains(QStringLiteral("value at its end")));
            ++edges;
        }
        QVERIFY2(edges >= 3, qPrintable(QString::number(edges)));
        // A ring round it all: its domain, and the values inside from the
        // foot of its sides to its top.
        QPointF centre;
        for (const Topology3::Point& q : t.points) centre += view->pixelOf(q.position) / double(t.points.size());
        double radius = 0;
        for (const Topology3::Point& q : t.points) radius = std::max(radius, QLineF(centre, view->pixelOf(q.position)).length());
        QList<QPointF> ring;
        for (int k = 0; k <= 48; ++k) ring << centre + (radius + 20) * QPointF(std::cos(2 * M_PI * k / 48), std::sin(2 * M_PI * k / 48));
        QVERIFY(view->drawThrough(ring, pen));
        QJsonObject r = lastRead();
        QCOMPARE(r.value(QStringLiteral("drawn as")).toString(), QStringLiteral("ring"));
        const QJsonArray domains = r.value(QStringLiteral("around")).toObject().value(QStringLiteral("domains")).toArray();
        QVERIFY2(domains.size() == 1 && domains.at(0).toString() == QStringLiteral("domain 1 (blk)"), qPrintable(text(r)));
        const double least = valueOf(r.value(QStringLiteral("least inside")).toString()), most = valueOf(r.value(QStringLiteral("greatest inside")).toString());
        QVERIFY2(least < 300.5 && most > 302 && most <= 302.5 + 1e-3, qPrintable(text(r)));
        QVERIFY(r.value(QStringLiteral("least inside")).toString().contains(QStringLiteral(" at (")));
        // A small ring on a face: part of it, not the domain.
        {
            const int f = view->idAt(centre.toPoint());
            const QPointF at = view->pixelOf(t.faces[std::size_t(f)].middle);
            QList<QPointF> small;
            for (int k = 0; k <= 32; ++k) small << at + 10.0 * QPointF(std::cos(2 * M_PI * k / 32), std::sin(2 * M_PI * k / 32));
            QVERIFY(view->drawThrough(small, pen));
            r = lastRead();
            QVERIFY2(!r.contains(QStringLiteral("around")), qPrintable(text(r)));
            QCOMPARE(r.value(QStringLiteral("around part of")).toArray(), QJsonArray{QStringLiteral("boundary %1 (of domain 1 (blk), outside)").arg(f + 1)});
        }
        // The prompt's sentences say the values and the edge.
        const QString said = block->drawingSentences(100);
        QVERIFY2(said.contains(QStringLiteral("; value at ht.T = ")) && said.contains(QStringLiteral(" along edge ")) && said.contains(QStringLiteral("; least inside ht.T = ")),
                 qPrintable(said));
        // The geometry shown: no values.
        block->showGeometry();
        r = block->readDrawing(false).at(0).toObject();
        QVERIFY2(r.contains(QStringLiteral("on")) && !r.contains(QStringLiteral("value at")), qPrintable(text(r)));
    }

    /// The ruler, right of the pen, as the 2D tab's: from the top, the
    /// front or the side in the screen's plane - on the Cut's face where it
    /// shows, snapped to its outline -; turned, between points of the model
    /// that show, in perspective too; Shift along an axis; Escape in turn;
    /// the pen and it one at a time; fem_plot's rulers.
    void theRulerMeasures()
    {
        Multiphysics3DDoc* doc = app->newMultiphysics3DModel();
        const std::optional<Model> model = Model::fromJson(QJsonDocument(blockAndPost()).toJson());
        QVERIFY(model);
        doc->setModel(*model, QStringLiteral("block and post"));
        QVERIFY(doc->waitForIdle());
        QVERIFY2(doc->geometry().ok(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        doc->showGeometry();
        View3D* view = doc->view();
        if (qEnvironmentVariable("QT_SCALE_FACTOR") == QLatin1String("2")) QCOMPARE(view->devicePixelRatioF(), 2.0);
        QToolButton* ruler = doc->rulerButton();
        QVERIFY(ruler != nullptr && ruler->isVisible() && ruler->isCheckable() && !ruler->isChecked());
        QCOMPARE(ruler->objectName(), QStringLiteral("mp3Ruler"));
        QVERIFY(ruler->toolTip().startsWith(QStringLiteral("Ruler: drag to measure")));
        // Right of the pen in the view bar, drawn as it is.
        QCOMPARE(ruler->parentWidget(), doc->penButton()->parentWidget());
        QCOMPARE(ruler->parentWidget()->objectName(), QStringLiteral("multiphysics3dViewBar"));
        QVERIFY(ruler->geometry().left() >= doc->penButton()->geometry().right());
        QCOMPARE(ruler->styleSheet(), LayoutDoc::toolButtonRules(doc->palette()));
        QVERIFY(view->rulers().isEmpty());

        const auto send = [view](QEvent::Type type, QPointF pixel, Qt::MouseButton button, Qt::MouseButtons held,
                                 Qt::KeyboardModifiers keys = Qt::NoModifier) {
            QMouseEvent e(type, pixel, view->mapToGlobal(pixel), button, held, keys);
            QCoreApplication::sendEvent(view, &e);
        };
        const auto drag = [&send](QPointF a, QPointF b, Qt::MouseButton button = Qt::LeftButton, Qt::KeyboardModifiers keys = Qt::NoModifier) {
            send(QEvent::MouseButtonPress, a, button, button, keys);
            for (int i = 1; i <= 4; ++i) send(QEvent::MouseMove, a + (b - a) * i / 4.0, Qt::NoButton, button, keys);
            send(QEvent::MouseButtonRelease, b, button, Qt::NoButton, keys);
        };
        // The point of the model \a x, \a y, \a z where it shows, \a dx, \a dy
        // pixels on.
        const auto near = [view](double x, double y, double z, double dx = 0, double dy = 0) {
            return view->pixelOf(Vec3{x, y, z}) + QPointF(dx, dy);
        };
        const auto said = [](const Vec3& q) { return QStringLiteral("%1, %2, %3").arg(q.x).arg(q.y).arg(q.z); };
        const auto exactly = [](const Vec3& a, const Vec3& b) { return a.x == b.x && a.y == b.y && a.z == b.z; };
        const auto close = [](const Vec3& a, const Vec3& b, double within) { return (a - b).norm() <= within; };

        // Put down, a drag turns the model and measures nothing. (Turned
        // about z alone, it still looks straight down z.)
        view->viewFrom(View3D::Preset::Top);
        QCOMPARE(view->planeAxis(), 2);
        drag(near(1, 0.5, 0.5), near(1, 0.5, 0.5, 40, 0));
        QVERIFY(view->azimuth() != -90 && view->elevation() == 90);
        QCOMPARE(view->planeAxis(), 2);
        drag(near(1, 0.5, 0.5), near(1, 0.5, 0.5, 0, -30));
        QVERIFY(view->elevation() < 90);
        QVERIFY(view->rulers().isEmpty());
        QCOMPARE(view->planeAxis(), -1);

        // Taken up, from the top: a drag from near a corner of the block to
        // near the next measures between them in the plane of the face its
        // start is on, the view not turned.
        view->viewFrom(View3D::Preset::Top);
        ruler->click();
        QVERIFY(view->rulerActive());
        QCOMPARE(view->cursor().shape(), Qt::CrossCursor);
        drag(near(0, 0, 0.5, 3, -2), near(2, 0, 0.5, -2, 3));
        QCOMPARE(view->azimuth(), -90.0);
        QCOMPARE(view->elevation(), 90.0);
        QCOMPARE(view->rulers().size(), 1);
        View3D::Ruler r = view->rulers().last();
        QVERIFY2(exactly(r.from, Vec3{0, 0, 0.5}) && exactly(r.to, Vec3{2, 0, 0.5}), qPrintable(said(r.from) + " to " + said(r.to)));
        QCOMPARE(view->rulerText(r), QStringLiteral("2 mm"));
        QCOMPARE(view->rulerSaid(), QStringLiteral("Ruler: 2 mm (dx 2, dy 0, dz 0) from 0, 0, 0.5 to 2, 0, 0.5"));
        // From near the block's far edge (no corner near), with Shift: the
        // start on the edge, the end straight up the screen from it.
        drag(near(1, 1, 0.5, 0, 3), near(1.2, 1.8, 0.5), Qt::LeftButton, Qt::ShiftModifier);
        QCOMPARE(view->rulers().size(), 2);
        r = view->rulers().last();
        QVERIFY2(r.from.y == 1 && r.from.z == 0.5 && std::abs(r.from.x - 1) < 0.05, qPrintable(said(r.from)));
        QVERIFY2(r.to.x == r.from.x && r.to.z == 0.5 && r.to.y > 1.6, qPrintable(said(r.to)));
        // Without Shift, the end where it is let go (nothing near).
        drag(near(1, 1, 0.5, 0, 3), near(1.2, 1.8, 0.5));
        r = view->rulers().last();
        QVERIFY2(std::abs(r.to.x - 1.2) < 0.02 && std::abs(r.to.y - 1.8) < 0.02 && r.to.z == 0.5, qPrintable(said(r.to)));
        // The post's rim, from just outside it.
        drag(near(4 + 0.5 * M_SQRT1_2, 0.5 + 0.5 * M_SQRT1_2, 0.5, 3, -3), near(4, 0.5, 0.5));
        r = view->rulers().last();
        QVERIFY2(std::abs(std::hypot(r.from.x - 4, r.from.y - 0.5) - 0.5) < 0.005 && r.from.z == 0.5, qPrintable(said(r.from)));
        QCOMPARE(view->rulers().size(), 4);
        // A click alone measures nothing; nothing is picked.
        QSignalSpy clicked(view, &View3D::clicked);
        drag(near(1, 0.5, 0.5), near(1, 0.5, 0.5));
        QCOMPARE(view->rulers().size(), 4);
        QCOMPARE(clicked.count(), 0);
        // The right button still pans.
        const QPointF before = near(0, 0, 0);
        drag(near(1, 0.5, 0.5), near(1, 0.5, 0.5, 30, 0), Qt::RightButton);
        QVERIFY(QLineF(near(0, 0, 0), before).length() > 20);
        QCOMPARE(view->rulers().size(), 4);
        view->viewFrom(View3D::Preset::Top);
        // The labels over none before them; the first beside its middle.
        const QList<QRectF> labels = view->rulerLabels();
        QCOMPARE(labels.size(), 4);
        for (int i = 0; i < labels.size(); ++i)
            for (int j = 0; j < i; ++j) QVERIFY2(!labels.at(i).intersects(labels.at(j)), qPrintable(QStringLiteral("label %1 over %2").arg(i).arg(j)));
        const View3D::Ruler& first = view->rulers().first();
        QCOMPARE(labels.at(0).topLeft(), (view->pixelOf(first.from) + view->pixelOf(first.to)) / 2 + QPointF(6, -6));
        // Drawn, and the last said at the top left.
        {
            const QList<View3D::Ruler> kept = view->rulers();
            const QImage with = view->picture();
            view->clearRulers();
            const QImage without = view->picture();
            for (const View3D::Ruler& k : kept) view->addRuler(k);
            const auto changed = [&](const QRectF& in) {
                int n = 0;
                const qreal dpr = with.devicePixelRatio();
                const QRect px = QRectF(in.topLeft() * dpr, in.size() * dpr).toAlignedRect() & with.rect();
                for (int y = px.top(); y <= px.bottom(); ++y)
                    for (int x = px.left(); x <= px.right(); ++x) n += with.pixel(x, y) != without.pixel(x, y);
                return n;
            };
            QVERIFY2(changed(labels.at(0)) > 30, qPrintable(QString::number(changed(labels.at(0)))));
            QVERIFY2(changed(QRectF(8, 6, 200, 14)) > 100, qPrintable(QString::number(changed(QRectF(8, 6, 200, 14)))));
            QVERIFY(view->rulerSaid().startsWith(QStringLiteral("Ruler: 0.5 mm")));
        }
        // (Pictures of it, where a folder is named for them.)
        const QString pictures = qEnvironmentVariable("QUCS_MP3_PICTURES");
        if (!pictures.isEmpty()) {
            QDir().mkpath(pictures);
            view->picture().save(pictures + QStringLiteral("/ruler-top.png"));
        }
        // Kept as the scene is made again; turned with the model.
        doc->setDrawn(false, true, false);
        doc->setDrawn(true, true, false);
        QCOMPARE(view->rulers().size(), 4);
        view->viewFrom(View3D::Preset::Iso);
        QVERIFY(QLineF(view->rulerLabels().at(0).topLeft(), labels.at(0).topLeft()).length() > 5);
        if (!pictures.isEmpty()) view->picture().save(pictures + QStringLiteral("/ruler-top-turned.png"));
        view->clearRulers();

        // From the front, from the block's face with nothing near to snap to:
        // in that face's plane, its depth.
        view->viewFrom(View3D::Preset::Front);
        QCOMPARE(view->planeAxis(), 1);
        drag(near(0.8, 0, 0.25), near(1.3, 0, 0.35));
        r = view->rulers().last();
        QVERIFY2(std::abs(r.from.y) < 1e-6 && r.to.y == r.from.y, qPrintable(said(r.from) + " to " + said(r.to)));
        QVERIFY2(close(r.from, Vec3{0.8, 0, 0.25}, 0.02) && close(r.to, Vec3{1.3, 0, 0.35}, 0.02), qPrintable(said(r.from) + " to " + said(r.to)));
        view->clearRulers();

        // From the side with the Cut across x through the post: on the Cut's
        // face, its outline snapped to - across the post where it is cut.
        view->viewFrom(View3D::Preset::Side);
        QCOMPARE(view->planeAxis(), 0);
        const double halfWidth = std::sqrt(0.25 - 0.25 * 0.25);
        view->setClip(0, 4.25 / 4.5);
        const double cut = view->clipValue();
        QVERIFY(std::abs(cut - 4.25) < 1e-12);
        drag(near(cut, 0.5 + halfWidth, 0.25, -5, 0), near(cut, 0.5 - halfWidth, 0.25, 5, 2), Qt::LeftButton, Qt::ShiftModifier);
        QCOMPARE(view->rulers().size(), 1);
        r = view->rulers().last();
        QVERIFY2(r.from.x == cut && r.to.x == cut && r.to.z == r.from.z, qPrintable(said(r.from) + " to " + said(r.to)));
        QVERIFY2(std::abs(r.from.y - (0.5 + halfWidth)) < 0.003 && std::abs(r.to.y - (0.5 - halfWidth)) < 0.003,
                 qPrintable(said(r.from) + " to " + said(r.to)));
        QVERIFY2(std::abs(r.length() - 2 * halfWidth) < 0.006, qPrintable(QString::number(r.length())));
        if (!pictures.isEmpty()) view->picture().save(pictures + QStringLiteral("/ruler-side-cut.png"));
        // (On the outline, not where the pointer was: from 2 pixels nearer,
        // the same point.)
        drag(near(cut, 0.5 + halfWidth, 0.25, -2, 0), near(cut, 0.5 - halfWidth, 0.25, 2, 2), Qt::LeftButton, Qt::ShiftModifier);
        QCOMPARE(view->rulers().size(), 2);
        QVERIFY2(std::abs(view->rulers().last().from.y - r.from.y) < 1e-9 && std::abs(view->rulers().last().to.y - r.to.y) < 1e-9,
                 qPrintable(said(view->rulers().last().from) + " to " + said(view->rulers().last().to)));
        view->setClip(-1, 0.5);
        view->clearRulers();
        // (From the front, the Cut across x through the block: the corner it
        // cuts away is not snapped to.)
        view->viewFrom(View3D::Preset::Front);
        view->setClip(0, 1 / 4.5);
        drag(near(0, 0, 0.5, 3, -2), near(2, 0, 0.5, 3, -2));
        r = view->rulers().last();
        QVERIFY2(exactly(r.from, Vec3{0, 0, 0.5}) && r.to.x != 2 && std::abs(r.to.x - 2) < 0.05, qPrintable(said(r.from) + " to " + said(r.to)));
        view->setClip(-1, 0.5);
        view->clearRulers();

        // Turned: between points of the model that show - a corner, the
        // face under the pointer, never a corner behind it.
        view->viewFrom(View3D::Preset::Iso);
        QCOMPARE(view->planeAxis(), -1);
        drag(near(2, 0, 0.5, 3, 2), near(0, 0, 0.5, -2, -3));
        r = view->rulers().last();
        QVERIFY2(exactly(r.from, Vec3{2, 0, 0.5}) && exactly(r.to, Vec3{0, 0, 0.5}), qPrintable(said(r.from) + " to " + said(r.to)));
        drag(near(2, 0, 0.5, 2, -2), near(2, 0, 0, -3, 1));
        r = view->rulers().last();
        QVERIFY2(exactly(r.from, Vec3{2, 0, 0.5}) && exactly(r.to, Vec3{2, 0, 0}), qPrintable(said(r.from) + " to " + said(r.to)));
        QCOMPARE(view->rulerSaid(), QStringLiteral("Ruler: 0.5 mm (dx 0, dy 0, dz -0.5) from 2, 0, 0.5 to 2, 0, 0"));
        const double size = doc->geometry().topology->bounds.diagonal();
        drag(near(1, 0.5, 0.5), near(1, 0, 0.25));
        r = view->rulers().last();
        QVERIFY2(std::abs(r.from.z - 0.5) < 1e-4 * size && std::abs(r.to.y) < 1e-4 * size, qPrintable(said(r.from) + " to " + said(r.to)));
        QVERIFY2(close(r.from, Vec3{1, 0.5, 0.5}, 0.03) && close(r.to, Vec3{1, 0, 0.25}, 0.03), qPrintable(said(r.from) + " to " + said(r.to)));
        // (The block's back bottom corner is behind it: not snapped to.)
        drag(near(2, 0, 0.5, 2, -2), near(0, 1, 0, 1, 1));
        r = view->rulers().last();
        QVERIFY2(!close(r.to, Vec3{0, 1, 0}, 0.05) && (std::abs(r.to.z - 0.5) < 1e-4 * size || std::abs(r.to.y) < 1e-4 * size), qPrintable(said(r.to)));
        // With Shift, straight down z from the corner: to the edge near the
        // pointer, then off the model up.
        drag(near(2, 0, 0.5, 2, -2), near(2, 0, 0.2, 4, 0), Qt::LeftButton, Qt::ShiftModifier);
        r = view->rulers().last();
        QVERIFY2(r.to.x == 2 && r.to.y == 0 && std::abs(r.to.z - 0.2) < 0.03, qPrintable(said(r.to)));
        drag(near(2, 0, 0.5, 2, -2), near(2, 0, 0.9, 3, 0), Qt::LeftButton, Qt::ShiftModifier);
        r = view->rulers().last();
        QVERIFY2(r.to.x == 2 && r.to.y == 0 && std::abs(r.to.z - 0.9) < 0.03, qPrintable(said(r.to)));
        // (To a corner: its run along z exactly, wherever the pointer was.)
        drag(near(2, 0, 0.5, 2, -2), near(2, 0, 0, 4, 2), Qt::LeftButton, Qt::ShiftModifier);
        r = view->rulers().last();
        QVERIFY2(exactly(r.to, Vec3{2, 0, 0}), qPrintable(said(r.to)));
        QCOMPARE(view->rulers().size(), 7);
        if (!pictures.isEmpty()) view->picture().save(pictures + QStringLiteral("/ruler-iso.png"));
        // In perspective too.
        view->setPerspective(true);
        view->viewFrom(View3D::Preset::Iso);
        drag(near(2, 0, 0.5, 3, 2), near(0, 0, 0.5, -2, -3));
        r = view->rulers().last();
        QVERIFY2(exactly(r.from, Vec3{2, 0, 0.5}) && exactly(r.to, Vec3{0, 0, 0.5}), qPrintable(said(r.from) + " to " + said(r.to)));
        drag(near(1, 0.5, 0.5), near(1, 0, 0.25));
        r = view->rulers().last();
        QVERIFY2(close(r.from, Vec3{1, 0.5, 0.5}, 0.03) && close(r.to, Vec3{1, 0, 0.25}, 0.03), qPrintable(said(r.from) + " to " + said(r.to)));
        // (From the top in perspective it measures in space.)
        view->viewFrom(View3D::Preset::Top);
        QCOMPARE(view->planeAxis(), -1);
        view->setPerspective(false);
        view->clearRulers();

        // A hidden part's corners are not snapped to.
        QString block;
        for (const FNode& g : doc->model().geometry().children)
            if (g.label == QLatin1String("blk")) block = g.tag;
        QVERIFY(doc->setVisibility(block, Multiphysics3DDoc::Visibility::Hidden));
        view->viewFrom(View3D::Preset::Top);
        drag(near(0, 0, 0.5, 3, -2), near(2, 0, 0.5, -2, 3));
        r = view->rulers().last();
        QVERIFY2(!exactly(r.from, Vec3{0, 0, r.from.z}) && !exactly(r.to, Vec3{2, 0, r.to.z}), qPrintable(said(r.from) + " to " + said(r.to)));
        QVERIFY(doc->setVisibility(block, Multiphysics3DDoc::Visibility::Shown));
        view->clearRulers();

        // The pen and the ruler one at a time.
        doc->penButton()->click();
        QVERIFY(view->penActive() && !view->rulerActive() && !ruler->isChecked());
        ruler->click();
        QVERIFY(view->rulerActive() && !view->penActive() && !doc->penButton()->isChecked());

        // Escape: the ruler being drawn, then the rulers, then the ruler -
        // each claimed ahead of the window's shortcuts.
        const auto claimsEscape = [view] {
            QKeyEvent over(QEvent::ShortcutOverride, Qt::Key_Escape, Qt::NoModifier);
            over.ignore();
            QCoreApplication::sendEvent(view, &over);
            return over.isAccepted();
        };
        view->setFocus();
        drag(near(0, 0, 0.5, 3, -2), near(2, 0, 0.5, -2, 3));
        send(QEvent::MouseButtonPress, near(0, 1, 0.5, 3, 3), Qt::LeftButton, Qt::LeftButton);
        send(QEvent::MouseMove, near(1, 1, 0.5), Qt::NoButton, Qt::LeftButton);
        QVERIFY(view->measuring());
        QCOMPARE(view->rulers().size(), 2);
        QVERIFY(claimsEscape());
        QTest::keyClick(view, Qt::Key_Escape);
        QVERIFY(!view->measuring());
        QCOMPARE(view->rulers().size(), 1);
        send(QEvent::MouseButtonRelease, near(1, 1, 0.5), Qt::LeftButton, Qt::NoButton);
        QCOMPARE(view->rulers().size(), 1);
        QVERIFY(claimsEscape());
        QTest::keyClick(view, Qt::Key_Escape);
        QVERIFY(view->rulers().isEmpty() && view->rulerActive());
        QVERIFY(view->rulerSaid().isEmpty());
        QVERIFY(claimsEscape());
        QTest::keyClick(view, Qt::Key_Escape);
        QVERIFY(!view->rulerActive() && !ruler->isChecked());
        QCOMPARE(view->cursor().shape(), Qt::ArrowCursor);
        QVERIFY(!claimsEscape());

        // Claude: fem_plot's rulers in x y z, as given; refused before
        // anything is done where they are not six numbers; cleared.
        const QString file = doc->getDocName();
        // (Lists of lists appended: a braced copy of one is the one, to GCC.)
        QJsonArray four, six;
        four.append(QJsonArray{0, 0, 2, 1});
        six.append(QJsonArray{0, 0, 0, 2, 1, 0.5});
        QVERIFY(failed(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), file}, {QStringLiteral("rulers"), four}})));
        QVERIFY(view->rulers().isEmpty());
        QJsonObject o = json(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), file}, {QStringLiteral("rulers"), six}}));
        QCOMPARE(view->rulers().size(), 1);
        QJsonArray rulers = o.value(QStringLiteral("rulers")).toArray();
        QVERIFY2(rulers.size() == 1 && o.value(QStringLiteral("rulers measure")).toString() == QStringLiteral("the geometry's unit (mm), x y z"),
                 qPrintable(QJsonDocument(o).toJson()));
        const QJsonObject one = rulers.at(0).toObject();
        QCOMPARE(one.value(QStringLiteral("to")).toArray(), (QJsonArray{2, 1, 0.5}));
        QCOMPARE(one.value(QStringLiteral("length")).toDouble(), QString::number(std::sqrt(5.25), 'g', 9).toDouble());
        QCOMPARE(one.value(QStringLiteral("dz")).toDouble(), 0.5);
        // (Shown again with something else, the rulers there said.)
        o = json(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), file}, {QStringLiteral("camera"), QStringLiteral("front")}}));
        QCOMPARE(o.value(QStringLiteral("rulers")).toArray().size(), 1);
        o = json(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), file}, {QStringLiteral("rulers"), QStringLiteral("clear")}}));
        QVERIFY(view->rulers().isEmpty() && !o.contains(QStringLiteral("rulers")));
        QVERIFY2(o.value(QStringLiteral("done")).toString().contains(QStringLiteral("the rulers taken away")), qPrintable(QJsonDocument(o).toJson()));
        doc->setDocChanged(false);
    }

    /// The ruler at its edges: from the top with the Cut across z above a
    /// face, a ruler on that face at its own depth and one on the Cut's
    /// face at the Cut's; a drag leaving the view; fem_plot adding and
    /// clearing mid-drag; a resize between drags; another button's release
    /// mid-drag; rulers fem_plot refuses (seven numbers, no length, nothing
    /// built) and one far longer than the model (its length finite).
    void theRulerEdgeCases()
    {
        Multiphysics3DDoc* doc = app->newMultiphysics3DModel();
        const std::optional<Model> model = Model::fromJson(QJsonDocument(blockAndPost(QStringLiteral("1"))).toJson());
        QVERIFY(model);
        doc->setModel(*model, QStringLiteral("block and tall post"));
        QVERIFY(doc->waitForIdle());
        QVERIFY2(doc->geometry().ok(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        doc->showGeometry();
        View3D* view = doc->view();
        const QString file = doc->getDocName();
        const auto send = [view](QEvent::Type type, QPointF pixel, Qt::MouseButton button, Qt::MouseButtons held,
                                 Qt::KeyboardModifiers keys = Qt::NoModifier) {
            QMouseEvent e(type, pixel, view->mapToGlobal(pixel), button, held, keys);
            QCoreApplication::sendEvent(view, &e);
        };
        const auto drag = [&send](QPointF a, QPointF b) {
            send(QEvent::MouseButtonPress, a, Qt::LeftButton, Qt::LeftButton);
            for (int i = 1; i <= 4; ++i) send(QEvent::MouseMove, a + (b - a) * i / 4.0, Qt::NoButton, Qt::LeftButton);
            send(QEvent::MouseButtonRelease, b, Qt::LeftButton, Qt::NoButton);
        };
        const auto near = [view](double x, double y, double z, double dx = 0, double dy = 0) {
            return view->pixelOf(Vec3{x, y, z}) + QPointF(dx, dy);
        };
        const auto said = [](const View3D::Ruler& r) {
            return QStringLiteral("%1, %2, %3 to %4, %5, %6").arg(r.from.x).arg(r.from.y).arg(r.from.z).arg(r.to.x).arg(r.to.y).arg(r.to.z);
        };
        const auto exactly = [](const Vec3& a, const Vec3& b) { return a.x == b.x && a.y == b.y && a.z == b.z; };
        const auto finite = [](const View3D::Ruler& r) {
            return std::isfinite(r.from.x) && std::isfinite(r.from.y) && std::isfinite(r.from.z) && std::isfinite(r.to.x) && std::isfinite(r.to.y)
                   && std::isfinite(r.to.z) && std::isfinite(r.length());
        };
        doc->rulerButton()->click();
        QVERIFY(view->rulerActive());

        // From the top, the Cut across z at 0.75 - through the post, above
        // the block: a ruler on the block's top at its depth, 0.5, not the
        // Cut's; one inside the post's cut at the Cut's; one from its
        // outline at the Cut's too.
        view->viewFrom(View3D::Preset::Top);
        view->setClip(2, 0.75);
        const double cut = view->clipValue();
        QVERIFY(std::abs(cut - 0.75) < 1e-12);
        drag(near(0.5, 0.3, 0.5), near(1.5, 0.7, 0.5));
        View3D::Ruler r = view->rulers().last();
        QVERIFY2(std::abs(r.from.z - 0.5) < 1e-4 && r.to.z == r.from.z, qPrintable(said(r)));
        drag(near(3.9, 0.5, cut), near(4.2, 0.4, cut));
        r = view->rulers().last();
        QVERIFY2(r.from.z == cut && r.to.z == cut, qPrintable(said(r)));
        drag(near(4.5, 0.5, cut, 3, 0), near(4.1, 0.5, cut));
        r = view->rulers().last();
        QVERIFY2(r.from.z == cut && std::abs(r.from.x - 4.5) < 0.01, qPrintable(said(r)));
        // (Turned, the block's ruler lies on its face: where it shows.)
        view->viewFrom(View3D::Preset::Iso);
        QVERIFY2(std::abs(view->rulers().at(0).from.z - 0.5) < 1e-4, qPrintable(said(view->rulers().at(0))));
        view->setClip(-1, 0.5);
        view->clearRulers();

        // A drag leaving the view, far: its end finite, the view not read
        // past its edges.
        send(QEvent::MouseButtonPress, near(0, 0, 0.5), Qt::LeftButton, Qt::LeftButton);
        for (const QPointF out : {QPointF(-15, -15), QPointF(view->width() + 40, view->height() + 40), QPointF(-1e6, 1e6), QPointF(1e9, -1e9)})
            send(QEvent::MouseMove, out, Qt::NoButton, Qt::LeftButton);
        send(QEvent::MouseButtonRelease, QPointF(-1e6, -1e6), Qt::LeftButton, Qt::NoButton);
        QCOMPARE(view->rulers().size(), 1);
        QVERIFY2(finite(view->rulers().last()), qPrintable(said(view->rulers().last())));
        QVERIFY(exactly(view->rulers().last().from, Vec3{0, 0, 0.5}));
        view->clearRulers();

        // fem_plot mid-drag: a ruler added goes before the one being drawn,
        // which goes on; "clear" takes both away and ends the drag.
        QJsonArray six;
        six.append(QJsonArray{0, 0, 0, 2, 1, 0.5});
        send(QEvent::MouseButtonPress, near(0, 0, 0.5), Qt::LeftButton, Qt::LeftButton);
        send(QEvent::MouseMove, near(1, 0, 0.5), Qt::NoButton, Qt::LeftButton);
        QVERIFY(view->measuring());
        QVERIFY(!failed(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), file}, {QStringLiteral("rulers"), six}})));
        QCOMPARE(view->rulers().size(), 2);
        QVERIFY(view->measuring());
        QVERIFY(exactly(view->rulers().at(0).to, Vec3{2, 1, 0.5}) && exactly(view->rulers().at(1).from, Vec3{0, 0, 0.5}));
        send(QEvent::MouseMove, near(2, 0, 0.5), Qt::NoButton, Qt::LeftButton);
        send(QEvent::MouseButtonRelease, near(2, 0, 0.5), Qt::LeftButton, Qt::NoButton);
        QCOMPARE(view->rulers().size(), 2);
        QVERIFY2(exactly(view->rulers().at(1).to, Vec3{2, 0, 0.5}), qPrintable(said(view->rulers().at(1))));
        send(QEvent::MouseButtonPress, near(0, 0, 0.5), Qt::LeftButton, Qt::LeftButton);
        send(QEvent::MouseMove, near(1, 0, 0.5), Qt::NoButton, Qt::LeftButton);
        QVERIFY(!failed(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), file}, {QStringLiteral("rulers"), QStringLiteral("clear")}})));
        QVERIFY(view->rulers().isEmpty() && !view->measuring());
        send(QEvent::MouseMove, near(2, 0, 0.5), Qt::NoButton, Qt::LeftButton);
        send(QEvent::MouseButtonRelease, near(2, 0, 0.5), Qt::LeftButton, Qt::NoButton);
        QVERIFY(view->rulers().isEmpty());

        // Another button let go mid-drag: the drag goes on, the left one's
        // release ends it.
        send(QEvent::MouseButtonPress, near(0, 0, 0.5), Qt::LeftButton, Qt::LeftButton);
        send(QEvent::MouseMove, near(1, 0, 0.5), Qt::NoButton, Qt::LeftButton);
        send(QEvent::MouseButtonRelease, near(1, 0, 0.5), Qt::RightButton, Qt::LeftButton);
        QVERIFY(view->measuring());
        send(QEvent::MouseMove, near(2, 0, 0.5), Qt::NoButton, Qt::LeftButton);
        send(QEvent::MouseButtonRelease, near(2, 0, 0.5), Qt::LeftButton, Qt::NoButton);
        QVERIFY(!view->measuring());
        QVERIFY2(exactly(view->rulers().last().to, Vec3{2, 0, 0.5}), qPrintable(said(view->rulers().last())));
        view->clearRulers();

        // Resized between drags: turned, corners that show still snapped
        // to (the faces' depth read again at the new size).
        const QSize was = view->size();
        drag(near(0, 0, 0.5, 2, -2), near(2, 0, 0.5, -2, 2));
        QVERIFY(exactly(view->rulers().last().to, Vec3{2, 0, 0.5}));
        view->resize(was.width() - 90, was.height() - 50);
        QCOMPARE(view->size(), QSize(was.width() - 90, was.height() - 50));
        drag(near(0, 0, 0.5, 2, -2), near(2, 0, 0.5, -2, 2));
        QVERIFY2(exactly(view->rulers().last().from, Vec3{0, 0, 0.5}) && exactly(view->rulers().last().to, Vec3{2, 0, 0.5}),
                 qPrintable(said(view->rulers().last())));
        view->resize(was);
        view->clearRulers();

        // In perspective, a point of an edge snapped to is where the screen
        // shows it, not as far along the edge as along its picture.
        view->setPerspective(true);
        const QPointF a = view->pixelOf(Vec3{0, 0, 0.5}), b = view->pixelOf(Vec3{2, 0, 0.5});
        const QPointF middle = (a + b) / 2, across = QPointF(-(b - a).y(), (b - a).x()) / QLineF(a, b).length() * 2.0;
        drag(near(0, 0, 0.5, 2, -2), middle + across);
        r = view->rulers().last();
        const double off = QLineF(view->pixelOf(r.to), middle).length();
        QVERIFY2(std::abs(r.to.y) < 1e-9 && std::abs(r.to.z - 0.5) < 1e-9 && off < 0.25,
                 qPrintable(said(r) + QStringLiteral(" (%1 px from the picture's middle; the edge's middle %2 px)")
                                          .arg(off)
                                          .arg(QLineF(view->pixelOf(Vec3{1, 0, 0.5}), middle).length())));
        view->setPerspective(false);
        view->clearRulers();

        // fem_plot refuses seven numbers and a ruler of no length, adding
        // nothing; one far longer than the model has its length, finite.
        QJsonArray seven, none, far;
        seven.append(QJsonArray{0, 0, 0, 2, 1, 0.5, 1});
        none.append(QJsonArray{1, 1, 0.5, 1, 1, 0.5});
        far.append(QJsonArray{0, 0, 0, 1e200, 0, 0});
        QVERIFY(failed(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), file}, {QStringLiteral("rulers"), seven}})));
        const QJsonObject nothing = call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), file}, {QStringLiteral("rulers"), none}});
        QVERIFY2(failed(nothing) && text(nothing).contains(QStringLiteral("the same point")), qPrintable(text(nothing)));
        QVERIFY(view->rulers().isEmpty());
        const QJsonObject o = json(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), file}, {QStringLiteral("rulers"), far}}));
        QCOMPARE(view->rulers().size(), 1);
        QCOMPARE(view->rulers().last().length(), 1e200);
        QCOMPARE(o.value(QStringLiteral("rulers")).toArray().at(0).toObject().value(QStringLiteral("length")).toDouble(), 1e200);
        QVERIFY2(!view->rulerSaid().contains(QStringLiteral("inf")), qPrintable(view->rulerSaid()));
        // (Ends a hair apart: a length above zero, kept and said.)
        // (QCOMPARE takes any two doubles under 1e-12 as equal: the tiny
        // ones compared exactly.)
        QVERIFY((View3D::Ruler{Vec3{0, 0, 0}, Vec3{1e-300, 0, 0}}.length()) == 1e-300);
        // (Its length alike under every library's maths: the runs' own,
        // infinite for a run that is or is no number, a subnormal for one.)
        QCOMPARE((View3D::Ruler{Vec3{1, 2, 3}, Vec3{4, 6, 15}}.length()), 13.0);
        QVERIFY((View3D::Ruler{Vec3{0, 0, 0}, Vec3{0, 0, 0}}.length()) == 0.0);
        QVERIFY((View3D::Ruler{Vec3{0, 0, 0}, Vec3{5e-324, 0, 0}}.length()) == 5e-324);
        // (3-4-5 in the least subnormal, as products: 3e-324 and 4e-324
        // written out are both that one.)
        const double least = std::numeric_limits<double>::denorm_min();
        QVERIFY((View3D::Ruler{Vec3{0, 0, 0}, Vec3{0, 3 * least, 4 * least}}.length()) == 5 * least);
        // (Measurable - kept by the view, said by fem_plot - from the least
        // normal number up to the largest finite one.)
        QVERIFY((View3D::Ruler{Vec3{0, 0, 0}, Vec3{1e-300, 0, 0}}.measurable()));
        QVERIFY((View3D::Ruler{Vec3{0, 0, 0}, Vec3{std::numeric_limits<double>::min(), 0, 0}}.measurable()));
        QVERIFY(!(View3D::Ruler{Vec3{0, 0, 0}, Vec3{5e-324, 0, 0}}.measurable()));
        QVERIFY(!(View3D::Ruler{Vec3{0, 0, 0}, Vec3{0, 0, 0}}.measurable()));
        QVERIFY(!(View3D::Ruler{Vec3{-1e308, 0, 0}, Vec3{1e308, 0, 0}}.measurable()));
        QVERIFY((View3D::Ruler{Vec3{0, 0, 0}, Vec3{1e308, 0, 0}}.measurable()));
        QCOMPARE((View3D::Ruler{Vec3{-1e308, 0, 0}, Vec3{1e308, 0, 0}}.length()), std::numeric_limits<double>::infinity());
        QCOMPARE((View3D::Ruler{Vec3{0, 0, 0}, Vec3{0, std::numeric_limits<double>::quiet_NaN(), 0}}.length()), std::numeric_limits<double>::infinity());
        QCOMPARE((View3D::Ruler{Vec3{0, 0, 0}, Vec3{1e200, 1e200, 0}}.length()), std::sqrt(2.0) * 1e200);
        // Ends a subnormal apart, and farther apart than a number holds:
        // refused, said why.
        const int kept = int(view->rulers().size());
        QJsonArray tinyOne, hugeOne;
        tinyOne.append(QJsonArray{0, 0, 0, 5e-324, 0, 0});
        hugeOne.append(QJsonArray{-1e308, 0, 0, 1e308, 0, 0});
        const QJsonObject tiny = call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), file}, {QStringLiteral("rulers"), tinyOne}});
        QVERIFY2(failed(tiny) && text(tiny).contains(QStringLiteral("too close to measure")), qPrintable(text(tiny)));
        const QJsonObject huge = call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), file}, {QStringLiteral("rulers"), hugeOne}});
        QVERIFY2(failed(huge) && text(huge).contains(QStringLiteral("too far apart to measure")), qPrintable(text(huge)));
        QCOMPARE(int(view->rulers().size()), kept);
        view->clearRulers();
        doc->setDocChanged(false);

        // A model with nothing built refuses rulers.
        Multiphysics3DDoc* blank = app->newMultiphysics3DModel();
        const QJsonObject unbuilt = call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), blank->getDocName()}, {QStringLiteral("rulers"), six}});
        QVERIFY2(failed(unbuilt) && text(unbuilt).startsWith(QStringLiteral("Nothing is built to measure")), qPrintable(text(unbuilt)));
        QVERIFY(blank->view()->rulers().isEmpty());
        blank->setDocChanged(false);
    }

    /// From the top with the Cut across z, a ruler starts on the Cut's face
    /// only where it is: inside the model's cut sides (a core inside a
    /// block, cut through both, on it), at its outline beside a lower face
    /// (a step's), at its corner over another below; a geometry edge below
    /// the Cut, at that edge.
    void theRulerStartsOnTheCutsFace()
    {
        Multiphysics3DDoc* doc = app->newMultiphysics3DModel();
        std::optional<Model> model = Model::fromJson(QJsonDocument(blockAndStep()).toJson());
        QVERIFY(model);
        doc->setModel(*model, QStringLiteral("a step"));
        QVERIFY(doc->waitForIdle());
        QVERIFY2(doc->geometry().ok(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        doc->showGeometry();
        View3D* view = doc->view();
        const auto send = [view](QEvent::Type type, QPointF pixel, Qt::MouseButton button, Qt::MouseButtons held) {
            QMouseEvent e(type, pixel, view->mapToGlobal(pixel), button, held, Qt::NoModifier);
            QCoreApplication::sendEvent(view, &e);
        };
        const auto drag = [&send](QPointF a, QPointF b) {
            send(QEvent::MouseButtonPress, a, Qt::LeftButton, Qt::LeftButton);
            for (int i = 1; i <= 4; ++i) send(QEvent::MouseMove, a + (b - a) * i / 4.0, Qt::NoButton, Qt::LeftButton);
            send(QEvent::MouseButtonRelease, b, Qt::LeftButton, Qt::NoButton);
        };
        const auto near = [view](double x, double y, double z, double dx = 0, double dy = 0) {
            return view->pixelOf(Vec3{x, y, z}) + QPointF(dx, dy);
        };
        const auto said = [](const View3D::Ruler& r) {
            return QStringLiteral("%1, %2, %3 to %4, %5, %6").arg(r.from.x).arg(r.from.y).arg(r.from.z).arg(r.to.x).arg(r.to.y).arg(r.to.z);
        };
        doc->rulerButton()->click();
        QVERIFY(view->rulerActive());
        view->viewFrom(View3D::Preset::Top);
        view->setClip(2, 0.75);
        double cut = view->clipValue();
        QVERIFY(std::abs(cut - 0.75) < 1e-12);
        // (The step's face at x = 2 seen edge-on: a pixel left of it, the
        // block's top below.)
        const double px = near(3, 0.5, cut).x() - near(2, 0.5, cut).x();
        QVERIFY2(px > 20, qPrintable(QString::number(px)));
        // Beside the step's cut face, three pixels onto the block's top: at
        // its outline, on the Cut.
        drag(near(2, 0.5, cut, -3, 0), near(2.6, 0.5, cut));
        View3D::Ruler r = view->rulers().last();
        QVERIFY2(r.from.z == cut && std::abs(r.from.x - 2) < 1e-9, qPrintable(said(r)));
        // Three pixels off its far corner (nothing under the pointer, the
        // step's bottom corner there too): the Cut's corner.
        drag(near(3, 0, cut, 2, 2), near(2.6, 0.5, cut));
        r = view->rulers().last();
        QVERIFY2(r.from.z == cut && std::abs(r.from.x - 3) < 1e-9 && std::abs(r.from.y) < 1e-9, qPrintable(said(r)));
        // Off its corner by the block (the block's top under the pointer):
        // the Cut's corner, on the Cut.
        drag(near(2, 0, cut, -2, -2), near(2.6, 0.5, cut));
        r = view->rulers().last();
        QVERIFY2(r.from.z == cut && std::abs(r.from.x - 2) < 1e-9 && std::abs(r.from.y) < 1e-9 && r.to.z == cut, qPrintable(said(r)));
        // A start at the block's top edge (the Cut above the block): at the
        // edge.
        drag(near(1, 0, 0.5, 0, 3), near(1.5, 0.5, 0.5));
        r = view->rulers().last();
        QVERIFY2(std::abs(r.from.z - 0.5) < 1e-9 && std::abs(r.from.y) < 1e-9, qPrintable(said(r)));
        view->clearRulers();
        view->setClip(-1, 0.5);
        doc->setDocChanged(false);

        // A core in the heated block, the Cut through both at 0.25: on the
        // core's cut face and the block's, at the Cut.
        model = Model::fromJson(QJsonDocument(heatedBlock()).toJson());
        QVERIFY(model);
        FNode core = model->make(QStringLiteral("cylinder"));
        core.label = QStringLiteral("core");
        core.props.insert(QStringLiteral("center"), QJsonArray{QStringLiteral("1"), QStringLiteral("0.5")});
        core.props.insert(QStringLiteral("radius"), QStringLiteral("0.3"));
        core.props.insert(QStringLiteral("z"), QStringLiteral("0"));
        core.props.insert(QStringLiteral("height"), QStringLiteral("0.5"));
        model->add(model->geometry().tag, core);
        doc->setModel(*model, QStringLiteral("a core"));
        QVERIFY(doc->waitForIdle());
        QVERIFY2(doc->geometry().ok(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        QCOMPARE(int(doc->geometry().topology->domains.size()), 2);
        doc->showGeometry();
        view->viewFrom(View3D::Preset::Top);
        view->setClip(2, 0.5);
        cut = view->clipValue();
        QVERIFY(std::abs(cut - 0.25) < 1e-12);
        for (const QPointF& at : {QPointF(1, 0.5), QPointF(1.2, 0.5), QPointF(0.3, 0.5), QPointF(1.7, 0.2)}) {
            drag(near(at.x(), at.y(), cut), near(at.x() + 0.1, at.y() + 0.05, cut));
            r = view->rulers().last();
            QVERIFY2(r.from.z == cut && r.to.z == cut, qPrintable(said(r)));
        }
        // The core hidden (the Cut set again: the view's parts set anew
        // clear it; at 0.35, off the model's middle height): its hole no
        // part of the Cut's face - a start over it off the Cut, the block's
        // still on it.
        QVERIFY(doc->setVisibility(core.tag, Multiphysics3DDoc::Visibility::Hidden));
        view->setClip(2, 0.7);
        cut = view->clipValue();
        QVERIFY(std::abs(cut - 0.35) < 1e-12);
        for (const QPointF& at : {QPointF(1, 0.5), QPointF(1.2, 0.5)}) {
            drag(near(at.x(), at.y(), cut), near(at.x() + 0.05, at.y() + 0.05, cut));
            r = view->rulers().last();
            QVERIFY2(r.from.z != cut, qPrintable(said(r)));
        }
        for (const QPointF& at : {QPointF(0.3, 0.5), QPointF(1.7, 0.2)}) {
            drag(near(at.x(), at.y(), cut), near(at.x() + 0.1, at.y() + 0.05, cut));
            r = view->rulers().last();
            QVERIFY2(r.from.z == cut && r.to.z == cut, qPrintable(said(r)));
        }
        view->clearRulers();
        view->setClip(-1, 0.5);
        doc->setDocChanged(false);
    }

    /// The ruler on a 3D plot group's slice: face-on, on its plane, snapped
    /// to its domains' borders - a core's width across it -; turned, to
    /// them where they show.
    void theRulerMeasuresOnASlice()
    {
        // The heated block with a core in it (a cylinder of radius 0.3 mm
        // about 1, 0.5, as tall): a domain of its own.
        std::optional<Model> m = Model::fromJson(QJsonDocument(heatedBlock()).toJson());
        QVERIFY(m);
        FNode core = m->make(QStringLiteral("cylinder"));
        core.label = QStringLiteral("core");
        core.props.insert(QStringLiteral("center"), QJsonArray{QStringLiteral("1"), QStringLiteral("0.5")});
        core.props.insert(QStringLiteral("radius"), QStringLiteral("0.3"));
        core.props.insert(QStringLiteral("z"), QStringLiteral("0"));
        core.props.insert(QStringLiteral("height"), QStringLiteral("0.5"));
        m->add(m->geometry().tag, core);
        Multiphysics3DDoc* doc = app->newMultiphysics3DModel();
        doc->setModel(*m, QStringLiteral("a core"));
        doc->compute();
        QVERIFY(doc->waitForIdle(300000));
        QVERIFY2(doc->solution() && !doc->solutionStale(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        QCOMPARE(int(doc->geometry().topology->domains.size()), 2);
        // A slice across x at 1.15, alone: the core's border on it at
        // y = 0.5 ± 0.26.
        QJsonArray slices;
        slices.append(QJsonObject{{QStringLiteral("x"), 1.15}});
        const QJsonObject r = call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), doc->getDocName()}, {QStringLiteral("expression"), QStringLiteral("ht.T")},
                                                                {QStringLiteral("slices"), slices}, {QStringLiteral("surface"), false}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(doc->show(), Multiphysics3DDoc::Show::Plot);
        View3D* view = doc->view();
        if (qEnvironmentVariable("QT_SCALE_FACTOR") == QLatin1String("2")) QCOMPARE(view->devicePixelRatioF(), 2.0);
        QVERIFY(!view->scene().outlines.empty());
        const double at = 1.15, half = std::sqrt(0.09 - 0.15 * 0.15);
        // (Its outline the block's sides and the core's border alone: no
        // edge inside a domain.)
        const Box3 bounds = view->scene().bounds;
        for (const auto& o : view->scene().outlines)
            for (const Vec3& q : o) {
                const bool side = std::abs(q.y - bounds.y0) < 1e-9 || std::abs(q.y - bounds.y1) < 1e-9 || std::abs(q.z - bounds.z0) < 1e-9
                                  || std::abs(q.z - bounds.z1) < 1e-9;
                QVERIFY2(std::abs(q.x - at) < 1e-9 && (side || std::abs(std::abs(q.y - 0.5) - half) < 0.02),
                         qPrintable(QStringLiteral("%1, %2, %3").arg(q.x).arg(q.y).arg(q.z)));
            }
        const std::size_t oneOutline = view->scene().outlines.size(), oneSlice = view->scene().triangles.size();
        // (Its borders drawn while the ruler is up: a line on the slice's
        // plane through the core, none before.)
        const auto bordersDrawn = [view, at] {
            int n = 0;
            for (const View3D::Line& l : view->scene().lines)
                n += l.id < 0 && std::abs(l.a.x - at) < 1e-9 && std::abs(l.b.x - at) < 1e-9 && std::abs(l.a.y - 0.5) < 0.29 && std::abs(l.b.y - 0.5) < 0.29;
            return n;
        };
        QCOMPARE(bordersDrawn(), 0);
        const auto send = [view](QEvent::Type type, QPointF pixel, Qt::MouseButton button, Qt::MouseButtons held, Qt::KeyboardModifiers keys) {
            QMouseEvent e(type, pixel, view->mapToGlobal(pixel), button, held, keys);
            QCoreApplication::sendEvent(view, &e);
        };
        const auto drag = [&send](QPointF a, QPointF b, Qt::KeyboardModifiers keys = Qt::NoModifier) {
            send(QEvent::MouseButtonPress, a, Qt::LeftButton, Qt::LeftButton, keys);
            for (int i = 1; i <= 4; ++i) send(QEvent::MouseMove, a + (b - a) * i / 4.0, Qt::NoButton, Qt::LeftButton, keys);
            send(QEvent::MouseButtonRelease, b, Qt::LeftButton, Qt::NoButton, keys);
        };
        const auto near = [view](double x, double y, double z, double dx = 0, double dy = 0) {
            return view->pixelOf(Vec3{x, y, z}) + QPointF(dx, dy);
        };
        const auto said = [](const View3D::Ruler& r) {
            return QStringLiteral("%1, %2, %3 to %4, %5, %6").arg(r.from.x).arg(r.from.y).arg(r.from.z).arg(r.to.x).arg(r.to.y).arg(r.to.z);
        };
        doc->rulerButton()->click();
        QVERIFY(view->rulerActive());
        QVERIFY(bordersDrawn() > 0);

        // Face-on, from the side: on the slice's plane, across the core from
        // border to border - and from two pixels nearer, the same points.
        view->viewFrom(View3D::Preset::Side);
        QCOMPARE(view->planeAxis(), 0);
        drag(near(at, 0.5 + half, 0.25, -4, 0), near(at, 0.5 - half, 0.25, 4, 1), Qt::ShiftModifier);
        QCOMPARE(view->rulers().size(), 1);
        const View3D::Ruler across = view->rulers().last();
        QVERIFY2(std::abs(across.from.x - at) < 1e-5 && across.to.x == across.from.x && across.to.z == across.from.z, qPrintable(said(across)));
        QVERIFY2(std::abs(across.from.y - (0.5 + half)) < 0.03 && std::abs(across.to.y - (0.5 - half)) < 0.03, qPrintable(said(across)));
        drag(near(at, 0.5 + half, 0.25, -2, 0), near(at, 0.5 - half, 0.25, 2, 1), Qt::ShiftModifier);
        const View3D::Ruler again = view->rulers().last();
        QVERIFY2(std::abs(again.from.y - across.from.y) < 1e-9 && std::abs(again.to.y - across.to.y) < 1e-9, qPrintable(said(again) + " / " + said(across)));
        const QString pictures = qEnvironmentVariable("QUCS_MP3_PICTURES");
        if (!pictures.isEmpty()) {
            QDir().mkpath(pictures);
            view->picture().save(pictures + QStringLiteral("/ruler-slice-side.png"));
        }
        view->clearRulers();

        // Turned: a border where it shows, on the slice's plane exactly.
        view->viewFrom(View3D::Preset::Iso);
        drag(near(at, 0, 0.25, 0, 0), near(at, 0.5 - half, 0.25, 4, 0));
        View3D::Ruler r1 = view->rulers().last();
        drag(near(at, 0, 0.25, 0, 0), near(at, 0.5 - half, 0.25, 2, -1));
        View3D::Ruler r2 = view->rulers().last();
        QVERIFY2(std::abs(r1.to.x - at) < 1e-9 && std::abs(r2.to.x - at) < 1e-9 && std::abs(r1.to.y - r2.to.y) < 1e-9, qPrintable(said(r1) + " / " + said(r2)));
        QVERIFY2(std::abs(std::hypot(r1.to.x - 1, r1.to.y - 0.5) - 0.3) < 0.03, qPrintable(said(r1)));
        if (!pictures.isEmpty()) view->picture().save(pictures + QStringLiteral("/ruler-slice-iso.png"));
        // Put down, its borders no longer drawn.
        doc->rulerButton()->click();
        QVERIFY(!view->rulerActive());
        QCOMPARE(bordersDrawn(), 0);

        // The same place twice: one slice, its outline as before; two a
        // hair apart: two, each with its own.
        const auto slicedAt = [&](const QJsonArray& places) {
            QJsonArray both;
            both.append(QJsonObject{{QStringLiteral("x"), places}});
            const QJsonObject done = call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), doc->getDocName()}, {QStringLiteral("expression"), QStringLiteral("ht.T")},
                                                                       {QStringLiteral("slices"), both}, {QStringLiteral("surface"), false}});
            return !failed(done);
        };
        QVERIFY(slicedAt(QJsonArray{at, at}));
        QCOMPARE(view->scene().triangles.size(), oneSlice);
        QCOMPARE(view->scene().outlines.size(), oneOutline);
        QVERIFY(slicedAt(QJsonArray{at, at + 1e-6}));
        QCOMPARE(view->scene().triangles.size(), 2 * oneSlice);
        QCOMPARE(view->scene().outlines.size(), 2 * oneOutline);
        // (Closer than corners are matched, yet two places: each its own
        // outline still - taken together, each edge would have a twin.)
        QVERIFY(slicedAt(QJsonArray{at, at + 1e-12}));
        QCOMPARE(view->scene().triangles.size(), 2 * oneSlice);
        QCOMPARE(view->scene().outlines.size(), 2 * oneOutline);
        // A place across the block alone (0.3), after a repeat and between
        // two alike: each place once, each its own outline - 0.3's the
        // block's sides alone, no border of the core's.
        QVERIFY(slicedAt(QJsonArray{0.3}));
        const std::size_t blockSlice = view->scene().triangles.size(), blockOutline = view->scene().outlines.size();
        QVERIFY(blockSlice > 0 && blockOutline > 0);
        const auto sidesAlone = [view, &bounds](double x) {
            for (const auto& o : view->scene().outlines)
                for (const Vec3& q : o) {
                    if (std::abs(q.x - x) > 1e-9) continue;
                    if (std::abs(q.y - bounds.y0) > 1e-9 && std::abs(q.y - bounds.y1) > 1e-9 && std::abs(q.z - bounds.z0) > 1e-9 && std::abs(q.z - bounds.z1) > 1e-9)
                        return false;
                }
            return true;
        };
        QVERIFY(sidesAlone(0.3));
        for (const QJsonArray& places : {QJsonArray{at, at, 0.3}, QJsonArray{at, 0.3, at}, QJsonArray{0.3, at, 0.3, at}}) {
            QVERIFY(slicedAt(places));
            QCOMPARE(view->scene().triangles.size(), oneSlice + blockSlice);
            QCOMPARE(view->scene().outlines.size(), oneOutline + blockOutline);
            QVERIFY(sidesAlone(0.3));
        }
        doc->setDocChanged(false);
    }

    /// A slice along an edge of the mesh's plan (the prisms on both sides
    /// of it): drawn once, its outline whole - as long as a hair beside it;
    /// a plane through the prisms' faces (a normal along x) too.
    void aSliceAlongTheMeshHasItsOutline()
    {
        std::optional<Model> m = Model::fromJson(QJsonDocument(heatedBlock()).toJson());
        QVERIFY(m);
        Multiphysics3DDoc* doc = app->newMultiphysics3DModel();
        doc->setModel(*m, QStringLiteral("heated block"));
        doc->compute();
        QVERIFY(doc->waitForIdle(300000));
        QVERIFY2(doc->solution() && !doc->solutionStale(), qPrintable(doc->messages().join(QStringLiteral("\n"))));
        View3D* view = doc->view();
        // (The outline's length, and whether any triangle is drawn twice.)
        const auto length = [view] {
            double l = 0;
            for (const auto& o : view->scene().outlines) l += (o[1] - o[0]).norm();
            return l;
        };
        const auto twice = [view] {
            const auto& t = view->scene().triangles;
            for (std::size_t i = 0; i < t.size(); ++i)
                for (std::size_t j = i + 1; j < t.size(); ++j) {
                    const Vec3 a = (t[i].p[0] + t[i].p[1] + t[i].p[2]) / 3.0, b = (t[j].p[0] + t[j].p[1] + t[j].p[2]) / 3.0;
                    if ((a - b).norm() < 1e-9) return true;
                }
            return false;
        };
        const auto sliced = [&](const QString& axis, double at) {
            QJsonArray slices;
            slices.append(QJsonObject{{axis, at}});
            return !failed(call(QStringLiteral("fem_plot"), {{QStringLiteral("path"), doc->getDocName()}, {QStringLiteral("expression"), QStringLiteral("ht.T")},
                                                             {QStringLiteral("slices"), slices}, {QStringLiteral("surface"), false}}));
        };
        // Across x (the block 1 wide, 0.5 high: 3 round) and y (2 long: 5).
        for (const auto& [axis, at, around] : {std::tuple{QStringLiteral("x"), 0.5, 3.0}, std::tuple{QStringLiteral("y"), 0.5, 5.0}}) {
            QVERIFY(sliced(axis, at + 1e-7));
            QVERIFY2(std::abs(length() - around) < 1e-5, qPrintable(QStringLiteral("%1 %2: %3").arg(axis).arg(at + 1e-7).arg(length())));
            QVERIFY(sliced(axis, at));
            QVERIFY2(std::abs(length() - around) < 1e-9 && !twice(), qPrintable(QStringLiteral("%1 %2: %3").arg(axis).arg(at).arg(length())));
        }
        // On the model's sides (x 0 and 2: a prism on one side alone, past
        // the line and before it): its face whole.
        for (double at : {0.0, 2.0}) {
            QVERIFY(sliced(QStringLiteral("x"), at));
            QVERIFY2(std::abs(length() - 3) < 1e-9 && !twice(), qPrintable(QStringLiteral("x %1: %2").arg(at).arg(length())));
        }
        // A plane through x = 0.5, by its normal.
        Model plane = doc->model();
        bool changed = false;
        for (FNode& g : plane.results().children)
            for (FNode& p : g.children)
                if (p.type == QLatin1String("slice")) {
                    p.props.insert(QStringLiteral("plane"), QStringLiteral("normal"));
                    p.props.insert(QStringLiteral("origin"), QStringLiteral("0.5, 0, 0"));
                    p.props.insert(QStringLiteral("normal"), QStringLiteral("1, 0, 0"));
                    changed = true;
                }
        QVERIFY(changed);
        QVERIFY(doc->setModel(plane, QStringLiteral("a plane")));
        QTRY_VERIFY(!view->scene().outlines.empty());
        QVERIFY2(std::abs(length() - 3) < 1e-9 && !twice(), qPrintable(QString::number(length())));
        doc->setDocChanged(false);
    }

    void theView()
    {
        {
            View3D lone;
            lone.resize(200, 200);
            View3D::Scene scene;
            View3D::Triangle t{{Vec3{0, 0, 0}, Vec3{1, 0, 0}, Vec3{0, 1, 0}}, QColor(Qt::black), 1};
            t.shaded = true;
            t.colors = {QColor(255, 0, 0), QColor(0, 255, 0), QColor(0, 0, 255)};
            scene.triangles.push_back(t);
            lone.setScene(scene, true);
            lone.viewFrom(View3D::Preset::Top);
            const QImage image = lone.picture();
            // (Its middle - the centroid - a mix of all three.)
            const QColor mid = image.pixelColor(image.width() / 2 - image.width() / 12, image.height() / 2 + image.height() / 12);
            QVERIFY2(mid.red() > 20 && mid.green() > 20 && mid.blue() > 20, qPrintable(mid.name()));
        }
        Multiphysics3DDoc* doc = open(copyOf(QStringLiteral("extruded_ring.qfem3d")));
        QVERIFY(doc && doc->waitForIdle());
        View3D* view = doc->view();
        view->viewFrom(View3D::Preset::Top);
        QCOMPARE(view->elevation(), 90.0);
        const QImage top = view->picture();
        QVERIFY(drawn(top) > 100);
        // From the top the ring's face is under the middle of the view.
        const int id = view->idAt(QPoint(view->width() / 2, view->height() / 2));
        QVERIFY2(id >= 0, "the plate under the ring's hole");
        // The nearest face there: the plate's top, not its bottom.
        const Topology3::Face& under = doc->geometry().topology->faces[std::size_t(id)];
        QVERIFY2(under.floor && under.bounds.z0 == 0 && under.bounds.z1 == 0, qPrintable(QString::number(under.bounds.z0)));
        view->viewFrom(View3D::Preset::Iso);
        const QImage iso = view->picture();
        QVERIFY(iso != top);
        // Cut across x at its middle: another picture.
        auto* clip = doc->findChild<QComboBox*>(QStringLiteral("mp3Clip"));
        QVERIFY(clip);
        clip->setCurrentIndex(1);
        emit clip->activated(1);
        QCOMPARE(view->clipAxis(), 0);
        QVERIFY(view->picture() != iso);
        const double scale = view->scale();
        doc->zoomBy(2);
        QVERIFY(std::abs(view->scale() - 2 * scale) < 1e-9 * scale);
        doc->showAll();
        QVERIFY(std::abs(view->scale() - scale) < 1e-6 * scale);
    }
};

QTEST_MAIN(TestMultiphysics3DDoc)
#include "test_multiphysics3d_doc.moc"
