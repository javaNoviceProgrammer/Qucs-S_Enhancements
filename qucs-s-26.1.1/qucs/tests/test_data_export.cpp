/*
 * test_data_export.cpp - a dataset's variables written for other programs
 * (dataexport.h), and the Export tab of a diagram's dialog
 *
 * This file is part of Qucs-S.
 */
#include <QtTest>
#include <QTemporaryDir>

#include "config.h"
#include "dataexport.h"
#include "dataimport.h"
#include "dataset.h"
#include "spreadsheet.h"
#include "zipfile.h"
#include "diagrams/dataexportpanel.h"
#include "diagrams/dataimportpanel.h"
#include "diagrams/diagramdialog.h"
#include "diagrams/graph.h"
#include "diagrams/rectdiagram.h"
#include "diagrams/smithdiagram.h"
#include "diagrams/tabdiagram.h"
#include "extsimkernels/spicecompat.h"
#include "isolated_settings.h"
#include "main.h"
#include "schematic.h"

#include <QComboBox>
#include <QFontMetricsF>
#include <QLabel>
#include <QLocale>
#include <QProgressDialog>
#include <QPushButton>
#include <QTableWidget>
#include <QTabWidget>
#include <QTimer>

#include <cmath>
#include <cstring>
#include <tuple>

namespace de = qucs_s::dataexport;
namespace ds = qucs_s::dataset;
namespace di = qucs_s::dataimport;

namespace {

// A transient's two variables (one complex) over time, an AC analysis's
// over frequency, one swept over time and R1, two operating point values,
// one whose values do not fill what it is over, one with a missing value.
const char* const kDataset =
    "<Qucs Dataset " PACKAGE_VERSION ">\n"
    "<indep time 3>\n  0\n  1e-3\n  2e-3\n</indep>\n"
    "<dep tran.v(out) time>\n  0\n  0.5\n  1\n</dep>\n"
    "<dep i(V1) time>\n  1+j2\n  3-j4\n  0+j0\n</dep>\n"
    "<indep frequency 2>\n  1000\n  1e6\n</indep>\n"
    "<dep ac.v(out) frequency>\n  1+j1\n  0-j0.5\n</dep>\n"
    "<indep R1 2>\n  1000\n  2000\n</indep>\n"
    "<dep sw time R1>\n  1\n  2\n  3\n  4\n  5\n  6\n</dep>\n"
    "<indep v(op) 1>\n  2.5\n</indep>\n"
    "<indep i(op) 1>\n  -0.001\n</indep>\n"
    "<dep bad time>\n  1\n  2\n</dep>\n"
    "<dep nanvar time>\n  1\n  x\n  3\n</dep>\n";

// The values of an .npy: its header's descr and shape, and the doubles.
bool readNpy(const QByteArray& npy, QString* descr, QString* shape, QVector<double>* values)
{
    if (!npy.startsWith(QByteArray("\x93NUMPY\x01\x00", 8))) return false;
    const int length = quint8(npy.at(8)) | (quint8(npy.at(9)) << 8);
    if ((10 + length) % 64 != 0) return false;
    const QString header = QString::fromLatin1(npy.mid(10, length));
    static const QRegularExpression d(QStringLiteral("'descr': '([^']*)'")), s(QStringLiteral("'shape': \\(([^)]*)\\)"));
    *descr = d.match(header).captured(1);
    *shape = s.match(header).captured(1);
    values->clear();
    for (qsizetype at = 10 + length; at + 8 <= npy.size(); at += 8) {
        double v;
        std::memcpy(&v, npy.constData() + at, 8);
        values->append(v);
    }
    return header.endsWith('\n');
}

// A number as the exporter writes it (as short as it reads back).
QString shortest(double v)
{
    if (std::isnan(v)) return QStringLiteral("NaN");
    if (std::isinf(v)) return v > 0 ? QStringLiteral("inf") : QStringLiteral("-inf");
    return QString::number(v, 'g', QLocale::FloatingPointShortest);
}

} // namespace

class TestDataExport : public QObject
{
    Q_OBJECT

    QTemporaryDir dir;
    ds::Dataset data;

    QString write(const QString& name, const QByteArray& bytes)
    {
        const QString path = dir.filePath(name);
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile f(path);
        if (f.open(QIODevice::WriteOnly)) f.write(bytes);
        return path;
    }
    QByteArray encoded(const QStringList& chosen, de::Format format, ds::Form form = ds::Form::RealImaginary, QString* error = nullptr,
                       de::Written* written = nullptr)
    {
        QByteArray bytes;
        QString why;
        const bool ok = de::encode(data, chosen, {format, form}, &bytes, written, &why);
        if (error != nullptr) *error = why;
        return ok ? bytes : QByteArray();
    }

private slots:
    void initTestCase()
    {
        QVERIFY(dir.isValid());
        useIsolatedSettings(dir.filePath("settings"));
        QVERIFY(data.read(write("run.dat.ngspice", kDataset)));
    }

    // The variables chosen in tables: one for each sweep; an independent
    // one in a table over it, else its own; the operating point's values
    // a row; what does not fit left out, and said.
    void tablesByTheirSweep()
    {
        QStringList notes;
        QList<de::Table> t = de::tablesOf(data, {"tran.v(out)", "ac.v(out)", "i(V1)"}, &notes);
        QCOMPARE(t.size(), 2);
        QCOMPARE(t.at(0).independents, QStringList{"time"});
        QCOMPARE(t.at(0).dependents, (QStringList{"tran.v(out)", "i(V1)"}));
        QCOMPARE(t.at(0).rows, 3);
        QCOMPARE(t.at(1).name(), QStringLiteral("frequency"));
        QVERIFY(notes.isEmpty());
        t = de::tablesOf(data, {"time"});
        QVERIFY(t.size() == 1 && t.first().independents == QStringList{"time"} && t.first().dependents.isEmpty());
        QCOMPARE(de::tablesOf(data, {"time", "tran.v(out)"}).size(), 1);
        t = de::tablesOf(data, {"sw", "time", "R1"});
        QVERIFY(t.size() == 1 && t.first().independents == (QStringList{"time", "R1"}) && t.first().rows == 6);
        t = de::tablesOf(data, {"v(op)", "i(op)"});
        QVERIFY(t.size() == 1 && t.first().independents.isEmpty() && t.first().rows == 1);
        QCOMPARE(t.first().name(), QStringLiteral("operating point"));
        notes.clear();
        QVERIFY(de::tablesOf(data, {"bad", "nothere"}, &notes).isEmpty());
        QCOMPARE(notes, (QStringList{"bad: 2 values, where what it is over makes 3 - left out.", "nothere: not in the dataset."}));
    }

