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
 * whole netlist, subcircuits included (controlLines()), and writes the
 * lines, each copy they read named in a copyMarker() comment. Writing a
 * netlist touches no folder: the run copies the files into the work
 * folder (copyFiles(), Ngspice::slotSimulate()), and a netlist saved
 * elsewhere gets them beside it. A marker is a comment, so ngspice
 * ignores it where it stays. What a block cannot give ngspice it says in
 * a refusal() comment, and the run is refused with its reason.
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
    bool optionIndented = false; ///< the first # line starts after blanks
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
/// hash of the file's content and \a salt (what else makes two copies
/// different: the fit's options). A file edited is another copy, never
/// one fitted before; two files alike, with the same options, are one
/// (of a file that cannot be read: the hash of its path).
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
/// \a why ("cannot read the Touchstone file ...", "cannot copy ... to
/// ...") when it cannot be read or written there.
bool copyInto(const QString& source, const QString& copy, const QString& workdir, QString* why = nullptr);

/// The comment that names a copy the netlist reads and its source:
/// "* qucs-s copy: <copy> <- <source>" (copyFiles() makes them).
QString copyMarker(const QString& copy, const QString& source);

/// Copies each file a copyMarker() of \a netlist names into \a folder
/// (copyInto()), each once; false, with what failed in \a errors, when
/// one could not be.
bool copyFiles(const QString& netlist, const QString& folder, QStringList* errors = nullptr);

/// Removes from \a folder's touchstone/ the copies and fits (ts_<hash>.*)
/// \a netlist does not read that have not changed for \a ageSeconds - an
/// edited file's old copies, which would pile up there; the recent ones
/// may be another schematic's, in a run going on in the same folder.
/// The number of files removed.
int pruneCopies(const QString& folder, const QString& netlist, qint64 ageSeconds = 24 * 3600);

/// Whether \a file has noise parameters after its network data: a
/// Touchstone 2 [Noise Data] block, or the rows of a Touchstone 1 two-port
/// file whose frequency falls back to the last network frequency or
/// below, as rdsnp reads them. \a ports: the port count of a Touchstone 1
/// file whose name does not say it (-1: the header's).
bool hasNoiseData(const QString& file, int ports = -1);

/// Whether the data of the Touchstone 1 file \a file reads as a \a ports
/// port file: its numbers split into frames of 1 + 2 N^2 whose frequencies
/// rise, no line inside a frame starting with a frequency - the frequency
/// and pairs on its first line, pairs alone on the others -, the rest (a
/// two-port's) noise rows of 5 numbers starting at the last frequency or
/// below. A count that is
/// not the file's is read by rdsnp without a word: as a frequency or two
/// and noise data, or as every third frequency.
bool readsAsPorts(const QString& file, int ports);

/// The .control lines of the markers of \a netlist, each once and in the
/// order met, a copyMarker() before the first that reads each copy. A
/// file that cannot be read becomes a refusal() comment, in \a errors
/// too. Nothing is copied.
QString controlLines(const QString& netlist, QStringList* errors = nullptr);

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

/// The number of the first blank line of \a file that falls inside one
/// frequency's rows - after a count of data numbers that is not a
/// multiple of \a span (1 + 2 N^2) - or 0 when there is none. The
/// network data alone: a two-port's noise rows (a frequency at the last
/// one or below), which xfer does not read, end the search.
int blankLineInsideFrame(const QString& file, int span);

/// The number of the first line of the two-port Touchstone 1 file \a file
/// that holds five numbers where xfer loses network data by it, or 0 when
/// there is none. ngspice's xfer takes a two-port's line of five numbers
/// for its first noise row and reads no further: a frame written five and
/// four numbers to a line, or four and five, or five to every line, ends
/// the table there. Lines of five from a frame's start to the end whose
/// frequencies rise - noise rows, even ones above the last frequency -
/// lose nothing.
int fiveNumberLine(const QString& file);

/// The marker a block writes when it needs XSPICE's analog code models
/// (analog.cm: xfer) loaded before the circuit is read.
QString codeModelMarker();

/// Where analog.cm is for the ngspice \a ngspice (a path, or a name on
/// PATH): $SPICE_LIB_DIR/codemodels, codemodels beside the executable (as
/// a build that is not installed keeps them), ../lib/ngspice from it (an
/// installed one); empty when none of them holds it.
QString analogCodeModel(const QString& ngspice);

/// The line Qucs-S writes into the work folder's .spiceinit to load
/// analog.cm (analogCodeModel()): "codemodel '<path>'", empty when there
/// is none. Its own line, which the check of commands leaves out.
QString codeModelLine(const QString& ngspice);

/// The .spiceinit lines \a netlist asks for: a codemodel line for
/// analog.cm when a block wrote codeModelMarker() and the library is found
/// (ngspice reads .spiceinit before the circuit; one that loaded it from
/// its own spinit already takes the second load in silence).
QString spiceinitLines(const QString& netlist, const QString& ngspice);

} // namespace qucs_s::touchstone

#endif
