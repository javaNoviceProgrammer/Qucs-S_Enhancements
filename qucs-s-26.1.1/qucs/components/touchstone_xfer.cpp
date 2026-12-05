/*
 * touchstone_xfer.cpp - one element of a Touchstone file as an AC
 * transfer function (touchstone_xfer.h).
 *
 * The netlist of S21 of a two-port file, input and output differential:
 *
 *   AXF1 %vd(a b) %vd(c d) XF1_xfer
 *   .model XF1_xfer xfer(file="/path/to/rc.s2p" span=9 offset=3 r_i=true db=false)
 *
 * span is the numbers of a frequency (1 + 2 N^2 for N ports), offset where
 * the element's first number is among them (Touchstone 1 orders a
 * two-port's 11 21 12 22, any other file row by row). r_i and db are
 * always given, from the file's option line or the Format property: xfer
 * reads the option line's words in upper case alone ("RI", "DB"), and a
 * file that writes "ri" would be read as magnitude and angle.
 *
 * The block refuses - in the netlist (touchstone::refusal()) and in Check
 * Schematic - what xfer would read wrong without a word: a file whose frequencies are not in Hz
 * (xfer reads the unit and never applies it), a Touchstone 2 file, a data
 * line of more than 9 numbers (xfer reads 9 of a line). It writes a
 * marker for analog.cm, which ngspice must have loaded before the circuit
 * (touchstone::spiceinitLines()).
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "touchstone_xfer.h"

#include "extsimkernels/spicecompat.h"
#include "extsimkernels/touchstone.h"
#include "main.h"
#include "misc.h"
#include "node.h"

#include <QFileInfo>

namespace {
// The numbers xfer's reader takes from a line (read_file() in the code
// model: one frequency and four complex values).
constexpr int kNumbersPerLine = 9;
} // namespace

TouchstoneXfer::TouchstoneXfer()
{
    Description = QObject::tr("Touchstone transfer: one element of a .sNp file as an AC transfer function (XSPICE xfer)");
    Simulator = spicecompat::simNgspice;

    Model = "SnpXfer";
    Name = "XF";
    SpiceModel = "A";

    const QPen pen(Qt::darkBlue, 2);
    Lines.append(new qucs::Line(-20, -30, 20, -30, pen));
    Lines.append(new qucs::Line(20, -30, 20, 30, pen));
    Lines.append(new qucs::Line(-20, 30, 20, 30, pen));
    Lines.append(new qucs::Line(-20, -30, -20, 30, pen));
    Lines.append(new qucs::Line(-30, -20, -20, -20, pen));
    Lines.append(new qucs::Line(-30, 20, -20, 20, pen));
    Lines.append(new qucs::Line(20, -20, 30, -20, pen));
    Lines.append(new qucs::Line(20, 20, 30, 20, pen));
    // the plus signs of the input and the output
    Lines.append(new qucs::Line(-16, -20, -10, -20, QPen(Qt::red, 1)));
    Lines.append(new qucs::Line(-13, -23, -13, -17, QPen(Qt::red, 1)));
    Lines.append(new qucs::Line(10, -20, 16, -20, QPen(Qt::red, 1)));
    Lines.append(new qucs::Line(13, -23, 13, -17, QPen(Qt::red, 1)));
    Lines.append(new qucs::Line(-16, 20, -10, 20, QPen(Qt::black, 1)));
    Lines.append(new qucs::Line(10, 20, 16, 20, QPen(Qt::black, 1)));
    Texts.append(new Text(-14, -11, "H(f)", Qt::darkBlue, 10.0));

    Ports.append(new Port(-30, -20));   // input +
    Ports.append(new Port(-30, 20));    // input -
    Ports.append(new Port(30, -20));    // output +
    Ports.append(new Port(30, 20));     // output -

    x1 = -30; y1 = -32;
    x2 = 30; y2 = 32;
    tx = x1 + 4;
    ty = y2 + 4;

    // must be the first property
    Props.append(new Property("File", "test.s2p", true,
                              QObject::tr("Touchstone 1 file, frequencies in Hz, relative to the schematic")));
    Props.append(new Property("Row", "2", true, QObject::tr("the element's row i (S_ij: to port i)")));
    Props.append(new Property("Column", "1", true, QObject::tr("the element's column j (S_ij: from port j)")));
    Props.append(new Property("Format", "auto", false,
                              QObject::tr("how the file's numbers are read: auto, as its option line says; "
                                          "ri, ma or db whatever it says") +
                                  " [auto, ri, ma, db]"));
    Props.append(new Property("Input", "vd", false,
                              QObject::tr("the input: the voltage across its pins, or the current through them "
                                          "(a short)") +
                                  " [vd, id]"));
    Props.append(new Property("Output", "vd", false,
                              QObject::tr("the output: a voltage across its pins, or a current from + to - "
                                          "through the block, as a SPICE current source's (a load from + to - "
                                          "sees minus H times the input)") +
                                  " [vd, id]"));
    // must be the last property
    Props.append(new Property("Ports", "2", false,
                              QObject::tr("number of ports, when the file's name does not say (.sNp)")));
}

Component* TouchstoneXfer::newOne()
{
    auto* p = new TouchstoneXfer();
    for (qsizetype i = 0; i < Props.size() && i < p->Props.size(); ++i) p->Props.at(i)->Value = Props.at(i)->Value;
    return p;
}

Element* TouchstoneXfer::info(QString& Name, char*& BitmapFile, bool getNewOne)
{
    Name = QObject::tr("Touchstone transfer (ngspice)");
    BitmapFile = (char*) "spfile2";
    if (getNewOne) return new TouchstoneXfer();
    return nullptr;
}

QString TouchstoneXfer::getSubcircuitFile()
{
    return misc::properAbsFileName(Props.front()->Value, containingSchematic);
}

bool TouchstoneXfer::setup(Setup* s, QString* why) const
{
    namespace ts = qucs_s::touchstone;
    const auto fail = [why](const QString& text) {
        if (why != nullptr) *why = text;
        return false;
    };
    const QString named = Props.at(0)->Value.trimmed();
    if (named.isEmpty()) return fail(QObject::tr("no Touchstone file is given"));
    const QString file = misc::properAbsFileName(named, containingSchematic);
    const ts::Header h = ts::readHeader(file);
    if (!h.readable) return fail(QObject::tr("cannot read the Touchstone file %1").arg(named));
    if (h.version != 1)
        return fail(QObject::tr("%1 is a Touchstone 2 file: ngspice's xfer reads Touchstone 1 alone "
                                "(the Touchstone n-port reads both)")
                        .arg(named));
    if (h.unit != QLatin1String("hz")) {
        static const QHash<QString, QString> units{{"khz", "kHz"}, {"mhz", "MHz"}, {"ghz", "GHz"}};
        const QString unit = units.value(h.unit, h.unit);
        return fail(QObject::tr("%1 gives its frequencies in %2%3: ngspice's xfer reads the unit and does not "
                                "apply it, so it would take them for Hz - write the file in Hz, or use the "
                                "Touchstone n-port")
                        .arg(named, unit, h.optionLine ? QString() : QObject::tr(" (no option line: the default)")));
    }
    if (h.optionIndented)
        return fail(QObject::tr("the option line of %1 starts after blanks: ngspice's xfer looks for # at the start "
                                "of a line alone, and finding none it reads nothing - start the line with #")
                        .arg(named));
    int ports = h.ports;
    if (ports < 1) {
        bool ok = false;
        ports = Props.back()->Value.trimmed().toInt(&ok);
        if (!ok || ports < 1 || ports > ts::MaxPorts)
            return fail(QObject::tr("Ports is \"%1\": the file's name does not give its port count (.sNp), "
                                    "so Ports must, from 1 to %2")
                            .arg(Props.back()->Value)
                            .arg(ts::MaxPorts));
    }
    const auto index = [&](int prop, int* n) {
        bool ok = false;
        *n = Props.at(prop)->Value.trimmed().toInt(&ok);
        if (ok && *n >= 1 && *n <= ports) return true;
        if (why != nullptr)
            *why = QObject::tr("%1 is \"%2\": a port of the file, from 1 to %3").arg(Props.at(prop)->Name, Props.at(prop)->Value).arg(ports);
        return false;
    };
    int row = 0, column = 0;
    if (!index(1, &row) || !index(2, &column)) return false;

    QString format = Props.at(3)->Value.trimmed().toLower();
    if (format == QLatin1String("auto")) format = h.format;
    if (format != QLatin1String("ri") && format != QLatin1String("ma") && format != QLatin1String("db"))
        return fail(QObject::tr("Format is \"%1\": auto, ri, ma or db").arg(Props.at(3)->Value));
    for (int prop : {4, 5}) {
        const QString type = Props.at(prop)->Value.trimmed().toLower();
        if (type != QLatin1String("vd") && type != QLatin1String("id"))
            return fail(QObject::tr("%1 is \"%2\": vd or id").arg(Props.at(prop)->Name, Props.at(prop)->Value));
    }
    int line = 0;
    const int widest = ts::widestDataLine(file, &line);
    if (widest > kNumbersPerLine)
        return fail(QObject::tr("line %1 of %2 holds %3 numbers: ngspice's xfer reads %4 numbers of a line and "
                                "loses the rest - break the file's lines (Touchstone 1 puts four values on a line "
                                "from three ports on), or use the Touchstone n-port")
                        .arg(line)
                        .arg(named)
                        .arg(widest)
                        .arg(kNumbersPerLine));

    // A blank line inside one frequency's rows: xfer counts it as a number
    // less, and the rows after it shift.
    if (const int blank = ts::blankLineInsideFrame(file, 1 + 2 * ports * ports); blank > 0)
        return fail(QObject::tr("line %1 of %2 is blank inside one frequency's rows: ngspice's xfer would shift the "
                                "rows after it - remove it (blank lines between frequencies are harmless)")
                        .arg(blank)
                        .arg(named));

    // A two-port's line of five numbers: xfer's first noise row, the end.
    if (ports == 2) {
        if (const int five = ts::fiveNumberLine(file); five > 0)
            return fail(QObject::tr("line %1 of %2 holds five numbers: ngspice's xfer takes a two-port's line of five "
                                    "numbers for its first noise row and reads no further - write each frequency's "
                                    "nine numbers on one line, and noise rows from the last frequency or below, "
                                    "rising, or use the Touchstone n-port")
                            .arg(five)
                            .arg(named));
    }

    // Touchstone 1: a two-port's 11 21 12 22, any other file's row by row.
    const int element = ports == 2 ? (column - 1) * 2 + (row - 1) : (row - 1) * ports + (column - 1);
    s->ports = ports;
    s->span = 1 + 2 * ports * ports;
    s->offset = 1 + 2 * element;
    s->ri = format == QLatin1String("ri");
    s->db = format == QLatin1String("db");
    return true;
}

QString TouchstoneXfer::netlist()
{
    return QString();   // ngspice only
}

QString TouchstoneXfer::spice_netlist(spicecompat::SpiceDialect dialect)
{
    if (dialect != spicecompat::SPICEDefault) return QString();
    namespace ts = qucs_s::touchstone;
    const QString model = Name + QStringLiteral("_xfer");
    const auto node = [this](int i) { return spicecompat::normalize_node_name(Ports.at(i)->Connection->Name); };
    const auto instance = [&](const QString& in, const QString& out) {
        return QStringLiteral("%1 %%2(%3 %4) %%5(%6 %7) %8\n")
            .arg(spicecompat::check_refdes(Name, SpiceModel), in, node(0), node(1), out, node(2), node(3), model);
    };
    Setup s;
    QString why;
    if (!setup(&s, &why))   // (no model: given the netlist, ngspice stops there)
        return ts::refusal(QStringLiteral("%1: %2").arg(Name, why)) + instance(QStringLiteral("vd"), QStringLiteral("vd"));
    QString file = getSubcircuitFile();
    file.replace(QLatin1Char('"'), QLatin1Char('_'));
    return ts::codeModelMarker() + instance(Props.at(4)->Value.trimmed().toLower(), Props.at(5)->Value.trimmed().toLower())
         + QStringLiteral(".model %1 xfer(file=\"%2\" span=%3 offset=%4 r_i=%5 db=%6)\n")
               .arg(model, file)
               .arg(s.span)
               .arg(s.offset)
               .arg(s.ri ? "true" : "false", s.db ? "true" : "false");
}
