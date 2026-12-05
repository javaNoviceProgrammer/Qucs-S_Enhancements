/*
 * touchstone_data.cpp - a Touchstone file read into the dataset
 * (touchstone_data.h).
 *
 * The block of a two-port file with noise data, stability asked for:
 *
 *   * qucs-s copy: touchstone/ts_<hash>.s2p <- <file>
 *   destroy all
 *   rdsnp 'touchstone/ts_<hash>.s2p'
 *   set qucs_net = $curplot
 *   rfstab
 *   set qucs_stab = $curplot
 *   setplot $qucs_net
 *   let k = {$qucs_stab}.k               (magdelta, mu, mu_src, gmax, msg, stable)
 *   unlet rbase
 *   unlet zref
 *   write spice4qucs.ts1.plot
 *   setplot sp2
 *   write spice4qucs.ts1_noise.plot
 *   destroy all
 *
 * rdsnp makes a plot of the network data and, for a noise block, a second
 * one (its frequencies are its own): with every plot destroyed first, they
 * are sp1 and sp2. rfstab makes a plot of its own, whose vectors are
 * copied into the network's, so that one plot - one frequency - holds
 * them all. The file is a copy in the work folder, made when the run
 * starts (touchstone::copyFiles()): a path in a .control line loses its
 * case.
 *
 * rdsnp is given a port count only when the file does not say it (a
 * Touchstone 1 file whose name is not .sNp), and only one its numbers
 * read as (touchstone::readsAsPorts()): one that is not the file's rdsnp
 * reads without a word - the first frequency, the rest as noise data, or
 * every third frequency of a one-port read as a two-port.
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "touchstone_data.h"

#include "extsimkernels/spicecompat.h"
#include "extsimkernels/touchstone.h"
#include "main.h"
#include "misc.h"

#include <QDir>
#include <QFileInfo>

TouchstoneData::TouchstoneData()
{
    isSimulation = true;
    Description = QObject::tr("Touchstone data");
    initSymbol(Description);
    Simulator = spicecompat::simNgspice;
    Model = ".SNP";
    Name = "TS";
    SpiceModel = ".SNP";

    Props.append(new Property("File", "test.s2p", true,
                              QObject::tr("Touchstone file (S, Y or Z; version 1 or 2), relative to the schematic")));
    Props.append(new Property("Ports", "", false,
                              QObject::tr("number of ports of a Touchstone 1 file whose name does not say (.sNp); "
                                          "empty: the name's")));
    Props.append(new Property("Stability", "no", false,
                              QObject::tr("add a two-port's stability factors (ngspice's rfstab): k, mu, mu_src, "
                                          "magdelta, gmax, msg, stable") +
                                  " [no, yes]"));
}

Component* TouchstoneData::newOne()
{
    auto* p = new TouchstoneData();
    for (qsizetype i = 0; i < Props.size() && i < p->Props.size(); ++i) p->Props.at(i)->Value = Props.at(i)->Value;
    return p;
}

Element* TouchstoneData::info(QString& Name, char*& BitmapFile, bool getNewOne)
{
    Name = QObject::tr("Touchstone data (ngspice)");
    BitmapFile = (char*) "sparameter";
    if (getNewOne) return new TouchstoneData();
    return nullptr;
}

QString TouchstoneData::getSubcircuitFile()
{
    return misc::properAbsFileName(Props.at(0)->Value, containingSchematic);
}

bool TouchstoneData::reading(Reading* r, QString* why) const
{
    namespace ts = qucs_s::touchstone;
    const auto fail = [why](const QString& text) {
        if (why != nullptr) *why = text;
        return false;
    };
    const QString named = Props.at(0)->Value.trimmed();
    if (named.isEmpty()) return fail(QObject::tr("no Touchstone file is given"));
    r->file = misc::properAbsFileName(named, containingSchematic);
    const ts::Header h = ts::readHeader(r->file);
    if (!h.readable) return fail(QObject::tr("cannot read the Touchstone file %1").arg(named));

    r->ports = h.ports;
    r->portsGiven = 0;
    if (r->ports < 1) {
        // Touchstone 1 named otherwise: rdsnp must be told.
        bool ok = false;
        const int n = Props.at(1)->Value.trimmed().toInt(&ok);
        if (!ok || n < 1 || n > ts::MaxPorts)
            return fail(QObject::tr("Ports is \"%1\": the name of %2 does not give its port count (.sNp), so Ports "
                                    "must, from 1 to %3")
                            .arg(Props.at(1)->Value, named)
                            .arg(ts::MaxPorts));
        // (A count that is not the file's rdsnp reads without a word.)
        if (!ts::readsAsPorts(r->file, n))
            return fail(QObject::tr("Ports is \"%1\": the numbers of %2 do not read as a %1-port file's - frames of "
                                    "1 + 2 N^2 with rising frequencies and no line inside one starting with a "
                                    "frequency, a two-port's noise rows after them - so rdsnp would read it wrong: "
                                    "give the file's port count")
                            .arg(n)
                            .arg(named));
        r->ports = r->portsGiven = n;
    }
    const QString stability = Props.at(2)->Value.trimmed().toLower();
    if (stability != QLatin1String("yes") && stability != QLatin1String("no"))
        return fail(QObject::tr("Stability is \"%1\": yes or no").arg(Props.at(2)->Value));
    r->stability = stability == QLatin1String("yes");
    if (r->stability && r->ports != 2)
        return fail(QObject::tr("%1 has %2 ports: the stability factors (rfstab) are a two-port's").arg(named).arg(r->ports));
    r->noise = ts::hasNoiseData(r->file, r->ports);
    return true;
}

QString TouchstoneData::controlBlock(const QString& name, QStringList* outputs, QString* noiseOutput) const
{
    namespace ts = qucs_s::touchstone;
    Reading r;
    QString why;
    if (!reading(&r, &why)) return ts::refusal(QStringLiteral("%1: %2").arg(Name, why));
    const QString copy = ts::copyName(r.file);

    QString s = ts::copyMarker(copy, r.file) + QStringLiteral("destroy all\nrdsnp %1%2\n").arg(ts::quoted(copy), r.portsGiven > 0 ? QStringLiteral(" %1").arg(r.portsGiven) : QString());
    if (r.stability) {
        s += QStringLiteral("set qucs_net = $curplot\nrfstab\nset qucs_stab = $curplot\nsetplot $qucs_net\n");
        for (const char* v : {"k", "magdelta", "mu", "mu_src", "gmax", "msg", "stable"})
            s += QStringLiteral("let %1 = {$qucs_stab}.%1\n").arg(QLatin1String(v));
    }
    // rbase (one value) and zref (a port's each) are no frequency's: in the
    // plot written they would read as the first point's, then zeros.
    const QString out = QStringLiteral("spice4qucs.%1.plot").arg(name);
    s += QStringLiteral("unlet rbase\nunlet zref\nwrite %1\n").arg(out);
    *outputs << out;
    if (r.noise) {
        // (every plot destroyed before rdsnp: its network plot is sp1, the noise data's sp2)
        const QString noise = QStringLiteral("spice4qucs.%1_noise.plot").arg(name);
        s += QStringLiteral("setplot sp2\nwrite %1\n").arg(noise);
        *outputs << noise;
        if (noiseOutput != nullptr) *noiseOutput = name + QStringLiteral("_noise");
    }
    return s;
}

QString TouchstoneData::sweptBy(const QString& sweep, const QString& block)
{
    return QObject::tr("%1 sweeps %2, the Touchstone data: a file read does not change with a parameter - sweep the "
                       "S-parameter simulation, or read the file once")
        .arg(sweep, block);
}

QString TouchstoneData::netlist()
{
    return QString();   // ngspice only
}

QString TouchstoneData::spice_netlist(spicecompat::SpiceDialect)
{
    return QString();   // its lines are the .control block's (controlBlock())
}
