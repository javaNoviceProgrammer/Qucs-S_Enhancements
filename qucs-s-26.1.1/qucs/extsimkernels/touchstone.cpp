/*
 * touchstone.cpp - Touchstone files for the ngspice blocks: the header,
 * the work folder's copy, the .control lines (touchstone.h).
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "touchstone.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QTextStream>

namespace qucs_s::touchstone {

namespace {

// Calls \a f with each word of \a line - split at white space by hand -
// until it returns false. A QRegularExpression made for each line took most
// of a file's reading: a 24 MB file read at 2.4 MB/s.
template <typename F>
void forEachWord(QStringView line, F&& f)
{
    // The blanks a regular expression's \s and sscanf take, ASCII alone: a
    // no-break space between two numbers joins them, as the module reads
    // them, into one that is no number.
    const auto blank = [](QChar c) { return c == u' ' || (c >= u'\t' && c <= u'\r'); };
    const qsizetype n = line.size();
    qsizetype i = 0;
    while (i < n) {
        while (i < n && blank(line.at(i))) ++i;
        qsizetype j = i;
        while (j < n && !blank(line.at(j))) ++j;
        if (j > i && !f(line.sliced(i, j - i))) return;
        i = j;
    }
}

// What a reading of a file found, kept by the file - its path, size, last
// change and the hash of its ends - and by what was asked. The schematic's
// check runs 400 ms after each edit and read the whole file again each time:
// a 24 MB file under a transfer function froze the window 10 s an edit.
struct Remembered {
    QMutex mutex;
    QHash<QString, QPair<qint64, qint64>> values;
};

Remembered& remembered()
{
    static Remembered r;
    return r;
}

QString fileKey(const QString& file, const char* what, qint64 arg)
{
    const QFileInfo info(file);
    QFile f(file);
    if (!info.isFile() || !f.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha1);
    constexpr qint64 kEnds = 65536;
    hash.addData(f.read(kEnds));
    if (f.size() > 2 * kEnds && f.seek(f.size() - kEnds)) hash.addData(f.read(kEnds));
    return QStringLiteral("%1|%2|%3|%4|%5|%6")
        .arg(info.absoluteFilePath())
        .arg(info.size())
        .arg(info.lastModified().toMSecsSinceEpoch())
        .arg(QString::fromLatin1(hash.result().toHex()), QLatin1String(what))
        .arg(arg);
}

// \a read's two numbers for \a file and \a what was asked, read once while
// the file stays as it is.
template <typename F>
QPair<qint64, qint64> once(const QString& file, const char* what, qint64 arg, F&& read)
{
    const QString key = fileKey(file, what, arg);
    Remembered& r = remembered();
    if (!key.isEmpty()) {
        QMutexLocker lock(&r.mutex);
        if (const auto it = r.values.constFind(key); it != r.values.cend()) return *it;
    }
    const QPair<qint64, qint64> v = read();
    if (!key.isEmpty()) {
        QMutexLocker lock(&r.mutex);
        if (r.values.size() >= 256) r.values.clear();
        r.values.insert(key, v);
    }
    return v;
}

const QString kMarker = QStringLiteral("* qucs-s touchstone: ");
const QString kRefusal = QStringLiteral("* qucs-s refused: ");
const QString kCopy = QStringLiteral("* qucs-s copy: ");

// A keyword line's name, lower case, inner blanks collapsed: "[Number  of
// Ports] 2" -> "number of ports", and the rest of the line after "]".
bool keyword(const QString& line, QString* name, QString* rest)
{
    const QString t = line.trimmed();
    if (!t.startsWith(QLatin1Char('['))) return false;
    const qsizetype close = t.indexOf(QLatin1Char(']'));
    if (close < 0) return false;
    *name = t.mid(1, close - 1).simplified().toLower();
    *rest = t.mid(close + 1).trimmed();
    return true;
}

} // namespace

int portsOfName(const QString& file)
{
    static const QRegularExpression rx(QStringLiteral("^[syz](\\d+)p$"), QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch m = rx.match(QFileInfo(file).suffix());
    if (!m.hasMatch()) return -1;
    bool ok = false;
    const int n = m.captured(1).toInt(&ok);
    return ok && n >= 1 && n <= MaxPorts ? n : -1;
}

Header readHeader(const QString& file)
{
    Header h;
    h.ports = portsOfName(file);
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return h;
    h.readable = true;
    // The specification's defaults, for a file with no option line.
    h.unit = QStringLiteral("ghz");
    h.parameter = QLatin1Char('s');
    h.format = QStringLiteral("ma");
    QTextStream in(&f);
    QString line;
    int namedPorts = -1;
    while (in.readLineInto(&line)) {
        const qsizetype bang = line.indexOf(QLatin1Char('!'));
        if (bang >= 0) line.truncate(bang);
        const QString t = line.trimmed();
        if (t.isEmpty()) continue;
        QString name, rest;
        if (keyword(t, &name, &rest)) {
            if (name == QLatin1String("version")) h.version = 2;
            else if (name == QLatin1String("number of ports")) {
                bool ok = false;
                const int n = rest.section(QLatin1Char(' '), 0, 0).toInt(&ok);
                if (ok && n >= 1 && n <= MaxPorts) namedPorts = n;
            } else if (name == QLatin1String("network data")) break;
            continue;
        }
        if (t.startsWith(QLatin1Char('#'))) {
            if (h.optionLine) continue;   // (the first counts, as for ngspice)
            h.optionLine = true;
            h.optionIndented = !line.startsWith(QLatin1Char('#'));
            const QStringList words = t.mid(1).toLower().split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
            for (qsizetype i = 0; i < words.size(); ++i) {
                const QString& w = words.at(i);
                if (w == QLatin1String("hz") || w == QLatin1String("khz") || w == QLatin1String("mhz") || w == QLatin1String("ghz"))
                    h.unit = w;
                else if (w == QLatin1String("s") || w == QLatin1String("y") || w == QLatin1String("z")
                         || w == QLatin1String("g") || w == QLatin1String("h"))
                    h.parameter = w.at(0);
                else if (w == QLatin1String("ri") || w == QLatin1String("ma") || w == QLatin1String("db"))
                    h.format = w;
                else if (w == QLatin1String("r") && i + 1 < words.size()) {
                    bool ok = false;
                    const double r = words.at(i + 1).toDouble(&ok);
                    if (ok && r > 0) h.reference = r;
                    ++i;
                }
            }
            continue;
        }
        if (h.version == 1) break;   // the first number of the network data
    }
    if (namedPorts > 0) h.ports = namedPorts;
    return h;
}

QString copyName(const QString& source, const QString& salt)
{
    const QFileInfo info(source);
    QCryptographicHash sha(QCryptographicHash::Sha1);
    QFile file(source);
    if (info.isFile() && file.open(QIODevice::ReadOnly)) {
        sha.addData(&file);
    } else {
        // (refused in any case: one name however the path is written)
        const QString where = info.canonicalFilePath().isEmpty() ? info.absoluteFilePath() : info.canonicalFilePath();
        sha.addData(QByteArrayLiteral("path\n") + where.toUtf8());
    }
    sha.addData(QByteArrayLiteral("\n") + salt.toUtf8());
    const QString hash = QString::fromLatin1(sha.result().toHex().left(12));
    QString suffix = info.suffix().toLower();
    static const QRegularExpression plain(QStringLiteral("^[a-z0-9]+$"));
    if (!plain.match(suffix).hasMatch()) suffix = QStringLiteral("ts");
    return QStringLiteral("touchstone/ts_%1.%2").arg(hash, suffix);
}

QString withSuffix(const QString& name, const QString& suffix)
{
    const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));
    const qsizetype slash = name.lastIndexOf(QLatin1Char('/'));
    return (dot > slash ? name.left(dot) : name) + QLatin1Char('.') + suffix;
}

QString marker(const QString& line, const QString& copy, const QString& source)
{
    return kMarker + copy + QStringLiteral(" | ") + line + QStringLiteral(" <- ") + QDir::toNativeSeparators(source) + QLatin1Char('\n');
}

QString marker(const QString& line)
{
    return kMarker + QStringLiteral("| ") + line + QLatin1Char('\n');
}

QString refusal(const QString& why)
{
    QString line = why;
    line.replace(QLatin1Char('\n'), QLatin1Char(' '));
    return kRefusal + line + QLatin1Char('\n');
}

QStringList refusals(const QString& netlist)
{
    QStringList out;
    for (const QString& line : netlist.split(QLatin1Char('\n')))
        if (line.startsWith(kRefusal)) out << line.mid(kRefusal.size()).trimmed();
    return out;
}

QString quoted(const QString& path)
{
    QString p = path;
    p.replace(QLatin1Char('\''), QStringLiteral("_"));
    return QLatin1Char('\'') + p + QLatin1Char('\'');
}

bool copyInto(const QString& source, const QString& copy, const QString& workdir, QString* why)
{
    const QString target = QDir(workdir).filePath(copy);
    QDir().mkpath(QFileInfo(target).absolutePath());
    // What an earlier run fitted from it goes too: a fit refused this time
    // must not leave the last one to be simulated.
    for (const QString& suffix : {QStringLiteral("nport"), QStringLiteral("va"), QStringLiteral("osdi")})
        QFile::remove(withSuffix(target, suffix));
    QFile::remove(target);
    if (!QFile::copy(source, target)) {
        if (why != nullptr) {
            const QFileInfo from(source);
            *why = !from.isFile() || !from.isReadable()
                       ? QStringLiteral("cannot read the Touchstone file %1").arg(QDir::toNativeSeparators(source))
                       : QStringLiteral("cannot copy the Touchstone file %1 to %2")
                             .arg(QDir::toNativeSeparators(source), QDir::toNativeSeparators(target));
        }
        return false;
    }
    QFile::setPermissions(target, QFile::permissions(target) | QFileDevice::WriteOwner | QFileDevice::ReadOwner);
    // Dated now, not with the source's time a copy may keep: pruneCopies()
    // goes by it, and must not take a copy a run has just made.
    QFile made(target);
    if (made.open(QIODevice::ReadWrite)) made.setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
    return true;
}

QString copyMarker(const QString& copy, const QString& source)
{
    return kCopy + copy + QStringLiteral(" <- ") + QDir::toNativeSeparators(source) + QLatin1Char('\n');
}

bool copyFiles(const QString& netlist, const QString& folder, QStringList* errors)
{
    bool all = true;
    QSet<QString> copied;
    for (const QString& raw : netlist.split(QLatin1Char('\n'))) {
        if (!raw.startsWith(kCopy)) continue;
        const QString body = raw.mid(kCopy.size());
        const qsizetype arrow = body.indexOf(QStringLiteral(" <- "));
        if (arrow < 0) continue;
        const QString copy = body.left(arrow).trimmed();
        if (copy.isEmpty() || copied.contains(copy)) continue;
        copied.insert(copy);
        QString why;
        if (!copyInto(QDir::fromNativeSeparators(body.mid(arrow + 4).trimmed()), copy, folder, &why)) {
            all = false;
            if (errors != nullptr) *errors << why;
        }
    }
    return all;
}

int pruneCopies(const QString& folder, const QString& netlist, qint64 ageSeconds)
{
    QSet<QString> kept;   // the copies' base names, ts_<hash>
    for (const QString& raw : netlist.split(QLatin1Char('\n'))) {
        if (!raw.startsWith(kCopy)) continue;
        const QString copy = raw.mid(kCopy.size()).section(QStringLiteral(" <- "), 0, 0).trimmed();
        kept.insert(QFileInfo(copy).completeBaseName());
    }
    const QDir dir(QDir(folder).filePath(QStringLiteral("touchstone")));
    const QDateTime before = QDateTime::currentDateTime().addSecs(-ageSeconds);
    int removed = 0;
    for (const QFileInfo& f : dir.entryInfoList({QStringLiteral("ts_*")}, QDir::Files)) {
        if (kept.contains(f.completeBaseName()) || f.lastModified() > before) continue;
        if (QFile::remove(f.absoluteFilePath())) ++removed;
    }
    return removed;
}

namespace {

// The numbers of a Touchstone 1 file's data, each line's leading numbers up
// to a comment or a word, and the line each is on. Every line counts but
// the option line, comments and keywords - as for rdsnp, which reads a
// file with no option line too.
struct DataNumbers {
    QList<double> numbers;
    QList<int> line;
};

DataNumbers dataNumbers(const QString& file)
{
    DataNumbers data;
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return data;
    QTextStream in(&f);
    QString text;
    int number = 0;
    while (in.readLineInto(&text)) {
        ++number;
        const QString t = text.section(QLatin1Char('!'), 0, 0).trimmed();
        if (t.isEmpty() || t.startsWith(QLatin1Char('#')) || t.startsWith(QLatin1Char('['))) continue;
        forEachWord(t, [&](QStringView word) {
            bool ok = false;
            const double v = word.toDouble(&ok);
            if (!ok) return false;
            data.numbers << v;
            data.line << number;
            return true;
        });
    }
    return data;
}

// Whether the first \a used numbers' frames of \a span follow the lines:
// in each frame, the numbers on its first line are the frequency and pairs
// (an odd count), those on any line after it pairs alone (an even count).
// A one-port's lines of 3 read as a two-port's frames of 9 rise (every
// third frequency), but a frame then holds lines with a frequency in them.
// Frequencies sharing a line, off Touchstone 1's layout, rdsnp still reads
// right (it counts numbers): a frame need not begin or end a line.
bool framesFollowLines(const DataNumbers& data, qsizetype span, qsizetype used)
{
    const QList<int>& line = data.line;
    for (qsizetype start = 0; start + span <= used; start += span) {
        const qsizetype end = start + span;
        bool first = true;
        for (qsizetype i = start; i < end;) {
            qsizetype j = i;
            while (j < end && line.at(j) == line.at(i)) ++j;
            if (((j - i) % 2 == 1) != first) return false;
            first = false;
            i = j;
        }
    }
    return true;
}

// The frames of rising frequencies \a numbers begin with, each 1 + 2 N^2
// numbers, and in \a used how many numbers they take.
int risingFrames(const QList<double>& numbers, int ports, qsizetype* used)
{
    const qsizetype span = 1 + 2 * qsizetype(ports) * ports;
    qsizetype i = 0;
    int frames = 0;
    while (i + span <= numbers.size()) {
        if (frames > 0 && numbers.at(i) <= numbers.at(i - span)) break;   // (rdsnp: the noise rows)
        ++frames;
        i += span;
    }
    *used = i;
    return frames;
}

} // namespace

static bool hasNoiseDataRead(const QString& file, int ports)
{
    const Header h = readHeader(file);
    if (!h.readable) return false;
    if (h.version == 2) {
        QFile f(file);
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return false;
        QTextStream in(&f);
        QString line;
        while (in.readLineInto(&line)) {
            QString name, rest;
            if (keyword(line.section(QLatin1Char('!'), 0, 0), &name, &rest) && name == QLatin1String("noise data")) return true;
        }
        return false;
    }
    const int n = h.ports > 0 ? h.ports : ports;
    if (n != 2) return false;   // (Touchstone 1 has noise data for two-ports alone)
    // A frequency at the one before or below it after the network frames
    // starts the noise rows.
    const QList<double> numbers = dataNumbers(file).numbers;
    qsizetype used = 0;
    risingFrames(numbers, 2, &used);
    return used > 0 && used < numbers.size();
}

static bool readsAsPortsRead(const QString& file, int ports)
{
    if (ports < 1 || ports > MaxPorts) return false;
    const DataNumbers data = dataNumbers(file);
    const QList<double>& numbers = data.numbers;
    qsizetype used = 0;
    if (risingFrames(numbers, ports, &used) < 1) return false;
    if (!framesFollowLines(data, 1 + 2 * qsizetype(ports) * ports, used)) return false;
    const qsizetype rest = numbers.size() - used;
    if (rest == 0) return true;
    return ports == 2 && rest % 5 == 0 && numbers.at(used) <= numbers.at(used - 9);
}

QString controlLines(const QString& netlist, QStringList* errors)
{
    QString out;
    QSet<QString> seen, copied;
    for (const QString& raw : netlist.split(QLatin1Char('\n'))) {
        if (!raw.startsWith(kMarker)) continue;
        const QString body = raw.mid(kMarker.size());
        const qsizetype bar = body.indexOf(QStringLiteral("| "));
        if (bar < 0) continue;
        const QString copy = body.left(bar).trimmed();
        QString line = body.mid(bar + 2);
        QString source;
        if (!copy.isEmpty()) {
            const qsizetype arrow = line.indexOf(QStringLiteral(" <- "));
            if (arrow < 0) continue;
            source = line.mid(arrow + 4).trimmed();
            line = line.left(arrow);
        }
        if (seen.contains(line)) continue;
        seen.insert(line);
        if (!copy.isEmpty() && !copied.contains(copy)) {
            copied.insert(copy);
            const QFileInfo file(QDir::fromNativeSeparators(source));
            if (!file.isFile() || !file.isReadable()) {
                const QString why = QStringLiteral("cannot read the Touchstone file %1").arg(QDir::toNativeSeparators(source));
                if (errors != nullptr) *errors << why;
                out += refusal(why);
                continue;
            }
            out += copyMarker(copy, source);
        }
        out += line + QLatin1Char('\n');
    }
    return out;
}

static int widestDataLineRead(const QString& file, int* line)
{
    if (line != nullptr) *line = 0;
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return 0;
    QTextStream in(&f);
    QString text;
    int number = 0, widest = 0;
    bool data = false;   // past the option line
    while (in.readLineInto(&text)) {
        ++number;
        const qsizetype bang = text.indexOf(QLatin1Char('!'));
        if (bang >= 0) text.truncate(bang);
        const QString t = text.trimmed();
        if (!data) {
            data = t.startsWith(QLatin1Char('#'));
            continue;
        }
        int count = 0;
        forEachWord(t, [&count](QStringView word) {
            bool ok = false;
            word.toDouble(&ok);
            if (ok) ++count;
            return ok;
        });
        if (count > widest) {
            widest = count;
            if (line != nullptr) *line = number;
        }
    }
    return widest;
}

static int blankLineInsideFrameRead(const QString& file, int span)
{
    QFile f(file);
    if (span < 1 || !f.open(QIODevice::ReadOnly | QIODevice::Text)) return 0;
    QTextStream in(&f);
    QString text;
    int number = 0;
    qint64 count = 0;
    double frequency = 0;   // the last frame's
    bool data = false;      // past the option line
    while (in.readLineInto(&text)) {
        ++number;
        if (!data) {
            data = text.section(QLatin1Char('!'), 0, 0).trimmed().startsWith(QLatin1Char('#'));
            continue;
        }
        if (text.trimmed().isEmpty()) {
            if (count % span != 0) return number;
            continue;
        }
        const qsizetype bang = text.indexOf(QLatin1Char('!'));
        if (bang >= 0) text.truncate(bang);
        bool rose = false;   // (a frequency at the last or below: the noise rows)
        forEachWord(text, [&](QStringView word) {
            bool ok = false;
            const double v = word.toDouble(&ok);
            if (!ok) return false;
            // A frame's frequency at the last one or below: the noise rows,
            // which xfer does not read - nothing after them counts.
            if (count % span == 0) {
                if (count > 0 && v <= frequency) {
                    rose = true;
                    return false;
                }
                frequency = v;
            }
            ++count;
            return true;
        });
        if (rose) return 0;
    }
    return 0;
}

static int fiveNumberLineRead(const QString& file)
{
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return 0;
    QTextStream in(&f);
    QString text;
    int number = 0;
    qint64 count = 0;
    double frequency = 0;   // the last frame's
    bool data = false;      // past the option line
    int five = 0;           // a five-number line at a frame's start, rows after it to be seen
    double noise = 0;       // the first number of the last row of five after it
    while (in.readLineInto(&text)) {
        ++number;
        if (!data) {
            data = text.section(QLatin1Char('!'), 0, 0).trimmed().startsWith(QLatin1Char('#'));
            continue;
        }
        const qsizetype bang = text.indexOf(QLatin1Char('!'));
        if (bang >= 0) text.truncate(bang);
        const qint64 before = count;
        int onLine = 0;
        double first = 0;
        bool rose = false;   // (a frequency at the last or below: the noise rows)
        forEachWord(text, [&](QStringView word) {
            bool ok = false;
            const double v = word.toDouble(&ok);
            if (!ok) return false;
            if (onLine == 0) first = v;
            // A frame's frequency at the last one or below: the noise rows,
            // where xfer is right to stop.
            if (five == 0 && count % 9 == 0) {
                if (count > 0 && v <= frequency) {
                    rose = true;
                    return false;
                }
                frequency = v;
            }
            ++count;
            ++onLine;
            return true;
        });
        if (rose) return 0;
        if (onLine == 0) continue;
        if (five > 0) {
            // After a five-number line at a frame's start: rows of five whose
            // frequencies rise (noise rows, if above the last frequency)
            // lose xfer nothing; anything else - a frame written five
            // numbers to every line among them - is network data it does
            // not read.
            if (onLine != 5 || first <= noise) return five;
            noise = first;
            continue;
        }
        if (onLine == 5) {
            if (before % 9 != 0) return number;   // inside a frame: its rest lost
            five = number;
            noise = first;
        }
    }
    return 0;
}

QString codeModelMarker()
{
    return QStringLiteral("* qucs-s codemodel: analog.cm\n");
}

QString analogCodeModel(const QString& ngspice)
{
    QStringList folders;
    const QString lib = qEnvironmentVariable("SPICE_LIB_DIR");
    if (!lib.isEmpty()) folders << lib + QStringLiteral("/codemodels");
    QString exe = ngspice.trimmed();
    if (!exe.isEmpty() && !QFileInfo(exe).isAbsolute() && !exe.contains(QLatin1Char('/')) && !exe.contains(QLatin1Char('\\')))
        exe = QStandardPaths::findExecutable(exe);
    if (!exe.isEmpty()) {
        QStringList bins{QFileInfo(exe).absolutePath()};
        const QString real = QFileInfo(exe).canonicalFilePath();   // (a link to it: where it is)
        if (!real.isEmpty() && QFileInfo(real).absolutePath() != bins.first()) bins << QFileInfo(real).absolutePath();
        for (const QString& bin : bins) folders << bin + QStringLiteral("/codemodels") << bin + QStringLiteral("/../lib/ngspice");
    }
    for (const QString& folder : folders) {
        const QFileInfo cm(QDir(folder).filePath(QStringLiteral("analog.cm")));
        if (cm.isFile()) return QDir::cleanPath(cm.absoluteFilePath());
    }
    return QString();
}

QString codeModelLine(const QString& ngspice)
{
    const QString cm = analogCodeModel(ngspice);
    return cm.isEmpty() ? QString() : QStringLiteral("codemodel %1").arg(quoted(cm));
}

QString spiceinitLines(const QString& netlist, const QString& ngspice)
{
    if (!netlist.contains(codeModelMarker())) return QString();
    const QString line = codeModelLine(ngspice);
    return line.isEmpty() ? QString() : line + QLatin1Char('\n');
}

// Each read once while its file stays as it is (once()).
bool hasNoiseData(const QString& file, int ports)
{
    return once(file, "noise", ports, [&] { return qMakePair(qint64(hasNoiseDataRead(file, ports)), qint64(0)); }).first != 0;
}

bool readsAsPorts(const QString& file, int ports)
{
    return once(file, "ports", ports, [&] { return qMakePair(qint64(readsAsPortsRead(file, ports)), qint64(0)); }).first != 0;
}

int widestDataLine(const QString& file, int* line)
{
    const QPair<qint64, qint64> v = once(file, "widest", 0, [&] {
        int at = 0;
        const int widest = widestDataLineRead(file, &at);
        return qMakePair(qint64(widest), qint64(at));
    });
    if (line != nullptr) *line = int(v.second);
    return int(v.first);
}

int blankLineInsideFrame(const QString& file, int span)
{
    return int(once(file, "blank", span, [&] { return qMakePair(qint64(blankLineInsideFrameRead(file, span)), qint64(0)); }).first);
}

int fiveNumberLine(const QString& file)
{
    return int(once(file, "five", 0, [&] { return qMakePair(qint64(fiveNumberLineRead(file)), qint64(0)); }).first);
}

} // namespace qucs_s::touchstone
