/*
 * touchstone_nport.h - a Touchstone file (.sNp) as an n-port device of
 * ngspice: pre_snp fits it to a rational model, which the native nport
 * device (pre_snp -native) or a compiled Verilog-A module (pre_snp -osdi)
 * simulates in op, dc, ac, transient, noise, pole-zero and S-parameter
 * analyses.
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef TOUCHSTONE_NPORT_H
#define TOUCHSTONE_NPORT_H

#include "component.h"

class TouchstoneNport : public MultiViewComponent
{
public:
    TouchstoneNport();
    ~TouchstoneNport() override = default;
    Component* newOne() override;
    static Element* info(QString&, char*&, bool getNewOne = false);

    QString getSubcircuitFile() override;

    /// The pre_snp options of the properties ("-native -maxerr 0.2"), or
    /// empty with \a why when one of them is not a value ngspice takes.
    QString preSnpOptions(QString* why = nullptr) const;

    /// The port count the file gives ([Number of Ports], else its .sNp
    /// name), -1 when it gives none or cannot be read.
    int portsOfFile() const;

    /// Sets Ports to the file's count, for a file just picked (the
    /// component dialog, a tool setting File): true when it gives one.
    /// The symbol follows Ports alone, so a file that is missing or has
    /// changed when the schematic loads moves no pin.
    bool takePortsFromFile();

    /// Why the file and the symbol disagree ("<file> has 3 ports, the
    /// symbol 2: ..."), empty when they do not.
    QString portMismatch() const;

protected:
    QString netlist() override;
    QString spice_netlist(spicecompat::SpiceDialect dialect = spicecompat::SPICEDefault) override;
    void createSymbol() override;
};

#endif
