/*
 * touchstone_nport.cpp - a Touchstone file as an ngspice n-port device
 * (touchstone_nport.h).
 *
 * The netlist of an N-port with its reference pin:
 *
 *   * qucs-s touchstone: touchstone/ts_<hash>.s2p | pre_snp -native 'touchstone/ts_<hash>.s2p' <- <file>
 *   N1 p1 p2 ref N1_snp
 *   .model N1_snp nport(file="touchstone/ts_<hash>.nport")
 *
 * or, with the osdi backend, the module pre_snp compiles and pre_osdi
 * loads ("pre_snp -osdi ... ts_<hash>", "pre_osdi ..."). The marker line
 * becomes the .control line (touchstone.h); the copy it names is the
 * file's, in the work folder, where pre_snp writes its fit.
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "touchstone_nport.h"

#include "extsimkernels/spicecompat.h"
#include "extsimkernels/touchstone.h"
#include "main.h"
#include "misc.h"
#include "node.h"

#include <QFileInfo>

namespace {
// ngspice's defaults (com_presnp.c, snp2va.c).
const QString kMaxErr = QStringLiteral("0.1");
const QString kMaxPoles = QStringLiteral("80");
} // namespace

TouchstoneNport::TouchstoneNport()
{
    Description = QObject::tr("Touchstone n-port: a .sNp file fitted by ngspice's pre_snp, for every analysis");
    Simulator = spicecompat::simNgspice;

    Model = "SnpNport";
    Name = "N";
    SpiceModel = "N";

    // must be the first property
    Props.append(new Property("File", "test.s2p", true,
                              QObject::tr("Touchstone file (S, Y or Z; version 1 or 2), relative to the schematic")));
    Props.append(new Property("Backend", "native", false,
                              QObject::tr("pre_snp backend: the built-in nport device (no compiler; thermal noise), "
                                          "or a Verilog-A module compiled by OpenVAF (noiseless)") +
                                  " [native, osdi]"));
    Props.append(new Property("MaxErr", kMaxErr, false,
                              QObject::tr("refuse a fit whose rms relative error is above this (pre_snp -maxerr)")));
    Props.append(new Property("Force", "no", false,
                              QObject::tr("accept any fit, whatever its error (pre_snp -force)") + " [yes, no]"));
    Props.append(new Property("MaxPoles", kMaxPoles, false,
                              QObject::tr("cap of the fit's order climb (pre_snp -maxpoles)")));
    Props.append(new Property("Order", "", false,
                              QObject::tr("pole count to fit with, instead of climbing; empty: climb (pre_snp -order)")));
    // must be the last property
    Props.append(new Property("Ports", "2", false,
                              QObject::tr("number of ports of the symbol: the file's, taken when the file is picked; "
                                          "a file that says otherwise is refused")));

    createSymbol();
}

Component* TouchstoneNport::newOne()
{
    auto* p = new TouchstoneNport();
    for (qsizetype i = 0; i < Props.size() && i < p->Props.size(); ++i) p->Props.at(i)->Value = Props.at(i)->Value;
    p->recreate();
    return p;
}

Element* TouchstoneNport::info(QString& Name, char*& BitmapFile, bool getNewOne)
{
    Name = QObject::tr("Touchstone n-port (ngspice)");
    BitmapFile = (char*) "spfile2";
    if (getNewOne) return new TouchstoneNport();
    return nullptr;
}

QString TouchstoneNport::getSubcircuitFile()
{
    return misc::properAbsFileName(Props.front()->Value, containingSchematic);
}

int TouchstoneNport::portsOfFile() const
{
    namespace ts = qucs_s::touchstone;
    const QString named = Props.front()->Value.trimmed();
    if (named.isEmpty()) return -1;
    if (containingSchematic != nullptr || QFileInfo(named).isAbsolute()) {
        const QString file = misc::properAbsFileName(named, containingSchematic);
        const ts::Header h = ts::readHeader(file);
        if (h.readable) return h.ports;
    }
    return ts::portsOfName(named);
}

bool TouchstoneNport::takePortsFromFile()
{
    const int n = portsOfFile();
    if (n < 1 || n > qucs_s::touchstone::MaxPorts) return false;
    Props.back()->Value = QString::number(n);
    return true;
}

QString TouchstoneNport::portMismatch() const
{
    const int file = portsOfFile();
    const int symbol = Props.back()->Value.trimmed().toInt();
    if (file < 1 || file == symbol) return QString();
    return QObject::tr("%1 has %2 ports, the symbol %3: set Ports to %2 (or pick the file again) for the file's count, "
                       "then wire the pins again")
        .arg(Props.front()->Value.trimmed())
        .arg(file)
        .arg(symbol);
}

QString TouchstoneNport::preSnpOptions(QString* why) const
{
    const auto fail = [why](const QString& text) {
        if (why != nullptr) *why = text;
        return QString();
    };
    QStringList options;
    const QString backend = Props.at(1)->Value.trimmed().toLower();
    if (backend == QLatin1String("native")) options << QStringLiteral("-native");
    else if (backend == QLatin1String("osdi")) options << QStringLiteral("-osdi");
    else return fail(QObject::tr("Backend is \"%1\": native or osdi").arg(Props.at(1)->Value));

    const QString force = Props.at(3)->Value.trimmed().toLower();
    if (force == QLatin1String("yes")) options << QStringLiteral("-force");
    else if (force != QLatin1String("no")) return fail(QObject::tr("Force is \"%1\": yes or no").arg(Props.at(3)->Value));
    else {
        const QString text = Props.at(2)->Value.trimmed();
        bool ok = false;
        const double v = text.toDouble(&ok);
        if (!ok || !(v > 0)) return fail(QObject::tr("MaxErr is \"%1\": a positive number (ngspice's default %2)").arg(text, kMaxErr));
        if (v != kMaxErr.toDouble()) options << QStringLiteral("-maxerr") << QString::number(v, 'g', 12);
    }

    const auto count = [&](const QString& name, const QString& text, int* n) {
        bool ok = false;
        *n = text.toInt(&ok);
        if (ok && *n > 0 && *n <= 4096) return true;
        if (why != nullptr) *why = QObject::tr("%1 is \"%2\": a pole count from 1 to 4096").arg(name, text);
        return false;
    };
    const QString order = Props.at(5)->Value.trimmed();
    int n = 0;
    if (!order.isEmpty()) {
        if (!count(QStringLiteral("Order"), order, &n)) return QString();
        options << QStringLiteral("-order") << QString::number(n);
    } else {
        const QString maxPoles = Props.at(4)->Value.trimmed();
        if (!count(QStringLiteral("MaxPoles"), maxPoles, &n)) return QString();
        if (n != kMaxPoles.toInt()) options << QStringLiteral("-maxpoles") << QString::number(n);
    }
    return options.join(QLatin1Char(' '));
}

QString TouchstoneNport::netlist()
{
    return QString();   // ngspice only
}

QString TouchstoneNport::spice_netlist(spicecompat::SpiceDialect dialect)
{
    if (dialect != spicecompat::SPICEDefault) return QString();
    namespace ts = qucs_s::touchstone;
    const QString file = getSubcircuitFile();
    const QString model = Name + QStringLiteral("_snp");
    QString s;
    QString why;
    const QString options = preSnpOptions(&why);
    const QString copy = ts::copyName(file, options);
    const QString module = QFileInfo(copy).completeBaseName();
    const bool osdi = options.startsWith(QLatin1String("-osdi"));
    const QString mismatch = portMismatch();
    if (options.isEmpty() || !mismatch.isEmpty()) {
        s += ts::refusal(QStringLiteral("%1: %2").arg(Name, options.isEmpty() ? why : mismatch));
    } else {
        s += ts::marker(QStringLiteral("pre_snp %1 %2%3").arg(options, ts::quoted(copy), osdi ? QLatin1Char(' ') + module : QString()),
                        copy, file);
        if (osdi) s += ts::marker(QStringLiteral("pre_osdi %1").arg(ts::quoted(ts::withSuffix(copy, QStringLiteral("osdi")))));
    }
    s += spicecompat::check_refdes(Name, SpiceModel);
    for (Port* p : Ports) s += QLatin1Char(' ') + spicecompat::normalize_node_name(p->Connection->Name);
    s += QLatin1Char(' ') + model + QLatin1Char('\n');
    if (osdi)
        s += QStringLiteral(".model %1 %2\n").arg(model, module);
    else
        s += QStringLiteral(".model %1 nport(file=\"%2\")\n").arg(model, ts::withSuffix(copy, QStringLiteral("nport")));
    return s;
}

void TouchstoneNport::createSymbol()
{
    // The port count saved (Ports), not the file's: a file missing or
    // changed when the schematic loads must not move the pins under their
    // wires. A file picked sets Ports (takePortsFromFile()); a file that
    // disagrees is refused at netlist and check time (portMismatch()).
    bool ok = false;
    int num = Props.back()->Value.trimmed().toInt(&ok);
    if (!ok) num = 2;
    num = std::clamp(num, 1, qucs_s::touchstone::MaxPorts);
    Props.back()->Value = QString::number(num);

    QFont font(QucsSettings.font);
    font.setPointSize(10);
    const QFontMetrics small(font, 0);
    const int fHeight = small.lineSpacing();
    const int distance = num > 8 ? 20 : 60;

    const int h = (distance / 2) * ((num - 1) / 2) + 15;
    const QPen pen(Qt::darkBlue, 2);
    Lines.append(new qucs::Line(-15, -h, 15, -h, pen));
    Lines.append(new qucs::Line(15, -h, 15, h, pen));
    Lines.append(new qucs::Line(-15, h, 15, h, pen));
    Lines.append(new qucs::Line(-15, -h, -15, h, pen));
    // a second, inner frame tells it from the S parameter file block
    Lines.append(new qucs::Line(-11, -h + 4, 11, -h + 4, QPen(Qt::darkBlue, 1)));
    Lines.append(new qucs::Line(-11, h - 4, 11, h - 4, QPen(Qt::darkBlue, 1)));
    const QString label = QStringLiteral("snp");
    Texts.append(new Text(-small.boundingRect(label).width() / 2, -fHeight / 2, label));

    int i = 0, y = 15 - h;
    while (i < num) {
        ++i;
        Lines.append(new qucs::Line(-30, y, -15, y, pen));
        Ports.append(new Port(-30, y));
        QString n = QString::number(i);
        Texts.append(new Text(-25 - small.boundingRect(n).width(), y - fHeight - 2, n));
        if (i == num) break;
        ++i;
        Lines.append(new qucs::Line(15, y, 30, y, pen));
        Ports.append(new Port(30, y));
        n = QString::number(i);
        Texts.append(new Text(25, y - fHeight - 2, n));
        y += distance;
    }

    Lines.append(new qucs::Line(0, h, 0, h + 15, pen));
    Texts.append(new Text(4, h, "Ref"));
    Ports.append(new Port(0, h + 15));   // the reference terminal

    x1 = -30; y1 = -h - 2;
    x2 = 30; y2 = h + 15;
    const QFontMetrics metrics(QucsSettings.font, 0);
    tx = x1 + 4;
    ty = y1 - 2 * metrics.lineSpacing() - 4;
}