    // CSV: a row of names, then the numbers as short as they read back;
    // a complex variable's two columns in each form; a sweep's rows with
    // the independent values going round; the operating point a row.
    void csvAndItsForms()
    {
        QCOMPARE(QString::fromUtf8(encoded({"tran.v(out)", "i(V1)"}, de::Format::Csv)),
                 QStringLiteral("time,tran.v(out),real(i(V1)),imag(i(V1))\n0,0,1,2\n0.001,0.5,3,-4\n0.002,1,0,0\n"));
        QCOMPARE(QString::fromUtf8(encoded({"sw"}, de::Format::Csv)),
                 QStringLiteral("time,R1,sw\n0,1000,1\n0.001,1000,2\n0.002,1000,3\n0,2000,4\n0.001,2000,5\n0.002,2000,6\n"));
        QCOMPARE(QString::fromUtf8(encoded({"v(op)", "i(op)"}, de::Format::Csv)), QStringLiteral("v(op),i(op)\n2.5,-0.001\n"));
        QCOMPARE(QString::fromUtf8(encoded({"tran.v(out)"}, de::Format::Tsv)), QStringLiteral("time\ttran.v(out)\n0\t0\n0.001\t0.5\n0.002\t1\n"));
        // Magnitude and phase, dB and phase.
        const auto rows = [this](ds::Form form) {
            QList<QStringList> out;
            for (const QString& line : QString::fromUtf8(encoded({"i(V1)"}, de::Format::Csv, form)).split('\n', Qt::SkipEmptyParts))
                out << line.split(',');
            return out;
        };
        QList<QStringList> r = rows(ds::Form::MagnitudePhase);
        QCOMPARE(r.at(0), (QStringList{"time", "mag(i(V1))", "phase(i(V1))"}));
        QCOMPARE(r.at(1).at(1).toDouble(), std::sqrt(5.0));
        QCOMPARE(r.at(2).at(1).toDouble(), 5.0);
        QVERIFY(std::abs(r.at(1).at(2).toDouble() - 63.43494882292201) < 1e-12);
        QVERIFY(std::abs(r.at(2).at(2).toDouble() + 53.13010235415598) < 1e-12);
        r = rows(ds::Form::DbPhase);
        QCOMPARE(r.at(0).at(1), QStringLiteral("dB(i(V1))"));
        QVERIFY(std::abs(r.at(2).at(1).toDouble() - 20 * std::log10(5.0)) < 1e-12);
        QCOMPARE(r.at(3).at(1), QStringLiteral("-inf"));   // (0: no dB)
        // A missing value is NaN.
        QVERIFY(QString::fromUtf8(encoded({"nanvar"}, de::Format::Csv)).contains("\n0.001,NaN\n"));
        // Read back by the importer: the same numbers.
        const QString csv = write("back.csv", encoded({"tran.v(out)", "i(V1)"}, de::Format::Csv));
        di::Data back;
        QString error;
        QVERIFY2(di::read(csv, {}, &back, &error), qPrintable(error));
        QCOMPARE(back.x, QStringLiteral("time"));
        QStringList names;
        for (const ds::Variable& v : back.variables) names << v.name;
        QCOMPARE(names, (QStringList{"time", "tran.v(out)", "real(i(V1))", "imag(i(V1))"}));
        QCOMPARE(back.variables.at(3).re, (QVector<double>{2, -4, 0}));
        QCOMPARE(back.variables.at(0).re, data.find("time")->re);
    }

    // One table for CSV, TSV and text: variables of two sweeps refused,
    // saying where they go; nothing chosen, nothing written.
    void oneTableFormatsTakeOneSweep()
    {
        for (de::Format f : {de::Format::Csv, de::Format::Tsv, de::Format::Text}) {
            QString error;
            QVERIFY(encoded({"tran.v(out)", "ac.v(out)"}, f, ds::Form::RealImaginary, &error).isEmpty());
            QVERIFY2(error.contains("holds one table, and these are over time; frequency") && error.contains("an Excel workbook"),
                     qPrintable(error));
        }
        QString error;
        QVERIFY(encoded({}, de::Format::Xlsx, ds::Form::RealImaginary, &error).isEmpty());
        QCOMPARE(error, QStringLiteral("Choose the variables to export."));
        QVERIFY(encoded({"nothere"}, de::Format::Npz, ds::Form::RealImaginary, &error).isEmpty());
        QCOMPARE(error, QStringLiteral("nothere: not in the dataset."));
    }

    // An Excel sheet has 1,048,576 rows, the names in one: a sweep of as
    // many points is refused for a workbook, and said where it goes.
    void excelsRows()
    {
        QByteArray big = "<Qucs Dataset " PACKAGE_VERSION ">\n<indep time 1048576>\n";
        big.reserve(16 << 20);
        for (int i = 0; i < 1048576; ++i) big += QByteArray::number(i) + '\n';
        big += "</indep>\n<dep y time>\n";
        for (int i = 0; i < 1048576; ++i) big += "1\n";
        big += "</dep>\n";
        ds::Dataset huge;
        QVERIFY(huge.read(write("huge.dat", big)));
        QByteArray bytes;
        QString error;
        QVERIFY(!de::encode(huge, {"y"}, {de::Format::Xlsx}, &bytes, nullptr, &error));
        QCOMPARE(error, QStringLiteral("An Excel sheet takes 1048576 rows and 16384 columns; time has 1048577 rows and 2 columns. "
                                       "CSV or NumPy take it."));
        QVERIFY(de::encode(huge, {"y"}, {de::Format::Npz}, &bytes, nullptr, &error));
    }

    // Text in columns: its names in a comment, the columns lined up; the
    // importer reads it back.
    void textInColumns()
    {
        const QString text = QString::fromUtf8(encoded({"tran.v(out)", "nanvar"}, de::Format::Text));
        const QStringList lines = text.split('\n', Qt::SkipEmptyParts);
        QCOMPARE(lines.size(), 5);
        QVERIFY2(lines.at(0).startsWith("# run.dat.ngspice, written by Qucs-S"), qPrintable(lines.at(0)));
        QCOMPARE(lines.at(1), QStringLiteral("#   time  tran.v(out)  nanvar"));
        QCOMPARE(lines.at(3), QStringLiteral("   0.001          0.5     NaN"));
        di::Data back;
        QString error;
        QVERIFY2(di::read(write("back.txt", text.toUtf8()), {}, &back, &error), qPrintable(error));
        QCOMPARE(back.variables.size(), 3);
        QCOMPARE(back.variables.at(1).name, QStringLiteral("tran.v(out)"));
        QCOMPARE(back.variables.at(1).re, data.find("tran.v(out)")->re);
        QVERIFY(std::isnan(back.variables.at(2).re.at(1)));
    }

