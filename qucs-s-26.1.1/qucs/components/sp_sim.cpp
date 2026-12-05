/***************************************************************************
                                sp_sim.cpp
                               ------------
    begin                : Sat Aug 23 2003
    copyright            : (C) 2003 by Michael Margraf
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
#include "sp_sim.h"

#include <QDir>
#include <QFileInfo>
#include "misc.h"
#include "schematic.h"
#include "settings.h"
#include "extsimkernels/touchstone.h"
#include "main.h"


SP_Sim::SP_Sim()
{
  isSimulation = true;
  Description = QObject::tr("S parameter simulation");
  initSymbol(Description);
  Model = ".SP";
  Name  = "SP";
  SpiceModel = ".SP";

  // The index of the first 4 properties must not changed. Used in recreate().
  Props.append(new Property("Type", "lin", true,
    QObject::tr("sweep type")+" [lin, log, list, const]"));
  Props.append(new Property("Start", "1 MHz", true,
    QObject::tr("start frequency in Hertz")));
  Props.append(new Property("Stop", "100 MHz", true,
    QObject::tr("stop frequency in Hertz")));
  Props.append(new Property("Points", "200", true,
    QObject::tr("number of simulation steps")));
  Props.append(new Property("Noise", "no", false,
    QObject::tr("calculate noise parameters")+
    " [yes, no]"));
  // Qucsator only: ngspice's sp analysis takes the noise flag alone.
  Props.append(new Property("NoiseIP", "1", false,
    QObject::tr("input port for noise figure"), Property::Type::Value, spicecompat::simQucsator));
  Props.append(new Property("NoiseOP", "2", false,
    QObject::tr("output port for noise figure"), Property::Type::Value, spicecompat::simQucsator));
  Props.append(new Property("saveCVs", "no", false,
    QObject::tr("put characteristic values into dataset")+
    " [yes, no]", Property::Type::Value, spicecompat::simQucsator));
  Props.append(new Property("saveAll", "no", false,
    QObject::tr("save subcircuit characteristic values into dataset")+
    " [yes, no]", Property::Type::Value, spicecompat::simQucsator));
  // ngspice only: the S-parameters written to a Touchstone file (wrsnp).
  // Appended, so a schematic saved without them loads with none.
  Props.append(new Property("Touchstone", "", false,
    QObject::tr("write the S-parameters to this Touchstone file (ngspice's wrsnp; "
                "Touchstone 1), relative to the schematic; empty: none. In a parameter sweep "
                "it holds the last step; in an optimization, the last candidate run"),
    Property::Type::Value, spicecompat::simNgspice));
  Props.append(new Property("TsFormat", "ri", false,
    QObject::tr("the Touchstone file's numbers: real and imaginary, magnitude and angle, or dB and angle")+
    " [ri, ma, db]", Property::Type::Value, spicecompat::simNgspice));
  Props.append(new Property("TsParameter", "s", false,
    QObject::tr("the Touchstone file's parameters (Y and Z normalized to the reference)")+
    " [s, y, z]", Property::Type::Value, spicecompat::simNgspice));
  Props.append(new Property("TsUnit", "hz", false,
    QObject::tr("the Touchstone file's frequency unit")+
    " [hz, khz, mhz, ghz]", Property::Type::Value, spicecompat::simNgspice));
}

SP_Sim::~SP_Sim()
{
}

Component* SP_Sim::newOne()
{
  return new SP_Sim();
}

Element* SP_Sim::info(QString& Name, char* &BitmapFile, bool getNewOne)
{
  Name = QObject::tr("S-parameter simulation");
  BitmapFile = (char *) "sparameter";

  if(getNewOne)  return new SP_Sim();
  return 0;
}

void SP_Sim::recreate()
{
  if((Props.at(0)->Value == "list") || (Props.at(0)->Value == "const")) {
    // Call them "Symbol" to omit them in the netlist.
    Props.at(1)->Name = "Symbol";
    Props.at(1)->display = false;
    Props.at(2)->Name = "Symbol";
    Props.at(2)->display = false;
    Props.at(3)->Name = "Values";
  }
  else {
    Props.at(1)->Name = "Start";
    Props.at(2)->Name = "Stop";
    Props.at(3)->Name = "Points";
  }
}

int SP_Sim::getSPortsNumber()
{
    int p_num = 0;
    if (containingSchematic != nullptr) {
        for (Component *pc : containingSchematic->a_DocComps) {
            if (pc->Model == "Pac") p_num++;
        }
        return  p_num;
    } else {
        return p_num;
    }
}

QStringList SP_Sim::getExtraVariables()
{
    // The simulator in use (a run's own, --ngspice), not the one stored.
    switch (QucsSettings.DefaultSimulator) {
        case spicecompat::simNgspice:
            return getNgspiceExtraVariables();
        case spicecompat::simXyce:
            return getXyceExtraVariables();
        default:
            return QStringList();
    }
}

QStringList SP_Sim::getNgspiceExtraVariables()
{
    QStringList vars;
    bool donoise = false;
    if (getProperty("Noise")->Value == "yes") donoise = true;
    int port_number = getSPortsNumber();
    for (int i = 0; i < port_number; i++) {
        for (int j = 0; j < port_number; j++) {
            QString tail = QStringLiteral("_%1_%2").arg(i+1).arg(j+1);
            vars.append(QStringLiteral("S%1").arg(tail));
            vars.append(QStringLiteral("Y%1").arg(tail));
            vars.append(QStringLiteral("Z%1").arg(tail));
            if (donoise) {
                vars.append(QStringLiteral("Cy%1").arg(tail));
            }
        }
    }
    if (port_number == 2 && donoise) {
        vars.append("Rn");
        vars.append("NF");
        vars.append("SOpt");
        vars.append("NFmin");
    }
    return vars;
}

QStringList SP_Sim::getXyceExtraVariables()
{
    QStringList vars;
    int ports_num = getSPortsNumber();
    for (int i = 0; i < ports_num; i++) {
        for (int j = 0; j < ports_num; j++) {
            QString tail = QStringLiteral("(%1,%2)").arg(i+1).arg(j+1);
            vars.append(QStringLiteral("sdb%1").arg(tail));
            vars.append(QStringLiteral("s%1").arg(tail));
            vars.append(QStringLiteral("sp%1").arg(tail));
            vars.append(QStringLiteral("y%1").arg(tail));
            vars.append(QStringLiteral("z%1").arg(tail));
        }
    }
    return vars;
}

QString SP_Sim::getSweepString()
{
    QString s;
    QString unit;
    if (Props.at(0)->Value=="log") { // convert points number for spice compatibility
        double Np,Fstart,Fstop,fac = 1.0;
        misc::str2num(Props.at(3)->Value,Np,unit,fac); // Points number
        Np *= fac;
        misc::str2num(Props.at(1)->Value,Fstart,unit,fac);
        Fstart *= fac;
        misc::str2num(Props.at(2)->Value,Fstop,unit,fac);
        Fstop *= fac;
        double Nd = ceil(log10(Fstop/Fstart)); // number of decades
        double Npd = ceil((Np - 1)/Nd); // points per decade
        s += QStringLiteral("DEC %1 ").arg(Npd);
    } else {  // no need conversion
        s += QStringLiteral("LIN %1 ").arg(Props.at(3)->Value);
    }
    QString fstart = spicecompat::normalize_value(Props.at(1)->Value); // Start freq.
    QString fstop = spicecompat::normalize_value(Props.at(2)->Value); // Stop freq.
    s += QStringLiteral("%1 %2").arg(fstart).arg(fstop);
    return s;
}

namespace {
const Property* propertyOf(const QList<Property*>& props, const char* name)
{
    for (const Property* p : props)
        if (p->Name == QLatin1String(name)) return p;
    return nullptr;
}
} // namespace

QString SP_Sim::touchstoneExport() const
{
    const Property* p = propertyOf(Props, "Touchstone");
    const QString named = p != nullptr ? p->Value.trimmed() : QString();
    if (named.isEmpty()) return QString();
    // A file to write: beside the schematic, not looked for where one of
    // its name may be (properAbsFileName() would find the workspace's).
    const QFileInfo given(named);
    if (given.isAbsolute() || containingSchematic == nullptr) return QDir::cleanPath(given.absoluteFilePath());
    return QDir::cleanPath(containingSchematic->getFileInfo().dir().filePath(named));
}

QString SP_Sim::netlist()
{
    QString s = Model + ":" + Name;
    for (const Property* p : Props)
        if ((p->simulators & spicecompat::simQucsator) != 0 && p->Name != QLatin1String("Symbol"))
            s += " " + p->Name + "=\"" + p->Value + "\"";
    return s + '\n';
}

QString SP_Sim::touchstoneWorkFile() const
{
    return QStringLiteral("spice4qucs.%1.touchstone").arg(Name.toLower());
}

QString SP_Sim::wrsnpOptions(QString* why) const
{
    QStringList options;
    const struct { const char* name; QStringList words; } fields[] = {
        {"TsFormat", {"ri", "ma", "db"}},
        {"TsParameter", {"s", "y", "z"}},
        {"TsUnit", {"hz", "khz", "mhz", "ghz"}},
    };
    for (const auto& field : fields) {
        const Property* p = propertyOf(Props, field.name);
        const QString word = p != nullptr ? p->Value.trimmed().toLower() : QString();
        if (!field.words.contains(word)) {
            if (why != nullptr)
                *why = QObject::tr("%1 is \"%2\": %3").arg(QString::fromLatin1(field.name), p != nullptr ? p->Value : QString(),
                                                         field.words.join(QStringLiteral(", ")));
            return QString();
        }
        options << word;
    }
    if (options.at(1) == QLatin1String("s")) {
        if (const QString differ = portImpedanceMismatch(); !differ.isEmpty()) {
            if (why != nullptr) *why = differ;
            return QString();
        }
    }
    return options.join(QLatin1Char(' '));
}

QString SP_Sim::portImpedanceMismatch() const
{
    if (containingSchematic == nullptr) return QString();
    QStringList values, shown;
    bool parameter = false;   // a Z given by a name, whose value is not known here
    for (Component* c : containingSchematic->a_DocComps) {
        if (c->Model != QLatin1String("Pac") || c->isActive != COMP_IS_ACTIVE) continue;
        const Property* z = c->getProperty(QStringLiteral("Z"));
        if (z == nullptr) continue;
        const QString text = z->Value.trimmed();
        // A number with its scale (50 Ohm, 0.05k) by its value; anything
        // else (a parameter) by its text.
        QString value = text.toLower();
        if (!text.isEmpty() && (text.at(0).isDigit() || text.at(0) == QLatin1Char('.'))) {
            double number = 0, factor = 1;
            QString unit;
            misc::str2num(text, number, unit, factor);
            value = QString::number(number * factor, 'g', 12);
        } else if (!text.isEmpty()) {
            parameter = true;
        }
        if (!values.contains(value)) values << value;
        shown << QStringLiteral("%1 %2").arg(c->Name, text);
    }
    if (values.size() < 2) return QString();
    QString why = QObject::tr("the power sources' impedances differ (%1): ngspice's S-parameters are each port's own, "
                              "and a Touchstone file has one reference - write Y or Z (TsParameter y or z), or give the "
                              "ports one impedance")
                      .arg(shown.join(QStringLiteral(", ")));
    if (parameter)
        why += QObject::tr(" (a parameter is compared by its name, its value not known here: give every port the "
                           "one parameter, or numbers)");
    return why;
}

QString SP_Sim::ngspice_netlist()
{
    QString s = "SP ";
    s += getSweepString();
    if (getProperty("Noise")->Value == "yes") s += " 1";
    s += "\n";
    // The S-parameters to a Touchstone file: wrsnp writes the sp plot into
    // the work folder, and Ngspice copies the file where it is wanted.
    if (!touchstoneExport().isEmpty()) {
        QString why;
        const QString options = wrsnpOptions(&why);
        if (options.isEmpty())
            s += qucs_s::touchstone::refusal(QStringLiteral("%1: %2").arg(Name, why));
        else
            s += QStringLiteral("wrsnp %1 %2\n").arg(touchstoneWorkFile(), options);
    }
    return s;
}

QString SP_Sim::xyce_netlist()
{
    QString s = ".AC ";
    s += getSweepString();
    s += "\n.LIN format=touchstone sparcalc=1\n"; // enable s-param
    /*int ports_num = getSPortsNumber();
    s += ".PRINT ac format=std file=spice4qucs_sparam.prn ";
    for (int i = 0; i < ports_num; i++) {
        for (int j = 0; j < ports_num; j++) {
            s += QStringLiteral(" sdb(%1,%2) s(%1,%2) sp(%1,%2) y(%1,%2) z(%1,%2) ").arg(i+1).arg(j+1);
        }
    }
    s += "\n";*/
    return s;
}

QString SP_Sim::spice_netlist(spicecompat::SpiceDialect dialect /* = spicecompat::SPICEDefault */)
{
    if (dialect == spicecompat::SPICEXyce) {
        return xyce_netlist();
    } else {
        return ngspice_netlist();
    }
}
