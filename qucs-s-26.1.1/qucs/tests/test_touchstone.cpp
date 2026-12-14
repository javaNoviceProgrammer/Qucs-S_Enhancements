/*
 * test_touchstone.cpp - the ngspice blocks that use Touchstone files: the
 * header read, the work folder's copy and the .control lines lifted from
 * the netlist; the Touchstone n-port (pre_snp) - its options, its symbol,
 * its netlist with either backend; and, with an ngspice that has pre_snp,
 * the block simulated against the circuit its file was made from, in ac,
 * transient and S-parameter analyses.
 *
 * The Touchstone files are made here, from a series 100 ohm, shunt 1 nF,
 * series 100 ohm two-port, whose S-parameters are known in closed form.
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include <QtTest>
#include <QLineEdit>
#include <QDateTime>
#include <QTimer>
#include <QMessageBox>
#include <QFileDialog>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QTableWidget>
#include <QProcess>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <cmath>
#include <complex>

#include "config.h"
#include "erc.h"
#include "main.h"
#include "misc.h"
#include "module.h"
#include "optimization.h"
#include "qucs.h"
#include "qucscontrol.h"
#include "schematic.h"
#include "simulationconsole.h"
#include "components/component.h"
#include "components/componentdialog.h"
#include "components/touchstone_nport.h"
#include "components/touchstone_xfer.h"
#include "components/touchstone_data.h"
#include "components/sp_sim.h"
#include "extsimkernels/ngspice.h"
#include "extsimkernels/spicecompat.h"
#include "extsimkernels/touchstone.h"
#include "isolated_settings.h"

namespace ts = qucs_s::touchstone;
using cplx = std::complex<double>;

namespace {

struct MainGuard {
    explicit MainGuard(QucsApp* app) { QucsMain = app; }
    ~MainGuard() { QucsMain = nullptr; }
};

bool write(const QString& file, const QString& text)
{
    QFile f(file);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    f.write(text.toUtf8());
    return true;
}

QString read(const QString& file)
{
    QFile f(file);
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
}

// The circuit the files are made from: R1 - C to ground - R2.
constexpr double kR = 100, kC = 1e-9, kZ0 = 50;

// Its S-matrix at f, from its ABCD matrix [1 R;0 1][1 0;Y 1][1 R;0 1].
void rcS(double f, cplx* s11, cplx* s21, cplx* s12, cplx* s22)
{
    const cplx y(0, 2 * M_PI * f * kC);
    const cplx a = 1.0 + kR * y, b = kR * (2.0 + kR * y), c = y, d = a;
    const cplx den = a + b / kZ0 + c * kZ0 + d;
    *s11 = (a + b / kZ0 - c * kZ0 - d) / den;
    *s21 = 2.0 / den;
    *s12 = 2.0 * (a * d - b * c) / den;
    *s22 = (-a + b / kZ0 - c * kZ0 + d) / den;
}

QVector<double> rcFrequencies()
{
    QVector<double> f;
    for (int i = 0; i <= 30; ++i) f << 1e5 * std::pow(10.0, i / 10.0);   // 100 kHz .. 100 MHz
    return f;
}

QString num(double v) { return QString::number(v, 'e', 10); }

// The two-port as a Touchstone 1 file: # Hz S RI R 50.
// The complex values of \a name in the text of a Qucs dataset (with or
// without an analysis prefix): "<re>+j<im>" or a real number a line.
QVector<std::complex<double>> complexOf(const QString& dataset, const QString& name)
{
    QVector<std::complex<double>> out;
    bool in = false;
    for (const QString& raw : dataset.split('\n')) {
        const QString line = raw.trimmed();
        if (line.startsWith("<dep ") || line.startsWith("<indep ")) {
            const QString n = line.section(' ', 1, 1);
            in = n == name || n.endsWith("." + name);
            continue;
        }
        if (line.startsWith("</")) {
            if (in && !out.isEmpty()) return out;
            in = false;
            continue;
        }
        if (!in || line.isEmpty()) continue;
        const qsizetype j = line.indexOf('j');
        if (j < 1) {
            out << std::complex<double>(line.toDouble(), 0);
            continue;
        }
        const double im = line.mid(j + 1).toDouble() * (line.at(j - 1) == '-' ? -1 : 1);
        out << std::complex<double>(line.left(j - 1).toDouble(), im);
    }
    return out;
}

QString rcTouchstone1()
{
    QString s = "! RC two-port: 100 ohm, 1 nF to ground, 100 ohm\n# Hz S RI R 50\n";
    for (double f : rcFrequencies()) {
        cplx s11, s21, s12, s22;
        rcS(f, &s11, &s21, &s12, &s22);
        s += QStringLiteral("%1 %2 %3 %4 %5 %6 %7 %8 %9\n")
                 .arg(num(f), num(s11.real()), num(s11.imag()), num(s21.real()), num(s21.imag()), num(s12.real()),
                      num(s12.imag()), num(s22.real()), num(s22.imag()));
    }
    return s;
}

// The same as Touchstone 2, MHz, magnitude and angle.
QString rcTouchstone2()
{
    QString s = "! RC two-port\n[Version] 2.0\n# MHz S MA R 50\n[Number of Ports] 2\n"
                "[Two-Port Data Order] 12_21\n[Number of Frequencies] 31\n[Network Data]\n";
    for (double f : rcFrequencies()) {
        cplx s11, s21, s12, s22;
        rcS(f, &s11, &s21, &s12, &s22);
        s += num(f / 1e6);
        for (const cplx& v : {s11, s12, s21, s22})
            s += QLatin1Char(' ') + num(std::abs(v)) + QLatin1Char(' ') + num(std::arg(v) * 180 / M_PI);
        s += QLatin1Char('\n');
    }
    return s + "[End]\n";
}

// The two-port as a Touchstone 1 file whose option line is \a option
// ("# hz s ma r 50"): its numbers in the unit and format the line says.
QString rcTouchstone1As(const QString& option)
{
    const QStringList words = option.toLower().split(' ', Qt::SkipEmptyParts);
    const double unit = words.contains("ghz") ? 1e9 : words.contains("mhz") ? 1e6 : words.contains("khz") ? 1e3 : 1;
    const QString format = words.contains("ri") ? "ri" : words.contains("db") ? "db" : "ma";
    QString s = "! RC two-port\n" + option + "\n";
    for (double f : rcFrequencies()) {
        cplx s11, s21, s12, s22;
        rcS(f, &s11, &s21, &s12, &s22);
        s += num(f / unit);
        for (const cplx& v : {s11, s21, s12, s22}) {
            if (format == "ri") s += ' ' + num(v.real()) + ' ' + num(v.imag());
            else s += ' ' + num(format == "db" ? 20 * std::log10(std::abs(v)) : std::abs(v)) + ' ' + num(std::arg(v) * 180 / M_PI);
        }
        s += '\n';
    }
    return s;
}

// Noise parameters after a two-port's network data (Touchstone 1): the
// frequency falls back. f, NFmin (dB), |SOpt|, angle, Rn / R.
const char* const kNoiseRows = "! noise parameters\n1e5 1.5 0.2 30 0.4\n1e6 1.8 0.25 45 0.45\n1e7 2.5 0.3 60 0.5\n";

// A schematic: its components, and the wires that give their pins nets.
// Every component is horizontal; a pin's stub goes up 10 to a label, or
// a ground sits on it.
struct Sheet {
    QString components, wires;
    int grounds = 0;
    void add(const QString& line) { components += "  " + line + "\n"; }
    void net(int x, int y, const QString& name)
    {
        if (name == "gnd") {
            components += QStringLiteral("  <GND * 1 %1 %2 0 0 0 0>\n").arg(x).arg(y);
            return;
        }
        wires += QStringLiteral("  <%1 %2 %1 %3 \"%4\" %5 %6 0 \"\">\n").arg(x).arg(y).arg(y - 10).arg(name).arg(x + 5).arg(y - 30);
    }
    // A two-pin part centred at (x, y): pins at x - 30 and x + 30.
    void twoPin(const QString& line, int x, int y, const QString& left, const QString& right)
    {
        add(line);
        net(x - 30, y, left);
        net(x + 30, y, right);
    }
    void resistor(const QString& name, const QString& value, int x, int y, const QString& a, const QString& b)
    {
        twoPin(QStringLiteral("<R %1 1 %2 %3 -26 15 0 0 \"%4\" 1 \"26.85\" 0 \"0.0\" 0 \"0.0\" 0 \"26.85\" 0 \"european\" 0>")
                   .arg(name).arg(x).arg(y).arg(value),
               x, y, a, b);
    }
    void capacitor(const QString& name, const QString& value, int x, int y, const QString& a, const QString& b)
    {
        twoPin(QStringLiteral("<C %1 1 %2 %3 -26 10 0 0 \"%4\" 1 \"\" 0 \"neutral\" 0>").arg(name).arg(x).arg(y).arg(value), x, y,
               a, b);
    }
    // The Touchstone n-port of a two-port file at (x, y): pins 1 and 2 at
    // x -/+ 30, the reference 30 below.
    void nport(const QString& name, const QString& file, int x, int y, const QString& p1, const QString& p2,
               const QString& ref = "gnd", const QString& backend = "native", const QString& order = "")
    {
        add(QStringLiteral("<SnpNport %1 1 %2 %3 -26 -60 0 0 \"%4\" 1 \"%5\" 0 \"0.1\" 0 \"no\" 0 \"80\" 0 \"%6\" 0 \"2\" 0>")
                .arg(name).arg(x).arg(y).arg(file, backend, order));
        net(x - 30, y, p1);
        net(x + 30, y, p2);
        net(x, y + 30, ref);
    }
    // The Touchstone transfer at (x, y): its input's pins at x - 30, its
    // output's at x + 30, + 20 above y and - 20 below.
    void xfer(const QString& name, const QString& file, int x, int y, const QStringList& pins, const QString& row = "2",
              const QString& column = "1", const QString& format = "auto", const QString& in = "vd", const QString& out = "vd")
    {
        add(QStringLiteral("<SnpXfer %1 1 %2 %3 -26 40 0 0 \"%4\" 1 \"%5\" 1 \"%6\" 1 \"%7\" 0 \"%8\" 0 \"%9\" 0 \"2\" 0>")
                .arg(name)
                .arg(x)
                .arg(y)
                .arg(file, row, column, format, in, out));
        net(x - 30, y - 20, pins.at(0));
        net(x - 30, y + 20, pins.at(1));
        net(x + 30, y - 20, pins.at(2));
        net(x + 30, y + 20, pins.at(3));
    }
    // The Touchstone data block.
    void data(const QString& name, const QString& file, const QString& ports = "", const QString& stability = "no")
    {
        add(QStringLiteral("<.SNP %1 1 0 400 0 79 0 0 \"%2\" 1 \"%3\" 0 \"%4\" 0>").arg(name, file, ports, stability));
    }
    // The two-port itself, from p1 to p2 (its middle node m<tag>).
    void rcTwoPort(const QString& tag, int x, int y, const QString& p1, const QString& p2)
    {
        const QString m = "m" + tag;
        resistor("RA" + tag, "100", x, y, p1, m);
        capacitor("CA" + tag, "1n", x + 200, y, m, "gnd");
        resistor("RB" + tag, "100", x + 400, y, m, p2);
    }
    QString text(const QString& file) const
    {
        const QString base = QFileInfo(file).completeBaseName();
        return QStringLiteral("<Qucs Schematic " PACKAGE_VERSION ">\n<Properties>\n  <View=0,0,800,600,1,0,0>\n"
                              "  <Grid=10,10,1>\n  <DataSet=%1.dat>\n  <DataDisplay=%1.dpl>\n  <OpenDisplay=0>\n"
                              "  <Script=%1.m>\n  <RunScript=0>\n  <showFrame=0>\n</Properties>\n<Symbol>\n</Symbol>\n"
                              "<Components>\n%2</Components>\n<Wires>\n%3</Wires>\n<Diagrams>\n</Diagrams>\n"
                              "<Paintings>\n</Paintings>\n")
            .arg(base, components, wires);
    }
};

// The fork's ngspice from PATH: one with pre_snp, else empty.
QString touchstoneNgspice(const QString& dir)
{
    const QString exe = QStandardPaths::findExecutable("ngspice");
    if (exe.isEmpty()) return QString();
    const QString deck = dir + "/probe.cir";
    if (!write(deck, "* probe\nR1 1 0 1\nV1 1 0 1\n.control\nhelp snp\n.endc\n.end\n")) return QString();
    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.start(exe, {"-b", deck});
    if (!p.waitForFinished(20000)) return QString();
    return QString::fromUtf8(p.readAll()).contains("Touchstone") ? exe : QString();
}

Component* find(Schematic* doc, const QString& name)
{
    for (Component* c : doc->a_DocComps)
        if (c->Name == name) return c;
    return nullptr;
}

} // namespace

class TestTouchstone : public QObject
{
    Q_OBJECT

    QTemporaryDir dir;
    QString ngspice;

    QString path(const QString& name) const { return dir.filePath(name); }

    std::unique_ptr<Schematic> load(const QString& name, const Sheet& sheet)
    {
        const QString file = path(name + ".sch");
        if (!write(file, sheet.text(file))) return nullptr;
        Module::registerModules();   // (a QucsApp closed takes them away)
        auto doc = std::make_unique<Schematic>(nullptr, file);
        if (!doc->loadDocument()) return nullptr;
        return doc;
    }

    QString netlistOf(Schematic* doc)
    {
        Ngspice kernel(doc);
        kernel.setWorkdir(path("work"));
        kernel.SaveNetlist(path("work/net.cir"), false);
        return read(path("work/net.cir"));
    }

    Schematic* simulate(QucsApp& app, const QString& file)
    {
        if (!app.gotoPage(file)) return nullptr;
        Schematic* doc = app.currentSchematic();
        if (doc == nullptr || !QMetaObject::invokeMethod(&app, "slotSimulate")) return nullptr;
        QTest::qWait(50);
        QElapsedTimer t;
        t.start();
        while (app.simulationConsole()->isRunning() && t.elapsed() < 180000) QTest::qWait(50);
        return doc;
    }

    // Runs the sheet through Qucs-S and ngspice; the dataset's table.
    QHash<QString, QVector<double>> run(const QString& name, const Sheet& sheet, QString* log = nullptr)
    {
        const QString file = path(name + ".sch");
        if (!write(file, sheet.text(file))) return {};
        QucsApp app(false);
        MainGuard guard(&app);
        if (simulate(app, file) == nullptr) return {};
        if (log != nullptr) {
            QStringList lines;
            const QListWidget* status = app.simulationConsole()->statusLog();
            for (int i = 0; i < status->count(); ++i) lines << status->item(i)->text();
            *log = lines.join('\n') + "\n" + app.simulationConsole()->console()->toPlainText().right(4000) + "\n"
                 + read(path(name + ".dat.ngspice")).left(2000);
        }
        return qucs_s::optimization::readDataset(path(name + ".dat.ngspice"));
    }

private slots:
    void initTestCase()
    {
        QVERIFY(dir.isValid());
        useIsolatedSettings(dir.filePath("settings"));
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        QucsSettings.NgspiceExecutable = QStandardPaths::findExecutable("sh");
        QucsSettings.firstRun = false;
        QucsSettings.maxUndo = 20;
        QucsSettings.S4Qworkdir = path("work");
        QucsSettings.tempFilesDir.setPath(path("work"));
        QVERIFY(QDir().mkpath(path("work")));
        QucsVersion = VersionTriplet(PACKAGE_VERSION);
        Module::registerModules();
        QVERIFY(write(path("rc.s2p"), rcTouchstone1()));
        QVERIFY(write(path("rc_v2.ts"), rcTouchstone2()));
        QVERIFY(write(path("rc_ma.s2p"), rcTouchstone1As("# hz s ma r 50")));
        QVERIFY(write(path("rc_db.s2p"), rcTouchstone1As("# HZ S DB R 50")));
        QVERIFY(write(path("rc_mhz.s2p"), rcTouchstone1As("# MHz S RI R 50")));
        QVERIFY(write(path("rc_noise.s2p"), rcTouchstone1() + kNoiseRows));
        ngspice = touchstoneNgspice(dir.path());
    }

    // The header: the port count from the name or [Number of Ports], the
    // option line in any case and order, the specification's default
    // without one.
    void theHeader()
    {
        QCOMPARE(ts::portsOfName("a/b.s2p"), 2);
        QCOMPARE(ts::portsOfName("B.S12P"), 12);
        QCOMPARE(ts::portsOfName("x.y3p"), 3);
        QCOMPARE(ts::portsOfName("x.z1p"), 1);
        QCOMPARE(ts::portsOfName("x.ts"), -1);
        QCOMPARE(ts::portsOfName("x.s0p"), -1);
        QCOMPARE(ts::portsOfName("x.s513p"), -1);
        QCOMPARE(ts::portsOfName("x.snp"), -1);

        ts::Header h = ts::readHeader(path("rc.s2p"));
        QVERIFY(h.readable);
        QCOMPARE(h.version, 1);
        QCOMPARE(h.ports, 2);
        QVERIFY(h.optionLine);
        QCOMPARE(h.unit, QString("hz"));
        QCOMPARE(h.parameter, QChar('s'));
        QCOMPARE(h.format, QString("ri"));
        QCOMPARE(h.reference, 50.0);

        h = ts::readHeader(path("rc_v2.ts"));
        QCOMPARE(h.version, 2);
        QCOMPARE(h.ports, 2);
        QCOMPARE(h.unit, QString("mhz"));
        QCOMPARE(h.format, QString("ma"));

        QVERIFY(write(path("odd.z3p"), "! no option line\n1 2 3\n"));
        h = ts::readHeader(path("odd.z3p"));
        QVERIFY(!h.optionLine);
        QCOMPARE(h.ports, 3);
        QCOMPARE(h.unit, QString("ghz"));
        QCOMPARE(h.format, QString("ma"));
        QVERIFY(write(path("odd.s1p"), "# r 75 DB y khz ! trailing\n1 2 3\n"));
        h = ts::readHeader(path("odd.s1p"));
        QCOMPARE(h.reference, 75.0);
        QCOMPARE(h.format, QString("db"));
        QCOMPARE(h.parameter, QChar('y'));
        QCOMPARE(h.unit, QString("khz"));
        QVERIFY(!ts::readHeader(path("missing.s2p")).readable);
        QCOMPARE(ts::readHeader(path("missing.s2p")).ports, 2);
        // Two option lines: the first counts, as for ngspice.
        QVERIFY(write(path("twice.s2p"), "# Hz S RI R 50\n# GHz Y MA R 75\n1e6 1 0 0 0 0 0 1 0\n"));
        h = ts::readHeader(path("twice.s2p"));
        QCOMPARE(h.unit, QString("hz"));
        QCOMPARE(h.parameter, QChar('s'));
        QCOMPARE(h.format, QString("ri"));
        QCOMPARE(h.reference, 50.0);
        QVERIFY(!h.optionIndented);
        QVERIFY(write(path("indented.s2p"), "  # Hz S RI R 50\n1e6 1 0 0 0 0 0 1 0\n"));
        h = ts::readHeader(path("indented.s2p"));
        QVERIFY(h.optionLine && h.optionIndented && h.unit == "hz");
    }

    // The copy's name: lower case, in touchstone/, one per file and salt;
    // the markers become .control lines, each once, the files copied and
    // what an earlier fit left removed; an unreadable file an error.
    void theCopyAndTheControlLines()
    {
        const QString a = ts::copyName(path("Up Case/RC.S2P"));
        QVERIFY(a.startsWith("touchstone/ts_"));
        QVERIFY(a.endsWith(".s2p"));
        QCOMPARE(a, a.toLower());
        QCOMPARE(ts::copyName(path("Up Case/RC.S2P")), a);
        QVERIFY(ts::copyName(path("Up Case/RC.S2P"), "-osdi") != a);
        QVERIFY(ts::copyName(path("rc.s2p")) != a);
        QVERIFY(ts::copyName(path("weird.s 2p")).endsWith(".ts"));
        QCOMPARE(ts::withSuffix("touchstone/ts_ab.s2p", "nport"), QString("touchstone/ts_ab.nport"));
        QCOMPARE(ts::quoted("it's"), QString("'it_s'"));

        const QString copy = ts::copyName(path("rc.s2p"), "x");
        const QString work = path("lines");
        QVERIFY(QDir().mkpath(work + "/touchstone"));
        QVERIFY(write(work + "/" + ts::withSuffix(copy, "nport"), "stale"));
        const QString netlist = "R1 1 0 1\n" + ts::marker("pre_snp -native " + ts::quoted(copy), copy, path("rc.s2p"))
                              + ".subckt s a b\n" + ts::marker("pre_snp -native " + ts::quoted(copy), copy, path("rc.s2p"))
                              + ts::marker("echo hello") + ".ends\n"
                              + ts::marker("pre_snp -native 'touchstone/x.s2p'", "touchstone/x.s2p", path("missing.s2p"));
        QStringList errors;
        const QString lines = ts::controlLines(netlist, &errors);
        QCOMPARE(lines, QStringLiteral("* qucs-s copy: %1 <- %3\npre_snp -native '%1'\necho hello\n"
                                       "* qucs-s refused: cannot read the Touchstone file %2\n")
                            .arg(copy, QDir::toNativeSeparators(path("missing.s2p")), QDir::toNativeSeparators(path("rc.s2p"))));
        QCOMPARE(errors.size(), 1);
        QCOMPARE(ts::refusals("x\n" + lines), QStringList{"cannot read the Touchstone file " + QDir::toNativeSeparators(path("missing.s2p"))});
        // Writing the lines touches no folder; the run's copyFiles() copies,
        // the last fit removed.
        QVERIFY(!QFile::exists(work + "/" + copy));
        QVERIFY(QFile::exists(work + "/" + ts::withSuffix(copy, "nport")));
        errors.clear();
        QVERIFY(ts::copyFiles(lines, work, &errors));
        QVERIFY(errors.isEmpty());
        QCOMPARE(read(work + "/" + copy), rcTouchstone1());
        QVERIFY(!QFile::exists(work + "/" + ts::withSuffix(copy, "nport")));
        QVERIFY(!ts::copyFiles(ts::copyMarker("touchstone/y.s2p", path("missing.s2p")), work, &errors));
        QCOMPARE(errors, QStringList{"cannot read the Touchstone file " + QDir::toNativeSeparators(path("missing.s2p"))});

        // The copy is named by the content: an edited file is another copy,
        // two files alike one.
        QVERIFY(QFile::copy(path("rc.s2p"), path("rc_twin.s2p")));
        QCOMPARE(ts::copyName(path("rc_twin.s2p"), "x"), copy);
        QVERIFY(ts::copyName(path("rc_twin.s2p"), "y") != copy);
        QVERIFY(write(path("rc_twin.s2p"), rcTouchstone1() + "! edited\n"));
        QVERIFY(ts::copyName(path("rc_twin.s2p"), "x") != copy);

        // A read-only source: its copy can be written, and copied over
        // (on Windows a read-only file cannot be removed).
        QVERIFY(write(path("ro.s2p"), rcTouchstone1()));
        QVERIFY(QFile::setPermissions(path("ro.s2p"), QFileDevice::ReadOwner | QFileDevice::ReadUser));
        QVERIFY(ts::copyInto(path("ro.s2p"), "touchstone/ro.s2p", work));
        QVERIFY(QFileInfo(work + "/touchstone/ro.s2p").isWritable());
        QVERIFY(ts::copyInto(path("ro.s2p"), "touchstone/ro.s2p", work));
        QFile::setPermissions(path("ro.s2p"), QFileDevice::ReadOwner | QFileDevice::WriteOwner);

        // Old copies and fits the netlist does not read go; the ones it
        // reads, and recent ones (another schematic's run), stay.
        const QString prune = path("prune");
        QVERIFY(QDir().mkpath(prune + "/touchstone"));
        const QDateTime old = QDateTime::currentDateTime().addDays(-2);
        for (const char* f : {"ts_aaaaaaaaaaaa.s2p", "ts_aaaaaaaaaaaa.nport", "ts_bbbbbbbbbbbb.s2p", "ts_cccccccccccc.s2p", "other.txt"}) {
            const QString name = prune + "/touchstone/" + QLatin1String(f);
            QVERIFY(write(name, "x"));
            if (QLatin1String(f) != QLatin1String("ts_cccccccccccc.s2p")) {
                QFile touched(name);
                QVERIFY(touched.open(QIODevice::ReadWrite) && touched.setFileTime(old, QFileDevice::FileModificationTime));
            }
        }
        // A copy of a file untouched for days is itself dated now.
        QVERIFY(write(prune + "/old_source.s2p", rcTouchstone1()));
        {
            QFile source(prune + "/old_source.s2p");
            QVERIFY(source.open(QIODevice::ReadWrite) && source.setFileTime(old, QFileDevice::FileModificationTime));
        }
        QVERIFY(ts::copyInto(prune + "/old_source.s2p", "touchstone/ts_dddddddddddd.s2p", prune));
        QVERIFY(QFileInfo(prune + "/touchstone/ts_dddddddddddd.s2p").lastModified() > QDateTime::currentDateTime().addSecs(-3600));
        QCOMPARE(ts::pruneCopies(prune, ts::copyMarker("touchstone/ts_bbbbbbbbbbbb.s2p", path("rc.s2p"))), 2);
        QVERIFY(QFile::exists(prune + "/touchstone/ts_dddddddddddd.s2p"));
        QVERIFY(!QFile::exists(prune + "/touchstone/ts_aaaaaaaaaaaa.s2p") && !QFile::exists(prune + "/touchstone/ts_aaaaaaaaaaaa.nport"));
        QVERIFY(QFile::exists(prune + "/touchstone/ts_bbbbbbbbbbbb.s2p"));
        QVERIFY(QFile::exists(prune + "/touchstone/ts_cccccccccccc.s2p"));
        QVERIFY(QFile::exists(prune + "/touchstone/other.txt"));
    }

    // The component: ngspice only, in the file components; its options.
    void theNportComponent()
    {
        QString name;
        char* bitmap = nullptr;
        auto* c = static_cast<TouchstoneNport*>(TouchstoneNport::info(name, bitmap, true));
        QVERIFY(c != nullptr);
        QCOMPARE(name, QString("Touchstone n-port (ngspice)"));
        QVERIFY(QFile::exists(QStringLiteral(":/bitmaps/svg/%1.svg").arg(bitmap)));
        QCOMPARE(c->Simulator, int(spicecompat::simNgspice));
        QCOMPARE(c->Model, QString("SnpNport"));
        QCOMPARE(c->Props.front()->Name, QString("File"));
        QCOMPARE(c->Props.back()->Name, QString("Ports"));
        QCOMPARE(c->getProperty("MaxErr")->Value, QString("0.1"));
        QCOMPARE(c->getProperty("MaxPoles")->Value, QString("80"));
        QCOMPARE(c->getNetlist(), QString());   // not for Qucsator
        QCOMPARE(c->preSnpOptions(), QString("-native"));
        c->getProperty("Backend")->Value = "osdi";
        c->getProperty("MaxErr")->Value = "0.25";
        c->getProperty("MaxPoles")->Value = "20";
        QCOMPARE(c->preSnpOptions(), QString("-osdi -maxerr 0.25 -maxpoles 20"));
        c->getProperty("Order")->Value = "6";
        c->getProperty("Force")->Value = "yes";
        QCOMPARE(c->preSnpOptions(), QString("-osdi -force -order 6"));
        QString why;
        c->getProperty("Order")->Value = "0";
        QCOMPARE(c->preSnpOptions(&why), QString());
        QVERIFY(why.contains("Order is \"0\""));
        c->getProperty("Order")->Value.clear();
        c->getProperty("Force")->Value = "no";
        c->getProperty("MaxErr")->Value = "-1";
        QCOMPARE(c->preSnpOptions(&why), QString());
        QVERIFY(why.contains("MaxErr"));
        c->getProperty("MaxErr")->Value = "0.1";
        c->getProperty("Backend")->Value = "spectre";
        QCOMPARE(c->preSnpOptions(&why), QString());
        QVERIFY(why.contains("native or osdi"));
        delete c;

        bool listed = false;
        for (Category* cat : Category::Categories)
            for (Module* m : cat->Content)
                if (m->info == &TouchstoneNport::info) listed = true;
        QVERIFY(listed);
    }

    // The symbol follows Ports as saved, not the file: a file whose port
    // count is not the symbol's moves no pin when the schematic loads,
    // and is refused at netlist and check time, saying how to take the
    // file's count; a file picked brings its count (takePortsFromFile()).
    void theSymbolKeepsItsPorts()
    {
        QVERIFY(write(path("three.s3p"), "# Hz S RI R 50\n"));
        QVERIFY(write(path("four.ts"), "[Version] 2.0\n# Hz S RI R 50\n[Number of Ports] 4\n[Network Data]\n"));
        Sheet sheet;
        sheet.add("<SnpNport N1 1 100 100 -26 -60 0 0 \"three.s3p\" 1 \"native\" 0 \"0.1\" 0 \"no\" 0 \"80\" 0 \"\" 0 \"2\" 0>");
        sheet.add("<SnpNport N2 1 400 100 -26 -60 0 0 \"four.ts\" 1 \"native\" 0 \"0.1\" 0 \"no\" 0 \"80\" 0 \"\" 0 \"4\" 0>");
        sheet.add("<SnpNport N3 1 700 100 -26 -60 0 0 \"nothing.ts\" 1 \"native\" 0 \"0.1\" 0 \"no\" 0 \"80\" 0 \"\" 0 \"5\" 0>");
        auto doc = load("symbols", sheet);
        QVERIFY(doc != nullptr);
        auto* n1 = dynamic_cast<TouchstoneNport*>(find(doc.get(), "N1"));
        auto* n2 = dynamic_cast<TouchstoneNport*>(find(doc.get(), "N2"));
        auto* n3 = dynamic_cast<TouchstoneNport*>(find(doc.get(), "N3"));
        QVERIFY(n1 != nullptr && n2 != nullptr && n3 != nullptr);
        QCOMPARE(n1->Ports.size(), 3);   // two ports and Ref, as saved
        QCOMPARE(n1->Props.back()->Value, QString("2"));
        QCOMPARE(n2->Ports.size(), 5);
        QCOMPARE(n3->Ports.size(), 6);
        QCOMPARE(n1->portsOfFile(), 3);
        QCOMPARE(n2->portsOfFile(), 4);
        QCOMPARE(n3->portsOfFile(), -1);
        const QString why = "three.s3p has 3 ports, the symbol 2: set Ports to 3 (or pick the file again) for the file's count";
        QVERIFY(n1->portMismatch().startsWith(why));
        QVERIFY(n2->portMismatch().isEmpty() && n3->portMismatch().isEmpty());
        const QString net = netlistOf(doc.get());
        QVERIFY2(net.contains("\n* qucs-s refused: N1: " + why), qPrintable(net));
        bool erc = false;
        for (const qucs_s::erc::Issue& i : qucs_s::erc::check(doc.get()))
            erc |= i.severity == qucs_s::erc::Severity::Error && i.message.startsWith("N1: " + why);
        QVERIFY(erc);

        // Saved and loaded: the same.
        QVERIFY(doc->save() >= 0);
        auto again = std::make_unique<Schematic>(nullptr, path("symbols.sch"));
        QVERIFY(again->loadDocument());
        QCOMPARE(find(again.get(), "N1")->Props.back()->Value, QString("2"));
        QCOMPARE(find(again.get(), "N1")->Ports.size(), 3);
        QCOMPARE(find(again.get(), "N3")->Props.back()->Value, QString("5"));

        // Picked in the component dialog: the file's count, unless Ports
        // is changed too.
        {
            auto* n2d = n2;
            QVERIFY(write(path("six.s6p"), "# Hz S RI R 50\n"));
            ComponentDialog dialog(n2d, doc.get());
            QLineEdit* fileEdit = nullptr;
            for (QLineEdit* e : dialog.findChildren<QLineEdit*>())
                if (e->text() == "four.ts") fileEdit = e;
            QVERIFY(fileEdit != nullptr);
            fileEdit->setText("six.s6p");
            QVERIFY(QMetaObject::invokeMethod(&dialog, "slotApplyButton"));
            n2d = dynamic_cast<TouchstoneNport*>(find(doc.get(), "N2"));
            QVERIFY(n2d != nullptr);
            QCOMPARE(n2d->Props.back()->Value, QString("6"));
            QCOMPARE(n2d->Ports.size(), 7);
            ComponentDialog again(n2d, doc.get());
            QLineEdit* fileAgain = nullptr;
            for (QLineEdit* e : again.findChildren<QLineEdit*>())
                if (e->text() == "six.s6p") fileAgain = e;
            QTableWidgetItem* portsAgain = nullptr;   // a plain cell of the table
            for (QTableWidget* table : again.findChildren<QTableWidget*>())
                for (int row = 0; row < table->rowCount(); ++row)
                    if (table->item(row, 0) != nullptr && table->item(row, 0)->text() == "Ports")
                        portsAgain = table->item(row, 1);
            QVERIFY(fileAgain != nullptr && portsAgain != nullptr);
            QCOMPARE(portsAgain->text(), QString("6"));
            fileAgain->setText("four.ts");
            portsAgain->setText("5");
            QVERIFY(QMetaObject::invokeMethod(&again, "slotApplyButton"));
            n2d = dynamic_cast<TouchstoneNport*>(find(doc.get(), "N2"));
            QCOMPARE(n2d->Props.back()->Value, QString("5"));
            n2d->Props.back()->Value = "4";
            doc->recreateComponent(n2d);
            n2 = n2d;
        }

        // A file picked: its count, the pins with it.
        QVERIFY(n1->takePortsFromFile());
        doc->recreateComponent(n1);
        QCOMPARE(n1->Props.back()->Value, QString("3"));
        QCOMPARE(n1->Ports.size(), 4);
        QVERIFY(n1->portMismatch().isEmpty());
        QVERIFY(!n3->takePortsFromFile());
        QCOMPARE(n3->Props.back()->Value, QString("5"));
        // A Touchstone 2 file growing from 4 ports to 5: N2 keeps its pins.
        QVERIFY(write(path("four.ts"), "[Version] 2.0\n# Hz S RI R 50\n[Number of Ports] 5\n[Network Data]\n"));
        auto grown = std::make_unique<Schematic>(nullptr, path("symbols.sch"));
        QVERIFY(grown->loadDocument());
        QCOMPARE(find(grown.get(), "N2")->Ports.size(), 5);
    }

    // The netlist: the instance with its reference, the model of the fit
    // file, the pre_snp line in .control; the copy in the work folder; the
    // osdi backend's module and pre_osdi; a bad option an error, said.
    void theNportNetlist()
    {
        Sheet sheet;
        sheet.add("<Vac V1 1 0 0 18 -26 0 0 \"1 V\" 1 \"1 kHz\" 0 \"0\" 0 \"0\" 0>");
        sheet.net(30, 0, "in");
        sheet.net(-30, 0, "gnd");
        sheet.nport("N1", "rc.s2p", 300, 0, "in", "out");
        sheet.resistor("RL", "50", 600, 0, "out", "gnd");
        sheet.add("<.AC AC1 1 0 300 0 45 0 0 \"log\" 1 \"1 MHz\" 1 \"10 MHz\" 1 \"2\" 1 \"no\" 0>");
        auto doc = load("nportnet", sheet);
        QVERIFY(doc != nullptr);
        const QString copy = ts::copyName(path("rc.s2p"), "-native");
        QString net = netlistOf(doc.get());
        QVERIFY(copy.startsWith("touchstone/ts_"));
        QVERIFY2(net.contains(QStringLiteral("\nN1 in out 0 N1_snp\n.model N1_snp nport(file=\"%1\")\n")
                                  .arg(ts::withSuffix(copy, "nport"))),
                 qPrintable(net));
        const qsizetype control = net.indexOf("\n.control\n");
        const qsizetype pre = net.indexOf(QStringLiteral("\npre_snp -native '%1'\n").arg(copy));
        QVERIFY2(control > 0 && pre > control && pre < net.indexOf("\nac "), qPrintable(net));
        // Written, the netlist names its copy; the run makes it, not the
        // netlister (a preview or get_netlist leaves the work folder alone).
        QVERIFY2(net.contains(QStringLiteral("\n* qucs-s copy: %1 <- %2\n").arg(copy, QDir::toNativeSeparators(QFileInfo(path("rc.s2p")).canonicalFilePath()))),
                 qPrintable(net));
        QVERIFY(!QFile::exists(path("work/" + copy)));
        // A netlist saved for the user (Save netlist, -n) gets the copies
        // beside it; one written to be read (get_netlist's, a probe's)
        // does not.
        {
            Ngspice kernel(doc.get());
            kernel.setWorkdir(path("work"));
            QVERIFY(QDir().mkpath(path("export")) && QDir().mkpath(path("scratchnet")));
            kernel.SaveNetlist(path("scratchnet/net.cir"), false);
            QVERIFY(!QFile::exists(path("scratchnet/" + copy)));
            kernel.setTouchstoneCopiesBeside(true);
            kernel.SaveNetlist(path("export/net.cir"), false);
            QCOMPARE(read(path("export/" + copy)), rcTouchstone1());
            QVERIFY(!QFile::exists(path("work/" + copy)));
        }

        Component* n1 = find(doc.get(), "N1");
        n1->getProperty("Backend")->Value = "osdi";
        n1->getProperty("Order")->Value = "4";
        net = netlistOf(doc.get());
        const QString ocopy = ts::copyName(path("rc.s2p"), "-osdi -order 4");
        const QString module = QFileInfo(ocopy).completeBaseName();
        QVERIFY2(net.contains(QStringLiteral("\nN1 in out 0 N1_snp\n.model N1_snp %1\n").arg(module)), qPrintable(net));
        QVERIFY2(net.contains(QStringLiteral("\npre_snp -osdi -order 4 '%1' %2\npre_osdi '%3'\n")
                                  .arg(ocopy, module, ts::withSuffix(ocopy, "osdi"))),
                 qPrintable(net));

        n1->getProperty("Order")->Value = "many";
        net = netlistOf(doc.get());
        QVERIFY2(net.contains("\n* qucs-s refused: N1: Order is \"many\": a pole count from 1 to 4096\n"), qPrintable(net));
        QVERIFY(!net.contains("\npre_snp "));
    }

    // Check Schematic: a missing file is said.
    void theErc()
    {
        Sheet sheet;
        sheet.nport("N1", "nowhere.s2p", 300, 0, "a", "b");
        sheet.resistor("R1", "50", 600, 0, "a", "b");
        auto doc = load("erc", sheet);
        QVERIFY(doc != nullptr);
        bool found = false;
        for (const qucs_s::erc::Issue& i : qucs_s::erc::check(doc.get()))
            found |= i.message.contains("N1: its S parameter file nowhere.s2p is not found");
        QVERIFY(found);
    }

    // With the fork's ngspice: the block beside the circuit its file was
    // made from, both driven by one source through 50 ohm into 50 ohm, in
    // an ac analysis - the same voltage at every frequency.
    void anAcAnalysisMatchesTheCircuit_data()
    {
        QTest::addColumn<QString>("file");
        QTest::newRow("touchstone 1") << "rc.s2p";
        QTest::newRow("touchstone 2") << "rc_v2.ts";
    }
    void anAcAnalysisMatchesTheCircuit()
    {
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QFETCH(QString, file);
        QucsSettings.NgspiceExecutable = ngspice;
        Sheet sheet;
        sheet.add("<Vac V1 1 0 0 18 -26 0 0 \"1 V\" 1 \"1 kHz\" 0 \"0\" 0 \"0\" 0>");
        sheet.net(30, 0, "in");
        sheet.net(-30, 0, "gnd");
        sheet.resistor("RS1", "50", 300, 0, "in", "a");
        sheet.nport("N1", file, 600, 0, "a", "b");
        sheet.resistor("RL1", "50", 900, 0, "b", "gnd");
        sheet.resistor("RS2", "50", 300, 300, "in", "a2");
        sheet.rcTwoPort("2", 600, 300, "a2", "b2");
        sheet.resistor("RL2", "50", 1300, 300, "b2", "gnd");
        sheet.add("<.AC AC1 1 0 600 0 45 0 0 \"log\" 1 \"100 kHz\" 1 \"100 MHz\" 1 \"16\" 1 \"no\" 0>");
        QString log;
        const auto table = run("acrun", sheet, &log);
        const QVector<double> b = table.value("v(b)").isEmpty() ? table.value("ac.v(b)") : table.value("v(b)");
        const QVector<double> b2 = table.value("v(b2)").isEmpty() ? table.value("ac.v(b2)") : table.value("v(b2)");
        QVERIFY2(b.size() >= 16 && b.size() == b2.size(), qPrintable(log));
        for (int i = 0; i < b.size(); ++i)
            QVERIFY2(std::abs(b.at(i) - b2.at(i)) <= 1e-5 * b2.at(i) + 1e-9, qPrintable(QString("%1: %2 %3").arg(i).arg(b.at(i)).arg(b2.at(i))));
        QVERIFY(b.first() > 0.16 && b.last() < 0.01);   // the low-pass the circuit is
        // The user's folder holds no fit: it is beside the work folder's copy.
        QVERIFY(!QFile::exists(path("rc.nport")));
    }

    // The same pair in a transient: a 1 V step, both outputs alike.
    void aTransientMatchesTheCircuit()
    {
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QucsSettings.NgspiceExecutable = ngspice;
        Sheet sheet;
        sheet.add("<Vpulse V1 1 0 0 18 -26 0 0 \"0 V\" 1 \"1 V\" 1 \"10 ns\" 1 \"1 ms\" 1 \"1 ns\" 0 \"1 ns\" 0>");
        sheet.net(30, 0, "in");
        sheet.net(-30, 0, "gnd");
        sheet.resistor("RS1", "50", 300, 0, "in", "a");
        sheet.nport("N1", "rc.s2p", 600, 0, "a", "b");
        sheet.resistor("RL1", "50", 900, 0, "b", "gnd");
        sheet.resistor("RS2", "50", 300, 300, "in", "a2");
        sheet.rcTwoPort("2", 600, 300, "a2", "b2");
        sheet.resistor("RL2", "50", 1300, 300, "b2", "gnd");
        sheet.add("<.TR TR1 1 0 600 0 75 0 0 \"lin\" 1 \"0\" 1 \"2 us\" 1 \"401\" 0 \"Trapezoidal\" 0 \"2\" 0 \"1 ns\" 0 "
                  "\"1e-16\" 0 \"150\" 0 \"0.001\" 0 \"1 pA\" 0 \"1 uV\" 0 \"26.85\" 0 \"1e-3\" 0 \"1e-6\" 0 \"1\" 0 "
                  "\"CroutLU\" 0 \"no\" 0 \"yes\" 0 \"0\" 0>");
        QString log;
        const auto table = run("tranrun", sheet, &log);
        const QVector<double> b = table.value("v(b)").isEmpty() ? table.value("tran.v(b)") : table.value("v(b)");
        const QVector<double> b2 = table.value("v(b2)").isEmpty() ? table.value("tran.v(b2)") : table.value("v(b2)");
        QVERIFY2(b.size() > 100 && b.size() == b2.size(), qPrintable(log));
        double worst = 0;
        for (int i = 0; i < b.size(); ++i) worst = std::max(worst, std::abs(b.at(i) - b2.at(i)));
        QVERIFY2(worst < 2e-3, qPrintable(QString::number(worst)));
        QVERIFY(std::abs(b.last() - 1.0 / 6) < 1e-3);   // 50 / (50 + 100 + 100 + 50) at the end
    }

    // The block alone between two ports in an S-parameter simulation: its
    // |S21| and |S11| the closed form's.
    void anSpAnalysisGivesTheFilesSParameters()
    {
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QucsSettings.NgspiceExecutable = ngspice;
        Sheet sheet;
        sheet.twoPin("<Pac P1 1 0 0 18 -26 0 0 \"1\" 1 \"50 Ohm\" 1 \"0 dBm\" 0 \"1 GHz\" 0 \"26.85\" 0>", 0, 0, "a", "gnd");
        sheet.nport("N1", "rc.s2p", 300, 0, "a", "b");
        sheet.twoPin("<Pac P2 1 600 0 18 -26 0 0 \"2\" 1 \"50 Ohm\" 1 \"0 dBm\" 0 \"1 GHz\" 0 \"26.85\" 0>", 600, 0, "b", "gnd");
        sheet.add("<.SP SP1 1 0 300 0 79 0 0 \"lin\" 1 \"1 MHz\" 1 \"91 MHz\" 1 \"10\" 1 \"no\" 0 \"1\" 0 \"2\" 0 \"no\" 0 \"no\" 0>");
        QString log;
        const auto table = run("sprun", sheet, &log);
        QStringList names = table.keys();
        const QString f = qucs_s::optimization::resolve(names, "frequency");
        const QString s21 = qucs_s::optimization::resolve(names, "s_2_1");
        const QString s11 = qucs_s::optimization::resolve(names, "s_1_1");
        QVERIFY2(!f.isEmpty() && !s21.isEmpty() && !s11.isEmpty(), qPrintable(names.join(' ') + "\n" + log));
        const QVector<double> fv = table.value(f), s21v = table.value(s21), s11v = table.value(s11);
        QCOMPARE(fv.size(), 10);
        for (int i = 0; i < fv.size(); ++i) {
            cplx e11, e21, e12, e22;
            rcS(fv.at(i), &e11, &e21, &e12, &e22);
            QVERIFY2(std::abs(s21v.at(i) - std::abs(e21)) < 1e-5, qPrintable(QString("%1 %2 %3").arg(fv.at(i)).arg(s21v.at(i)).arg(std::abs(e21))));
            QVERIFY2(std::abs(s11v.at(i) - std::abs(e11)) < 1e-5, qPrintable(QString::number(fv.at(i))));
        }
    }

    // The noise figure .sp computes through the block (the native
    // device's thermal noise) is that through the circuit itself.
    void theNoiseFigureIsTheCircuits()
    {
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QucsSettings.NgspiceExecutable = ngspice;
        QVector<double> nf[2];
        for (int k = 0; k < 2; ++k) {
            Sheet sheet;
            sheet.twoPin("<Pac P1 1 0 0 18 -26 0 0 \"1\" 1 \"50 Ohm\" 1 \"0 dBm\" 0 \"1 GHz\" 0 \"26.85\" 0>", 0, 0, "a", "gnd");
            if (k == 0) sheet.nport("N1", "rc.s2p", 300, 0, "a", "b");
            else sheet.rcTwoPort("1", 300, 300, "a", "b");
            sheet.twoPin("<Pac P2 1 1200 0 18 -26 0 0 \"2\" 1 \"50 Ohm\" 1 \"0 dBm\" 0 \"1 GHz\" 0 \"26.85\" 0>", 1200, 0, "b", "gnd");
            sheet.add("<.SP SP1 1 0 600 0 79 0 0 \"log\" 1 \"1 MHz\" 1 \"100 MHz\" 1 \"3\" 1 \"yes\" 0 \"1\" 0 \"2\" 0 \"no\" 0 \"no\" 0>");
            QString log;
            const auto table = run(k == 0 ? "nfblock" : "nfcircuit", sheet, &log);
            const QString name = qucs_s::optimization::resolve(table.keys(), "nf");
            QVERIFY2(!name.isEmpty(), qPrintable(QStringList(table.keys()).join(' ') + "\n" + log));
            nf[k] = table.value(name);
        }
        QVERIFY(nf[0].size() >= 3 && nf[0].size() == nf[1].size());
        for (int i = 0; i < nf[0].size(); ++i)
            QVERIFY2(std::abs(nf[0].at(i) - nf[1].at(i)) < 1e-3 * std::abs(nf[1].at(i)) + 1e-6,
                     qPrintable(QString("%1 %2").arg(nf[0].at(i)).arg(nf[1].at(i))));
        QVERIFY(nf[1].first() > 1);   // a lossy two-port: a noise figure well above 0 dB
    }

    // In a subcircuit: the marker of the block in the subcircuit's
    // netlist reaches the .control block too.
    void inASubcircuit()
    {
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QucsSettings.NgspiceExecutable = ngspice;
        Sheet sub;
        sub.add("<Port P1 1 -100 0 -23 12 0 0 \"1\" 1 \"analog\" 0 \"v\" 0 \"\" 0>");
        sub.add("<Port P2 1 700 0 4 12 0 2 \"2\" 1 \"analog\" 0 \"v\" 0 \"\" 0>");
        sub.net(-100, 0, "p");
        sub.net(700, 0, "q");
        sub.nport("N1", "rc.s2p", 300, 0, "p", "q");
        QVERIFY(write(path("blk.sch"), sub.text(path("blk.sch"))));
        Sheet sheet;
        sheet.add("<Vac V1 1 0 0 18 -26 0 0 \"1 V\" 1 \"1 kHz\" 0 \"0\" 0 \"0\" 0>");
        sheet.net(30, 0, "in");
        sheet.net(-30, 0, "gnd");
        sheet.resistor("RS1", "50", 300, 0, "in", "a");
        sheet.add("<Sub SUB1 1 600 0 -26 40 0 0 \"blk.sch\" 0>");
        sheet.resistor("RL1", "50", 1000, 0, "b", "gnd");
        sheet.add("<.AC AC1 1 0 600 0 45 0 0 \"lin\" 1 \"1 MHz\" 1 \"1 MHz\" 1 \"1\" 1 \"no\" 0>");
        // The subcircuit's pins: found on the loaded symbol.
        auto doc = load("subtop", sheet);
        QVERIFY(doc != nullptr);
        Component* s1 = find(doc.get(), "SUB1");
        QVERIFY(s1 != nullptr);
        QCOMPARE(s1->Ports.size(), 2);
        sheet.net(s1->Ports.at(0)->x + 600, s1->Ports.at(0)->y, "a");
        sheet.net(s1->Ports.at(1)->x + 600, s1->Ports.at(1)->y, "b");
        QString log;
        const auto table = run("subtop", sheet, &log);
        const QVector<double> b = table.value("v(b)").isEmpty() ? table.value("ac.v(b)") : table.value("v(b)");
        QVERIFY2(b.size() == 1, qPrintable(log));
        QVERIFY2(std::abs(b.first() - 0.1507653) < 1e-5, qPrintable(QString::number(b.first(), 'g', 10)));
    }

    // The shipped example: its netlist has the block, and with the fork's
    // ngspice both of its paths give the same output.
    void theNportExample()
    {
        const QString example = QStringLiteral(QUCS_EXAMPLES_DIR "/ngspice/NGspice features/RC_touchstone_nport.sch");
        QVERIFY(QFile::exists(example));
        const QString copyDir = path("example");
        QVERIFY(QDir().mkpath(copyDir));
        for (const QString& f : {QStringLiteral("RC_touchstone_nport.sch"), QStringLiteral("rctwoport.s2p")})
            QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/ngspice/NGspice features/") + f, copyDir + "/" + f));
        Module::registerModules();
        auto doc = std::make_unique<Schematic>(nullptr, copyDir + "/RC_touchstone_nport.sch");
        QVERIFY(doc->loadDocument());
        const QString net = netlistOf(doc.get());
        QVERIFY2(net.contains("\nN1 _net0 out1 0 N1_snp\n") || net.contains(" out1 0 N1_snp\n"), qPrintable(net));
        QVERIFY(net.contains("\npre_snp -native 'touchstone/ts_"));
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QucsSettings.NgspiceExecutable = ngspice;
        QucsApp app(false);
        MainGuard guard(&app);
        QVERIFY(simulate(app, copyDir + "/RC_touchstone_nport.sch") != nullptr);
        const auto table = qucs_s::optimization::readDataset(copyDir + "/RC_touchstone_nport.dat.ngspice");
        const QVector<double> a1 = table.value("ac.v(out1)"), a2 = table.value("ac.v(out2)");
        const QVector<double> t1 = table.value("tran.v(out1)"), t2 = table.value("tran.v(out2)");
        QCOMPARE(a1.size(), 61);
        QCOMPARE(a1.size(), a2.size());
        QVERIFY(t1.size() > 100 && t1.size() == t2.size());
        for (int i = 0; i < a1.size(); ++i) QVERIFY(std::abs(a1.at(i) - a2.at(i)) <= 1e-5 * a2.at(i));
        for (int i = 0; i < t1.size(); ++i) QVERIFY(std::abs(t1.at(i) - t2.at(i)) < 2e-3);
        QVERIFY(!QFile::exists(copyDir + "/rctwoport.nport"));
    }

    // A two-port of 200,000 frequencies (24 MB): its readings - what the
    // schematic's check asks of a transfer function's and a data block's
    // file - quick, and made once while the file stays as it is; changed,
    // read again. The check runs 400 ms after each edit, and read the file
    // at 2.4 MB/s, three times for a transfer function: 10 s an edit.
    void aLargeFileIsReadQuicklyAndOnce()
    {
        // (Read in 0.7 s here; each reading's lines split by a
        // QRegularExpression, 3.5 s a reading.) The first reading's time is
        // judged in Release alone: sanitized at -O0, as CI's Linux job builds,
        // it took 8.4 s. GCC before 14 has no __has_feature, so
        // __SANITIZE_ADDRESS__ is asked first. Read again, it is judged
        // everywhere.
#if defined(__SANITIZE_ADDRESS__)
        constexpr bool judged = false;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
        constexpr bool judged = false;
#else
        constexpr bool judged = true;
#endif
#else
        constexpr bool judged = true;
#endif
        QString text = QStringLiteral("! large\n# Hz S RI R 50\n");
        text.reserve(25000000);
        for (int i = 0; i < 200000; ++i)
            text += QStringLiteral("%1 0.6659 -0.0156 0.3325 -0.0156 0.3325 -0.0156 0.6659 -0.0156\n").arg(1e5 + 1e3 * i, 0, 'e', 9);
        const QString file = path("large.s2p");
        QVERIFY(write(file, text));
        const auto readAll = [&file](int* widest, int* blank, int* five, bool* noise, bool* reads) {
            int line = 0;
            *widest = ts::widestDataLine(file, &line);
            *blank = ts::blankLineInsideFrame(file, 9);
            *five = ts::fiveNumberLine(file);
            *noise = ts::hasNoiseData(file, 2);
            *reads = ts::readsAsPorts(file, 2);
        };
        int widest = 0, blank = -1, five = -1;
        bool noise = true, reads = false;
        QElapsedTimer t;
        t.start();
        readAll(&widest, &blank, &five, &noise, &reads);
        const qint64 first = t.elapsed();
        QCOMPARE(widest, 9);
        QCOMPARE(blank, 0);
        QCOMPARE(five, 0);
        QVERIFY(!noise && reads);
        t.restart();
        for (int k = 0; k < 20; ++k) readAll(&widest, &blank, &five, &noise, &reads);
        const qint64 again = t.elapsed();
        qInfo("24 MB read in %lld ms; 20 times again in %lld ms", first, again);
        if (judged) QVERIFY2(first < 3000, qPrintable(QString::number(first)));
        QVERIFY2(again < std::max<qint64>(first / 4, 200), qPrintable(QString::number(again)));
        // Changed - a blank line inside its first frequency's rows -: read
        // again, the line found.
        QVERIFY(write(file, text.replace(QStringLiteral(" 0.3325 -0.0156 0.3325"), QStringLiteral(" 0.3325\n\n-0.0156 0.3325"))));
        QCOMPARE(ts::blankLineInsideFrame(file, 9), 4);
    }

    // A no-break or thin space between two numbers joins them into a word
    // that is no number, as a regular expression's \s split them and xfer
    // stops scanning there: one number on the line, not nine, and the file
    // no two-port.
    void aNoBreakSpaceJoinsTwoNumbers()
    {
        for (const QChar space : {QChar(0x00A0), QChar(0x2009)}) {
            const QString file = path(QStringLiteral("joined_%1.s2p").arg(int(space.unicode())));
            QVERIFY(write(file, QStringLiteral("# Hz S RI R 50\n1e9 0.5") + space + QStringLiteral("0.1 0.2 0.3 0.4 0.5 0.6 0.7\n")));
            QCOMPARE(ts::widestDataLine(file), 1);
            QVERIFY(!ts::readsAsPorts(file, 2));
        }
        // The same with a plain space: nine numbers, a two-port.
        QVERIFY(write(path("plain.s2p"), "# Hz S RI R 50\n1e9 0.5 0.1 0.2 0.3 0.4 0.5 0.6 0.7\n"));
        QCOMPARE(ts::widestDataLine(path("plain.s2p")), 9);
        QVERIFY(ts::readsAsPorts(path("plain.s2p"), 2));
    }

    // Past the network data's last frequency, a frequency at it or below
    // begins the noise rows, which xfer does not read: nothing after them
    // counts - not a row of five above the last frequency, nor a blank line
    // or a row of nine after it.
    void nothingAfterTheNoiseRowsCounts()
    {
        const QString file = path("noise_then.s2p");
        QVERIFY(write(file, "# Hz S RI R 50\n"
                            "1e9 0.9 0 0.1 0 0.1 0 0.9 0\n"
                            "2e9 0.8 0 0.2 0 0.2 0 0.8 0\n"
                            "1e9 1.5 0.5 0 50\n"
                            "3e9 1.2 0.4 0 50\n"
                            "\n"
                            "5e9 0.7 0 0.3 0 0.3 0 0.7 0\n"));
        QVERIFY(ts::hasNoiseData(file, 2));
        QCOMPARE(ts::blankLineInsideFrame(file, 9), 0);
        QCOMPARE(ts::fiveNumberLine(file), 0);
    }

    // The widest data line (what xfer reads of a line), and where
    // analog.cm is for an ngspice: in $SPICE_LIB_DIR, beside the
    // executable, in ../lib/ngspice; the .spiceinit line for it.
    void theWidestLineAndTheCodeModel()
    {
        int line = 0;
        QCOMPARE(ts::widestDataLine(path("rc.s2p"), &line), 9);
        QCOMPARE(line, 3);
        QVERIFY(write(path("wide.s3p"), "! three ports on one line\n# Hz S RI R 50\n"
                                        "1e6 1 0 0 0 0 0 0 0 1 0 0 0 0 0 0 0 1 0 ! a comment\n"));
        QCOMPARE(ts::widestDataLine(path("wide.s3p"), &line), 19);
        QCOMPARE(line, 3);
        QCOMPARE(ts::widestDataLine(path("nowhere.s2p")), 0);
        // The numbers before a word alone, as a C reader scans them.
        QVERIFY(write(path("word.s2p"), "# Hz S RI R 50\n1e6 1 0 x 0 0 0 1 0 0 0 0 0\n"));
        QCOMPARE(ts::widestDataLine(path("word.s2p"), &line), 3);
        // A blank line inside one frequency's rows (span 19 for three
        // ports), not one between frequencies.
        const QString row3 = "1e6 1 0 0 0 0 0\n 0 0 1 0 0 0\n 0 0 0 0 1 0\n";
        QVERIFY(write(path("gap.s3p"), "# Hz S RI R 50\n" + row3 + "\n" + QString(row3).replace("1e6", "2e6")));
        QCOMPARE(ts::blankLineInsideFrame(path("gap.s3p"), 19), 0);
        QVERIFY(write(path("split.s3p"), "# Hz S RI R 50\n1e6 1 0 0 0 0 0\n 0 0 1 0 0 0\n\n 0 0 0 0 1 0\n"));
        QCOMPARE(ts::blankLineInsideFrame(path("split.s3p"), 19), 4);
        QCOMPARE(ts::blankLineInsideFrame(path("nowhere.s3p"), 19), 0);
        // A two-port's noise rows, which xfer does not read: a blank line
        // after them (5 k numbers, no multiple of 9) or among them is no
        // blank line inside a frequency's rows.
        QVERIFY(write(path("rc_noise_blank.s2p"), rcTouchstone1() + kNoiseRows + "\n"));
        QCOMPARE(ts::blankLineInsideFrame(path("rc_noise_blank.s2p"), 9), 0);
        QVERIFY(write(path("rc_noise_gap.s2p"), rcTouchstone1() + "1e5 1.5 0.2 30 0.4\n\n1e6 1.8 0.25 45 0.45\n"));
        QCOMPARE(ts::blankLineInsideFrame(path("rc_noise_gap.s2p"), 9), 0);
        QVERIFY(write(path("rc_split.s2p"), "# Hz S RI R 50\n1e6 1 0 0 0\n\n0 0 1 0\n"));
        QCOMPARE(ts::blankLineInsideFrame(path("rc_split.s2p"), 9), 3);
        // A noise row at the last network frequency starts the noise rows
        // too: a blank line after it is none of the network's.
        QVERIFY(write(path("rc_noise_last_blank.s2p"), rcTouchstone1() + "1e8 2.5 0.3 60 0.5\n\n"));
        QCOMPARE(ts::blankLineInsideFrame(path("rc_noise_last_blank.s2p"), 9), 0);

        // A two-port's line of five numbers before its noise rows, which
        // xfer takes for the first noise row: frames written five and four
        // to a line, or one such frame partway.
        QString fiveFour, onePartway;
        int rowsSeen = 0;
        for (const QString& line : rcTouchstone1().split('\n', Qt::SkipEmptyParts)) {
            const QStringList w = line.split(' ', Qt::SkipEmptyParts);
            if (w.size() != 9 || line.startsWith('!') || line.startsWith('#')) {
                fiveFour += line + "\n";
                onePartway += line + "\n";
                continue;
            }
            const QString split = w.mid(0, 5).join(' ') + "\n" + w.mid(5).join(' ') + "\n";
            fiveFour += split;
            onePartway += ++rowsSeen == 11 ? split : line + "\n";
        }
        QVERIFY(write(path("rc_five.s2p"), fiveFour));
        QCOMPARE(ts::fiveNumberLine(path("rc_five.s2p")), 3);
        QVERIFY(write(path("rc_five_partway.s2p"), onePartway));
        QCOMPARE(ts::fiveNumberLine(path("rc_five_partway.s2p")), 13);
        QVERIFY(write(path("rc_noise_rows.s2p"), rcTouchstone1() + kNoiseRows));
        QCOMPARE(ts::fiveNumberLine(path("rc_noise_rows.s2p")), 0);
        QCOMPARE(ts::fiveNumberLine(path("rc_noise_last_blank.s2p")), 0);
        QCOMPARE(ts::fiveNumberLine(path("rc.s2p")), 0);
        QVERIFY(write(path("rc_split_noblank.s2p"), "# Hz S RI R 50\n1e6 1 0 0 0\n0 0 1 0\n"));
        QCOMPARE(ts::fiveNumberLine(path("rc_split_noblank.s2p")), 2);
        // Frames of four and five: the five a frame's second line.
        QString fourFive, lastFourFive;
        rowsSeen = 0;
        for (const QString& line : rcTouchstone1().split('\n', Qt::SkipEmptyParts)) {
            const QStringList w = line.split(' ', Qt::SkipEmptyParts);
            if (w.size() != 9 || line.startsWith('!') || line.startsWith('#')) {
                fourFive += line + "\n";
                lastFourFive += line + "\n";
                continue;
            }
            const QString split = w.mid(0, 4).join(' ') + "\n" + w.mid(4).join(' ') + "\n";
            fourFive += split;
            lastFourFive += ++rowsSeen == 31 ? split : line + "\n";
        }
        QVERIFY(write(path("rc_four_five.s2p"), fourFive));
        QCOMPARE(ts::fiveNumberLine(path("rc_four_five.s2p")), 4);
        QVERIFY(write(path("rc_four_five_last.s2p"), lastFourFive));
        QCOMPARE(ts::fiveNumberLine(path("rc_four_five_last.s2p")), 34);
        // A noise row above the last frequency, off the specification: xfer
        // reads every frame before it, and loses nothing.
        QVERIFY(write(path("rc_noise_above.s2p"), rcTouchstone1() + "2e8 2.5 0.3 60 0.5\n3e8 2.6 0.3 61 0.5\n"));
        QCOMPARE(ts::fiveNumberLine(path("rc_noise_above.s2p")), 0);
        // A two-port written five numbers to every line, 30 frames (54
        // lines of five): no rows of rising frequencies - xfer reads no
        // frame at all.
        {
            QString numbers;
            for (const QString& line : rcTouchstone1().split('\n', Qt::SkipEmptyParts))
                if (!line.startsWith('!') && !line.startsWith('#')) numbers += line + ' ';
            QStringList all = numbers.split(' ', Qt::SkipEmptyParts).mid(0, 30 * 9);
            QString fives = "# Hz S RI R 50\n";
            for (qsizetype i = 0; i < all.size(); i += 5) fives += all.mid(i, 5).join(' ') + "\n";
            QVERIFY(write(path("rc_fives.s2p"), fives));
            QCOMPARE(ts::fiveNumberLine(path("rc_fives.s2p")), 2);
        }
        // Noise rows above the last frequency that do not rise: refused.
        QVERIFY(write(path("rc_noise_above_falling.s2p"), rcTouchstone1() + "2e8 2.5 0.3 60 0.5\n1e6 2.6 0.3 61 0.5\n"));
        QCOMPARE(ts::fiveNumberLine(path("rc_noise_above_falling.s2p")), 34);
        // ... but with network data after it, the data is lost.
        QVERIFY(write(path("rc_five_then_data.s2p"), rcTouchstone1() + "2e8 2.5 0.3 60 0.5\n3e8 0 0 1 0 1 0 0 0\n"));
        QCOMPARE(ts::fiveNumberLine(path("rc_five_then_data.s2p")), 34);

        const QByteArray saved = qgetenv("SPICE_LIB_DIR");
        qunsetenv("SPICE_LIB_DIR");
        const auto touch = [](const QString& file) { return QDir().mkpath(QFileInfo(file).absolutePath()) && write(file, "x"); };
        // a build that is not installed: codemodels beside the executable
        QVERIFY(touch(path("cm1/bin/ngspice")) && touch(path("cm1/bin/codemodels/analog.cm")));
        QCOMPARE(ts::analogCodeModel(path("cm1/bin/ngspice")), QDir::cleanPath(path("cm1/bin/codemodels/analog.cm")));
        // an installed one: ../lib/ngspice
        QVERIFY(touch(path("cm2/bin/ngspice")) && touch(path("cm2/lib/ngspice/analog.cm")));
        QCOMPARE(ts::analogCodeModel(path("cm2/bin/ngspice")), QDir::cleanPath(path("cm2/lib/ngspice/analog.cm")));
        QVERIFY(touch(path("cm3/bin/ngspice")));
        QVERIFY(ts::analogCodeModel(path("cm3/bin/ngspice")).isEmpty());
#ifndef Q_OS_WIN
        // a link to the executable: where it is (a ~/bin link to a build)
        QVERIFY(QDir().mkpath(path("cm4/bin")));
        QVERIFY(QFile::link(path("cm1/bin/ngspice"), path("cm4/bin/ngspice")));
        QCOMPARE(QFileInfo(ts::analogCodeModel(path("cm4/bin/ngspice"))).canonicalFilePath(),
                 QFileInfo(path("cm1/bin/codemodels/analog.cm")).canonicalFilePath());
#endif
        // $SPICE_LIB_DIR first
        qputenv("SPICE_LIB_DIR", path("cm2/lib/ngspice/..").toUtf8());
        QVERIFY(touch(path("cm2/lib/codemodels/analog.cm")));
        QCOMPARE(ts::analogCodeModel(path("cm1/bin/ngspice")), QDir::cleanPath(path("cm2/lib/codemodels/analog.cm")));
        qunsetenv("SPICE_LIB_DIR");

        QCOMPARE(ts::spiceinitLines("R1 1 0 1\n", path("cm2/bin/ngspice")), QString());
        QCOMPARE(ts::spiceinitLines("x\n" + ts::codeModelMarker() + "y\n", path("cm2/bin/ngspice")),
                 QStringLiteral("codemodel '%1'\n").arg(QDir::cleanPath(path("cm2/lib/ngspice/analog.cm"))));
        QVERIFY(ts::spiceinitLines(ts::codeModelMarker(), path("cm3/bin/ngspice")).isEmpty());
        QCOMPARE(ts::codeModelLine(path("cm2/bin/ngspice")),
                 QStringLiteral("codemodel '%1'").arg(QDir::cleanPath(path("cm2/lib/ngspice/analog.cm"))));
        QVERIFY(ts::codeModelLine(path("cm3/bin/ngspice")).isEmpty());
        if (!saved.isNull()) qputenv("SPICE_LIB_DIR", saved);
    }

    // The Touchstone transfer's netlist: span and offset of the element,
    // r_i and db always given, the port types; what xfer would read wrong
    // refused, in the netlist and by Check Schematic.
    void theXferNetlist()
    {
        Sheet sheet;
        sheet.add("<Vac V1 1 0 0 18 -26 0 0 \"1 V\" 1 \"1 kHz\" 0 \"0\" 0 \"0\" 0>");
        sheet.net(30, 0, "in");
        sheet.net(-30, 0, "gnd");
        sheet.xfer("XF1", "rc.s2p", 300, 0, {"in", "gnd", "out", "gnd"});
        sheet.resistor("RL", "1k", 600, 0, "out", "gnd");
        sheet.add("<.AC AC1 1 0 300 0 45 0 0 \"log\" 1 \"1 MHz\" 1 \"10 MHz\" 1 \"2\" 1 \"no\" 0>");
        auto doc = load("xfernet", sheet);
        QVERIFY(doc != nullptr);
        Component* xf = find(doc.get(), "XF1");
        QVERIFY(xf != nullptr);
        QCOMPARE(xf->Ports.size(), 4);
        const auto model = [&](const QString& file, const QString& rest) {
            return QStringLiteral("\n.model XF1_xfer xfer(file=\"%1\" %2)\n").arg(QFileInfo(path(file)).canonicalFilePath(), rest);
        };
        QString net = netlistOf(doc.get());
        QVERIFY2(net.contains("\nAXF1 %vd(in 0) %vd(out 0) XF1_xfer" + model("rc.s2p", "span=9 offset=3 r_i=true db=false")),
                 qPrintable(net));
        QVERIFY(net.contains(ts::codeModelMarker()));
        const auto set = [&](const QString& prop, const QString& value) { xf->getProperty(prop)->Value = value; };

        set("Row", "1"); set("Column", "2");
        QVERIFY2(netlistOf(doc.get()).contains(model("rc.s2p", "span=9 offset=5 r_i=true db=false")), qPrintable(net));
        set("Row", "2"); set("Column", "2");
        QVERIFY(netlistOf(doc.get()).contains(model("rc.s2p", "span=9 offset=7 r_i=true db=false")));
        set("Format", "db");
        QVERIFY(netlistOf(doc.get()).contains(model("rc.s2p", "span=9 offset=7 r_i=false db=true")));
        set("Format", "auto"); set("Row", "2"); set("Column", "1");
        set("Input", "id"); set("Output", "id");
        QVERIFY(netlistOf(doc.get()).contains("\nAXF1 %id(in 0) %id(out 0) XF1_xfer\n"));
        set("Input", "vd"); set("Output", "vd");
        // the option line's words in any case: given explicitly
        set("File", "rc_ma.s2p");
        QVERIFY(netlistOf(doc.get()).contains(model("rc_ma.s2p", "span=9 offset=3 r_i=false db=false")));
        set("File", "rc_db.s2p");
        QVERIFY(netlistOf(doc.get()).contains(model("rc_db.s2p", "span=9 offset=3 r_i=false db=true")));
        // three ports, four values to a line: row by row
        QVERIFY(write(path("three.s3p"), "# Hz Y RI R 50\n1e6 1 0 2 0 3 0\n 4 0 5 0 6 0\n 7 0 8 0 9 0\n"));
        set("File", "three.s3p");
        QVERIFY(netlistOf(doc.get()).contains(model("three.s3p", "span=19 offset=7 r_i=true db=false")));
        set("Row", "3"); set("Column", "3");
        QVERIFY(netlistOf(doc.get()).contains(model("three.s3p", "span=19 offset=17 r_i=true db=false")));

        // refused: the reason in the netlist, no model; and Check Schematic's
        const auto refused = [&](const QString& file, const QString& said) {
            set("File", file);
            const QString n = netlistOf(doc.get());
            bool erc = false;
            for (const qucs_s::erc::Issue& i : qucs_s::erc::check(doc.get()))
                erc |= i.severity == qucs_s::erc::Severity::Error && i.message.startsWith("XF1: ") && i.message.contains(said);
            const QStringList why = ts::refusals(n);
            return why.size() == 1 && why.first().startsWith("XF1: ") && why.first().contains(said) && !n.contains(".model XF1_xfer")
                && erc && !n.contains(ts::codeModelMarker());
        };
        set("Row", "2"); set("Column", "1");
        QVERIFY(refused("rc_mhz.s2p", "gives its frequencies in MHz: ngspice's xfer reads the unit and does not apply it"));
        QVERIFY(refused("rc_v2.ts", "is a Touchstone 2 file"));
        QVERIFY(refused("wide.s3p", "line 3 of wide.s3p holds 19 numbers"));
        set("Row", "3");
        QVERIFY(refused("rc.s2p", "Row is \"3\": a port of the file, from 1 to 2"));
        set("Row", "2");
        set("Format", "polar");
        QVERIFY(refused("rc.s2p", "Format is \"polar\""));
        set("Format", "auto");
        QVERIFY(write(path("noline.s2p"), "1e6 1 0 0 0 0 0 1 0\n"));
        QVERIFY(refused("noline.s2p", "in GHz (no option line: the default)"));
        QVERIFY(refused("indented.s2p", "the option line of indented.s2p starts after blanks"));
        QVERIFY(refused("split.s3p", "line 4 of split.s3p is blank inside one frequency's rows"));
        QVERIFY(refused("rc_five.s2p", "line 3 of rc_five.s2p holds five numbers: ngspice's xfer takes a two-port's line"));
        QVERIFY(refused("rc_split_noblank.s2p", "line 2 of rc_split_noblank.s2p holds five numbers"));
        QVERIFY(refused("rc_four_five.s2p", "line 4 of rc_four_five.s2p holds five numbers"));
        QVERIFY(refused("rc_fives.s2p", "line 2 of rc_fives.s2p holds five numbers"));
        QVERIFY(refused("rc_noise_above_falling.s2p", "and noise rows from the last frequency or below, rising"));
        set("File", "rc_noise_above.s2p");
        QVERIFY(ts::refusals(netlistOf(doc.get())).isEmpty());
        set("File", "rc_noise_rows.s2p");
        QVERIFY(ts::refusals(netlistOf(doc.get())).isEmpty());
        set("File", "gap.s3p");
        QVERIFY(ts::refusals(netlistOf(doc.get())).isEmpty());
        set("File", "rc_noise_blank.s2p");
        QVERIFY(ts::refusals(netlistOf(doc.get())).isEmpty());
        set("File", "rc.s2p");
        for (const qucs_s::erc::Issue& i : qucs_s::erc::check(doc.get())) QVERIFY2(!i.message.startsWith("XF1"), qPrintable(i.message));
    }

    // Check Schematic: a transfer beside a transient analysis is warned of
    // (xfer is a flat gain there); with the check of commands on, the line
    // Qucs-S writes into the work folder's .spiceinit for the transfer is
    // not taken for one of the user's.
    void theXferWarningsAndTheSpiceinit()
    {
        Sheet sheet;
        sheet.add("<Vac V1 1 0 0 18 -26 0 0 \"1 V\" 1 \"1 kHz\" 0 \"0\" 0 \"0\" 0>");
        sheet.net(30, 0, "in");
        sheet.net(-30, 0, "gnd");
        sheet.xfer("XF1", "rc.s2p", 300, 0, {"in", "gnd", "out", "gnd"});
        sheet.resistor("RL", "1k", 600, 0, "out", "gnd");
        sheet.add("<.AC AC1 1 0 300 0 45 0 0 \"log\" 1 \"1 MHz\" 1 \"10 MHz\" 1 \"2\" 1 \"no\" 0>");
        auto doc = load("xferwarn", sheet);
        QVERIFY(doc != nullptr);
        const auto warned = [&] {
            for (const qucs_s::erc::Issue& i : qucs_s::erc::check(doc.get()))
                if (i.severity == qucs_s::erc::Severity::Warning && i.message.startsWith("XF1: ngspice's xfer has no transient model"))
                    return true;
            return false;
        };
        QVERIFY(!warned());
        sheet.add("<.TR TR1 1 0 500 0 45 0 0 \"lin\" 1 \"0\" 1 \"1 us\" 1 \"11\" 0 \"no\" 0>");
        doc = load("xferwarn", sheet);
        QVERIFY(doc != nullptr);
        QVERIFY(warned());

        // The work folder's .spiceinit as a run with the transfer leaves it.
        const QString cm = path("cmrun/bin/codemodels/analog.cm");
        QVERIFY(QDir().mkpath(QFileInfo(cm).absolutePath()) && write(cm, "x") && write(path("cmrun/bin/ngspice"), "x"));
        const QString savedExe = QucsSettings.NgspiceExecutable;
        const bool savedCheck = QucsSettings.CheckCommands;
        QucsSettings.NgspiceExecutable = path("cmrun/bin/ngspice");
        const QString init = QDir(misc::scratchDirFor(doc->getDocName())).filePath(".spiceinit");
        QVERIFY(write(init, "\n" + ts::codeModelLine(QucsSettings.NgspiceExecutable) + "\n\n"));
        QVERIFY2(qucs_s::erc::commandsRun(doc.get()).isEmpty(), qPrintable(qucs_s::erc::commandsRun(doc.get()).join('\n')));
        // another codemodel line is the user's, and said
        QVERIFY(write(init, "codemodel '/elsewhere/mine.cm'\n"));
        QCOMPARE(qucs_s::erc::commandsRun(doc.get()).size(), 1);
        QFile::remove(init);
        QucsSettings.NgspiceExecutable = savedExe;
        QucsSettings.CheckCommands = savedCheck;
    }

    // With the fork's ngspice: a file whose elements all differ (not
    // reciprocal), a two-port and a three-port written over several lines,
    // each element given by its own transfer, as a complex number.
    void anXferGivesEachElementInPhase()
    {
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QucsSettings.NgspiceExecutable = ngspice;
        const auto element = [](int i, int j) { return cplx(0.1 * i + 0.03 * j, 0.05 * i - 0.07 * j); };
        // (the same at each frequency: whatever xfer interpolates)
        const auto file = [&](int n) {
            QString text = "! every element its own\n# Hz S RI R 50\n";
            for (const char* f : {"1e5", "1e6", "1e7"}) {
                QStringList values;
                const auto add = [&](int i, int j) { values << QString::number(element(i, j).real()) << QString::number(element(i, j).imag()); };
                if (n == 2) {
                    add(1, 1); add(2, 1); add(1, 2); add(2, 2);
                    text += QString(f) + " " + values.join(' ') + "\n";
                } else {
                    for (int i = 1; i <= n; ++i) {
                        values.clear();
                        for (int j = 1; j <= n; ++j) add(i, j);
                        text += (i == 1 ? QString(f) : QString(" ")) + " " + values.join(' ') + "\n";
                    }
                }
            }
            return text;
        };
        QVERIFY(write(path("skew.s2p"), file(2)));
        QVERIFY(write(path("skew.s3p"), file(3)));
        Sheet sheet;
        sheet.add("<Vac V1 1 0 0 18 -26 0 0 \"1 V\" 1 \"1 kHz\" 0 \"0\" 0 \"0\" 0>");
        sheet.net(30, 0, "in");
        sheet.net(-30, 0, "gnd");
        QStringList names;
        int y = 0;
        for (int n : {2, 3})
            for (int i = 1; i <= n; ++i)
                for (int j = 1; j <= n; ++j) {
                    const QString name = QStringLiteral("x%1p%2%3").arg(n).arg(i).arg(j);
                    y += 200;
                    sheet.xfer("XF" + name, QStringLiteral("skew.s%1p").arg(n), 300, y, {"in", "gnd", name, "gnd"},
                               QString::number(i), QString::number(j));
                    sheet.resistor("R" + name, "1k", 600, y, name, "gnd");
                    names << name;
                }
        sheet.add("<.AC AC1 1 0 900 0 45 0 0 \"log\" 1 \"100 kHz\" 1 \"10 MHz\" 1 \"5\" 1 \"no\" 0>");
        QString log;
        const auto table = run("xferphase", sheet, &log);
        const QString dat = read(path("xferphase.dat.ngspice"));
        for (const QString& name : std::as_const(names)) {
            const int i = name.mid(3, 1).toInt(), j = name.mid(4, 1).toInt();
            const QVector<cplx> v = complexOf(dat, "v(" + name + ")");
            QVERIFY2(v.size() == 5, qPrintable(name + "\n" + log));
            for (const cplx& z : v)
                QVERIFY2(std::abs(z - element(i, j)) < 1e-9,
                         qPrintable(QString("%1: %2%3j%4, not S%5%6").arg(name).arg(z.real()).arg(z.imag() < 0 ? "" : "+").arg(z.imag()).arg(i).arg(j)));
        }
    }

    // With the fork's ngspice: the transfer's output is the file's element
    // at each of its frequencies - S21 that of the circuit itself, driven
    // through 50 ohm into 50 ohm with twice the voltage; S11 the closed
    // form's -, whatever the format and the case of the option line.
    void anXferGivesTheFilesElement_data()
    {
        QTest::addColumn<QString>("file");
        QTest::addColumn<QString>("row");
        QTest::addColumn<QString>("column");
        QTest::newRow("RI, S21") << "rc.s2p" << "2" << "1";
        QTest::newRow("ma in lower case, S21") << "rc_ma.s2p" << "2" << "1";
        QTest::newRow("DB, S21") << "rc_db.s2p" << "2" << "1";
        QTest::newRow("RI, S11") << "rc.s2p" << "1" << "1";
    }
    void anXferGivesTheFilesElement()
    {
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QFETCH(QString, file);
        QFETCH(QString, row);
        QFETCH(QString, column);
        QucsSettings.NgspiceExecutable = ngspice;
        Sheet sheet;
        sheet.add("<Vac V1 1 0 0 18 -26 0 0 \"1 V\" 1 \"1 kHz\" 0 \"0\" 0 \"0\" 0>");
        sheet.net(30, 0, "in");
        sheet.net(-30, 0, "gnd");
        sheet.xfer("XF1", file, 300, 0, {"in", "gnd", "b", "gnd"}, row, column);
        sheet.resistor("RL1", "1k", 600, 0, "b", "gnd");
        sheet.add("<Vac V2 1 0 300 18 -26 0 0 \"2 V\" 1 \"1 kHz\" 0 \"0\" 0 \"0\" 0>");
        sheet.net(30, 300, "in2");
        sheet.net(-30, 300, "gnd");
        sheet.resistor("RS2", "50", 300, 300, "in2", "a2");
        sheet.rcTwoPort("2", 600, 300, "a2", "b2");
        sheet.resistor("RL2", "50", 1300, 300, "b2", "gnd");
        // the file's own frequencies: 100 kHz .. 100 MHz, ten a decade
        sheet.add("<.AC AC1 1 0 600 0 45 0 0 \"log\" 1 \"100 kHz\" 1 \"100 MHz\" 1 \"31\" 1 \"no\" 0>");
        QString log;
        const auto table = run("xferrun", sheet, &log);
        const QVector<double> b = table.value("v(b)").isEmpty() ? table.value("ac.v(b)") : table.value("v(b)");
        const QVector<double> b2 = table.value("v(b2)").isEmpty() ? table.value("ac.v(b2)") : table.value("v(b2)");
        QVERIFY2(b.size() == 31 && b2.size() == 31, qPrintable(log));
        const QVector<double> f = rcFrequencies();
        for (int i = 0; i < b.size(); ++i) {
            cplx s11, s21, s12, s22;
            rcS(f.at(i), &s11, &s21, &s12, &s22);
            const double expected = row == "1" ? std::abs(s11) : b2.at(i);
            QVERIFY2(std::abs(b.at(i) - expected) <= 1e-6 * expected,
                     qPrintable(QString("%1 Hz: %2, not %3\n%4").arg(f.at(i)).arg(b.at(i)).arg(expected).arg(log)));
            if (row != "1") QVERIFY(std::abs(b2.at(i) - std::abs(s21)) <= 1e-6 * std::abs(s21));
        }
    }

    // A file xfer would read wrong is refused: the run does not start, and
    // says why.
    void aRefusedXferStopsTheRun()
    {
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QucsSettings.NgspiceExecutable = ngspice;
        Sheet sheet;
        sheet.add("<Vac V1 1 0 0 18 -26 0 0 \"1 V\" 1 \"1 kHz\" 0 \"0\" 0 \"0\" 0>");
        sheet.net(30, 0, "in");
        sheet.net(-30, 0, "gnd");
        sheet.xfer("XF1", "rc_mhz.s2p", 300, 0, {"in", "gnd", "b", "gnd"});
        sheet.resistor("RL1", "1k", 600, 0, "b", "gnd");
        sheet.add("<.AC AC1 1 0 600 0 45 0 0 \"log\" 1 \"100 kHz\" 1 \"100 MHz\" 1 \"31\" 1 \"no\" 0>");
        QString log;
        const auto table = run("xferrefused", sheet, &log);
        QVERIFY2(table.value("ac.v(b)").isEmpty() && table.value("v(b)").isEmpty(), qPrintable(log));
        QVERIFY2(log.contains("The netlist cannot be simulated as it is:\nXF1: rc_mhz.s2p gives its frequencies in MHz"),
                 qPrintable(log));
    }

    // The shipped example of the transfer: its netlist, and with the
    // fork's ngspice the block's output on the circuit's.
    void theXferExample()
    {
        const QString example = QStringLiteral(QUCS_EXAMPLES_DIR "/ngspice/NGspice features/RC_touchstone_xfer.sch");
        QVERIFY(QFile::exists(example));
        const QString copyDir = path("xferexample");
        QVERIFY(QDir().mkpath(copyDir));
        for (const QString& f : {QStringLiteral("RC_touchstone_xfer.sch"), QStringLiteral("rctwoport.s2p")})
            QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/ngspice/NGspice features/") + f, copyDir + "/" + f));
        Module::registerModules();
        auto doc = std::make_unique<Schematic>(nullptr, copyDir + "/RC_touchstone_xfer.sch");
        QVERIFY(doc->loadDocument());
        const QString net = netlistOf(doc.get());
        QVERIFY2(net.contains(" XF1_xfer\n.model XF1_xfer xfer(file=\"") && net.contains("span=9 offset=3 r_i=true db=false)"),
                 qPrintable(net));
        for (const qucs_s::erc::Issue& i : qucs_s::erc::check(doc.get()))
            QVERIFY2(i.severity != qucs_s::erc::Severity::Error, qPrintable(i.message));
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QucsSettings.NgspiceExecutable = ngspice;
        QucsApp app(false);
        MainGuard guard(&app);
        QVERIFY(simulate(app, copyDir + "/RC_touchstone_xfer.sch") != nullptr);
        const auto table = qucs_s::optimization::readDataset(copyDir + "/RC_touchstone_xfer.dat.ngspice");
        const QVector<double> a1 = table.value("ac.v(out1)"), a2 = table.value("ac.v(out2)");
        QCOMPARE(a1.size(), 31);
        QCOMPARE(a1.size(), a2.size());
        for (int i = 0; i < a1.size(); ++i) QVERIFY(std::abs(a1.at(i) - a2.at(i)) <= 1e-6 * a2.at(i));
    }

    // The S-parameter simulation's Touchstone export (ngspice only): wrsnp
    // after sp, into the work folder, with the options; none without a
    // file; a schematic saved before the properties netlists as before.
    void theSpExportNetlist()
    {
        const QString sp = "<.SP SP1 1 0 300 0 79 0 0 \"lin\" 1 \"1 MHz\" 1 \"91 MHz\" 1 \"10\" 1 \"no\" 0 \"1\" 0 \"2\" 0 \"no\" 0 \"no\" 0";
        Sheet sheet;
        sheet.twoPin("<Pac P1 1 0 0 18 -26 0 0 \"1\" 1 \"50 Ohm\" 1 \"0 dBm\" 0 \"1 GHz\" 0 \"26.85\" 0>", 0, 0, "a", "gnd");
        sheet.rcTwoPort("1", 300, 0, "a", "b");
        sheet.twoPin("<Pac P2 1 900 0 18 -26 0 0 \"2\" 1 \"50 Ohm\" 1 \"0 dBm\" 0 \"1 GHz\" 0 \"26.85\" 0>", 900, 0, "b", "gnd");
        Sheet old = sheet;
        old.add(sp + ">");
        auto doc = load("spold", old);
        QVERIFY(doc != nullptr);
        Component* sp1 = find(doc.get(), "SP1");
        QVERIFY(sp1 != nullptr);
        QCOMPARE(sp1->getProperty("Touchstone")->Value, QString());
        QCOMPARE(sp1->getProperty("TsFormat")->Value, QString("ri"));
        QString net = netlistOf(doc.get());
        QVERIFY2(net.contains("\nSP LIN 10 1e6 91e6\n") || net.contains("\nSP LIN 10 "), qPrintable(net));
        QVERIFY(!net.contains("wrsnp"));

        sheet.add(sp + " \"out/rc sp.s2p\" 0 \"ma\" 0 \"s\" 0 \"mhz\" 0>");
        doc = load("spexport", sheet);
        QVERIFY(doc != nullptr);
        net = netlistOf(doc.get());
        const qsizetype at = net.indexOf("\nSP LIN 10 ");
        const qsizetype w = net.indexOf("\nwrsnp spice4qucs.sp1.touchstone ma s mhz\n");
        QVERIFY2(at > 0 && w > at && w < net.indexOf("\nwrite ", at), qPrintable(net));
        sp1 = find(doc.get(), "SP1");
        // qucsator's netlist: without the ngspice properties, which it would refuse
        const QString qucsator = sp1->getNetlist();
        QVERIFY2(qucsator.startsWith(".SP:SP1 Type=\"lin\"") && qucsator.contains("saveAll=\"no\"") && !qucsator.contains("Touchstone")
                     && !qucsator.contains("TsUnit"),
                 qPrintable(qucsator));
        sp1->getProperty("TsUnit")->Value = "thz";
        net = netlistOf(doc.get());
        QVERIFY2(ts::refusals(net) == QStringList{"SP1: TsUnit is \"thz\": hz, khz, mhz, ghz"}, qPrintable(net));
        QVERIFY(!net.contains("wrsnp"));
        // saved and loaded again: the properties kept
        sp1->getProperty("TsUnit")->Value = "ghz";
        QVERIFY(doc->save() >= 0);
        doc = std::make_unique<Schematic>(nullptr, path("spexport.sch"));
        QVERIFY(doc->loadDocument());
        QVERIFY(netlistOf(doc.get()).contains("\nwrsnp spice4qucs.sp1.touchstone ma s ghz\n"));

        // One kernel, two netlists: the second's exports alone.
        {
            Ngspice kernel(doc.get());
            kernel.setWorkdir(path("work"));
            kernel.SaveNetlist(path("work/net.cir"), false);
            QCOMPARE(kernel.touchstoneExports().size(), 1);
            find(doc.get(), "SP1")->getProperty("Touchstone")->Value.clear();
            kernel.SaveNetlist(path("work/net.cir"), false);
            QVERIFY(kernel.touchstoneExports().isEmpty());
            find(doc.get(), "SP1")->getProperty("Touchstone")->Value = "out/rc sp.s2p";
        }

        // Power sources of different impedances: S is each port's own, the
        // file has one reference - refused, here and by Check Schematic;
        // Y and Z are not. The same impedance written otherwise is alike.
        const auto errorsOf = [&](const QString& start) {
            QStringList said;
            for (const qucs_s::erc::Issue& i : qucs_s::erc::check(doc.get()))
                if (i.message.startsWith(start)) said << QString(i.severity == qucs_s::erc::Severity::Error ? "E " : "W ") + i.message;
            return said;
        };
        find(doc.get(), "P2")->getProperty("Z")->Value = "75 Ohm";
        const QString differ = "SP1: the power sources' impedances differ (P1 50 Ohm, P2 75 Ohm): ngspice's S-parameters are each port's own";
        net = netlistOf(doc.get());
        QVERIFY2(ts::refusals(net).size() == 1 && ts::refusals(net).first().startsWith(differ), qPrintable(net));
        QVERIFY2(!ts::refusals(net).first().contains("a parameter"), qPrintable(net));   // (numbers both)
        QVERIFY(!net.contains("wrsnp"));
        QVERIFY2(errorsOf("SP1: ").size() == 1 && errorsOf("SP1: ").first().startsWith("E " + differ), qPrintable(errorsOf("SP1").join('\n')));
        find(doc.get(), "SP1")->getProperty("TsParameter")->Value = "z";
        QVERIFY(netlistOf(doc.get()).contains("\nwrsnp spice4qucs.sp1.touchstone ma z ghz\n"));
        QVERIFY(errorsOf("SP1: ").isEmpty());
        find(doc.get(), "SP1")->getProperty("TsParameter")->Value = "s";
        find(doc.get(), "P2")->getProperty("Z")->Value = "0.05 kOhm";
        net = netlistOf(doc.get());
        QVERIFY(ts::refusals(net).isEmpty());
        QVERIFY(errorsOf("SP1: ").isEmpty());
        // ... and written for ngspice by its value: 0.05 kOhm is z0 50, not
        // z0 0 (with which ngspice aborts the S-parameter analysis).
        QVERIFY2(net.contains(" portnum 2 z0 50\n") && net.contains(" portnum 1 z0 50\n"), qPrintable(net));
        find(doc.get(), "P2")->getProperty("Z")->Value = "1k";
        QVERIFY2(netlistOf(doc.get()).contains(" portnum 2 z0 1000\n"), qPrintable(netlistOf(doc.get())));
        // Units spelt otherwise, read as the netlist writes values for SPICE:
        // numbers, not expressions ngspice would refuse ([ohms] undefined).
        const QList<QPair<QString, QString>> units{{"50 Ohms", "50"}, {"50 OHM", "50"}, {"1 KOhm", "1000"},
                                                   {"1 MOhm", "1000000"}, {"5 mOhm", "0.005"}, {QStringLiteral("50 \u03A9"), "50"}};
        for (const auto& [z, written] : units) {
            find(doc.get(), "P2")->getProperty("Z")->Value = z;
            net = netlistOf(doc.get());
            QVERIFY2(net.contains(" portnum 2 z0 " + written + "\n"), qPrintable(z + ":\n" + net));
        }
        find(doc.get(), "P2")->getProperty("Z")->Value = "50 Ohms";
        QVERIFY2(ts::refusals(netlistOf(doc.get())).isEmpty(), qPrintable(netlistOf(doc.get())));   // 50 alike to 50 Ohm
        // A parameter: by its name, for ngspice to evaluate - in z0 and in
        // the amplitude -; compared by its name, which the refusal says.
        find(doc.get(), "P2")->getProperty("Z")->Value = "Zport";
        net = netlistOf(doc.get());
        QVERIFY2(net.contains(" portnum 2 z0 {Zport}\n") && net.contains("'2*sqrt(2)*sqrt((Zport)/1000)*pow(10,(0)/20)'"), qPrintable(net));
        QVERIFY2(ts::refusals(net).size() == 1 && ts::refusals(net).first().contains("(P1 50 Ohm, P2 Zport)")
                     && ts::refusals(net).first().endsWith("(a parameter is compared by its name, its value not known here: "
                                                           "give every port the one parameter, or numbers)"),
                 qPrintable(net));
        find(doc.get(), "P1")->getProperty("Z")->Value = "Zport";
        QVERIFY(ts::refusals(netlistOf(doc.get())).isEmpty());
        // In braces, as SPICE writes it: once in braces, and alike to the
        // name without them.
        find(doc.get(), "P2")->getProperty("Z")->Value = "{Zport}";
        net = netlistOf(doc.get());
        QVERIFY2(net.contains(" portnum 2 z0 {Zport}\n") && !net.contains("{{") && net.contains("sqrt((Zport)/1000)"), qPrintable(net));
        QVERIFY(ts::refusals(net).isEmpty());
        // A name in another case: the same (SPICE's names know no case).
        find(doc.get(), "P2")->getProperty("Z")->Value = "{ZPORT}";
        QVERIFY(ts::refusals(netlistOf(doc.get())).isEmpty());
        // An expression starting with a digit: an expression, not its 2.
        find(doc.get(), "P1")->getProperty("Z")->Value = "50 Ohm";
        find(doc.get(), "P2")->getProperty("Z")->Value = "2*Zref";
        net = netlistOf(doc.get());
        QVERIFY2(net.contains(" portnum 2 z0 {2*Zref}\n") && net.contains("sqrt((2*Zref)/1000)"), qPrintable(net));
        QVERIFY2(ts::refusals(net).size() == 1 && ts::refusals(net).first().contains("(P1 50 Ohm, P2 2*Zref)")
                     && ts::refusals(net).first().contains("(a parameter is compared by its name"),
                 qPrintable(net));
        find(doc.get(), "P1")->getProperty("Z")->Value = "{2 * Zref}";
        QVERIFY(ts::refusals(netlistOf(doc.get())).isEmpty());
        find(doc.get(), "P1")->getProperty("Z")->Value = "50 Ohm";
        // A source not active is not a port: its Z is not compared.
        find(doc.get(), "P2")->getProperty("Z")->Value = "75 Ohm";
        find(doc.get(), "P2")->isActive = COMP_IS_OPEN;
        QVERIFY(errorsOf("SP1: the power sources").isEmpty());
        QVERIFY(dynamic_cast<SP_Sim*>(find(doc.get(), "SP1"))->portImpedanceMismatch().isEmpty());
        find(doc.get(), "P2")->isActive = COMP_IS_ACTIVE;
        QVERIFY(!dynamic_cast<SP_Sim*>(find(doc.get(), "SP1"))->portImpedanceMismatch().isEmpty());
        find(doc.get(), "P2")->getProperty("Z")->Value = "50 Ohm";

        // What keeps a run's exports from being copied, and what it says.
        QCOMPARE(Ngspice::unfinished(false, QProcess::NormalExit, 0), QString());
        QCOMPARE(Ngspice::unfinished(true, QProcess::NormalExit, 0), QString("the run was stopped"));
        QCOMPARE(Ngspice::unfinished(true, QProcess::CrashExit, 0), QString("the run was stopped"));
        QCOMPARE(Ngspice::unfinished(false, QProcess::CrashExit, 0), QString("ngspice crashed"));
        QCOMPARE(Ngspice::unfinished(false, QProcess::NormalExit, 3), QString("ngspice ended with an error"));

        // Two simulations writing one file: warned of.
        sheet.add("<.SP SP2 1 300 300 0 79 0 0 \"lin\" 1 \"1 MHz\" 1 \"91 MHz\" 1 \"5\" 1 \"no\" 0 \"1\" 0 \"2\" 0 \"no\" 0 \"no\" 0 "
                  "\"out/rc sp.s2p\" 0 \"ma\" 0 \"s\" 0 \"mhz\" 0>");
        doc = load("sptwice", sheet);
        QVERIFY(doc != nullptr);
        const QStringList twice = errorsOf("SP1 and SP2 both write the Touchstone file ");
        QVERIFY2(twice.size() == 1 && twice.first().startsWith("W "), qPrintable(twice.join('\n')));
        // The one file spelt two ways: the same.
        find(doc.get(), "SP2")->getProperty("Touchstone")->Value = "out/sub/../rc sp.s2p";
        const QStringList spelt = errorsOf("SP1 and SP2 both write the Touchstone file ");
        QVERIFY2(spelt.size() == 1 && spelt.first().startsWith("W "), qPrintable(spelt.join('\n')));
        find(doc.get(), "SP2")->getProperty("Touchstone")->Value = "out/other.s2p";
        QVERIFY(errorsOf("SP1 and SP2 both write").isEmpty());
    }

    // With the fork's ngspice: the S-parameter simulation of the circuit
    // writes a Touchstone file where it was asked to, in the format and
    // unit asked for, whose S-parameters are the closed form's - and a
    // second run puts the new file in the old one's place.
    void anSpWritesATouchstoneFile()
    {
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QucsSettings.NgspiceExecutable = ngspice;
        Sheet sheet;
        sheet.twoPin("<Pac P1 1 0 0 18 -26 0 0 \"1\" 1 \"50 Ohm\" 1 \"0 dBm\" 0 \"1 GHz\" 0 \"26.85\" 0>", 0, 0, "a", "gnd");
        sheet.rcTwoPort("1", 300, 0, "a", "b");
        sheet.twoPin("<Pac P2 1 900 0 18 -26 0 0 \"2\" 1 \"50 Ohm\" 1 \"0 dBm\" 0 \"1 GHz\" 0 \"26.85\" 0>", 900, 0, "b", "gnd");
        sheet.add("<.SP SP1 1 0 300 0 79 0 0 \"lin\" 1 \"1 MHz\" 1 \"91 MHz\" 1 \"10\" 1 \"no\" 0 \"1\" 0 \"2\" 0 \"no\" 0 \"no\" 0 "
                  "\"Out Dir/RC SP.s2p\" 0 \"ma\" 0 \"s\" 0 \"mhz\" 0>");
        const QString target = path("Out Dir/RC SP.s2p");
        QVERIFY(QDir().mkpath(path("Out Dir")));
        QVERIFY(write(target, "old\n"));
        QString log;
        const auto table = run("spwrite", sheet, &log);
        QVERIFY2(!table.isEmpty(), qPrintable(log));
        // (the path as the schematic's, /var or /private/var)
        QVERIFY2(log.contains(QRegularExpression("Touchstone file written: [^\n]*" + QRegularExpression::escape(
                                                     QDir::toNativeSeparators("/Out Dir/RC SP.s2p")) + "\n")),
                 qPrintable(log));
        QVERIFY(read(target) != "old\n");
        QVERIFY(!QFile::exists(target + ".part"));
        const ts::Header h = ts::readHeader(target);
        QVERIFY2(h.optionLine && h.unit == "mhz" && h.format == "ma" && h.parameter == QChar('s') && h.ports == 2, qPrintable(read(target)));
        QCOMPARE(h.reference, 50.0);
        int rows = 0;
        for (const QString& line : read(target).split('\n')) {
            const QString t = line.section('!', 0, 0).trimmed();
            if (t.isEmpty() || t.startsWith('#')) continue;
            const QStringList v = t.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
            QCOMPARE(v.size(), 9);
            const double f = v.at(0).toDouble() * 1e6;
            cplx s11, s21, s12, s22;
            rcS(f, &s11, &s21, &s12, &s22);
            const cplx expected[] = {s11, s21, s12, s22};   // Touchstone 1: 11 21 12 22
            for (int k = 0; k < 4; ++k) {
                const double mag = v.at(1 + 2 * k).toDouble(), deg = v.at(2 + 2 * k).toDouble();
                QVERIFY2(std::abs(mag - std::abs(expected[k])) < 1e-5, qPrintable(t));
                QVERIFY2(std::abs(deg - std::arg(expected[k]) * 180 / M_PI) < 1e-3, qPrintable(t));
            }
            ++rows;
        }
        QCOMPARE(rows, 10);

        // A power source's impedance with a scale (0.05 kOhm), another with
        // its unit spelt otherwise (50 Ohms): the same circuit, the same file.
        Sheet scaled;
        scaled.twoPin("<Pac P1 1 0 0 18 -26 0 0 \"1\" 1 \"0.05 kOhm\" 1 \"0 dBm\" 0 \"1 GHz\" 0 \"26.85\" 0>", 0, 0, "a", "gnd");
        scaled.rcTwoPort("1", 300, 0, "a", "b");
        scaled.twoPin("<Pac P2 1 900 0 18 -26 0 0 \"2\" 1 \"50 Ohms\" 1 \"0 dBm\" 0 \"1 GHz\" 0 \"26.85\" 0>", 900, 0, "b", "gnd");
        scaled.add("<.SP SP1 1 0 300 0 79 0 0 \"lin\" 1 \"1 MHz\" 1 \"91 MHz\" 1 \"10\" 1 \"no\" 0 \"1\" 0 \"2\" 0 \"no\" 0 \"no\" 0 "
                   "\"scaled.s2p\" 0 \"ri\" 0 \"s\" 0 \"hz\" 0>");
        QString scaledLog;
        QVERIFY2(!run("spscaled", scaled, &scaledLog).isEmpty(), qPrintable(scaledLog));
        QVERIFY2(scaledLog.contains("Touchstone file written: "), qPrintable(scaledLog));
        int scaledRows = 0;
        for (const QString& line : read(path("scaled.s2p")).split('\n')) {
            const QString t = line.section('!', 0, 0).trimmed();
            if (t.isEmpty() || t.startsWith('#')) continue;
            const QStringList v = t.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
            QCOMPARE(v.size(), 9);
            cplx s11, s21, s12, s22;
            rcS(v.at(0).toDouble(), &s11, &s21, &s12, &s22);
            QVERIFY2(std::abs(cplx(v.at(3).toDouble(), v.at(4).toDouble()) - s21) < 1e-5, qPrintable(t));
            ++scaledRows;
        }
        QCOMPARE(scaledRows, 10);

        // The ports' impedance an expression of a parameter (2*Zref, Zref
        // 25 Ohm): evaluated by ngspice, the file's reference 50 Ohm.
        Sheet byParameter;
        byParameter.add("<SpicePar SpicePar1 1 60 330 -28 16 0 0 \"Zref=25\" 1>");
        byParameter.twoPin("<Pac P1 1 0 0 18 -26 0 0 \"1\" 1 \"2*Zref\" 1 \"0 dBm\" 0 \"1 GHz\" 0 \"26.85\" 0>", 0, 0, "a", "gnd");
        byParameter.rcTwoPort("1", 300, 0, "a", "b");
        byParameter.twoPin("<Pac P2 1 900 0 18 -26 0 0 \"2\" 1 \"{2*Zref}\" 1 \"0 dBm\" 0 \"1 GHz\" 0 \"26.85\" 0>", 900, 0, "b", "gnd");
        byParameter.add("<.SP SP1 1 0 300 0 79 0 0 \"lin\" 1 \"1 MHz\" 1 \"91 MHz\" 1 \"10\" 1 \"no\" 0 \"1\" 0 \"2\" 0 \"no\" 0 \"no\" 0 "
                        "\"byparam.s2p\" 0 \"ri\" 0 \"s\" 0 \"hz\" 0>");
        QString paramLog;
        QVERIFY2(!run("spbyparam", byParameter, &paramLog).isEmpty(), qPrintable(paramLog));
        QVERIFY2(paramLog.contains("Touchstone file written: "), qPrintable(paramLog));
        QCOMPARE(ts::readHeader(path("byparam.s2p")).reference, 50.0);
        int paramRows = 0;
        for (const QString& line : read(path("byparam.s2p")).split('\n')) {
            const QString t = line.section('!', 0, 0).trimmed();
            if (t.isEmpty() || t.startsWith('#')) continue;
            const QStringList v = t.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
            QCOMPARE(v.size(), 9);
            cplx s11, s21, s12, s22;
            rcS(v.at(0).toDouble(), &s11, &s21, &s12, &s22);
            QVERIFY2(std::abs(cplx(v.at(3).toDouble(), v.at(4).toDouble()) - s21) < 1e-5, qPrintable(t));
            QVERIFY2(std::abs(cplx(v.at(1).toDouble(), v.at(2).toDouble()) - s11) < 1e-5, qPrintable(t));
            ++paramRows;
        }
        QCOMPARE(paramRows, 10);
    }

    // With the fork's ngspice, what keeps a Touchstone export from being
    // copied: wrsnp writing nothing (a file of an earlier run in the work
    // folder not taken for this one's), a target that cannot be written
    // (a folder of its name), and a run stopped - whatever wrsnp left is
    // part of a result, and the file there stays.
    void anExportThatCannotBeCopied()
    {
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QucsSettings.NgspiceExecutable = ngspice;
        const auto status = [](QucsApp& app) {
            QStringList lines;
            const QListWidget* log = app.simulationConsole()->statusLog();
            for (int i = 0; i < log->count(); ++i) lines << log->item(i)->text();
            return lines.join('\n') + "\n" + app.simulationConsole()->console()->toPlainText();
        };
        // No ports: wrsnp writes nothing; an earlier run's file is there.
        {
            Sheet sheet;
            sheet.add("<Vdc V1 1 0 0 18 -26 0 0 \"1 V\" 1>");
            sheet.net(30, 0, "a");
            sheet.net(-30, 0, "gnd");
            sheet.resistor("R1", "50", 300, 0, "a", "gnd");
            sheet.add("<.SP SP1 1 0 300 0 79 0 0 \"lin\" 1 \"1 MHz\" 1 \"91 MHz\" 1 \"10\" 1 \"no\" 0 \"1\" 0 \"2\" 0 \"no\" 0 \"no\" 0 "
                      "\"noports.s2p\" 0 \"ri\" 0 \"s\" 0 \"hz\" 0>");
            const QString file = path("noports.sch");
            QVERIFY(write(file, sheet.text(file)));
            QVERIFY(write(QDir(misc::scratchDirFor(file)).filePath("spice4qucs.sp1.touchstone"), rcTouchstone1()));
            QucsApp app(false);
            MainGuard guard(&app);
            QVERIFY(simulate(app, file) != nullptr);
            const QString said = status(app);
            QVERIFY2(said.contains(QRegularExpression("Error: the Touchstone file [^\n]*noports.s2p was not written \\(wrsnp wrote nothing\\)")),
                     qPrintable(said));
            QVERIFY(!QFile::exists(path("noports.s2p")));
        }
        Sheet sheet;
        sheet.twoPin("<Pac P1 1 0 0 18 -26 0 0 \"1\" 1 \"50 Ohm\" 1 \"0 dBm\" 0 \"1 GHz\" 0 \"26.85\" 0>", 0, 0, "a", "gnd");
        sheet.rcTwoPort("1", 300, 0, "a", "b");
        sheet.twoPin("<Pac P2 1 900 0 18 -26 0 0 \"2\" 1 \"50 Ohm\" 1 \"0 dBm\" 0 \"1 GHz\" 0 \"26.85\" 0>", 900, 0, "b", "gnd");
        // A folder where the file goes: the run's error, no .part left.
        {
            Sheet folder = sheet;
            folder.add("<.SP SP1 1 0 300 0 79 0 0 \"lin\" 1 \"1 MHz\" 1 \"91 MHz\" 1 \"10\" 1 \"no\" 0 \"1\" 0 \"2\" 0 \"no\" 0 \"no\" 0 "
                       "\"taken.s2p\" 0 \"ri\" 0 \"s\" 0 \"hz\" 0>");
            const QString file = path("taken.sch");
            QVERIFY(write(file, folder.text(file)));
            QVERIFY(QDir().mkpath(path("taken.s2p")));
            QucsApp app(false);
            MainGuard guard(&app);
            QVERIFY(simulate(app, file) != nullptr);
            const QString said = status(app);
            QVERIFY2(said.contains(QRegularExpression("Error: the Touchstone file [^\n]*taken.s2p could not be written there")), qPrintable(said));
            QVERIFY(QFileInfo(path("taken.s2p")).isDir());
            QVERIFY(!QFile::exists(path("taken.s2p.part")));
        }
        // A run stopped: a long transient after the SP analysis; the file
        // wrsnp wrote, or one put in its place, is not copied.
        {
            Sheet stopped = sheet;
            stopped.add("<.SP SP1 1 0 300 0 79 0 0 \"lin\" 1 \"1 MHz\" 1 \"91 MHz\" 1 \"10\" 1 \"no\" 0 \"1\" 0 \"2\" 0 \"no\" 0 \"no\" 0 "
                        "\"stopped.s2p\" 0 \"ri\" 0 \"s\" 0 \"hz\" 0>");
            // (a step of at most 1 ns over 10 s: running for hours)
            stopped.add("<.TR TR1 1 300 300 0 75 0 0 \"lin\" 1 \"0\" 1 \"10 s\" 1 \"1001\" 0 \"Trapezoidal\" 0 \"2\" 0 "
                        "\"1 ns\" 0 \"1e-16\" 0 \"150\" 0 \"0.001\" 0 \"1 pA\" 0 \"1 uV\" 0 \"26.85\" 0 \"1e-3\" 0 \"1e-6\" 0 "
                        "\"1\" 0 \"CroutLU\" 0 \"no\" 0 \"yes\" 0 \"1 ns\" 0>");
            const QString file = path("stopped.sch");
            QVERIFY(write(file, stopped.text(file)));
            QVERIFY(write(path("stopped.s2p"), "before\n"));
            QucsApp app(false);
            MainGuard guard(&app);
            QVERIFY(app.gotoPage(file));
            QVERIFY(QMetaObject::invokeMethod(&app, "slotSimulate"));
            QElapsedTimer t;
            t.start();
            while (!app.simulationConsole()->isRunning() && t.elapsed() < 10000) QTest::qWait(20);
            QTest::qWait(1500);
            QVERIFY2(app.simulationConsole()->isRunning(), qPrintable(status(app)));
            const QString work = QDir(misc::scratchDirFor(file)).filePath("spice4qucs.sp1.touchstone");
            if (!QFile::exists(work)) QVERIFY(write(work, rcTouchstone1()));
            QVERIFY(QMetaObject::invokeMethod(app.simulationConsole(), "slotStop"));
            t.restart();
            while (app.simulationConsole()->isRunning() && t.elapsed() < 30000) QTest::qWait(50);
            const QString said = status(app);
            QVERIFY2(said.contains(QRegularExpression("The Touchstone file [^\n]*stopped.s2p was not written: the run was stopped")),
                     qPrintable(said));
            QVERIFY(!said.contains("Touchstone file written"));
            QCOMPARE(read(path("stopped.s2p")), QString("before\n"));
        }
#ifndef Q_OS_WIN
        // ngspice ending with an exit code other than 0 (a wrapper that
        // runs it whole and then exits 3): not copied either.
        {
            Sheet failing = sheet;
            failing.add("<.SP SP1 1 0 300 0 79 0 0 \"lin\" 1 \"1 MHz\" 1 \"91 MHz\" 1 \"10\" 1 \"no\" 0 \"1\" 0 \"2\" 0 \"no\" 0 \"no\" 0 "
                        "\"failing.s2p\" 0 \"ri\" 0 \"s\" 0 \"hz\" 0>");
            const QString file = path("failing.sch");
            QVERIFY(write(file, failing.text(file)));
            const QString wrapper = path("exit3/ngspice");
            QVERIFY(QDir().mkpath(path("exit3")));
            QVERIFY(write(wrapper, QStringLiteral("#!/bin/sh\n\"%1\" \"$@\"\nexit 3\n").arg(ngspice)));
            QVERIFY(QFile::setPermissions(wrapper, QFile::permissions(wrapper) | QFileDevice::ExeOwner));
            QucsSettings.NgspiceExecutable = wrapper;
            QucsApp app(false);
            MainGuard guard(&app);
            QVERIFY(simulate(app, file) != nullptr);
            QucsSettings.NgspiceExecutable = ngspice;
            const QString said = status(app);
            QVERIFY2(said.contains(QRegularExpression("The Touchstone file [^\n]*failing.s2p was not written: ngspice ended with an error")),
                     qPrintable(said));
            QVERIFY(!QFile::exists(path("failing.s2p")));
        }
#endif
        // A kernel stopped, then run again (as the optimizer's workers
        // are): the stop is the first run's alone.
        {
            Sheet again = sheet;
            again.add("<.SP SP1 1 0 300 0 79 0 0 \"lin\" 1 \"1 MHz\" 1 \"91 MHz\" 1 \"10\" 1 \"no\" 0 \"1\" 0 \"2\" 0 \"no\" 0 \"no\" 0 "
                      "\"again.s2p\" 0 \"ri\" 0 \"s\" 0 \"hz\" 0>");
            auto doc = load("again", again);
            QVERIFY(doc != nullptr);
            Ngspice kernel(doc.get());
            kernel.setWorkdir(misc::scratchDirFor(path("again.sch")));
            kernel.killThemAll();
            QVERIFY(kernel.wasStopped());
            QSignalSpy finished(&kernel, &AbstractSpiceKernel::finished);
            kernel.slotSimulate();
            QVERIFY(finished.count() > 0 || finished.wait(120000));
            QVERIFY(!kernel.wasStopped());
            QVERIFY2(kernel.getOutput().contains("Touchstone file written: "), qPrintable(kernel.getOutput().right(3000)));
            QVERIFY(QFile::exists(path("again.s2p")));
        }
    }

    // The real paths: Save netlist (its file dialog answered) and the
    // command line's -n put the copies beside the netlist; a run prunes
    // the work folder's old copies, its own made now.
    void theSavedNetlistsAndTheRunCopyAndPrune()
    {
        Sheet sheet;
        sheet.add("<Vac V1 1 0 0 18 -26 0 0 \"1 V\" 1 \"1 kHz\" 0 \"0\" 0 \"0\" 0>");
        sheet.net(30, 0, "in");
        sheet.net(-30, 0, "gnd");
        sheet.nport("N1", "rc.s2p", 300, 0, "in", "out");
        sheet.resistor("RL", "50", 600, 0, "out", "gnd");
        sheet.add("<.AC AC1 1 0 300 0 45 0 0 \"log\" 1 \"1 MHz\" 1 \"10 MHz\" 1 \"2\" 1 \"no\" 0>");
        const QString file = path("realpaths.sch");
        QVERIFY(write(file, sheet.text(file)));
        const QString copy = ts::copyName(path("rc.s2p"), "-native");

        // Save netlist, from the menu's slot.
        QucsSettings.NgspiceExecutable = QStandardPaths::findExecutable("sh");
        {
            QucsApp app(false);
            MainGuard guard(&app);
            QVERIFY(app.gotoPage(file));
            const bool nativeBefore = QCoreApplication::testAttribute(Qt::AA_DontUseNativeDialogs);
            QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs, true);
            const QString saved = path("menusave/net.cir");
            QVERIFY(QDir().mkpath(path("menusave")));
            int answered = 0;
            QTimer answers;
            answers.setInterval(50);
            connect(&answers, &QTimer::timeout, this, [&] {
                if (auto* d = qobject_cast<QFileDialog*>(QApplication::activeModalWidget())) {
                    d->setDirectory(QFileInfo(saved).absolutePath());
                    d->findChild<QLineEdit*>(QStringLiteral("fileNameEdit"))->setText(QFileInfo(saved).fileName());
                    static_cast<QDialog*>(d)->accept();
                    ++answered;
                } else if (auto* b = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                    b->accept();
                }
            });
            answers.start();
            QVERIFY(QMetaObject::invokeMethod(&app, "slotSaveNetlist"));
            answers.stop();
            QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs, nativeBefore);
            QCOMPARE(answered, 1);
            QVERIFY(QFile::exists(saved));
            QCOMPARE(read(path("menusave/" + copy)), rcTouchstone1());

            // A run: the copy made in the work folder, dated now; an old
            // copy the netlist does not read removed, a recent one kept.
            const QString work = misc::scratchDirFor(file);
            QVERIFY(QDir().mkpath(work + "/touchstone"));
            const QString stale = work + "/touchstone/ts_000000000000.s2p";
            const QString recent = work + "/touchstone/ts_111111111111.s2p";
            QVERIFY(write(stale, "x") && write(recent, "x"));
            {
                QFile old(stale);
                QVERIFY(old.open(QIODevice::ReadWrite) && old.setFileTime(QDateTime::currentDateTime().addDays(-2), QFileDevice::FileModificationTime));
            }
            QVERIFY(simulate(app, file) != nullptr);
            QVERIFY(!QFile::exists(stale));
            QVERIFY(QFile::exists(recent));
            QCOMPARE(read(work + "/" + copy), rcTouchstone1());
        }

#ifdef QUCS_BINARY
        // The command line's -n.
        const QString program = QStringLiteral(QUCS_BINARY);
        if (!QFileInfo(program).isExecutable()) QSKIP("qucs-s is not built next to the tests");
        QTemporaryDir home;
        QVERIFY(home.isValid());
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("QT_QPA_PLATFORM", "offscreen");
        env.insert("QUCS_CLAUDE", "/nonexistent/claude");
        env.insert("QUCS_NO_SHELL_ENV", "1");
        env.insert("QUCS_SETTINGS_DIR", home.filePath("settings"));
        env.insert("HOME", home.path());
        QVERIFY(QDir().mkpath(path("cli")));
        QProcess p;
        p.setProcessEnvironment(env);
        p.start(program, {"-n", "--ngspice", "-i", file, "-o", path("cli/net.cir")});
        QVERIFY(p.waitForFinished(60000));
        QVERIFY2(p.exitCode() == 0 && QFile::exists(path("cli/net.cir")), qPrintable(QString::fromUtf8(p.readAllStandardError())));
        QCOMPARE(read(path("cli/" + copy)), rcTouchstone1());
#endif
    }

    // The netlist tools: get_netlist writes nothing into the work folder
    // (no copy made, no fit removed); export_netlist puts the copies the
    // netlist reads beside it, and ngspice runs it there.
    void theNetlistToolsAndTheCopies()
    {
        QVERIFY(write(path("rc_tools.s2p"), rcTouchstone1() + "! for the tools\n"));
        Sheet sheet;
        sheet.add("<Vac V1 1 0 0 18 -26 0 0 \"1 V\" 1 \"1 kHz\" 0 \"0\" 0 \"0\" 0>");
        sheet.net(30, 0, "in");
        sheet.net(-30, 0, "gnd");
        sheet.nport("N1", "rc_tools.s2p", 300, 0, "in", "out");
        sheet.resistor("RL", "50", 600, 0, "out", "gnd");
        sheet.add("<.AC AC1 1 0 300 0 45 0 0 \"log\" 1 \"1 MHz\" 1 \"10 MHz\" 1 \"2\" 1 \"no\" 0>");
        const QString file = path("tools.sch");
        QVERIFY(write(file, sheet.text(file)));
        const QString copy = ts::copyName(path("rc_tools.s2p"), "-native");
        QucsSettings.NgspiceExecutable = ngspice.isEmpty() ? QStandardPaths::findExecutable("sh") : ngspice;
        QucsApp app(false);
        MainGuard guard(&app);
        auto* control = app.findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        QVERIFY(app.gotoPage(file));
        const QString work = misc::scratchDirFor(file);
        const QJsonObject got = control->callNow("get_netlist", {{"path", file}});
        QVERIFY2(QucsControl::textOf(got).contains(QStringLiteral("pre_snp -native '%1'").arg(copy)), qPrintable(QucsControl::textOf(got)));
        QVERIFY(!QFile::exists(QDir(work).filePath(copy)));
        QVERIFY(QDir().mkpath(path("exported")));
        const QJsonObject exported = control->callNow("export_netlist", {{"path", file}, {"save_as", path("exported/tools.cir")}});
        QVERIFY2(!exported.value("isError").toBool(), qPrintable(QucsControl::textOf(exported)));
        QCOMPARE(read(path("exported/" + copy)), read(path("rc_tools.s2p")));
        QVERIFY(!QFile::exists(QDir(work).filePath(copy)));
        QVERIFY(!QucsControl::textOf(exported).contains("not copied"));
        // A copy that cannot be made there (a file named touchstone): said.
        QVERIFY(QDir().mkpath(path("exported2")) && write(path("exported2/touchstone"), "a file"));
        const QJsonObject blocked = control->callNow("export_netlist", {{"path", file}, {"save_as", path("exported2/tools.cir")}});
        QVERIFY2(!blocked.value("isError").toBool() && QucsControl::textOf(blocked).contains("not copied")
                     && QucsControl::textOf(blocked).contains("cannot copy the Touchstone file "),
                 qPrintable(QucsControl::textOf(blocked)));
        // edit_component giving a file: its port count comes with it,
        // unless Ports is given too.
        QVERIFY(write(path("three_ports.s3p"), "# Hz S RI R 50\n"));
        Schematic* doc = app.currentSchematic();
        QVERIFY(doc != nullptr);
        QJsonObject edited = control->callNow("edit_component", {{"path", file}, {"name", "N1"}, {"properties", QJsonObject{{"File", "three_ports.s3p"}}}});
        QVERIFY2(!edited.value("isError").toBool(), qPrintable(QucsControl::textOf(edited)));
        QCOMPARE(doc->getComponentByName("N1")->Props.back()->Value, QString("3"));
        QCOMPARE(doc->getComponentByName("N1")->Ports.size(), 4);
        edited = control->callNow("edit_component", {{"path", file}, {"name", "N1"},
                                                     {"properties", QJsonObject{{"File", "rc_tools.s2p"}, {"Ports", "3"}}}});
        QVERIFY2(!edited.value("isError").toBool(), qPrintable(QucsControl::textOf(edited)));
        QCOMPARE(doc->getComponentByName("N1")->Props.back()->Value, QString("3"));
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QProcess run;
        run.setWorkingDirectory(path("exported"));
        run.setProcessChannelMode(QProcess::MergedChannels);
        run.start(ngspice, {"-b", "tools.cir"});
        QVERIFY(run.waitForFinished(120000));
        const QString said = QString::fromUtf8(run.readAll());
        QVERIFY2(run.exitCode() == 0 && !said.contains("cannot open"), qPrintable(said));
        QVERIFY(QFile::exists(path("exported/" + ts::withSuffix(copy, "nport"))));
    }

    // The shipped example of the export: its netlist has wrsnp, and with
    // the fork's ngspice the file is written beside it, the S-parameters
    // of rctwoport.s2p.
    void theExportExample()
    {
        const QString copyDir = path("exportexample");
        QVERIFY(QDir().mkpath(copyDir));
        QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/ngspice/NGspice features/RC_touchstone_export.sch"),
                            copyDir + "/RC_touchstone_export.sch"));
        Module::registerModules();
        auto doc = std::make_unique<Schematic>(nullptr, copyDir + "/RC_touchstone_export.sch");
        QVERIFY(doc->loadDocument());
        QVERIFY(netlistOf(doc.get()).contains("\nwrsnp spice4qucs.sp1.touchstone ri s hz\n"));
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QucsSettings.NgspiceExecutable = ngspice;
        QucsApp app(false);
        MainGuard guard(&app);
        QVERIFY(simulate(app, copyDir + "/RC_touchstone_export.sch") != nullptr);
        const auto table = qucs_s::optimization::readDataset(copyDir + "/RC_touchstone_export.dat.ngspice");
        QCOMPARE(table.value("ac.s_2_1").size(), 31);
        const ts::Header h = ts::readHeader(copyDir + "/rcexport.s2p");
        QVERIFY(h.readable && h.unit == "hz" && h.format == "ri" && h.ports == 2);
        // Its first data line: that of rctwoport.s2p, to the digits wrsnp writes.
        const auto firstRow = [](const QString& file) {
            for (const QString& line : read(file).split('\n')) {
                const QString t = line.section('!', 0, 0).trimmed();
                if (!t.isEmpty() && !t.startsWith('#')) return t.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
            }
            return QStringList();
        };
        const QStringList a = firstRow(copyDir + "/rcexport.s2p");
        const QStringList b = firstRow(QStringLiteral(QUCS_EXAMPLES_DIR "/ngspice/NGspice features/rctwoport.s2p"));
        QCOMPARE(a.size(), 9);
        QCOMPARE(b.size(), 9);
        for (int k = 0; k < 9; ++k) QVERIFY2(std::abs(a.at(k).toDouble() - b.at(k).toDouble()) <= 1e-6 * std::abs(b.at(k).toDouble()), qPrintable(a.join(' ')));
    }

    // Noise data in a file (Touchstone 1 two-port rows, Touchstone 2
    // [Noise Data]); the copy into the work folder, and one that fails.
    void theNoiseDataAndTheCopy()
    {
        QVERIFY(!ts::hasNoiseData(path("rc.s2p")));
        QVERIFY(ts::hasNoiseData(path("rc_noise.s2p")));
        QVERIFY(!ts::hasNoiseData(path("rc_v2.ts")));
        QString v2 = rcTouchstone2();
        v2.replace("[End]\n", "[Noise Data]\n1 1.5 0.2 30 0.4\n[End]\n");
        QVERIFY(write(path("rc_v2_noise.ts"), v2));
        QVERIFY(ts::hasNoiseData(path("rc_v2_noise.ts")));
        QVERIFY(!ts::hasNoiseData(path("nowhere.s2p")));

        const QString work = path("copywork");
        QString why;
        QVERIFY(ts::copyInto(path("rc.s2p"), "touchstone/a.s2p", work, &why));
        QCOMPARE(read(work + "/touchstone/a.s2p"), rcTouchstone1());
        QVERIFY(!ts::copyInto(path("nowhere.s2p"), "touchstone/b.s2p", work, &why));
        QCOMPARE(why, "cannot read the Touchstone file " + QDir::toNativeSeparators(path("nowhere.s2p")));
        // a copy that cannot be written (a folder of its name): said as such
        QVERIFY(QDir().mkpath(work + "/touchstone/c.s2p"));
        QVERIFY(!ts::copyInto(path("rc.s2p"), "touchstone/c.s2p", work, &why));
        QVERIFY2(why.startsWith("cannot copy the Touchstone file " + QDir::toNativeSeparators(path("rc.s2p")) + " to "), qPrintable(why));

        // Noise rows as rdsnp finds them: from the last network frequency
        // or below; a Touchstone 1 two-port named otherwise by the count
        // given.
        QVERIFY(write(path("rc_noise_last.s2p"), rcTouchstone1() + "1e8 2.5 0.3 60 0.5\n"));
        QVERIFY(ts::hasNoiseData(path("rc_noise_last.s2p")));
        QVERIFY(QFile::copy(path("rc_noise.s2p"), path("rc_noise.txt")));
        QVERIFY(!ts::hasNoiseData(path("rc_noise.txt")));
        QVERIFY(ts::hasNoiseData(path("rc_noise.txt"), 2));
        QVERIFY(!ts::hasNoiseData(path("rc_noise.txt"), 3));
        // The count a file's numbers read as.
        QVERIFY(ts::readsAsPorts(path("rc.s2p"), 2));
        QVERIFY(ts::readsAsPorts(path("rc_noise.txt"), 2));
        QVERIFY(!ts::readsAsPorts(path("rc.s2p"), 3));
        QVERIFY(!ts::readsAsPorts(path("rc.s2p"), 1));
        QVERIFY(!ts::readsAsPorts(path("rc_noise.txt"), 3));
        QVERIFY(ts::readsAsPorts(path("gap.s3p"), 3));
        QVERIFY(!ts::readsAsPorts(path("gap.s3p"), 2));
        QVERIFY(!ts::readsAsPorts(path("nowhere.s2p"), 2));
        // Two noise rows from the last network frequency: a two-port still.
        QVERIFY(write(path("rc_noise_last2.txt"), rcTouchstone1() + "1e8 2.5 0.3 60 0.5\n2e8 2.6 0.3 61 0.5\n"));
        QVERIFY(ts::readsAsPorts(path("rc_noise_last2.txt"), 2));
        QVERIFY(ts::hasNoiseData(path("rc_noise_last2.txt"), 2));
        // A count whose frames are whole frames of the file's - a one-port
        // of 30 frequencies as a two-port, every third frequency rising; a
        // two-port of 33 as a 7-port - is not the file's: its frames hold
        // lines with a frequency in them.
        QString onePort = "# Hz S RI R 50\n";   // a 100 Ohm resistor to ground
        for (int i = 0; i < 30; ++i) onePort += QStringLiteral("%1 %2 0\n").arg(num(1e5 * std::pow(10.0, i / 10.0)), num(1.0 / 3));
        QVERIFY(write(path("r_30.txt"), onePort));
        QVERIFY(ts::readsAsPorts(path("r_30.txt"), 1));
        QVERIFY(!ts::readsAsPorts(path("r_30.txt"), 2));
        QVERIFY(!ts::readsAsPorts(path("r_30.txt"), 4));
        QString two33 = "# Hz S RI R 50\n";
        for (int i = 0; i < 33; ++i) {
            const double f = 1e5 * std::pow(10.0, i / 10.0);
            cplx s11, s21, s12, s22;
            rcS(f, &s11, &s21, &s12, &s22);
            two33 += QStringLiteral("%1 %2 %3 %4 %5 %6 %7 %8 %9\n")
                         .arg(num(f), num(s11.real()), num(s11.imag()), num(s21.real()), num(s21.imag()), num(s12.real()),
                              num(s12.imag()), num(s22.real()), num(s22.imag()));
        }
        QVERIFY(write(path("rc_33.txt"), two33));
        QVERIFY(ts::readsAsPorts(path("rc_33.txt"), 2));
        QVERIFY(!ts::readsAsPorts(path("rc_33.txt"), 7));
        // A two-port's frame over two lines, the frequency and a pair on
        // the first: still a two-port's.
        QString wrapped;
        for (const QString& line : rcTouchstone1().split('\n')) {
            const QStringList w = line.split(' ', Qt::SkipEmptyParts);
            if (w.size() == 9 && !line.startsWith('!') && !line.startsWith('#'))
                wrapped += w.mid(0, 3).join(' ') + "\n  " + w.mid(3).join(' ') + "\n";
            else
                wrapped += line + "\n";
        }
        QVERIFY(write(path("rc_wrapped.txt"), wrapped));
        QVERIFY(ts::readsAsPorts(path("rc_wrapped.txt"), 2));
        QVERIFY(!ts::readsAsPorts(path("rc_wrapped.txt"), 1));
        // Two frequencies to a line, off Touchstone 1's layout but read
        // right by rdsnp (it counts numbers): the file's count passes.
        QString onePair, twoPair;
        {
            const QStringList one = onePort.split('\n', Qt::SkipEmptyParts);
            onePair = one.first() + "\n";
            for (int i = 1; i + 1 < one.size(); i += 2) onePair += one.at(i) + "  " + one.at(i + 1) + "\n";
            const QStringList two = two33.split('\n', Qt::SkipEmptyParts);
            twoPair = two.first() + "\n";
            for (int i = 1; i < two.size(); i += 2) twoPair += two.at(i) + (i + 1 < two.size() ? "  " + two.at(i + 1) : QString()) + "\n";
        }
        QVERIFY(write(path("r_30_pairs.txt"), onePair));
        QVERIFY(ts::readsAsPorts(path("r_30_pairs.txt"), 1));
        QVERIFY(!ts::readsAsPorts(path("r_30_pairs.txt"), 2));
        QVERIFY(write(path("rc_33_pairs.txt"), twoPair));
        QVERIFY(ts::readsAsPorts(path("rc_33_pairs.txt"), 2));
        QVERIFY(!ts::readsAsPorts(path("rc_33_pairs.txt"), 7));
        // No option line: read as rdsnp reads it (the specification's
        // default), its noise rows found.
        QString bare = rcTouchstone1();
        bare.remove("# Hz S RI R 50\n");
        QVERIFY(write(path("rc_bare.txt"), bare));
        QVERIFY(ts::readsAsPorts(path("rc_bare.txt"), 2));
        QVERIFY(write(path("rc_bare_noise.s2p"), bare + kNoiseRows));
        QVERIFY(ts::hasNoiseData(path("rc_bare_noise.s2p")));
    }

    // The Touchstone data block's lines: rdsnp of the work folder's copy
    // (a port count only where the file does not say it), rfstab's
    // vectors into the network plot, the noise plot written apart; what
    // rdsnp cannot be given refused, here and by Check Schematic, which
    // asks no ground of a schematic that is the block alone.
    void theDataBlockNetlist()
    {
        Sheet sheet;
        sheet.data("TS1", "rc.s2p");
        auto doc = load("datanet", sheet);
        QVERIFY(doc != nullptr);
        Component* ts1 = find(doc.get(), "TS1");
        QVERIFY(ts1 != nullptr && ts1->isSimulation);
        const auto copyOf = [&](const QString& f) { return ts::copyName(misc::properAbsFileName(f, doc.get())); };
        QString net = netlistOf(doc.get());
        QVERIFY2(net.contains(QStringLiteral("\ndestroy all\nrdsnp '%1'\nunlet rbase\nunlet zref\nwrite spice4qucs.ts1.plot\ndestroy all\n")
                                  .arg(copyOf("rc.s2p"))),
                 qPrintable(net));
        QVERIFY(!QFile::exists(path("work/" + copyOf("rc.s2p"))));
        QVERIFY2(net.contains(QStringLiteral("\n* qucs-s copy: %1 <- %2\ndestroy all\nrdsnp ")
                                  .arg(copyOf("rc.s2p"), QDir::toNativeSeparators(QFileInfo(path("rc.s2p")).canonicalFilePath()))),
                 qPrintable(net));
        for (const qucs_s::erc::Issue& i : qucs_s::erc::check(doc.get()))
            QVERIFY2(i.severity != qucs_s::erc::Severity::Error, qPrintable(i.message));

        const auto set = [&](const QString& prop, const QString& value) { ts1->getProperty(prop)->Value = value; };
        set("Stability", "yes");
        set("File", "rc_noise.s2p");
        net = netlistOf(doc.get());
        QVERIFY2(net.contains(QStringLiteral("\nrdsnp '%1'\nset qucs_net = $curplot\nrfstab\nset qucs_stab = $curplot\nsetplot $qucs_net\n"
                                             "let k = {$qucs_stab}.k\nlet magdelta = {$qucs_stab}.magdelta\n")
                                  .arg(copyOf("rc_noise.s2p"))),
                 qPrintable(net));
        QVERIFY(net.contains("\nlet stable = {$qucs_stab}.stable\nunlet rbase\nunlet zref\nwrite spice4qucs.ts1.plot\n"
                             "setplot sp2\nwrite spice4qucs.ts1_noise.plot\ndestroy all\n"));
        // a Touchstone 1 file named otherwise: the count given
        QVERIFY(QFile::copy(path("rc.s2p"), path("rc_s.txt")));
        set("Stability", "no");
        set("File", "rc_s.txt");
        set("Ports", "2");
        QVERIFY2(netlistOf(doc.get()).contains(QStringLiteral("\nrdsnp '%1' 2\n").arg(copyOf("rc_s.txt"))), qPrintable(net));
        set("File", "rc_v2.ts");   // Touchstone 2 says it: none given, whatever Ports says
        QVERIFY(netlistOf(doc.get()).contains(QStringLiteral("\nrdsnp '%1'\n").arg(copyOf("rc_v2.ts"))));

        const auto refused = [&](const QString& said) {
            const QString n = netlistOf(doc.get());
            bool erc = false;
            for (const qucs_s::erc::Issue& i : qucs_s::erc::check(doc.get()))
                erc |= i.severity == qucs_s::erc::Severity::Error && i.message.startsWith("TS1: ") && i.message.contains(said);
            const QStringList why = ts::refusals(n);
            return why.size() == 1 && why.first().startsWith("TS1: ") && why.first().contains(said) && !n.contains("\nrdsnp ") && erc;
        };
        set("File", "rc_s.txt");
        set("Ports", "");
        QVERIFY(refused("Ports is \"\": the name of rc_s.txt does not give its port count"));
        set("Ports", "2");
        set("File", "three.s3p");
        QVERIFY(write(path("three.s3p"), "# Hz Y RI R 50\n1e6 1 0 2 0 3 0\n 4 0 5 0 6 0\n 7 0 8 0 9 0\n"));
        set("Stability", "yes");
        QVERIFY(refused("three.s3p has 3 ports: the stability factors (rfstab) are a two-port's"));
        set("Stability", "maybe");
        QVERIFY(refused("Stability is \"maybe\": yes or no"));
        set("Stability", "no");
        // A count the file's numbers do not read as (rdsnp would take one
        // frequency and the rest for noise data).
        set("File", "rc_s.txt");
        set("Ports", "3");
        QVERIFY(refused("Ports is \"3\": the numbers of rc_s.txt do not read as a 3-port file's"));
        // A two-port named otherwise with noise rows: its noise plot written.
        set("File", "rc_noise.txt");
        set("Ports", "2");
        net = netlistOf(doc.get());
        QVERIFY2(net.contains(QStringLiteral("\nrdsnp '%1' 2\n").arg(copyOf("rc_noise.txt"))) && net.contains("\nsetplot sp2\nwrite spice4qucs.ts1_noise.plot\n"),
                 qPrintable(net));
#ifndef Q_OS_WIN
        // A file there that cannot be read: said as such.
        QVERIFY(write(path("rc_locked.s2p"), rcTouchstone1()));
        QVERIFY(QFile::setPermissions(path("rc_locked.s2p"), QFileDevice::Permissions()));
        if (!QFileInfo(path("rc_locked.s2p")).isReadable()) {
            set("File", "rc_locked.s2p");
            QVERIFY(refused("cannot read the Touchstone file rc_locked.s2p"));
        }
        QFile::setPermissions(path("rc_locked.s2p"), QFileDevice::ReadOwner | QFileDevice::WriteOwner);
#endif

        // A parameter sweep running the block: refused (its loop would stay
        // open, and a file does not change with a parameter).
        Sheet swept;
        swept.data("TS1", "rc.s2p");
        swept.resistor("R1", "50", 300, 0, "a", "gnd");
        swept.add("<.SW SW1 1 260 340 0 61 0 0 \"TS1\" 1 \"lin\" 1 \"R1\" 1 \"1k\" 1 \"3k\" 1 \"3\" 1>");
        doc = load("dataswept", swept);
        QVERIFY(doc != nullptr);
        const QString why = "SW1 sweeps TS1, the Touchstone data: a file read does not change with a parameter";
        net = netlistOf(doc.get());
        QVERIFY2(ts::refusals(net).size() == 1 && ts::refusals(net).first().startsWith(why), qPrintable(net));
        QVERIFY(!net.contains("foreach"));
        bool erc = false;
        for (const qucs_s::erc::Issue& i : qucs_s::erc::check(doc.get()))
            erc |= i.severity == qucs_s::erc::Severity::Error && i.message.startsWith(why);
        QVERIFY(erc);
        // A sweep that is not active runs nothing: nothing said.
        find(doc.get(), "SW1")->isActive = COMP_IS_OPEN;
        net = netlistOf(doc.get());
        QVERIFY2(ts::refusals(net).isEmpty(), qPrintable(net));
        for (const qucs_s::erc::Issue& i : qucs_s::erc::check(doc.get())) QVERIFY2(!i.message.startsWith(why), qPrintable(i.message));
    }

    // A copy the run cannot make (a folder where it goes): the run refused,
    // saying so, before ngspice starts.
    void aCopyThatFailsRefusesTheRun()
    {
        QVERIFY(write(path("rc_blocked.s2p"), rcTouchstone1() + "! blocked\n"));
        Sheet sheet;
        sheet.data("TS1", "rc_blocked.s2p");
        const QString file = path("blocked.sch");
        QVERIFY(write(file, sheet.text(file)));
        const QString copy = ts::copyName(QFileInfo(path("rc_blocked.s2p")).canonicalFilePath());
        QVERIFY(QDir().mkpath(QDir(misc::scratchDirFor(file)).filePath(copy)));
        QucsSettings.NgspiceExecutable = ngspice.isEmpty() ? QStandardPaths::findExecutable("sh") : ngspice;
        QucsApp app(false);
        MainGuard guard(&app);
        QVERIFY(simulate(app, file) != nullptr);
        QStringList lines;
        const QListWidget* log = app.simulationConsole()->statusLog();
        for (int i = 0; i < log->count(); ++i) lines << log->item(i)->text();
        const QString said = lines.join('\n') + "\n" + app.simulationConsole()->console()->toPlainText();
        QVERIFY2(said.contains("The netlist cannot be simulated as it is:") && said.contains("cannot copy the Touchstone file "),
                 qPrintable(said));
        QVERIFY(!said.contains("Ngspice started"));
        QDir(QDir(misc::scratchDirFor(file)).filePath(copy)).removeRecursively();
    }

    // With the fork's ngspice: a schematic that is the block alone reads
    // the file into the dataset - its S-parameters the closed form's, the
    // stability factors of a passive two-port, the noise parameters as
    // the file gives them.
    void aDataBlockReadsTheFile()
    {
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QucsSettings.NgspiceExecutable = ngspice;
        Sheet sheet;
        sheet.data("TS1", "rc_noise.s2p", "", "yes");
        QString log;
        const auto table = run("datarun", sheet, &log);
        const QStringList names = table.keys();
        const QVector<double> f = table.value("ac.frequency").isEmpty() ? table.value("frequency") : table.value("ac.frequency");
        const QVector<double> s21 = table.value("ac.s_2_1"), s11 = table.value("ac.s_1_1");
        const QVector<double> k = table.value("ac.k"), stable = table.value("ac.stable"), mu = table.value("ac.mu");
        QVERIFY2(s21.size() == 31 && s11.size() == 31 && k.size() == 31 && stable.size() == 31 && mu.size() == 31,
                 qPrintable(QStringList(names).join(' ') + "\n" + log));
        QVERIFY(!names.contains("ac.rbase"));
        for (int i = 0; i < 31; ++i) {
            cplx e11, e21, e12, e22;
            rcS(rcFrequencies().at(i), &e11, &e21, &e12, &e22);
            QVERIFY2(std::abs(s21.at(i) - std::abs(e21)) < 1e-8 && std::abs(s11.at(i) - std::abs(e11)) < 1e-8, qPrintable(QString::number(i)));
            QVERIFY(k.at(i) > 1 && mu.at(i) > 1 && stable.at(i) == 1);
        }
        const QVector<double> nf = table.value("ts1_noise.ac.nfmin"), rn = table.value("ts1_noise.ac.rn");
        QVERIFY2(nf.size() == 3 && rn.size() == 3, qPrintable(QStringList(names).join(' ')));
        QCOMPARE(nf.at(0), 1.5);
        QCOMPARE(nf.at(2), 2.5);
        QVERIFY(std::abs(rn.at(1) - 0.45 * 50) < 1e-9);   // Touchstone 1: normalized to R
        // As complex numbers: S21 and S11 the closed form's, SOpt the file's
        // magnitude and angle.
        const QString dat = read(path("datarun.dat.ngspice"));
        const QVector<cplx> c21 = complexOf(dat, "ts1.ac.s_2_1").isEmpty() ? complexOf(dat, "ac.s_2_1") : complexOf(dat, "ts1.ac.s_2_1");
        const QVector<cplx> c11 = complexOf(dat, "ts1.ac.s_1_1").isEmpty() ? complexOf(dat, "ac.s_1_1") : complexOf(dat, "ts1.ac.s_1_1");
        QVERIFY(c21.size() == 31 && c11.size() == 31);
        for (int i = 0; i < 31; ++i) {
            cplx e11, e21, e12, e22;
            rcS(rcFrequencies().at(i), &e11, &e21, &e12, &e22);
            QVERIFY2(std::abs(c21.at(i) - e21) < 1e-8 && std::abs(c11.at(i) - e11) < 1e-8, qPrintable(QString::number(i)));
        }
        const QVector<cplx> sopt = complexOf(dat, "ts1_noise.ac.sopt");
        QVERIFY2(sopt.size() == 3, qPrintable(QStringList(names).join(' ')));
        const double mags[] = {0.2, 0.25, 0.3}, degs[] = {30, 45, 60};
        for (int i = 0; i < 3; ++i)
            QVERIFY2(std::abs(sopt.at(i) - std::polar(mags[i], degs[i] * M_PI / 180)) < 1e-9,
                     qPrintable(QString("%1: %2%3j%4").arg(i).arg(sopt.at(i).real()).arg(sopt.at(i).imag() < 0 ? "" : "+").arg(sopt.at(i).imag())));
    }

    // The shipped example of the data block: rdsnp in its netlist, and
    // with the fork's ngspice the file's S-parameters on those SP1
    // simulates, under each simulation's name, with the stability factors.
    void theDataExample()
    {
        const QString copyDir = path("dataexample");
        QVERIFY(QDir().mkpath(copyDir));
        for (const char* f : {"RC_touchstone_data.sch", "rctwoport.s2p"})
            QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/ngspice/NGspice features/") + QLatin1String(f),
                                copyDir + "/" + QLatin1String(f)));
        Module::registerModules();
        auto doc = std::make_unique<Schematic>(nullptr, copyDir + "/RC_touchstone_data.sch");
        QVERIFY(doc->loadDocument());
        const QString net = netlistOf(doc.get());
        QVERIFY2(net.contains("\nrdsnp '") && net.contains("\nrfstab\n") && net.contains("\nwrite spice4qucs.ts1.plot\n"),
                 qPrintable(net));
        for (const qucs_s::erc::Issue& i : qucs_s::erc::check(doc.get()))
            QVERIFY2(i.severity != qucs_s::erc::Severity::Error, qPrintable(i.message));
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        QucsSettings.NgspiceExecutable = ngspice;
        QucsApp app(false);
        MainGuard guard(&app);
        QVERIFY(simulate(app, copyDir + "/RC_touchstone_data.sch") != nullptr);
        const auto table = qucs_s::optimization::readDataset(copyDir + "/RC_touchstone_data.dat.ngspice");
        const QVector<double> file = table.value("ts1.ac.s_2_1"), circuit = table.value("sp1.ac.s_2_1");
        const QVector<double> k = table.value("ts1.ac.k");
        QVERIFY2(file.size() == 31 && circuit.size() == 31 && k.size() == 31, qPrintable(QStringList(table.keys()).join(' ')));
        for (int i = 0; i < 31; ++i) {
            QVERIFY2(std::abs(file.at(i) - circuit.at(i)) <= 1e-6 * circuit.at(i), qPrintable(QString::number(i)));
            QVERIFY(k.at(i) > 1);
        }
    }

    // The osdi backend, where OpenVAF is there: the ac pair again.
    void theOsdiBackendMatchesTheCircuit()
    {
        if (ngspice.isEmpty()) QSKIP("no ngspice with pre_snp on PATH");
        const QString openvaf = QStandardPaths::findExecutable("openvaf-r");
        if (openvaf.isEmpty()) QSKIP("no openvaf-r on PATH");
        QucsSettings.NgspiceExecutable = ngspice;
        QucsSettings.OpenVAFExecutable = openvaf;
        Sheet sheet;
        sheet.add("<Vac V1 1 0 0 18 -26 0 0 \"1 V\" 1 \"1 kHz\" 0 \"0\" 0 \"0\" 0>");
        sheet.net(30, 0, "in");
        sheet.net(-30, 0, "gnd");
        sheet.resistor("RS1", "50", 300, 0, "in", "a");
        sheet.nport("N1", "rc.s2p", 600, 0, "a", "b", "gnd", "osdi");
        sheet.resistor("RL1", "50", 900, 0, "b", "gnd");
        sheet.resistor("RS2", "50", 300, 300, "in", "a2");
        sheet.rcTwoPort("2", 600, 300, "a2", "b2");
        sheet.resistor("RL2", "50", 1300, 300, "b2", "gnd");
        sheet.add("<.AC AC1 1 0 600 0 45 0 0 \"log\" 1 \"100 kHz\" 1 \"100 MHz\" 1 \"7\" 1 \"no\" 0>");
        // ngspice finds OpenVAF through OPENVAF, which Qucs-S sets from its
        // settings: a PATH without openvaf-r, no OPENVAF of the user's.
        const QByteArray savedPath = qgetenv("PATH"), savedOpenVAF = qgetenv("OPENVAF");
        qputenv("PATH", "/usr/bin:/bin");
        qunsetenv("OPENVAF");
        QString log;
        const auto table = run("osdirun", sheet, &log);
        qputenv("PATH", savedPath);
        if (!savedOpenVAF.isNull()) qputenv("OPENVAF", savedOpenVAF);
        const QVector<double> b = table.value("v(b)").isEmpty() ? table.value("ac.v(b)") : table.value("v(b)");
        const QVector<double> b2 = table.value("v(b2)").isEmpty() ? table.value("ac.v(b2)") : table.value("v(b2)");
        QVERIFY2(b.size() >= 7 && b.size() == b2.size(), qPrintable(log));
        for (int i = 0; i < b.size(); ++i) QVERIFY(std::abs(b.at(i) - b2.at(i)) <= 1e-5 * b2.at(i) + 1e-9);
        QucsSettings.OpenVAFExecutable.clear();
    }
};

QTEST_MAIN(TestTouchstone)
#include "test_touchstone.moc"
