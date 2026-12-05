/*
 * touchstone.h - what the ngspice blocks that use a Touchstone file
 * (.sNp) need: the file's header read (version, port count, option
 * line), the copy of it in the simulation's work folder that ngspice
 * reads and writes beside, and the .control lines the blocks ask for.
 *
 * ngspice's pre_snp writes its fit (.nport, or .va and .osdi) beside the
 * file it reads, and rdsnp / wrsnp lower the case of a path written in a
 * .control line. A block therefore names a copy of its file, in the
 * folder ngspice runs in, under a name in lower case: the user's folder
 * is never written to, a read-only one (an installed example) works, and
 * no path loses its case.
 *
 * The blocks write a marker comment into the netlist for each line the
 * .control block must run; Ngspice::createNetlist() lifts them out of the
 * whole netlist, subcircuits included (controlLines()), copies the files
 * and writes the lines. A marker is a comment, so ngspice ignores it
 * where it stays. What a block cannot give ngspice it says in a refusal()
 * comment, and the run is refused with its reason.
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_TOUCHSTONE_H
#define QUCS_TOUCHSTONE_H

#include <QString>
#include <QStringList>

namespace qucs_s::touchstone {

/// The most ports ngspice's Touchstone readers take.
constexpr int MaxPorts = 512;

/// What a Touchstone file's header says.
struct Header {
    bool readable = false;   ///< the file could be opened
    int version = 1;         ///< 1, or 2 with a [Version] keyword
    int ports = -1;          ///< [Number of Ports], else the name's .sNp, else -1
    bool optionLine = false; ///< a # line was found
    QString unit;            ///< hz, khz, mhz or ghz (lower case; ghz without an option line)
    QChar parameter;         ///< s, y or z (lower case)
    QString format;          ///< ri, ma or db (lower case)
    double reference = 50;   ///< the option line's R
};

/// The port count a file name gives: N of .sNp, .yNp or .zNp (any case),
/// -1 for any other name or a count out of 1 .. MaxPorts.
int portsOfName(const QString& file);

/// The header of \a file (its lines up to the network data).
Header readHeader(const QString& file);

/// The name, relative to the work folder, of the copy of \a source that
/// ngspice reads: touchstone/ts_<hash>.<suffix>, all in lower case, the
/// hash of the file's real path and \a salt (what else makes two
/// copies different: the fit's options).
QString copyName(const QString& source, const QString& salt = QString());

/// \a name (a copyName()) with its suffix replaced by \a suffix.
QString withSuffix(const QString& name, const QString& suffix);

/// The marker a block writes for a .control line that reads the copy
/// \a copy of \a source: "* qucs-s touchstone: <line> <- <source>".
QString marker(const QString& line, const QString& copy, const QString& source);

/// The marker of a .control line that reads no file.
QString marker(const QString& line);

/// Copies \a source to \a copy (a copyName()) in \a workdir, what an
/// earlier run fitted from it (.nport, .va, .osdi) removed; false with
/// \a why when it cannot be read or written there.
bool copyInto(const QString& source, const QString& copy, const QString& workdir, QString* why = nullptr);

/// Whether \a file has noise parameters after its network data: a
/// Touchstone 2 [Noise Data] block, or the rows of a Touchstone 1 two-port
/// file whose frequency falls back below the last network frequency.
bool hasNoiseData(const QString& file);

/// The .control lines of the markers of \a netlist, each once and in the
/// order met, the files they read copied into \a workdir. A file that
/// cannot be copied becomes a refusal() comment, in \a errors too.
QString controlLines(const QString& netlist, const QString& workdir, QStringList* errors = nullptr);

/// The comment a block writes into the netlist instead of what it cannot
/// give ngspice (a file xfer would read wrong, an option pre_snp does not
/// take): "* qucs-s refused: <why>". Ngspice::slotSimulate() does not run
/// a netlist that has one, and says why; ngspice itself, given the
/// netlist, stops at what the block left out.
QString refusal(const QString& why);

/// The reasons of the refusal() comments of \a netlist, in order.
QStringList refusals(const QString& netlist);

/// \a path as a single-quoted ngspice word.
QString quoted(const QString& path);

/// The most numbers a data line of \a file holds (counted as a C reader
/// scans them: the leading numbers, up to a comment or a word), and in
/// \a line that line's number; 0 for a file that cannot be read.
int widestDataLine(const QString& file, int* line = nullptr);

/// The marker a block writes when it needs XSPICE's analog code models
/// (analog.cm: xfer) loaded before the circuit is read.
QString codeModelMarker();

/// Where analog.cm is for the ngspice \a ngspice (a path, or a name on
/// PATH): $SPICE_LIB_DIR/codemodels, codemodels beside the executable (as
/// a build that is not installed keeps them), ../lib/ngspice from it (an
/// installed one); empty when none of them holds it.
QString analogCodeModel(const QString& ngspice);

/// The .spiceinit lines \a netlist asks for: a codemodel line for
/// analog.cm when a block wrote codeModelMarker() and the library is found
/// (ngspice reads .spiceinit before the circuit; one that loaded it from
/// its own spinit already takes the second load in silence).
QString spiceinitLines(const QString& netlist, const QString& ngspice);

} // namespace qucs_s::touchstone

#endif
