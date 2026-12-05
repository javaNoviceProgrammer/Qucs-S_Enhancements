/*
 * touchstone_data.h - a Touchstone file (.sNp) read into the dataset, as
 * a simulation of its own: ngspice's rdsnp reads it (S, Y or Z, version
 * 1 or 2) into a plot, and rfstab adds the two-port stability factors;
 * the S-parameter simulation's names (S_i_j, Y_i_j, Z_i_j; NFmin, SOpt,
 * Rn) let a diagram show a file beside a simulation.
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef TOUCHSTONE_DATA_H
#define TOUCHSTONE_DATA_H

#include "simulation.h"

class TouchstoneData : public qucs::component::SimulationComponent
{
public:
    TouchstoneData();
    ~TouchstoneData() override = default;
    Component* newOne() override;
    static Element* info(QString&, char*&, bool getNewOne = false);

    QString getSubcircuitFile() override;

    /// What the block reads: the file, the count given to rdsnp (0: the
    /// file says), whether it has noise data; false with \a why when
    /// rdsnp cannot be given it as it is.
    struct Reading {
        QString file;        ///< the Touchstone file, absolute
        int ports = 0;       ///< its port count
        int portsGiven = 0;  ///< the count rdsnp is given (0: from the name or [Number of Ports])
        bool noise = false;  ///< a noise-parameter block follows the network data
        bool stability = false;
    };
    bool reading(Reading* r, QString* why) const;

    /// The .control lines of the block, \a name its simulation's name: the
    /// copy of its file it reads (touchstone::copyMarker()), rdsnp,
    /// rfstab, the plots written; the files written in \a outputs, the one
    /// whose frequencies are the noise data's in \a noiseOutput. A refusal
    /// (touchstone::refusal()) when reading() is false.
    QString controlBlock(const QString& name, QStringList* outputs, QString* noiseOutput) const;

    QString netlist() override;

    /// Why the parameter sweep \a sweep cannot run the block \a block: a
    /// file read does not change with a parameter.
    static QString sweptBy(const QString& sweep, const QString& block);

protected:
    QString spice_netlist(spicecompat::SpiceDialect dialect = spicecompat::SPICEDefault) override;
};

#endif