    // An Excel workbook: a sheet for each sweep, numbers as numbers, a
    // missing value an empty cell.
    void aWorkbookHasASheetForEachSweep()
    {
        de::Written w;
        const QByteArray bytes = encoded({"tran.v(out)", "ac.v(out)", "nanvar"}, de::Format::Xlsx, ds::Form::RealImaginary, nullptr, &w);
        QVERIFY(!bytes.isEmpty());
        QVERIFY(w.tables == 2 && w.rows == 3 && w.columns == 6);
        qucs_s::sheet::Workbook book;
        QString error;
        QVERIFY2(qucs_s::sheet::readXlsx(bytes, book, &error), qPrintable(error));
        QCOMPARE(book.sheets.size(), 2);
        QCOMPARE(book.sheets.at(0).name, QStringLiteral("time"));
        QCOMPARE(book.sheets.at(1).name, QStringLiteral("frequency"));
        const qucs_s::sheet::Sheet& time = book.sheets.at(0);
        QCOMPARE(time.at(0, 1).text, QStringLiteral("tran.v(out)"));
        QCOMPARE(time.at(2, 0).kind, qucs_s::sheet::Cell::Kind::Number);
        QCOMPARE(time.at(2, 0).value, QStringLiteral("0.001"));
        QCOMPARE(time.at(2, 2).kind, qucs_s::sheet::Cell::Kind::Empty);   // (NaN)
        QCOMPARE(time.at(3, 2).value, QStringLiteral("3"));
        const qucs_s::sheet::Sheet& ac = book.sheets.at(1);
        QCOMPARE(ac.at(0, 2).text, QStringLiteral("imag(ac.v(out))"));
        QCOMPARE(ac.at(2, 2).value, QStringLiteral("-0.5"));
        // Read back by the importer: its first sheet.
        di::Data back;
        QVERIFY2(di::read(write("back.xlsx", bytes), {}, &back, &error), qPrintable(error));
        QCOMPARE(back.sheets, (QStringList{"time", "frequency"}));
        QCOMPARE(back.variables.at(1).re, data.find("tran.v(out)")->re);
    }

    // NumPy: an array for each variable, by its name - independent ones of
    // one dimension, a swept one shaped by what it is over (the last the
    // fastest), complex ones complex; the header padded to 64 bytes.
    void numpyArrays()
    {
        de::Written w;
        const QByteArray bytes = encoded({"tran.v(out)", "i(V1)", "sw", "v(op)"}, de::Format::Npz, ds::Form::RealImaginary, nullptr, &w);
        QCOMPARE(w.arrays, 6);
        QString error;
        const QList<qucs_s::zip::Entry> entries = qucs_s::zip::read(bytes, &error);
        QStringList names;
        for (const auto& e : entries) names << e.name;
        QCOMPARE(names, (QStringList{"time.npy", "tran.v(out).npy", "i(V1).npy", "R1.npy", "sw.npy", "v(op).npy"}));
        QString descr, shape;
        QVector<double> values;
        QVERIFY(readNpy(entries.at(1).data, &descr, &shape, &values));
        QVERIFY(descr == "<f8" && shape == "3," && values == (QVector<double>{0, 0.5, 1}));
        QVERIFY(readNpy(entries.at(2).data, &descr, &shape, &values));
        QVERIFY(descr == "<c16" && shape == "3," && values == (QVector<double>{1, 2, 3, -4, 0, 0}));
        QVERIFY(readNpy(entries.at(4).data, &descr, &shape, &values));
        QCOMPARE(shape, QStringLiteral("2, 3"));
        QCOMPARE(values, (QVector<double>{1, 2, 3, 4, 5, 6}));
        QVERIFY(readNpy(entries.at(5).data, &descr, &shape, &values));
        QVERIFY(shape == "1," && values == QVector<double>{2.5});
        // The importer reads a one-dimensional one back.
        di::Data back;
        QVERIFY2(di::read(write("back.npz", encoded({"tran.v(out)"}, de::Format::Npz)), {}, &back, &error), qPrintable(error));
        bool found = false;
        for (const ds::Variable& v : back.variables) found = found || (v.name == "tran.v(out)" && v.re == data.find("tran.v(out)")->re);
        QVERIFY(found);
    }

