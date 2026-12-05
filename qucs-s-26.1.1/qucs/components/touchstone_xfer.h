/*
 * touchstone_xfer.h - one element of a Touchstone file (.sNp) as an AC
 * transfer function: ngspice's XSPICE xfer code model with file=, which
 * reads the element (S21, say) at each frequency and makes its output
 * that times its input. AC only: a transient run passes the gain at DC.
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef TOUCHSTONE_XFER_H
#define TOUCHSTONE_XFER_H

#include "component.h"

class TouchstoneXfer : public Component
{
public:
    TouchstoneXfer();
    ~TouchstoneXfer() override = default;
    Component* newOne() override;
    static Element* info(QString&, char*&, bool getNewOne = false);

    QString getSubcircuitFile() override;

    /// What xfer is given for the file and the properties.
    struct Setup {
        int ports = 0;     ///< the file's port count
        int span = 0;      ///< numbers per frequency: 1 + 2 N^2
        int offset = 0;    ///< where the element's first number is (the frequency's is 0)
        bool ri = false;   ///< r_i: real and imaginary parts
        bool db = false;   ///< db: magnitude in dB and angle (neither: magnitude and angle)
    };

    /// The setup of the file and the properties, or empty with \a why when
    /// xfer would not read the file as it is, or a property is not a
    /// value it takes.
    bool setup(Setup* s, QString* why) const;

protected:
    QString netlist() override;
    QString spice_netlist(spicecompat::SpiceDialect dialect = spicecompat::SPICEDefault) override;
};

#endif