    // Written row by row: a table went through a
    // spreadsheet's cells, hundreds of bytes for each value, 1.6 GB for a
    // workbook of 500,000 rows. The same files as before - a sheet's own
    // writers make them here from cells, as the exporter did - and how far
    // it is said; stopped, nothing is written.
    void aLargeTableIsWrittenAsItGoes()
    {
        const int n = 20000;
        QByteArray text = "<Qucs Dataset " PACKAGE_VERSION ">\n<indep time " + QByteArray::number(n) + ">\n";
        for (int i = 0; i < n; ++i) text += "  " + QByteArray::number(i * 1e-6) + '\n';
        text += "</indep>\n<dep v(a,b) time>\n";   // (a name CSV quotes)
        for (int i = 0; i < n; ++i) text += i == 5 ? QByteArray("  x\n") : "  " + QByteArray::number(std::sin(i * 0.01), 'g', 17) + '\n';
        text += "</dep>\n<dep z time>\n";
        for (int i = 0; i < n; ++i) text += "  " + QByteArray::number(i % 7) + (i % 3 ? "+j" : "-j") + QByteArray::number(i) + '\n';
        text += "</dep>\n";
        ds::Dataset big;
        QVERIFY(big.read(write("big.dat", text)));
        const ds::Variable *time = big.find("time"), *v = big.find("v(a,b)"), *z = big.find("z");
        QVERIFY(time != nullptr && v != nullptr && z != nullptr && z->isComplex());
        QVERIFY(std::isnan(v->re.at(5)));

        // The table as cells, as the exporter made it.
        const auto cells = [&](bool emptyForNaN) {
            qucs_s::sheet::Sheet sheet;
            sheet.name = QStringLiteral("time");
            sheet.rows.resize(n + 1);
            const QStringList names{"time", "v(a,b)", "real(z)", "imag(z)"};
            sheet.rows[0].cells.resize(4);
            for (int c = 0; c < 4; ++c) {
                qucs_s::sheet::Cell& cell = sheet.rows[0].cells[c];
                cell.kind = qucs_s::sheet::Cell::Kind::Text;
                cell.text = cell.value = names.at(c);
            }
            for (int r = 0; r < n; ++r) {
                sheet.rows[r + 1].cells.resize(4);
                const double values[4] = {time->re.at(r), v->re.at(r), z->re.at(r), z->im.at(r)};
                for (int c = 0; c < 4; ++c) {
                    if (emptyForNaN && !std::isfinite(values[c])) continue;
                    qucs_s::sheet::Cell& cell = sheet.rows[r + 1].cells[c];
                    cell.kind = qucs_s::sheet::Cell::Kind::Number;
                    cell.text = cell.value = shortest(values[c]);
                }
            }
            return sheet;
        };
        QByteArray bytes;
        QString error;
        qucs_s::sheet::Workbook csv;
        QVERIFY2(de::encode(big, {"v(a,b)", "z"}, {de::Format::Csv}, &bytes, nullptr, &error), qPrintable(error));
        QCOMPARE(bytes, qucs_s::sheet::writeCsv(cells(false), csv));
        csv.delimiter = QLatin1Char('\t');
        QVERIFY(de::encode(big, {"v(a,b)", "z"}, {de::Format::Tsv}, &bytes, nullptr, &error));
        QCOMPARE(bytes, qucs_s::sheet::writeCsv(cells(false), csv));
        // A workbook: its parts as a fresh workbook of those cells has them.
        qucs_s::sheet::Workbook book;
        book.sheets << cells(true);
        QVERIFY(de::encode(big, {"v(a,b)", "z"}, {de::Format::Xlsx}, &bytes, nullptr, &error));
        const QList<qucs_s::zip::Entry> got = qucs_s::zip::read(bytes, &error), wanted = qucs_s::zip::read(qucs_s::sheet::writeXlsx(book));
        QCOMPARE(got.size(), wanted.size());
        for (int i = 0; i < got.size(); ++i) {
            QCOMPARE(got.at(i).name, wanted.at(i).name);
            QVERIFY2(got.at(i).data == wanted.at(i).data, qPrintable(got.at(i).name));
        }
        // A row of no value at all left out, and the sheet's extent ends
        // at the last row with one.
        ds::Dataset gaps;
        QVERIFY(gaps.read(write("gaps.dat", "<Qucs Dataset " PACKAGE_VERSION ">\n<indep t 4>\n  0\n  1\n  x\n  x\n</indep>\n"
                                            "<dep w t>\n  5\n  x\n  x\n  x\n</dep>\n")));
        QVERIFY(de::encode(gaps, {"w"}, {de::Format::Xlsx}, &bytes, nullptr, &error));
        qucs_s::sheet::Sheet few;
        few.name = QStringLiteral("t");
        few.rows.resize(5);
        for (int r = 0; r < 5; ++r) few.rows[r].cells.resize(2);
        few.rows[0].cells[0].kind = few.rows[0].cells[1].kind = qucs_s::sheet::Cell::Kind::Text;
        few.rows[0].cells[0].text = few.rows[0].cells[0].value = QStringLiteral("t");
        few.rows[0].cells[1].text = few.rows[0].cells[1].value = QStringLiteral("w");
        for (const auto& [r, c, text] : {std::tuple{1, 0, "0"}, std::tuple{1, 1, "5"}, std::tuple{2, 0, "1"}}) {
            few.rows[r].cells[c].kind = qucs_s::sheet::Cell::Kind::Number;
            few.rows[r].cells[c].text = few.rows[r].cells[c].value = QString::fromLatin1(text);
        }
        qucs_s::sheet::Workbook fewBook;
        fewBook.sheets << few;
        const QList<qucs_s::zip::Entry> gotFew = qucs_s::zip::read(bytes, &error), wantedFew = qucs_s::zip::read(qucs_s::sheet::writeXlsx(fewBook));
        QCOMPARE(gotFew.size(), wantedFew.size());
        for (int i = 0; i < gotFew.size(); ++i) QVERIFY2(gotFew.at(i).data == wantedFew.at(i).data, qPrintable(gotFew.at(i).name));
        // Text: the columns as wide as their widest number.
        QVERIFY(de::encode(big, {"v(a,b)", "z"}, {de::Format::Text}, &bytes, nullptr, &error));
        const QList<QByteArray> lines = bytes.split('\n');
        QCOMPARE(lines.size(), n + 3);   // (two of the head, the last empty)
        qsizetype widths[4] = {4, 6, 7, 7};
        for (int r = 0; r < n; ++r) {
            const double values[4] = {time->re.at(r), v->re.at(r), z->re.at(r), z->im.at(r)};
            for (int c = 0; c < 4; ++c) widths[c] = std::max(widths[c], shortest(values[c]).size());
        }
        for (const int r : {0, 5, n - 1}) {
            const double values[4] = {time->re.at(r), v->re.at(r), z->re.at(r), z->im.at(r)};
            QString line = QStringLiteral(" ");
            for (int c = 0; c < 4; ++c) line += QStringLiteral("  ") + shortest(values[c]).rightJustified(widths[c]);
            QCOMPARE(QString::fromLatin1(lines.at(r + 2)), line);
        }

        // How far it is: every few thousand rows, to the end.
        QList<QPair<qint64, qint64>> said;
        const de::Progress tell = [&said](qint64 done, qint64 total) {
            said.append({done, total});
            return true;
        };
        QVERIFY(de::write(dir.filePath("big.csv"), big, {"v(a,b)"}, {de::Format::Csv}, nullptr, &error, tell));
        QVERIFY(said.size() >= 4);
        QCOMPARE(said.last().second, qint64(n));
        for (int i = 1; i < said.size(); ++i) QVERIFY(said.at(i).first > said.at(i - 1).first);
        // Stopped: nothing written, the file there as it was - each format.
        const QByteArray before = "kept as it was\n";
        for (de::Format f : de::formats()) {
            const QString kept = write("kept." + de::suffixOf(f), before);
            int asked = 0;
            const de::Progress stop = [&asked](qint64, qint64) { return ++asked < 2; };
            QVERIFY(!de::write(kept, big, {"v(a,b)", "z"}, {f}, nullptr, &error, stop));
            QVERIFY2(error.contains("Cancelled"), qPrintable(de::formatName(f) + ": " + error));
            QFile k(kept);
            QVERIFY(k.open(QIODevice::ReadOnly));
            QCOMPARE(k.readAll(), before);
        }
    }

    // A Qucs-S dataset: the variables as they are, with the independent
    // ones they are over, and no origin (it was not imported).
    void aDataset()
    {
        const QString path = dir.filePath("part.dat");
        de::Written w;
        QString error;
        QVERIFY2(de::write(path, data, {"i(V1)", "sw"}, {de::Format::Dataset, ds::Form::MagnitudePhase}, &w, &error), qPrintable(error));
        QCOMPARE(w.arrays, 4);
        ds::Dataset back;
        QVERIFY(back.read(path));
        QStringList names;
        for (const ds::Variable& v : back.variables()) names << v.name;
        QCOMPARE(names, (QStringList{"time", "R1", "i(V1)", "sw"}));
        QCOMPARE(back.find("i(V1)")->re, data.find("i(V1)")->re);
        QCOMPARE(back.find("i(V1)")->im, data.find("i(V1)")->im);
        QCOMPARE(back.find("sw")->dependencies, (QStringList{"time", "R1"}));
        di::Origin origin;
        QVERIFY(!di::originOf(path, &origin));
    }

    // The Export tab: the datasets of the folder, the variables of the one
    // chosen, what would be written said and the button only when it can.
    void theExportTab()
    {
        const QString folder = QFileInfo(dir.filePath("tab")).absoluteFilePath();
        write("tab/amp.sch", "<Qucs Schematic " PACKAGE_VERSION ">\n");
        write("tab/amp.dat.ngspice", kDataset);
        di::Imported bench;
        QString error;
        QVERIFY2(di::importFile(folder, write("bench.csv", "time,vout\n0,1\n1,2\n"), {}, &bench, &error), qPrintable(error));

        DataExportPanel panel(folder);
        // Read when it is shown: not before.
        panel.follow(folder + "/amp.dat.ngspice");
        QCOMPARE(panel.list()->rowCount(), 0);
        panel.show();
        QVERIFY(panel.list()->rowCount() > 0);
        QStringList listed;
        for (int i = 0; i < panel.datasetBox()->count(); ++i) listed << panel.datasetBox()->itemText(i);
        QCOMPARE(listed, (QStringList{"amp.dat.ngspice", "bench.dat  (imported)"}));
        panel.follow(folder + "/amp.dat.ngspice");
        QCOMPARE(panel.dataset(), folder + "/amp.dat.ngspice");
        QHash<QString, QString> kinds;
        for (int r = 0; r < panel.list()->rowCount(); ++r) kinds.insert(panel.list()->item(r, 0)->text(), panel.list()->item(r, 1)->text());
        QCOMPARE(kinds.value("v(op)"), QStringLiteral("value"));
        QCOMPARE(kinds.value("i(V1)"), QStringLiteral("dependent, complex"));
        QCOMPARE(kinds.value("frequency"), QStringLiteral("independent"));
        QCOMPARE(panel.summary()->text(), QStringLiteral("Check the variables to export."));
        QVERIFY(!panel.exportButton()->isEnabled());

        // Two sweeps: not for CSV; a workbook takes them, a sheet each.
        panel.choose({"tran.v(out)", "ac.v(out)"});
        QCOMPARE(panel.chosen(), (QStringList{"tran.v(out)", "ac.v(out)"}));
        QVERIFY2(panel.summary()->text().contains("CSV holds one table"), qPrintable(panel.summary()->text()));
        QVERIFY(!panel.exportButton()->isEnabled());
        panel.formatBox()->setCurrentIndex(panel.formatBox()->findData(int(de::Format::Xlsx)));
        QCOMPARE(panel.summary()->text(),
                 QStringLiteral("A sheet for each: over time, 3 rows of 2 columns; over frequency, 2 rows of 3 columns."));
        QVERIFY(panel.exportButton()->isEnabled());
        QVERIFY(panel.complexBox()->isEnabled());
        panel.formatBox()->setCurrentIndex(panel.formatBox()->findData(int(de::Format::Npz)));
        QVERIFY(!panel.complexBox()->isEnabled());   // (NumPy keeps it complex)
        QCOMPARE(panel.summary()->text(), QStringLiteral("An array for each: time, tran.v(out), frequency, ac.v(out)."));

        // Written; not onto the dataset itself.
        panel.formatBox()->setCurrentIndex(panel.formatBox()->findData(int(de::Format::Csv)));
        panel.choose({"tran.v(out)"});
        QVERIFY(!panel.complexBox()->isEnabled());
        const QString csv = dir.filePath("out/amp.csv");
        QDir().mkpath(dir.filePath("out"));
        QVERIFY2(panel.exportTo(csv, &error), qPrintable(error));
        QCOMPARE(panel.status()->text(), QStringLiteral("Wrote %1: 3 rows of 2 columns.").arg(QDir::toNativeSeparators(csv)));
        QFile f(csv);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("time,tran.v(out)\n0,0\n0.001,0.5\n0.002,1\n"));
        // The file's name says its format:
        // out.xlsx a workbook with CSV chosen, said; a name of no format's
        // gets the chosen one's suffix.
        const QString named = dir.filePath("out/named.xlsx");
        QVERIFY2(panel.exportTo(named, &error), qPrintable(error));
        QVERIFY2(panel.status()->text().contains("(Excel workbook, as its name says.)"), qPrintable(panel.status()->text()));
        QCOMPARE(panel.options().format, de::Format::Xlsx);
        {
            QFile x(named);
            QVERIFY(x.open(QIODevice::ReadOnly));
            QVERIFY(x.readAll().startsWith("PK"));
        }
        panel.formatBox()->setCurrentIndex(panel.formatBox()->findData(int(de::Format::Csv)));
        QVERIFY2(panel.exportTo(dir.filePath("out/plain.v2"), &error), qPrintable(error));
        QVERIFY(QFileInfo::exists(dir.filePath("out/plain.v2.csv")) && !QFileInfo::exists(dir.filePath("out/plain.v2")));
        QVERIFY(!panel.exportTo(folder + "/amp.dat.ngspice", &error));
        QVERIFY2(error.contains("is the dataset itself"), qPrintable(error));
        QVERIFY(!QFileInfo::exists(folder + "/amp.dat.ngspice.csv"));
        // A dataset written beside it: listed, to plot and export in turn.
        panel.formatBox()->setCurrentIndex(panel.formatBox()->findData(int(de::Format::Dataset)));
        QVERIFY(panel.exportTo(folder + "/amp_export.dat", &error));
        QVERIFY(panel.datasetBox()->findData(folder + "/amp_export.dat") >= 0);

        // The diagram's traces: of the dataset shown, else of the first here.
        panel.setTraces([folder] {
            return QList<QPair<QString, QString>>{{folder + "/bench.dat", "vout"}, {folder + "/elsewhere.dat", "x"}};
        });
        panel.tracesButton()->click();
        QCOMPARE(panel.dataset(), folder + "/bench.dat");
        QCOMPARE(panel.chosen(), QStringList{"vout"});
        QCOMPARE(panel.status()->text(), QStringLiteral("The diagram's traces: vout."));
        // Chosen here: the Data tab's is not followed any more.
        panel.follow(folder + "/amp.dat.ngspice");
        QCOMPARE(panel.dataset(), folder + "/bench.dat");
        // Not onto the file an imported dataset came from (B5): the file
        // proposed for one is another, and that one is refused.
        panel.formatBox()->setCurrentIndex(panel.formatBox()->findData(int(de::Format::Csv)));
        QCOMPARE(panel.proposedFile(), folder + "/bench_export.csv");
        QVERIFY(!panel.exportTo(dir.filePath("bench.csv"), &error));
        QVERIFY2(error.contains("is the file the dataset bench was imported from"), qPrintable(error));
        QVERIFY(!panel.exportTo(dir.filePath("bench"), &error));   // (bench.csv, its suffix added)
        {
            QFile source(dir.filePath("bench.csv"));
            QVERIFY(source.open(QIODevice::ReadOnly));
            QCOMPARE(source.readAll(), QByteArray("time,vout\n0,1\n1,2\n"));
        }
        QVERIFY(panel.chooseDataset(folder + "/amp.dat.ngspice"));
        QCOMPARE(panel.proposedFile(), folder + "/amp.csv");

        // A schematic not saved: nothing to export.
        DataExportPanel none{QString()};
        QVERIFY(!none.datasetBox()->isEnabled() && !none.exportButton()->isEnabled());
    }

    // An export that takes a while shows how far it is; Stop there stops
    // it, and the file there stays as it was (it
    // ran on, with nothing to see or stop).
    void aLongExportCanBeStopped()
    {
        const QString folder = QFileInfo(dir.filePath("stop")).absoluteFilePath();
        write("stop/amp.sch", "<Qucs Schematic " PACKAGE_VERSION ">\n");
        const int n = 60000;
        QByteArray text = "<Qucs Dataset " PACKAGE_VERSION ">\n<indep time " + QByteArray::number(n) + ">\n";
        for (int i = 0; i < n; ++i) text += QByteArray::number(i) + '\n';
        text += "</indep>\n<dep v time>\n";
        for (int i = 0; i < n; ++i) text += QByteArray::number(i * 0.5) + '\n';
        text += "</dep>\n";
        write("stop/amp.dat.ngspice", text);
        DataExportPanel panel(folder);
        panel.show();
        QVERIFY(panel.chooseDataset(folder + "/amp.dat.ngspice"));
        panel.choose({"v"});
        panel.formatBox()->setCurrentIndex(panel.formatBox()->findData(int(de::Format::Text)));
        panel.setProgressAfter(0);
        bool shown = false;
        QTimer stop;
        stop.setInterval(0);
        connect(&stop, &QTimer::timeout, &panel, [&] {
            if (auto* p = panel.findChild<QProgressDialog*>(); p != nullptr && p->isVisible()) {
                shown = true;
                p->cancel();
            }
        });
        stop.start();
        const QString out = write("stop/out.txt", "before\n");
        QString error;
        QVERIFY(!panel.exportTo(out, &error));
        stop.stop();
        QVERIFY(shown);
        QVERIFY2(error.contains("Cancelled"), qPrintable(error));
        QCOMPARE(panel.status()->text(), error);
        QFile f(out);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("before\n"));
        QVERIFY(panel.findChild<QProgressDialog*>() == nullptr);   // (gone with it)
        // Not stopped: written, the window gone.
        stop.disconnect();
        QVERIFY2(panel.exportTo(out, &error), qPrintable(error));
        QVERIFY(panel.findChild<QProgressDialog*>() == nullptr);
    }

    // In the diagram's dialog: after Import; the Data tab's dataset shown,
    // and the diagram's traces checked.
    void inTheDiagramsDialog()
    {
        const QString folder = QFileInfo(dir.filePath("dialog")).absoluteFilePath();
        write("dialog/amp.sch", "<Qucs Schematic " PACKAGE_VERSION ">\n");
        write("dialog/amp.dat.ngspice", kDataset);
        write("dialog/other.dat", "<Qucs Dataset " PACKAGE_VERSION ">\n<indep x 2>\n  1\n  2\n</indep>\n<dep y x>\n  3\n  4\n</dep>\n");
        const int simulator = QucsSettings.DefaultSimulator;
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        {
            Schematic sch(nullptr, folder + "/amp.sch");
            RectDiagram d;
            d.Graphs.append(new Graph(&d, "ngspice/tran.v(out)"));
            d.Graphs.append(new Graph(&d, "ngspice/ac.v(out)"));
            auto* dialog = new DiagramDialog(&d, &sch);
            auto* tabs = dialog->findChild<QTabWidget*>();
            QStringList titles;
            for (int i = 0; i < tabs->count(); ++i) titles << tabs->tabText(i);
            QCOMPARE(titles, (QStringList{"Data", "Properties", "Limits", "Theme", "Fonts", "Import", "Export"}));
            auto* panel = dialog->findChild<DataExportPanel*>();
            QVERIFY(panel != nullptr && panel->folder() == folder);
            QCOMPARE(panel->dataset(), folder + "/amp.dat.ngspice");
            QCOMPARE(panel->list()->rowCount(), 0);   // (not read: the tab is not shown)
            panel->tracesButton()->click();
            QCOMPARE(panel->chosen(), (QStringList{"tran.v(out)", "ac.v(out)"}));
            // The Data tab's dataset followed.
            auto* datasets = dialog->findChild<QComboBox*>("diagramDataset");
            datasets->setCurrentIndex(datasets->findData("other"));
            QMetaObject::invokeMethod(dialog, "slotReadVarsAndSetSimulator", Q_ARG(int, 0));
            QCOMPARE(panel->dataset(), folder + "/other.dat");
            // A file imported in the Import tab: listed here too.
            QString error;
            dialog->findChild<DataImportPanel*>()->importFiles({write("measured.csv", "t,v\n0,1\n1,2\n")});
            QVERIFY(panel->datasetBox()->findText("measured.dat  (imported)") >= 0);
            // A dataset the Export tab writes beside it: in the Data tab too.
            QVERIFY(datasets->findData("copied") < 0);
            const QString shown = datasets->currentData().toString();
            QVERIFY(panel->chooseDataset(folder + "/other.dat"));
            panel->formatBox()->setCurrentIndex(panel->formatBox()->findData(int(de::Format::Dataset)));
            panel->choose({"y"});
            QVERIFY2(panel->exportTo(folder + "/copied.dat", &error), qPrintable(error));
            QVERIFY(datasets->findData("copied") >= 0);
            QCOMPARE(datasets->currentData().toString(), shown);   // (the one chosen there stays)
            dialog->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }
        QucsSettings.DefaultSimulator = simulator;
    }
    // What of each value a trace shows:
    // the dialog's Shows box, for a Cartesian diagram and a table, not a
    // Smith chart; it shows the trace's, sets it, and the trace keeps it
    // through OK; the trace's row names it.
    void aTracesPartInTheDialog()
    {
        const QString folder = QFileInfo(dir.filePath("parts")).absoluteFilePath();
        write("parts/amp.sch", "<Qucs Schematic " PACKAGE_VERSION ">\n");
        write("parts/amp.dat.ngspice", kDataset);
        const int simulator = QucsSettings.DefaultSimulator;
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        {
            Schematic sch(nullptr, folder + "/amp.sch");
            RectDiagram d;
            auto* g = new Graph(&d, "ngspice/ac.v(out)");
            g->valuePart = Graph::ValuePart::Db;
            d.Graphs.append(g);
            auto* dialog = new DiagramDialog(&d, &sch);
            auto* box = dialog->findChild<QComboBox*>("graphValuePart");
            QVERIFY(box != nullptr);
            QCOMPARE(box->count(), 7);   // (and last: hide)
            auto* list = dialog->findChild<QTableWidget*>("diagramGraphs");
            QVERIFY(list != nullptr && list->rowCount() == 1);
            QCOMPARE(list->item(0, 0)->text(), QStringLiteral("dB(ngspice/ac.v(out))"));
            list->setCurrentCell(0, 0);
            QMetaObject::invokeMethod(dialog, "slotSelectGraph", Q_ARG(QTableWidgetItem*, list->item(0, 0)));
            QCOMPARE(box->currentIndex(), int(Graph::ValuePart::Db));
            box->setCurrentIndex(int(Graph::ValuePart::Phase));
            emit box->activated(int(Graph::ValuePart::Phase));
            QCOMPARE(list->item(0, 0)->text(), QStringLiteral("phase(ngspice/ac.v(out))"));
            QMetaObject::invokeMethod(dialog, "slotApply");
            QCOMPARE(d.Graphs.size(), 1);
            QCOMPARE(d.Graphs.first()->valuePart, Graph::ValuePart::Phase);
            dialog->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            // Read so: the phase of 1+j1 is 45 degrees.
            QVERIFY(d.Graphs.first()->loadDatFile(folder + "/amp.dat") >= 0);
            QVERIFY(d.Graphs.first()->cPointsY != nullptr);
            QVERIFY(std::abs(d.Graphs.first()->cPointsY[0] - 45.0) < 1e-9);
            QCOMPARE(d.Graphs.first()->cPointsY[1], 0.0);
        }
        {
            Schematic sch(nullptr, folder + "/amp.sch");
            SmithDiagram smith;
            auto* dialog = new DiagramDialog(&smith, &sch);
            QVERIFY(dialog->findChild<QComboBox*>("graphValuePart") == nullptr);
            dialog->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }
        QucsSettings.DefaultSimulator = simulator;
    }

    // A trace hidden - the Shows box's last item, a Cartesian diagram's -:
    // kept with its part, not drawn, left out of the legend and the axes'
    // limits; through Apply and the file; any part shows it again. Not
    // offered by a Smith chart (no Shows box) nor a table.
    void aTraceHiddenInTheDialog()
    {
        const QString folder = QFileInfo(dir.filePath("hidden")).absoluteFilePath();
        write("hidden/amp.sch", "<Qucs Schematic " PACKAGE_VERSION ">\n");
        write("hidden/amp.dat.ngspice", kDataset);
        const int simulator = QucsSettings.DefaultSimulator;
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        {
            Schematic sch(nullptr, folder + "/amp.sch");
            RectDiagram d;
            d.Graphs.append(new Graph(&d, "ngspice/tran.v(out)"));
            auto* sw = new Graph(&d, "ngspice/sw");
            sw->valuePart = Graph::ValuePart::Magnitude;
            d.Graphs.append(sw);
            auto* dialog = new DiagramDialog(&d, &sch);
            auto* box = dialog->findChild<QComboBox*>("graphValuePart");
            QVERIFY(box != nullptr && box->count() == 7);
            QCOMPARE(box->itemText(6), QStringLiteral("hide"));
            auto* list = dialog->findChild<QTableWidget*>("diagramGraphs");
            QVERIFY(list != nullptr && list->rowCount() == 2);
            auto select = [&](int row) {
                list->setCurrentCell(row, 0);
                QMetaObject::invokeMethod(dialog, "slotSelectGraph", Q_ARG(QTableWidgetItem*, list->item(row, 0)));
            };
            auto choose = [&](int index) {
                box->setCurrentIndex(index);
                emit box->activated(index);
            };
            select(1);
            QCOMPARE(box->currentIndex(), int(Graph::ValuePart::Magnitude));
            choose(6);
            QVERIFY(list->item(1, 0)->font().italic());
            QVERIFY2(list->item(1, 0)->toolTip().startsWith(QLatin1String("Hidden")), qPrintable(list->item(1, 0)->toolTip()));
            QVERIFY(!list->item(0, 0)->font().italic());
            QMetaObject::invokeMethod(dialog, "slotApply");
            QCOMPARE(d.Graphs.size(), 2);
            QVERIFY(d.Graphs.at(1)->hidden && !d.Graphs.at(0)->hidden);
            QCOMPARE(d.Graphs.at(1)->valuePart, Graph::ValuePart::Magnitude);   // (its part kept)
            const auto top = [&] { return QString::number(d.yAxis.max); };
            QVERIFY2(d.yAxis.max < 2, qPrintable(top()));   // the axes of v(out) alone
            // Selected again: the box says so; a part shows it again, as that.
            select(0);
            select(1);
            QCOMPARE(box->currentIndex(), 6);
            choose(int(Graph::ValuePart::Magnitude));
            QVERIFY(!list->item(1, 0)->font().italic());
            QMetaObject::invokeMethod(dialog, "slotApply");
            QVERIFY(!d.Graphs.at(1)->hidden);
            QCOMPARE(d.Graphs.at(1)->valuePart, Graph::ValuePart::Magnitude);
            // The axes of both again; hidden again, of v(out) alone.
            QVERIFY2(d.yAxis.max >= 6, qPrintable(top()));
            select(1);
            choose(6);
            QMetaObject::invokeMethod(dialog, "slotApply");
            QVERIFY(d.Graphs.at(1)->hidden);
            QVERIFY2(d.yAxis.max < 2, qPrintable(top()));
            select(1);
            choose(int(Graph::ValuePart::Magnitude));
            QMetaObject::invokeMethod(dialog, "slotApply");
            dialog->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            // In the diagram: the axes' limits and the legend of those shown.
            // (The dialog's own graphs the diagram's since Apply.)
            Graph* v = d.Graphs.at(0);
            sw = d.Graphs.at(1);
            QVERIFY(v->loadDatFile(folder + "/amp.dat") >= 0 && sw->loadDatFile(folder + "/amp.dat") >= 0);
            d.legendPos = Diagram::LegendTopRight;
            const QFontMetricsF fm(QFont(QStringLiteral("Helvetica"), 10));
            d.recalcGraphData();
            const double both = d.yAxis.max;
            const qreal legendBoth = d.legendRect(fm).height();
            sw->hidden = true;
            d.recalcGraphData();
            qInfo("the y axis's top with sw shown %g, hidden %g; the legend %g and %g high", both, d.yAxis.max, legendBoth, d.legendRect(fm).height());
            QVERIFY2(both >= 6 && d.yAxis.max < 2, qPrintable(QStringLiteral("%1 %2").arg(both).arg(d.yAxis.max)));
            QVERIFY(d.legendRect(fm).height() < legendBoth);
            // Its data read already: loadGraphData lays the diagram out again
            // when only the hidden set changed. (Apply and edit_trace read
            // the data again; a path that only hides would keep the axes.)
            d.loadGraphData(folder + "/amp.dat");
            QVERIFY2(d.yAxis.max < 2, qPrintable(top()));
            sw->hidden = false;
            d.loadGraphData(folder + "/amp.dat");
            QVERIFY2(d.yAxis.max >= 6, qPrintable(top()));
            sw->hidden = true;
            d.loadGraphData(folder + "/amp.dat");
            QVERIFY2(d.yAxis.max < 2, qPrintable(top()));
            // Through the file: hidden, its part and no ghost.
            Graph back(&d, QString());
            QVERIFY(back.load(sw->save().trimmed()));
            QVERIFY(back.hidden && !back.ghost);
            QCOMPARE(back.valuePart, Graph::ValuePart::Magnitude);
            sw->hidden = false;
            Graph shown(&d, QString());
            QVERIFY(shown.load(sw->save().trimmed()));
            QVERIFY(!shown.hidden);
        }
        {
            Schematic sch(nullptr, folder + "/amp.sch");
            TabDiagram table;
            auto* dialog = new DiagramDialog(&table, &sch);
            auto* box = dialog->findChild<QComboBox*>("graphValuePart");
            QVERIFY(box != nullptr && box->count() == 6);   // (a table hides nothing)
            dialog->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }
        QucsSettings.DefaultSimulator = simulator;
    }

    // QUCS_TEST_EXPORT_DIR=<dir>: a file of each format there, of the
    // transient and the AC analysis (Excel, NumPy: both), to open in the
    // programs they are for; with QUCS_TEST_GRAB=<dir>, a picture of the tab.
    void samplesForOtherPrograms()
    {
        const QString out = qEnvironmentVariable("QUCS_TEST_EXPORT_DIR"), grabs = qEnvironmentVariable("QUCS_TEST_GRAB");
        if (out.isEmpty() && grabs.isEmpty()) QSKIP("set QUCS_TEST_EXPORT_DIR (files) or QUCS_TEST_GRAB (a picture) to a folder");
        if (!out.isEmpty())
            for (de::Format f : de::formats()) {
                const QStringList chosen = de::oneTable(f) ? QStringList{"tran.v(out)", "i(V1)"}
                                                           : QStringList{"tran.v(out)", "i(V1)", "ac.v(out)", "sw", "v(op)", "i(op)"};
                QString error;
                QVERIFY2(de::write(out + "/sample." + de::suffixOf(f), data, chosen, {f, ds::Form::RealImaginary}, nullptr, &error),
                         qPrintable(error));
            }
        if (!grabs.isEmpty()) {
            const QString folder = QFileInfo(dir.filePath("grab")).absoluteFilePath();
            write("grab/rc.sch", "<Qucs Schematic " PACKAGE_VERSION ">\n");
            write("grab/rc.dat.ngspice", kDataset);
            const int simulator = QucsSettings.DefaultSimulator;
            QucsSettings.DefaultSimulator = spicecompat::simNgspice;
            {
                Schematic sch(nullptr, folder + "/rc.sch");
                RectDiagram d;
                d.Graphs.append(new Graph(&d, "ngspice/tran.v(out)"));
                d.Graphs.append(new Graph(&d, "ngspice/ac.v(out)"));
                auto* dialog = new DiagramDialog(&d, &sch);
                dialog->resize(820, 560);
                dialog->show();
                auto* panel = dialog->findChild<DataExportPanel*>();
                dialog->findChild<QTabWidget*>()->setCurrentWidget(panel);
                panel->tracesButton()->click();
                panel->formatBox()->setCurrentIndex(panel->formatBox()->findData(int(de::Format::Xlsx)));
                QTest::qWait(50);
                dialog->grab().save(grabs + "/export-tab.png");
                dialog->close();
                QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            }
            QucsSettings.DefaultSimulator = simulator;
        }
    }
};

QTEST_MAIN(TestDataExport)
#include "test_data_export.moc"
