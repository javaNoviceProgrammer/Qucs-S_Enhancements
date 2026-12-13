/*
 * Word documents read and laid out in pages (docx.h), in their tab
 * (docxdoc.h): documents made here part by part - styles, lists, tables,
 * pictures, sections, headers and footers - each laid out and looked at
 * where it should be; malformed ones read without a crash or a hang; the
 * tab's pages, its fits and its pen.
 */
#include <QtTest>
#include <QApplication>
#include <QBuffer>
#include <QClipboard>
#include <QComboBox>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QImageWriter>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QPainter>
#include <QRandomGenerator>
#include <QScrollBar>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QToolButton>
#include <QTreeWidget>

#include "config.h"
#include "docx.h"
#include "docxdoc.h"
#include "main.h"
#include "misc.h"
#include "module.h"
#include "qucs.h"
#include "qucscontrol.h"
#include "settings.h"
#include "zipfile.h"
#include "extsimkernels/spicecompat.h"
#include "isolated_settings.h"

#include <algorithm>
#include <cmath>

using namespace qucs_s;
namespace markup = qucs_s::markup;

namespace {

struct MainGuard {
    explicit MainGuard(QucsApp* app) { QucsMain = app; }
    ~MainGuard() { QucsMain = nullptr; }
};

QByteArray readFile(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

bool writeFile(const QString& path, const QByteArray& bytes)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
}

const char* const kNs = "xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\" "
                        "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\" "
                        "xmlns:wp=\"http://schemas.openxmlformats.org/drawingml/2006/wordprocessingDrawing\" "
                        "xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\" "
                        "xmlns:pic=\"http://schemas.openxmlformats.org/drawingml/2006/picture\" "
                        "xmlns:mc=\"http://schemas.openxmlformats.org/markup-compatibility/2006\" "
                        "xmlns:v=\"urn:schemas-microsoft-com:vml\" "
                        "xmlns:m=\"http://schemas.openxmlformats.org/officeDocument/2006/math\"";

QByteArray escaped(const QString& text)
{
    return text.toHtmlEscaped().toUtf8();
}

/// A run: its text, its properties.
QByteArray run(const QString& text, const QByteArray& rPr = QByteArray())
{
    return "<w:r>" + (rPr.isEmpty() ? QByteArray() : "<w:rPr>" + rPr + "</w:rPr>") + "<w:t xml:space=\"preserve\">" + escaped(text) + "</w:t></w:r>";
}

/// A paragraph of \a runs (a text: one run of it), its properties.
QByteArray para(const QByteArray& runs, const QByteArray& pPr = QByteArray())
{
    return "<w:p>" + (pPr.isEmpty() ? QByteArray() : "<w:pPr>" + pPr + "</w:pPr>") + runs + "</w:p>";
}

QByteArray para(const QString& text, const QByteArray& pPr = QByteArray())
{
    return para(run(text), pPr);
}

QByteArray para(const char* text, const QByteArray& pPr = QByteArray())
{
    return para(QString::fromUtf8(text), pPr);
}

/// A section's properties: its page (points) and margins (points).
QByteArray sectPr(double w = 612, double h = 792, double margin = 72, const QByteArray& more = QByteArray())
{
    const auto tw = [](double pt) { return QByteArray::number(qRound(pt * 20)); };
    return "<w:sectPr>" + more + "<w:pgSz w:w=\"" + tw(w) + "\" w:h=\"" + tw(h) + "\"/><w:pgMar w:top=\"" + tw(margin) + "\" w:right=\"" + tw(margin)
           + "\" w:bottom=\"" + tw(margin) + "\" w:left=\"" + tw(margin) + "\" w:header=\"" + tw(margin / 2) + "\" w:footer=\"" + tw(margin / 2)
           + "\" w:gutter=\"0\"/></w:sectPr>";
}

/// The styles every document here has: Normal, 11 point Arial, no space
/// after; Heading1 (outline level 0, 20 points, bold, blue); a "heading 2"
/// known by its name alone; a table style with borders.
const char* const kStyles =
    "<w:docDefaults><w:rPrDefault><w:rPr><w:rFonts w:ascii=\"Arial\" w:hAnsi=\"Arial\"/><w:sz w:val=\"22\"/></w:rPr></w:rPrDefault>"
    "<w:pPrDefault><w:pPr><w:spacing w:after=\"0\" w:line=\"240\" w:lineRule=\"auto\"/></w:pPr></w:pPrDefault></w:docDefaults>"
    "<w:style w:type=\"paragraph\" w:default=\"1\" w:styleId=\"Normal\"><w:name w:val=\"Normal\"/></w:style>"
    "<w:style w:type=\"paragraph\" w:styleId=\"Heading1\"><w:name w:val=\"Heading 1\"/><w:basedOn w:val=\"Normal\"/>"
    "<w:pPr><w:outlineLvl w:val=\"0\"/><w:spacing w:before=\"240\"/></w:pPr><w:rPr><w:b/><w:color w:val=\"0000FF\"/><w:sz w:val=\"40\"/></w:rPr></w:style>"
    "<w:style w:type=\"paragraph\" w:styleId=\"Sub\"><w:name w:val=\"heading 2\"/><w:basedOn w:val=\"Normal\"/>"
    "<w:rPr><w:i/><w:sz w:val=\"28\"/></w:rPr></w:style>"
    "<w:style w:type=\"character\" w:styleId=\"Red\"><w:name w:val=\"Red\"/><w:rPr><w:color w:val=\"FF0000\"/></w:rPr></w:style>"
    "<w:style w:type=\"table\" w:styleId=\"Grid\"><w:name w:val=\"Table Grid\"/><w:tblPr><w:tblBorders>"
    "<w:top w:val=\"single\" w:sz=\"4\"/><w:left w:val=\"single\" w:sz=\"4\"/><w:bottom w:val=\"single\" w:sz=\"4\"/>"
    "<w:right w:val=\"single\" w:sz=\"4\"/><w:insideH w:val=\"single\" w:sz=\"4\"/><w:insideV w:val=\"single\" w:sz=\"4\"/>"
    "</w:tblBorders></w:tblPr></w:style>";

/// A document: its body, and what more it holds.
struct Docx {
    QByteArray body;                     // the body's paragraphs and tables
    QByteArray lastSection = sectPr();   // the body's own section properties
    QByteArray styles = kStyles;
    QByteArray numbering;                // word/numbering.xml's elements
    QByteArray settings;                 // word/settings.xml's elements
    QByteArray rels;                     // more of the document's relationships
    QList<zip::Entry> extra;             // more parts (headers, media)
    QString title;

    QByteArray build() const
    {
        QList<zip::Entry> e;
        const auto add = [&e](const QString& name, const QByteArray& data) { e << zip::Entry{name, data}; };
        add(QStringLiteral("[Content_Types].xml"),
            "<?xml version=\"1.0\"?><Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
            "<Default Extension=\"png\" ContentType=\"image/png\"/>"
            "<Override PartName=\"/word/document.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml\"/></Types>");
        add(QStringLiteral("_rels/.rels"),
            "<?xml version=\"1.0\"?><Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
            "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"word/document.xml\"/>"
            "</Relationships>");
        if (!title.isEmpty())
            add(QStringLiteral("docProps/core.xml"),
                "<?xml version=\"1.0\"?><cp:coreProperties xmlns:cp=\"http://schemas.openxmlformats.org/package/2006/metadata/core-properties\" "
                "xmlns:dc=\"http://purl.org/dc/elements/1.1/\"><dc:title>"
                    + escaped(title) + "</dc:title></cp:coreProperties>");
        add(QStringLiteral("word/document.xml"),
            "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?><w:document " + QByteArray(kNs) + "><w:body>" + body + lastSection
                + "</w:body></w:document>");
        QByteArray docRels = "<Relationship Id=\"rIdStyles\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles\" Target=\"styles.xml\"/>";
        add(QStringLiteral("word/styles.xml"), "<?xml version=\"1.0\"?><w:styles " + QByteArray(kNs) + ">" + styles + "</w:styles>");
        if (!numbering.isEmpty()) {
            docRels += "<Relationship Id=\"rIdNum\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/numbering\" Target=\"numbering.xml\"/>";
            add(QStringLiteral("word/numbering.xml"), "<?xml version=\"1.0\"?><w:numbering " + QByteArray(kNs) + ">" + numbering + "</w:numbering>");
        }
        if (!settings.isEmpty()) {
            docRels += "<Relationship Id=\"rIdSet\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/settings\" Target=\"settings.xml\"/>";
            add(QStringLiteral("word/settings.xml"), "<?xml version=\"1.0\"?><w:settings " + QByteArray(kNs) + ">" + settings + "</w:settings>");
        }
        add(QStringLiteral("word/_rels/document.xml.rels"),
            "<?xml version=\"1.0\"?><Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">" + docRels + rels
                + "</Relationships>");
        e << extra;
        return zip::write(e);
    }
};

/// A header or a footer part, of \a paragraphs.
QByteArray headerPart(const char* root, const QByteArray& paragraphs)
{
    return "<?xml version=\"1.0\"?><w:" + QByteArray(root) + " " + QByteArray(kNs) + ">" + paragraphs + "</w:" + QByteArray(root) + ">";
}

QByteArray rel(const QByteArray& id, const QByteArray& type, const QByteArray& target)
{
    return "<Relationship Id=\"" + id + "\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/" + type + "\" Target=\"" + target
           + "\"/>";
}

/// A picture's run: \a id its relationship, \a w x \a h points.
QByteArray pictureRun(const QByteArray& id, double w, double h, const QByteArray& descr = "A red box")
{
    const auto emu = [](double pt) { return QByteArray::number(qint64(std::llround(pt * 12700))); };
    return "<w:r><w:drawing><wp:inline><wp:extent cx=\"" + emu(w) + "\" cy=\"" + emu(h) + "\"/><wp:docPr id=\"1\" name=\"Picture 1\" descr=\"" + descr
           + "\"/><a:graphic><a:graphicData uri=\"http://schemas.openxmlformats.org/drawingml/2006/picture\"><pic:pic><pic:blipFill><a:blip r:embed=\""
           + id + "\"/></pic:blipFill></pic:pic></a:graphicData></a:graphic></wp:inline></w:drawing></w:r>";
}

QByteArray png(const QColor& color, QSize size)
{
    QImage image(size, QImage::Format_RGB32);
    image.fill(color);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    QImageWriter writer(&buffer, "png");
    writer.write(image);
    return bytes;
}

/// A PNG of one colour, \a w x \a h pixels of a bit each: a few kilobytes
/// that decode to as many pixels as they say.
QByteArray bigPng(int w, int h)
{
    QImage image(w, h, QImage::Format_Mono);
    image.fill(0);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    QImageWriter writer(&buffer, "png");
    writer.write(image);
    return bytes;
}

bool near(const QColor& a, const QColor& b, int tolerance = 40)
{
    return std::abs(a.red() - b.red()) <= tolerance && std::abs(a.green() - b.green()) <= tolerance && std::abs(a.blue() - b.blue()) <= tolerance;
}

/// How many pixels of \a region (pixels) are near \a color.
int count(const QImage& image, const QRect& region, const QColor& color, int tolerance = 40)
{
    int n = 0;
    const QRect r = region & image.rect();
    for (int y = r.top(); y <= r.bottom(); ++y)
        for (int x = r.left(); x <= r.right(); ++x) n += near(image.pixelColor(x, y), color, tolerance) ? 1 : 0;
    return n;
}

/// How many pixels of \a region are not white.
int inked(const QImage& image, const QRect& region)
{
    int n = 0;
    const QRect r = region & image.rect();
    for (int y = r.top(); y <= r.bottom(); ++y)
        for (int x = r.left(); x <= r.right(); ++x) n += qGray(image.pixel(x, y)) < 200 ? 1 : 0;
    return n;
}

std::shared_ptr<docx::Document> readDocx(const QByteArray& bytes, QString* error = nullptr)
{
    return docx::Document::read(bytes, error);
}

/// The first word of page \a page whose text is \a text: where it is.
QRectF wordAt(const docx::Document& d, int page, const QString& text)
{
    for (const docx::PagePart& p : d.parts(page))
        for (const auto& [w, outline] : p.words)
            if (w == text) return outline.boundingRect();
    return QRectF();
}

} // namespace

class TestDocxDoc : public QObject
{
    Q_OBJECT

    QTemporaryDir dir;

private slots:
    void initTestCase()
    {
        QVERIFY(dir.isValid());
        useIsolatedSettings(dir.filePath("settings"));
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        QucsSettings.NgspiceExecutable = QStandardPaths::findExecutable("sh");   // (no box: "not found")
        QucsSettings.S4Qworkdir = dir.filePath("s4q");
        QucsSettings.firstRun = false;
        QucsSettings.maxUndo = 20;
        QucsSettings.qucsWorkspaceDir.setPath(dir.filePath("workspace"));
        QucsSettings.QucsWorkDir.setPath(dir.filePath("workspace"));
        QDir().mkpath(dir.filePath("workspace"));
        QucsVersion = VersionTriplet(PACKAGE_VERSION);
        Module::registerModules();
    }

    // Which files are Word documents.
    void wordFiles()
    {
        for (const char* name : {"a.docx", "B.DOCX", "c.docm", "d.dotx", "e.dotm"}) QVERIFY2(docx::isWordFile(QLatin1String(name)), name);
        for (const char* name : {"a.doc", "b.pptx", "c.xlsx", "d.docx.txt", "docx"}) QVERIFY2(!docx::isWordFile(QLatin1String(name)), name);
        QVERIFY(QucsApp::isWordFile(QStringLiteral("x.docx")));
    }

    // What is not a Word document is said to be not one.
    void notWordDocumentsSaid()
    {
        QString why;
        QVERIFY(readDocx(QByteArray(), &why) == nullptr);
        QVERIFY(why.contains("empty"));
        QVERIFY(readDocx("not a zip at all", &why) == nullptr);
        QVERIFY(!why.isEmpty());
        // An archive without a document in it (a presentation's parts).
        const QByteArray deck = zip::write({{QStringLiteral("ppt/presentation.xml"), "<p:presentation/>"}});
        QVERIFY(readDocx(deck, &why) == nullptr);
        QVERIFY(why.contains("no Word document"));
        // Its document part not XML at all.
        Docx d;
        QByteArray bytes = d.build();
        QList<zip::Entry> entries = zip::read(bytes);
        for (zip::Entry& e : entries)
            if (e.name == QLatin1String("word/document.xml")) e.data = "\x01\x02 garbage <<<";
        QVERIFY(readDocx(zip::write(entries), &why) == nullptr);
        // Cut short: the archive's directory lost.
        QVERIFY(readDocx(bytes.left(bytes.size() / 2), &why) == nullptr);
        QVERIFY(!why.isEmpty());
    }

    // Paragraphs, their runs' bold, italics, underline, size, colour and
    // font; the title from the file's properties.
    void paragraphsAndRunsRead()
    {
        Docx d;
        d.title = QStringLiteral("A Test");
        d.body = para(run("Plain ") + run("bold", "<w:b/>") + run(" and ") + run("red", "<w:rStyle w:val=\"Red\"/>") + run(" and ")
                      + run("green", "<w:color w:val=\"00A000\"/><w:u w:val=\"single\"/>"))
                 + para(run("Big text here", "<w:sz w:val=\"72\"/>"))
                 + para(run("Hidden", "<w:vanish/>") + run("Shown"))
                 + para(run("H") + run("2", "<w:vertAlign w:val=\"subscript\"/>") + run("O"))
                 + para("Centred line", "<w:jc w:val=\"center\"/>") + para("Right line", "<w:jc w:val=\"right\"/>");
        QString why;
        const auto doc = readDocx(d.build(), &why);
        QVERIFY2(doc != nullptr, qPrintable(why));
        QCOMPARE(doc->title(), QStringLiteral("A Test"));
        QCOMPARE(doc->pageCount(), 1);
        QCOMPARE(doc->pageSize(0), QSizeF(612, 792));
        const QString text = doc->pageText(0);
        QVERIFY2(text.contains("Plain bold and red and green"), qPrintable(text));
        QVERIFY(text.contains("Shown") && !text.contains("Hidden"));
        QVERIFY(text.contains("H2O"));
        const QImage page = doc->render(0, 2.0);
        QCOMPARE(page.size(), QSize(1224, 1584));
        // The red run red, the green one green, where their words are.
        const QRectF red = wordAt(*doc, 0, QStringLiteral("red"));
        QVERIFY(!red.isEmpty());
        QVERIFY(count(page, QRectF(red.topLeft() * 2, red.size() * 2).toAlignedRect(), Qt::red) > 20);
        const QRectF green = wordAt(*doc, 0, QStringLiteral("green"));
        QVERIFY(count(page, QRectF(green.topLeft() * 2, green.size() * 2).toAlignedRect(), QColor(0, 160, 0)) > 20);
        // The text within the margins: an inch from the left.
        const QRectF plain = wordAt(*doc, 0, QStringLiteral("Plain"));
        QVERIFY2(std::abs(plain.left() - 72) < 1.5, qPrintable(QString::number(plain.left())));
        QVERIFY2(plain.top() >= 72 - 0.5 && plain.top() < 80, qPrintable(QString::number(plain.top())));
        // Bold inks more than plain: "bold" against "and" (as wide, about).
        const QRectF bold = wordAt(*doc, 0, QStringLiteral("bold"));
        QVERIFY(bold.height() > 10 && bold.height() < 16);   // 11 points
        // 36 points: its line three times as tall.
        const QRectF big = wordAt(*doc, 0, QStringLiteral("Big"));
        QVERIFY2(big.height() > 3 * bold.height() * 0.8, qPrintable(QStringLiteral("%1 %2").arg(big.height()).arg(bold.height())));
        // Centred and to the right.
        const QRectF centred = wordAt(*doc, 0, QStringLiteral("Centred")).united(wordAt(*doc, 0, QStringLiteral("line")));
        QVERIFY2(std::abs(centred.center().x() - 306) < 4, qPrintable(QString::number(centred.center().x())));
        QRectF right;
        for (const docx::PagePart& p : doc->parts(0))
            if (p.text == QLatin1String("Right line")) right = p.words.last().second.boundingRect();
        QVERIFY2(std::abs(right.right() - 540) < 3, qPrintable(QString::number(right.right())));
        QVERIFY(doc->notShown().isEmpty());
    }

    // Styles: a heading's size, colour and boldness from styles.xml; the
    // headings listed, by their outline level or their style's name.
    void stylesAndHeadings()
    {
        Docx d;
        d.body = para("Introduction", "<w:pStyle w:val=\"Heading1\"/>") + para("Body text under it.") + para("Details", "<w:pStyle w:val=\"Sub\"/>")
                 + para("More body text.") + para(run("Second part"), "<w:pStyle w:val=\"Heading1\"/><w:pageBreakBefore/>");
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        QCOMPARE(doc->pageCount(), 2);
        const QList<docx::Heading>& h = doc->headings();
        QCOMPARE(h.size(), 3);
        QCOMPARE(h.at(0).text, QStringLiteral("Introduction"));
        QCOMPARE(h.at(0).level, 1);
        QCOMPARE(h.at(0).page, 0);
        QCOMPARE(h.at(1).text, QStringLiteral("Details"));
        QCOMPARE(h.at(1).level, 2);
        QCOMPARE(h.at(2).text, QStringLiteral("Second part"));
        QCOMPARE(h.at(2).page, 1);
        // 20 points, blue; the body 11, black.
        const QRectF title = wordAt(*doc, 0, QStringLiteral("Introduction"));
        const QRectF body = wordAt(*doc, 0, QStringLiteral("Body"));
        QVERIFY2(title.height() > body.height() * 1.6, qPrintable(QStringLiteral("%1 %2").arg(title.height()).arg(body.height())));
        const QImage page = doc->render(0, 2.0);
        QVERIFY(count(page, QRectF(title.topLeft() * 2, title.size() * 2).toAlignedRect(), Qt::blue) > 50);
        QCOMPARE(count(page, QRectF(body.topLeft() * 2, body.size() * 2).toAlignedRect(), Qt::blue), 0);
        // Its space before: 12 points above it, on top of the page's margin.
        QVERIFY2(title.top() > 72 && title.top() < 72 + 20, qPrintable(QString::number(title.top())));
    }

    // Lists: numbered, lettered within, bulleted; their labels as the
    // levels say, their text where the indent says, a list started over.
    void listsNumbered()
    {
        Docx d;
        d.numbering =
            "<w:abstractNum w:abstractNumId=\"0\">"
            "<w:lvl w:ilvl=\"0\"><w:start w:val=\"1\"/><w:numFmt w:val=\"decimal\"/><w:lvlText w:val=\"%1.\"/><w:pPr><w:ind w:left=\"720\" w:hanging=\"360\"/></w:pPr></w:lvl>"
            "<w:lvl w:ilvl=\"1\"><w:start w:val=\"1\"/><w:numFmt w:val=\"lowerLetter\"/><w:lvlText w:val=\"%2)\"/><w:pPr><w:ind w:left=\"1440\" w:hanging=\"360\"/></w:pPr></w:lvl>"
            "<w:lvl w:ilvl=\"2\"><w:start w:val=\"1\"/><w:numFmt w:val=\"upperRoman\"/><w:lvlText w:val=\"%1.%2.%3\"/><w:pPr><w:ind w:left=\"2160\" w:hanging=\"720\"/></w:pPr></w:lvl>"
            "</w:abstractNum>"
            "<w:abstractNum w:abstractNumId=\"1\"><w:lvl w:ilvl=\"0\"><w:numFmt w:val=\"bullet\"/><w:lvlText w:val=\"\xef\x82\xb7\"/>"
            "<w:pPr><w:ind w:left=\"720\" w:hanging=\"360\"/></w:pPr><w:rPr><w:rFonts w:ascii=\"Symbol\" w:hAnsi=\"Symbol\"/></w:rPr></w:lvl></w:abstractNum>"
            "<w:num w:numId=\"1\"><w:abstractNumId w:val=\"0\"/></w:num>"
            "<w:num w:numId=\"2\"><w:abstractNumId w:val=\"1\"/></w:num>"
            "<w:num w:numId=\"3\"><w:abstractNumId w:val=\"0\"/><w:lvlOverride w:ilvl=\"0\"><w:startOverride w:val=\"7\"/></w:lvlOverride></w:num>";
        const auto item = [](const QString& text, int num, int level) {
            return para(text, "<w:numPr><w:ilvl w:val=\"" + QByteArray::number(level) + "\"/><w:numId w:val=\"" + QByteArray::number(num) + "\"/></w:numPr>");
        };
        d.body = item("First", 1, 0) + item("Second", 1, 0) + item("Inner", 1, 1) + item("Inner2", 1, 1) + item("Deep", 1, 2) + item("Third", 1, 0)
                 + item("Dot", 2, 0) + item("Seventh", 3, 0);
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        const QString text = doc->pageText(0);
        for (const char* line : {"1.\tFirst", "2.\tSecond", "a)\tInner", "b)\tInner2", "2.b.I\tDeep", "3.\tThird", "•\tDot", "7.\tSeventh"})
            QVERIFY2(text.contains(QString::fromUtf8(line)), qPrintable(QString::fromUtf8(line) + QLatin1String(" in ") + text));
        // The text at the indent (half an inch in, past the page's inch),
        // the label a quarter of an inch before it.
        const QRectF first = wordAt(*doc, 0, QStringLiteral("First"));
        QVERIFY2(std::abs(first.left() - 108) < 1.5, qPrintable(QString::number(first.left())));
        const QRectF label = wordAt(*doc, 0, QStringLiteral("1."));
        QVERIFY2(std::abs(label.left() - 90) < 1.5, qPrintable(QString::number(label.left())));
        QVERIFY2(std::abs(wordAt(*doc, 0, QStringLiteral("Inner")).left() - 144) < 1.5, qPrintable(QString::number(wordAt(*doc, 0, QStringLiteral("Inner")).left())));
        QVERIFY2(std::abs(wordAt(*doc, 0, QStringLiteral("Deep")).left() - 180) < 1.5, qPrintable(QString::number(wordAt(*doc, 0, QStringLiteral("Deep")).left())));
    }

    // Tables: their cells' text, borders, a shaded cell, cells merged
    // across and down.
    void tablesDrawn()
    {
        Docx d;
        const auto cell = [](const QString& text, const QByteArray& tcPr = QByteArray()) {
            return "<w:tc><w:tcPr><w:tcW w:w=\"2880\" w:type=\"dxa\"/>" + tcPr + "</w:tcPr>" + para(text) + "</w:tc>";
        };
        d.body = para("Before the table.")
                 + "<w:tbl><w:tblPr><w:tblStyle w:val=\"Grid\"/><w:tblW w:w=\"8640\" w:type=\"dxa\"/></w:tblPr>"
                   "<w:tblGrid><w:gridCol w:w=\"2880\"/><w:gridCol w:w=\"2880\"/><w:gridCol w:w=\"2880\"/></w:tblGrid>"
                   "<w:tr>" + cell("Alpha") + cell("Beta", "<w:shd w:val=\"clear\" w:color=\"auto\" w:fill=\"FFFF00\"/>") + cell("Gamma") + "</w:tr>"
                   "<w:tr>" + cell("Wide", "<w:gridSpan w:val=\"2\"/>") + cell("Tall", "<w:vMerge w:val=\"restart\"/>") + "</w:tr>"
                   "<w:tr>" + cell("Delta") + cell("Epsilon") + cell("", "<w:vMerge/>") + "</w:tr>"
                   "</w:tbl>"
                 + para("After the table.");
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        const QString text = doc->pageText(0);
        for (const char* w : {"Alpha", "Beta", "Gamma", "Wide", "Tall", "Delta", "Epsilon", "After the table."}) QVERIFY2(text.contains(QLatin1String(w)), w);
        // The cells' paragraphs are cells.
        int cells = 0;
        for (const docx::PagePart& p : doc->parts(0)) cells += p.kind == docx::PagePart::Cell ? 1 : 0;
        QCOMPARE(cells, 7);
        // Columns two inches wide from the margin: Beta's in the second.
        const QRectF alpha = wordAt(*doc, 0, QStringLiteral("Alpha"));
        const QRectF beta = wordAt(*doc, 0, QStringLiteral("Beta"));
        const QRectF gamma = wordAt(*doc, 0, QStringLiteral("Gamma"));
        QVERIFY2(alpha.left() > 72 && alpha.left() < 72 + 12, qPrintable(QString::number(alpha.left())));
        QVERIFY2(beta.left() > 72 + 144 && beta.left() < 72 + 144 + 12, qPrintable(QString::number(beta.left())));
        QVERIFY2(gamma.left() > 72 + 288 && gamma.left() < 72 + 288 + 12, qPrintable(QString::number(gamma.left())));
        // Below the paragraph before it, above the one after.
        QVERIFY(alpha.top() > wordAt(*doc, 0, QStringLiteral("Before")).bottom());
        QVERIFY(wordAt(*doc, 0, QStringLiteral("After")).top() > wordAt(*doc, 0, QStringLiteral("Delta")).bottom());
        // The merged cell across: Wide in the first column, Tall in the
        // third; down: nothing of Tall's row's third cell left.
        QVERIFY(wordAt(*doc, 0, QStringLiteral("Tall")).left() > 72 + 288);
        const QImage page = doc->render(0, 2.0);
        // The shaded cell yellow; the borders drawn: a dark line between
        // the first and the second column.
        QVERIFY(count(page, QRectF((beta.topLeft() + QPointF(-4, 0)) * 2, QSizeF(4, beta.height()) * 2).toAlignedRect(), Qt::yellow) > 10);
        const int x = qRound((72 + 144) * 2.0);
        int dark = 0;
        for (int dx = -2; dx <= 2; ++dx) dark += inked(page, QRect(x + dx, qRound(alpha.top() * 2), 1, qRound(alpha.height() * 2)));
        QVERIFY2(dark > alpha.height(), qPrintable(QString::number(dark)));
        // No border where the merged cell spans two columns.
        const QRectF wide = wordAt(*doc, 0, QStringLiteral("Wide"));
        int across = 0;
        for (int dx = -2; dx <= 2; ++dx) across += inked(page, QRect(x + dx, qRound((wide.top() + 2) * 2), 1, qRound((wide.height() - 4) * 2)));
        QCOMPARE(across, 0);
    }

    // Page breaks, sections of their own page size and margins, a page full
    // going on to the next.
    void pagesAndSections()
    {
        Docx d;
        d.body = para("Page one.") + para(run("Still one.") + "<w:r><w:br w:type=\"page\"/></w:r>" + run("Page two."))
                 + para(run("End of the first section."), "<w:sectPr><w:pgSz w:w=\"12240\" w:h=\"15840\"/>"
                                                          "<w:pgMar w:top=\"1440\" w:right=\"1440\" w:bottom=\"1440\" w:left=\"1440\" w:header=\"720\" w:footer=\"720\" w:gutter=\"0\"/></w:sectPr>")
                 + para("Landscape page.");
        // The last section A4 across, two-inch margins on the left.
        d.lastSection = "<w:sectPr><w:pgSz w:w=\"16838\" w:h=\"11906\" w:orient=\"landscape\"/>"
                        "<w:pgMar w:top=\"720\" w:right=\"720\" w:bottom=\"720\" w:left=\"2880\" w:header=\"360\" w:footer=\"360\" w:gutter=\"0\"/></w:sectPr>";
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        QCOMPARE(doc->pageCount(), 3);
        QCOMPARE(doc->pageSize(0), QSizeF(612, 792));
        QCOMPARE(doc->pageSize(1), QSizeF(612, 792));
        QVERIFY(std::abs(doc->pageSize(2).width() - 841.9) < 0.1 && std::abs(doc->pageSize(2).height() - 595.3) < 0.1);
        QCOMPARE(doc->largestPageSize().width(), doc->pageSize(2).width());
        QVERIFY(doc->pageText(0).contains("Page one.") && doc->pageText(0).contains("Still one."));
        QVERIFY(doc->pageText(1).contains("Page two.") && doc->pageText(1).contains("End of the first section."));
        QVERIFY(doc->pageText(2).contains("Landscape page."));
        QVERIFY(!doc->pageText(0).contains("Page two."));
        QVERIFY2(std::abs(wordAt(*doc, 2, QStringLiteral("Landscape")).left() - 144) < 1.5, qPrintable(QString::number(wordAt(*doc, 2, QStringLiteral("Landscape")).left())));
        QVERIFY2(std::abs(wordAt(*doc, 2, QStringLiteral("Landscape")).top() - 36) < 3, qPrintable(QString::number(wordAt(*doc, 2, QStringLiteral("Landscape")).top())));
        QCOMPARE(doc->render(2, 1.0).size(), QSize(842, 596));
        QVERIFY(doc->render(3, 1.0).isNull());
        QVERIFY(doc->render(-1, 1.0).isNull());
        QCOMPARE(doc->find(QStringLiteral("page")), (QList<std::pair<int, int>>{{0, 1}, {1, 1}, {2, 1}}));

        // Two hundred paragraphs: on as many pages as they take, each line
        // within the margins, none lost.
        Docx many;
        for (int i = 0; i < 200; ++i) many.body += para(QStringLiteral("Line %1 of the long document.").arg(i + 1));
        const auto longDoc = readDocx(many.build());
        QVERIFY(longDoc != nullptr);
        QVERIFY2(longDoc->pageCount() >= 4 && longDoc->pageCount() <= 6, qPrintable(QString::number(longDoc->pageCount())));
        QString all;
        for (int p = 0; p < longDoc->pageCount(); ++p) {
            all += longDoc->pageText(p);
            for (const docx::PagePart& part : longDoc->parts(p)) {
                const QRectF r = part.outline.boundingRect();
                QVERIFY2(r.top() >= 72 - 0.5 && r.bottom() <= 792 - 72 + 0.5, qPrintable(QStringLiteral("page %1: %2 %3").arg(p).arg(r.top()).arg(r.bottom())));
            }
        }
        for (int i = 0; i < 200; ++i) QVERIFY(all.contains(QStringLiteral("Line %1 of").arg(i + 1)));
    }

    // Headers and footers: the default one, the first page's, a page's
    // number and the count of pages in their fields.
    void headersAndFooters()
    {
        Docx d;
        d.body = para("One") + para(run("Two"), "<w:pageBreakBefore/>") + para(run("Three"), "<w:pageBreakBefore/>");
        d.lastSection = sectPr(612, 792, 72,
                               "<w:headerReference w:type=\"default\" r:id=\"rIdH1\"/><w:headerReference w:type=\"first\" r:id=\"rIdH2\"/>"
                               "<w:footerReference w:type=\"default\" r:id=\"rIdF1\"/><w:titlePg/>");
        d.rels = rel("rIdH1", "header", "header1.xml") + rel("rIdH2", "header", "header2.xml") + rel("rIdF1", "footer", "footer1.xml");
        d.extra << zip::Entry{QStringLiteral("word/header1.xml"), headerPart("hdr", para(run("RUNNING HEAD", "<w:sz w:val=\"40\"/>")))};
        d.extra << zip::Entry{QStringLiteral("word/header2.xml"), headerPart("hdr", para(QString()))};
        d.extra << zip::Entry{QStringLiteral("word/footer1.xml"),
                              headerPart("ftr", para(run("Page ")
                                                         + "<w:r><w:fldChar w:fldCharType=\"begin\"/></w:r><w:r><w:instrText> PAGE </w:instrText></w:r>"
                                                           "<w:r><w:fldChar w:fldCharType=\"separate\"/></w:r><w:r><w:t>9</w:t></w:r><w:r><w:fldChar w:fldCharType=\"end\"/></w:r>"
                                                         + run(" of ") + "<w:fldSimple w:instr=\" NUMPAGES \"><w:r><w:t>9</w:t></w:r></w:fldSimple>",
                                                     "<w:jc w:val=\"center\"/>"))};
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        QCOMPARE(doc->pageCount(), 3);
        // The header's text is not the body's.
        QVERIFY(!doc->pageText(1).contains("RUNNING"));
        const QImage first = doc->render(0, 2.0), second = doc->render(1, 2.0), third = doc->render(2, 2.0);
        // The header between the page's top and its text: on pages 2 and 3,
        // not on the first, whose own header is empty.
        const QRect head(72 * 2, 36 * 2, 468 * 2, 30 * 2);
        QCOMPARE(inked(first, head), 0);
        QVERIFY(inked(second, head) > 200);
        QCOMPARE(inked(second, head), inked(third, head));
        // The footer: "Page 2 of 3", "Page 3 of 3" - the number its own.
        // (None on the first page: a first page of its own has the first
        // page's footer, and the document names none, as in Word.)
        const QRect foot(0, (792 - 36 - 20) * 2, 612 * 2, 20 * 2);
        QCOMPARE(inked(first, foot), 0);
        QVERIFY(inked(second, foot) > 100);
        QVERIFY(second.copy(foot) != third.copy(foot));
        // The same footer with the number 3 where 2 was: as wide.
        const auto inkedColumns = [&foot](const QImage& image) {
            int left = image.width(), right = 0;
            for (int x = 0; x < image.width(); ++x)
                if (inked(image, QRect(x, foot.top(), 1, foot.height())) > 0) {
                    left = std::min(left, x);
                    right = std::max(right, x);
                }
            return right - left;
        };
        QVERIFY(std::abs(inkedColumns(second) - inkedColumns(third)) < 6);
    }

    // Pictures: drawn where they are, as large as they say; one missing, in
    // EMF, or asking for too many pixels: a box in its place, and said.
    void picturesDrawn()
    {
        Docx d;
        d.body = para("Above.") + para(pictureRun("rIdP1", 144, 72)) + para("Between.") + para(pictureRun("rIdP2", 100, 50, "Missing one"))
                 + para(pictureRun("rIdP3", 100, 50, "An EMF")) + para(pictureRun("rIdP4", 100, 50, "Too big"))
                 + para(pictureRun("rIdP1", 2000, 1000, "Too wide for the page"));
        d.rels = rel("rIdP1", "image", "media/image1.png") + rel("rIdP2", "image", "media/none.png") + rel("rIdP3", "image", "media/image3.emf")
                 + rel("rIdP4", "image", "media/image4.png");
        d.extra << zip::Entry{QStringLiteral("word/media/image1.png"), png(Qt::red, QSize(40, 20))};
        d.extra << zip::Entry{QStringLiteral("word/media/image3.emf"), QByteArray(64, '\x01')};
        d.extra << zip::Entry{QStringLiteral("word/media/image4.png"), bigPng(12000, 9000)};
        QElapsedTimer clock;
        clock.start();
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        QVERIFY2(clock.elapsed() < 5000, qPrintable(QString::number(clock.elapsed())));
        QList<docx::PagePart> pictures;
        for (int p = 0; p < doc->pageCount(); ++p)
            for (const docx::PagePart& part : doc->parts(p))
                if (part.kind == docx::PagePart::Picture) pictures << part;
        QCOMPARE(pictures.size(), 5);
        QCOMPARE(pictures.first().text, QStringLiteral("A red box"));
        const QRectF at = pictures.first().outline.boundingRect();
        QVERIFY2(std::abs(at.width() - 144) < 0.5 && std::abs(at.height() - 72) < 0.5, qPrintable(QStringLiteral("%1 %2").arg(at.width()).arg(at.height())));
        QVERIFY2(std::abs(at.left() - 72) < 1, qPrintable(QString::number(at.left())));
        const QImage page = doc->render(0, 1.0);
        QVERIFY(count(page, at.adjusted(4, 4, -4, -4).toAlignedRect(), Qt::red, 10) > 120 * 60);
        // Below "Above." and above "Between.".
        QVERIFY(at.top() >= wordAt(*doc, 0, QStringLiteral("Above.")).bottom() - 0.5);
        QVERIFY(at.bottom() <= wordAt(*doc, 0, QStringLiteral("Between.")).top() + 0.5);
        // The one too wide: as wide as the text.
        const QRectF wide = pictures.last().outline.boundingRect();
        QVERIFY2(std::abs(wide.width() - 468) < 0.5, qPrintable(QString::number(wide.width())));
        const QString said = doc->notShown().join(QLatin1Char('\n'));
        QVERIFY2(said.contains("missing") && said.contains("EMF") && said.contains("million pixels"), qPrintable(said));
    }

    // What is not read as Word draws it falls back to its text: text
    // boxes, equations, content controls, fields' results, footnotes.
    void whatIsNotDrawnFallsBackToItsText()
    {
        Docx d;
        d.body = para(run("Before the box.")
                      + "<w:r><mc:AlternateContent><mc:Choice Requires=\"wps\"><w:drawing/></mc:Choice><mc:Fallback><w:pict><v:shape><v:textbox>"
                        "<w:txbxContent>" + para("Text in a box.") + "</w:txbxContent></v:textbox></v:shape></w:pict></mc:Fallback></mc:AlternateContent></w:r>")
                 + para(run("E = ") + "<m:oMath><m:r><m:t>mc</m:t></m:r><m:sSup><m:e><m:r><m:t>2</m:t></m:r></m:e></m:sSup></m:oMath>")
                 + "<w:sdt><w:sdtPr/><w:sdtContent>" + para("Inside a control.") + "</w:sdtContent></w:sdt>"
                 + para(run("Date: ") + "<w:r><w:fldChar w:fldCharType=\"begin\"/></w:r><w:r><w:instrText> DATE </w:instrText></w:r>"
                        "<w:r><w:fldChar w:fldCharType=\"separate\"/></w:r><w:r><w:t>1 May</w:t></w:r><w:r><w:fldChar w:fldCharType=\"end\"/></w:r>")
                 + para(run("Noted") + "<w:r><w:footnoteReference w:id=\"2\"/></w:r>" + run(" here."))
                 + "<w:customXml><w:unknownThing><w:r><w:t>Odd text.</w:t></w:r></w:unknownThing></w:customXml>"
                 + para(run("Kept") + "<w:del><w:r><w:delText>Gone</w:delText></w:r></w:del>" + "<w:ins><w:r><w:t> added</w:t></w:r></w:ins>");
        d.rels = rel("rIdFn", "footnotes", "footnotes.xml");
        d.extra << zip::Entry{QStringLiteral("word/footnotes.xml"),
                              "<?xml version=\"1.0\"?><w:footnotes " + QByteArray(kNs) + "><w:footnote w:id=\"2\">" + para(run("The note's text.")) + "</w:footnote></w:footnotes>"};
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        const QString text = doc->pageText(0);
        for (const char* t : {"Text in a box.", "E = mc2", "Inside a control.", "Date: 1 May", "Noted1 here.", "The note's text.", "Odd text.", "Kept added"})
            QVERIFY2(text.contains(QLatin1String(t)), qPrintable(QLatin1String(t) + QLatin1String(" in ") + text));
        QVERIFY(!text.contains("DATE") && !text.contains("Gone"));
        const QString said = doc->notShown().join(QLatin1Char('\n'));
        QVERIFY2(said.contains("text boxes") && said.contains("equations") && said.contains("footnotes"), qPrintable(said));
    }

    // What a malformed file says - numbers out of all reason, references
    // to nothing, styles based on each other, elements nested ten thousand
    // deep - is read without a crash, in reason.
    void malformedDocumentsAreHeld()
    {
        Docx d;
        d.styles = QByteArray(kStyles) + "<w:style w:type=\"paragraph\" w:styleId=\"A\"><w:basedOn w:val=\"B\"/></w:style>"
                                         "<w:style w:type=\"paragraph\" w:styleId=\"B\"><w:basedOn w:val=\"A\"/><w:rPr><w:sz w:val=\"-5\"/></w:rPr></w:style>";
        d.numbering = "<w:abstractNum w:abstractNumId=\"0\"><w:lvl w:ilvl=\"99\"><w:start w:val=\"-2147483648\"/><w:numFmt w:val=\"upperRoman\"/>"
                      "<w:lvlText w:val=\"%1%9%0%%\"/></w:lvl></w:abstractNum><w:num w:numId=\"1\"><w:abstractNumId w:val=\"0\"/></w:num>"
                      "<w:num w:numId=\"2\"><w:abstractNumId w:val=\"77\"/></w:num>";
        d.body = para("Cycle", "<w:pStyle w:val=\"A\"/>") + para("List", "<w:numPr><w:ilvl w:val=\"999999\"/><w:numId w:val=\"1\"/></w:numPr>")
                 + para("Nowhere", "<w:numPr><w:ilvl w:val=\"0\"/><w:numId w:val=\"2\"/></w:numPr>")
                 + para(run("Huge", "<w:sz w:val=\"99999999999\"/><w:spacing w:val=\"1e300\"/>"),
                        "<w:ind w:left=\"-99999999\" w:right=\"99999999\" w:hanging=\"1e30\"/><w:spacing w:before=\"1e20\" w:line=\"-5\" w:lineRule=\"exact\"/>")
                 + "<w:tbl><w:tblGrid><w:gridCol w:w=\"-100\"/></w:tblGrid><w:tr><w:tc><w:tcPr><w:gridSpan w:val=\"2147483647\"/><w:vMerge/></w:tcPr>"
                 + para("Cell") + "</w:tc></w:tr><w:tr/></w:tbl><w:tbl/>"
                 + para(run("Field") + "<w:r><w:fldChar w:fldCharType=\"end\"/><w:fldChar w:fldCharType=\"separate\"/></w:r>"
                        + "<w:r><w:fldChar w:fldCharType=\"begin\"/></w:r>" + run("swallowed"))
                 + para(pictureRun("rIdNone", 1e9, -5) + pictureRun("", 0, 0));
        d.lastSection = "<w:sectPr><w:pgSz w:w=\"-5\" w:h=\"1e30\"/><w:pgMar w:top=\"99999999\" w:bottom=\"99999999\" w:left=\"-7\" w:right=\"nan\"/>"
                        "<w:headerReference w:type=\"default\" r:id=\"nothing\"/><w:cols w:num=\"999\"/></w:sectPr>";
        QElapsedTimer clock;
        clock.start();
        QString why;
        const auto doc = readDocx(d.build(), &why);
        QVERIFY2(doc != nullptr, qPrintable(why));
        QVERIFY2(clock.elapsed() < 10000, qPrintable(QString::number(clock.elapsed())));
        QVERIFY(doc->pageCount() >= 1 && doc->pageCount() < 1000);
        for (int p = 0; p < doc->pageCount(); ++p) {
            const QSizeF s = doc->pageSize(p);
            QVERIFY(s.width() >= 36 && s.height() >= 36 && s.width() <= 15840 && s.height() <= 15840);
        }
        QVERIFY(!doc->render(0, 0.25).isNull());
        // (A page 36 points wide, with room for a line: its text over many.)
        QString all;
        for (int p = 0; p < doc->pageCount(); ++p) all += doc->pageText(p);
        QVERIFY2(all.contains("Cycle") && all.contains("Cell") && all.contains("Field"), qPrintable(all));
        QVERIFY(!all.contains("swallowed"));

        // Nested past reason: refused, not a stack overflow.
        QByteArray deep;
        for (int i = 0; i < 10000; ++i) deep += "<w:sdt><w:sdtContent>";
        Docx nested;
        nested.body = deep;
        QVERIFY(readDocx(nested.build(), &why) == nullptr);
        QVERIFY2(why.contains("deep"), qPrintable(why));
        // Tables in tables in tables: their text, as far down as they go.
        QByteArray tables = para("Innermost");
        for (int i = 0; i < 40; ++i) tables = "<w:tbl><w:tblGrid><w:gridCol w:w=\"2000\"/></w:tblGrid><w:tr><w:tc>" + tables + "</w:tc></w:tr></w:tbl>" + para(QString());
        Docx inTables;
        inTables.body = tables;
        clock.restart();
        const auto deepTables = readDocx(inTables.build(), &why);
        QVERIFY2(deepTables != nullptr, qPrintable(why));
        QVERIFY(deepTables->pageText(0).contains("Innermost"));
        QVERIFY2(clock.elapsed() < 10000, qPrintable(QString::number(clock.elapsed())));
    }

    // A document cut and scrambled at random is read, or said not to be,
    // each in reason - never a crash or a hang.
    void scrambledDocumentsAreHeld()
    {
        Docx d;
        d.numbering = "<w:abstractNum w:abstractNumId=\"0\"><w:lvl w:ilvl=\"0\"><w:numFmt w:val=\"decimal\"/><w:lvlText w:val=\"%1.\"/></w:lvl></w:abstractNum>"
                      "<w:num w:numId=\"1\"><w:abstractNumId w:val=\"0\"/></w:num>";
        d.body = para("Heading", "<w:pStyle w:val=\"Heading1\"/>") + para("Item", "<w:numPr><w:ilvl w:val=\"0\"/><w:numId w:val=\"1\"/></w:numPr>")
                 + "<w:tbl><w:tblPr><w:tblStyle w:val=\"Grid\"/></w:tblPr><w:tblGrid><w:gridCol w:w=\"2000\"/><w:gridCol w:w=\"2000\"/></w:tblGrid>"
                   "<w:tr><w:tc>" + para("a") + "</w:tc><w:tc><w:tcPr><w:vMerge w:val=\"restart\"/></w:tcPr>" + para("b") + "</w:tc></w:tr>"
                   "<w:tr><w:tc><w:tcPr><w:gridSpan w:val=\"2\"/></w:tcPr>" + para("c") + "</w:tc></w:tr></w:tbl>"
                 + para(run("x") + "<w:r><w:br w:type=\"page\"/></w:r>" + pictureRun("rIdP1", 50, 50)) + para("End", "<w:sectPr/>") + para("Last");
        d.rels = rel("rIdP1", "image", "media/image1.png");
        d.extra << zip::Entry{QStringLiteral("word/media/image1.png"), png(Qt::blue, QSize(8, 8))};
        const QByteArray bytes = d.build();
        QList<zip::Entry> entries = zip::read(bytes);
        QByteArray xml;
        for (const zip::Entry& e : entries)
            if (e.name == QLatin1String("word/document.xml")) xml = e.data;
        QVERIFY(!xml.isEmpty());
        QRandomGenerator random(20261212);
        QElapsedTimer clock;
        clock.start();
        int read = 0;
        for (int round = 0; round < 300; ++round) {
            QByteArray mutated = xml;
            const int edits = 1 + random.bounded(6);
            for (int e = 0; e < edits; ++e) {
                const int at = random.bounded(int(mutated.size()));
                switch (random.bounded(4)) {
                case 0: mutated.remove(at, random.bounded(1, 40)); break;   // cut
                case 1: mutated.insert(at, mutated.mid(random.bounded(int(mutated.size())), random.bounded(1, 80))); break;   // copied in
                case 2: mutated[at] = char(random.bounded(32, 127)); break;
                default: mutated.truncate(at); break;
                }
            }
            QList<zip::Entry> changed = entries;
            for (zip::Entry& e : changed)
                if (e.name == QLatin1String("word/document.xml")) e.data = mutated;
            QString why;
            const auto doc = readDocx(zip::write(changed), &why);
            if (doc != nullptr) {
                ++read;
                for (int p = 0; p < std::min(doc->pageCount(), 3); ++p) {
                    QVERIFY(!doc->render(p, 0.2).isNull());
                    doc->parts(p);
                }
            } else {
                QVERIFY(!why.isEmpty());
            }
        }
        QVERIFY(read > 0);
        QVERIFY2(clock.elapsed() < 120000, qPrintable(QString::number(clock.elapsed())));
    }

    // A document of more text than is laid out: the rest left out, and
    // said; read in reason.
    void aHugeDocumentIsCut()
    {
        Docx d;
        d.body.reserve(160000 * 64);
        for (int i = 0; i < 160000; ++i) d.body += para(run("w"));
        QElapsedTimer clock;
        clock.start();
        QString why;
        const auto doc = readDocx(d.build(), &why);
        QVERIFY2(doc != nullptr, qPrintable(why));
        QVERIFY2(doc->notShown().join(QLatin1Char(' ')).contains("the rest of the document"), qPrintable(doc->notShown().join(QLatin1Char(' '))));
        QVERIFY2(clock.elapsed() < 120000, qPrintable(QString::number(clock.elapsed())));
        QVERIFY(doc->pageCount() > 100);
        QVERIFY(!doc->render(doc->pageCount() - 1, 1.0).isNull());
    }

    // A part of a page drawn is that part of the page drawn whole.
    void aPieceIsThatPartOfThePage()
    {
        Docx d;
        d.body = para(run("Some text to draw, ") + run("in red", "<w:color w:val=\"FF0000\"/>")) + para(pictureRun("rIdP1", 100, 100));
        d.rels = rel("rIdP1", "image", "media/image1.png");
        d.extra << zip::Entry{QStringLiteral("word/media/image1.png"), png(Qt::blue, QSize(30, 30))};
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        const QImage whole = doc->render(0, 3.0);
        const QRect piece(150, 180, 420, 300);
        const QImage part = doc->render(0, 3.0, piece);
        QCOMPARE(part.size(), piece.size());
        int differ = 0;
        const QImage want = whole.copy(piece);
        for (int y = 0; y < piece.height(); ++y)
            for (int x = 0; x < piece.width(); ++x) differ += near(part.pixelColor(x, y), want.pixelColor(x, y), 24) ? 0 : 1;
        QVERIFY2(differ < piece.width() * piece.height() / 500, qPrintable(QString::number(differ)));
        // Past the page: none; more than one image holds: none.
        QVERIFY(doc->render(0, 3.0, QRect(5000, 5000, 10, 10)).isNull());
        QVERIFY(doc->render(0, 1000.0, QRect(0, 0, 20000, 20000)).isNull());
        // Into a painter: where placed() says, its aspect kept.
        QImage target(400, 400, QImage::Format_ARGB32_Premultiplied);
        target.fill(Qt::black);
        {
            QPainter p(&target);
            doc->render(0, &p, QRectF(0, 0, 400, 400));
        }
        const QRectF at = doc->placed(0, QRectF(0, 0, 400, 400));
        QVERIFY(std::abs(at.height() - 400) < 0.5 && std::abs(at.width() - 400 * 612.0 / 792) < 0.5);
        QCOMPARE(target.pixelColor(5, 200), QColor(Qt::black));
        QCOMPARE(target.pixelColor(200, 395), QColor(Qt::white));
    }

    // The tab: its pages, thumbnails and headings; its page field; zoom and
    // both fits; found; read again as the file changes; saved as a copy.
    void opensInATab()
    {
        QucsApp app(false);
        MainGuard guard(&app);
        app.resize(1200, 800);
        app.show();
        const QString file = dir.filePath("workspace/report.docx");
        const auto docOf = [](int pages, bool landscapeLast = false) {
            // (Landscape last: the last page a section of its own.)
            Docx d;
            for (int i = 0; i < pages; ++i) {
                const bool sectionStarts = landscapeLast && i == pages - 1;
                d.body += para(QStringLiteral("Chapter %1").arg(i + 1), i == 0 || sectionStarts ? QByteArray("<w:pStyle w:val=\"Heading1\"/>")
                                                                                                : QByteArray("<w:pStyle w:val=\"Heading1\"/><w:pageBreakBefore/>"))
                          + para(i == 1 ? QStringLiteral("The measured result.") : QStringLiteral("Some text."),
                                 landscapeLast && i == pages - 2 ? sectPr() : QByteArray());
            }
            if (landscapeLast) d.lastSection = sectPr(842, 595);
            return d.build();
        };
        QVERIFY(writeFile(file, docOf(3)));
        QVERIFY(app.gotoPage(file));
        auto* doc = qobject_cast<DocxDoc*>(app.DocumentTab->currentWidget());
        QVERIFY(doc != nullptr);
        QVERIFY(QucsApp::isWordDocument(doc));
        QVERIFY(doc->problem().isEmpty());
        QCOMPARE(doc->pageCount(), 3);
        QCOMPARE(doc->thumbnails()->count(), 3);
        QCOMPARE(doc->headingsView()->topLevelItemCount(), 3);
        QCOMPARE(doc->headingsView()->topLevelItem(1)->text(0), QStringLiteral("Chapter 2"));
        QCOMPARE(doc->currentPage(), 0);
        QCOMPARE(doc->pageField()->text(), QStringLiteral("1"));
        QVERIFY(!doc->notShownButton()->isVisible());
        doc->nextPage();
        QCOMPARE(doc->currentPage(), 1);
        QCOMPARE(doc->pageField()->text(), QStringLiteral("2"));
        QCOMPARE(doc->thumbnails()->currentRow(), 1);
        doc->thumbnails()->setCurrentRow(2);
        QCOMPARE(doc->currentPage(), 2);
        doc->previousPage();
        QCOMPARE(doc->currentPage(), 1);
        // A heading clicked: its page.
        emit doc->headingsView()->itemClicked(doc->headingsView()->topLevelItem(2), 0);
        QCOMPARE(doc->currentPage(), 2);
        doc->goToPage(1);
        // The thumbnails drawn, a few at a time.
        QTRY_VERIFY(!doc->thumbnails()->item(2)->icon().pixmap(QSize(120, 165)).toImage().isNull());
        // The fits: Fit Width the page as wide as the view; Fit Page the
        // whole page in it.
        docx::PageView* view = doc->view();
        doc->fitPageButton()->click();
        QCOMPARE(view->fit(), docx::PageView::Fit::Page);
        QCOMPARE(doc->zoomBox()->currentIndex(), 1);
        QCOMPARE(doc->currentPage(), 1);
        QApplication::processEvents();
        QVERIFY2(view->viewport()->rect().contains(view->pageRect(1)),
                 qPrintable(QStringLiteral("%1 %2").arg(view->pageRect(1).height()).arg(view->viewport()->height())));
        QVERIFY(view->pageRect(1).height() >= view->viewport()->height() - 2 * 16 - 2);
        doc->fitWidthButton()->click();
        QCOMPARE(view->fit(), docx::PageView::Fit::Width);
        QCOMPARE(doc->zoomBox()->currentIndex(), 0);
        QCOMPARE(doc->currentPage(), 1);
        QVERIFY2(std::abs(view->pageRect(1).width() - (view->viewport()->width() - 2 * 16)) <= 2,
                 qPrintable(QStringLiteral("%1 %2").arg(view->pageRect(1).width()).arg(view->viewport()->width())));
        // A scale, kept on the page in sight.
        view->setZoom(1.5);
        QCOMPARE(doc->zoomBox()->currentText(), QStringLiteral("150%"));
        QCOMPARE(doc->currentPage(), 1);
        view->zoomStep(true);
        QCOMPARE(view->zoom(), 2.0);
        doc->showAll();
        QCOMPARE(view->fit(), docx::PageView::Fit::Page);
        doc->zoomToSelection();
        QCOMPARE(view->fit(), docx::PageView::Fit::Width);
        // Found: the pages with it, the first from the one in sight on.
        doc->goToPage(0);
        QCOMPARE(doc->find(QStringLiteral("measured result")), QList<int>{1});
        QCOMPARE(doc->currentPage(), 1);
        QVERIFY(doc->searchLabel()->text().contains("page 2"));
        QCOMPARE(doc->find(QStringLiteral("chapter")), (QList<int>{0, 1, 2}));
        QVERIFY(doc->find(QStringLiteral("nowhere")).isEmpty());
        QCOMPARE(doc->searchLabel()->text(), QStringLiteral("Not found"));
        // Copied: the page as a picture, its text.
        doc->copyPage();
        QCOMPARE(QApplication::clipboard()->image().width(), qRound(612 * 150 / 72.0));
        doc->copyPageText();
        QVERIFY(QApplication::clipboard()->text().contains("Chapter 2"));
        // Written again: read again, the page and the zoom kept; a page of
        // another size fitted by its own measure.
        view->setZoom(1.25);
        doc->goToPage(1);
        QSignalSpy reloaded(doc, &DocxDoc::reloaded);
        QVERIFY(writeFile(file, docOf(4, true)));
        QTRY_COMPARE(doc->pageCount(), 4);
        QCOMPARE(doc->currentPage(), 1);
        QCOMPARE(view->zoom(), 1.25);
        QCOMPARE(doc->thumbnails()->count(), 4);
        doc->zoomToSelection();
        // (The widest page, the last one across, as wide as the view.)
        QVERIFY2(std::abs(view->pageRect(3).width() - (view->viewport()->width() - 2 * 16)) <= 2,
                 qPrintable(QStringLiteral("%1 %2").arg(view->pageRect(3).width()).arg(view->viewport()->width())));
        QVERIFY(view->pageRect(1).width() < view->pageRect(3).width());
        // Not readable: said; readable again: shown.
        QVERIFY(writeFile(file, "not a document"));
        QTRY_VERIFY(!doc->problem().isEmpty());
        QVERIFY(writeFile(file, docOf(3)));
        QTRY_VERIFY(doc->problem().isEmpty());
        QCOMPARE(doc->pageCount(), 3);
        // Saved under another name: a copy of the file.
        const QString copy = dir.filePath("workspace/copy.docx");
        doc->setName(copy);
        QCOMPARE(doc->save(), 0);
        QCOMPARE(readFile(copy), readFile(file));
    }

    // For Claude: read_docx reads a document (open or not) - its pages'
    // text, headings, pictures, what is not drawn; finds in its text; draws
    // pages; refuses what is no Word document. show_docx opens it at a page
    // (by number, heading or step), a search's hit, a zoom or a region,
    // its sidebar, the pen. screenshot draws a page, open_document opens at
    // one, read_drawings reads the pen's strokes. Its tools in every turn
    // while one is open.
    void claudesTools()
    {
        QucsApp app(false);
        MainGuard guard(&app);
        app.resize(1100, 800);
        app.show();
        auto* control = app.findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        const auto call = [control](const QString& tool, const QJsonObject& args) { return control->callNow(tool, args, 30000); };
        const auto json = [](const QJsonObject& r) { return QJsonDocument::fromJson(QucsControl::textOf(r).section(QLatin1Char('\n'), 0, 0).toUtf8()).object(); };
        const auto failed = [](const QJsonObject& r) { return r.value("isError").toBool(); };
        const auto picture = [](const QJsonObject& r) {
            for (const QJsonValue& v : r.value("content").toArray())
                if (v.toObject().value("type").toString() == "image")
                    return QImage::fromData(QByteArray::fromBase64(v.toObject().value("data").toString().toLatin1()), "PNG");
            return QImage();
        };
        // Three pages under their headings; a picture on the second.
        Docx d;
        d.title = QStringLiteral("The report");
        const char* const headings[] = {"Introduction", "Measured results", "Discussion"};
        for (int i = 0; i < 3; ++i)
            d.body += para(QString::fromLatin1(headings[i]), i == 0 ? QByteArray("<w:pStyle w:val=\"Heading1\"/>")
                                                                    : QByteArray("<w:pStyle w:val=\"Heading1\"/><w:pageBreakBefore/>"))
                      + para(i == 1 ? QStringLiteral("The loss is 3 dB at the band's edge.") : QStringLiteral("Some text on page %1.").arg(i + 1))
                      + (i == 1 ? para(pictureRun("rIdPic", 100, 50)) : QByteArray());
        d.rels = rel("rIdPic", "image", "media/image1.png");
        d.extra << zip::Entry{QStringLiteral("word/media/image1.png"), png(Qt::red, QSize(20, 10))};
        const QString file = dir.filePath("workspace/claude.docx");
        QVERIFY(writeFile(file, d.build()));
        // Not open: read from its file.
        QJsonObject r = call("read_docx", {{"path", "claude.docx"}});
        QVERIFY2(!failed(r), qPrintable(QucsControl::textOf(r)));
        QJsonObject o = json(r);
        QCOMPARE(o.value("pages in all").toInt(), 3);
        QCOMPARE(o.value("title").toString(), QStringLiteral("The report"));
        QCOMPARE(o.value("page size").toString(), QStringLiteral("612 x 792 points"));
        QVERIFY(!o.contains("its tab"));
        const QJsonArray outline = o.value("headings").toArray();
        QCOMPARE(outline.size(), 3);
        QCOMPARE(outline.at(1).toObject().value("text").toString(), QStringLiteral("Measured results"));
        QCOMPARE(outline.at(1).toObject().value("page").toInt(), 2);
        QCOMPARE(outline.at(1).toObject().value("level").toInt(), 1);
        const QJsonArray pages = o.value("pages").toArray();
        QCOMPARE(pages.size(), 3);
        QVERIFY(pages.at(1).toObject().value("text").toString().contains("3 dB"));
        QCOMPARE(pages.at(1).toObject().value("pictures").toInt(), 1);
        QVERIFY(!pages.at(0).toObject().contains("pictures"));
        // Found: the lines with it; some pages; drawn.
        o = json(call("read_docx", {{"path", "claude.docx"}, {"search", "3 DB"}}));
        QCOMPARE(o.value("found").toArray().size(), 1);
        QCOMPARE(o.value("found").toArray().at(0).toObject().value("page").toInt(), 2);
        QVERIFY(json(call("read_docx", {{"path", "claude.docx"}, {"search", "nowhere"}})).value("note").toString().contains("Not found"));
        o = json(call("read_docx", {{"path", "claude.docx"}, {"pages", "2-9"}}));
        QCOMPARE(o.value("pages").toArray().size(), 2);
        QCOMPARE(o.value("pages").toArray().at(0).toObject().value("page").toInt(), 2);
        r = call("read_docx", {{"path", "claude.docx"}, {"pages", 2}, {"image", true}});
        QImage drawn = picture(r);
        QVERIFY(!drawn.isNull());
        QVERIFY(std::abs(double(drawn.width()) / drawn.height() - 612.0 / 792) < 0.02);
        r = call("read_docx", {{"path", "claude.docx"}, {"pages", 1}, {"image", true}, {"region", QJsonArray{0, 0, 1, 0.5}}});
        drawn = picture(r);
        QVERIFY(!drawn.isNull() && drawn.width() > drawn.height());
        // Refused: no such page, no such file, no Word document, none named.
        QVERIFY(failed(call("read_docx", {{"path", "claude.docx"}, {"pages", 9}})));
        QVERIFY(QucsControl::textOf(call("read_docx", {{"path", "missing.docx"}})).contains("There is no file"));
        QVERIFY(writeFile(dir.filePath("workspace/notes.txt"), "text"));
        QVERIFY(QucsControl::textOf(call("read_docx", {{"path", "notes.txt"}})).contains("is no Word document"));
        QVERIFY(QucsControl::textOf(call("read_docx", {})).contains("Which Word document?"));
        QVERIFY(!control->inEveryTurn().contains("read_docx"));
        // Opened at page 2, then driven.
        o = json(call("show_docx", {{"path", "claude.docx"}, {"page", 2}}));
        auto* doc = qobject_cast<DocxDoc*>(app.DocumentTab->currentWidget());
        QVERIFY(doc != nullptr);
        QCOMPARE(o.value("pages in all").toInt(), 3);
        QCOMPARE(o.value("page shown").toInt(), 2);
        QCOMPARE(o.value("under the heading").toString(), QStringLiteral("Measured results"));
        QCOMPARE(doc->currentPage(), 1);
        QCOMPARE(json(call("show_docx", {{"page", "next"}})).value("page shown").toInt(), 3);
        QVERIFY(json(call("show_docx", {{"page", "next"}})).value("done").toString().contains("Already the last page"));
        QCOMPARE(json(call("show_docx", {{"page", "first"}})).value("page shown").toInt(), 1);
        QCOMPARE(json(call("show_docx", {{"page", "Discussion"}})).value("page shown").toInt(), 3);
        QCOMPARE(json(call("show_docx", {{"page", "results"}})).value("page shown").toInt(), 2);
        QVERIFY(QucsControl::textOf(call("show_docx", {{"page", "Nowhere"}})).contains("No heading is Nowhere"));
        QVERIFY(failed(call("show_docx", {{"page", 7}})));
        QVERIFY(failed(call("show_docx", {{"zoom", "sideways"}})));
        QCOMPARE(doc->currentPage(), 1);   // (nothing done when an argument is wrong)
        // Found: the pages with it, the bar open; on to the next.
        o = json(call("show_docx", {{"page", 1}, {"find", "page"}}));
        QCOMPARE(o.value("hits").toArray().size(), 2);
        QCOMPARE(o.value("find bar").toObject().value("pages with it").toArray(), (QJsonArray{1, 3}));
        QVERIFY(doc->findShown());
        QCOMPARE(json(call("show_docx", {{"find_next", "next"}})).value("page shown").toInt(), 3);
        call("show_docx", {{"find", ""}});
        QVERIFY(!doc->findShown());
        QVERIFY(failed(call("show_docx", {{"find_next", "next"}})));
        // The zoom, a region, the sidebar, the page's text copied.
        QCOMPARE(json(call("show_docx", {{"zoom", "fit page"}})).value("zoom").toString(), QStringLiteral("fit page"));
        QCOMPARE(json(call("show_docx", {{"zoom", 150}})).value("zoom").toString(), QStringLiteral("150%"));
        o = json(call("show_docx", {{"page", 2}, {"region", QJsonArray{0, 0, 0.5, 0.25}}}));
        QVERIFY(o.value("done").toString().contains("Page 2"));
        QVERIFY(doc->view()->zoom() > 1.5);
        QCOMPARE(json(call("show_docx", {{"sidebar", false}})).value("sidebar shown").toBool(), false);
        QVERIFY(!doc->sidebarShown());
        call("show_docx", {{"page", 2}, {"copy", "text"}});
        QVERIFY(QApplication::clipboard()->text().contains("3 dB"));
        // Open: read as its tab shows it; its tools in every turn.
        o = json(call("read_docx", {}));
        QCOMPARE(o.value("its tab").toObject().value("page shown").toInt(), 2);
        QVERIFY(control->inEveryTurn().contains("read_docx") && control->inEveryTurn().contains("show_docx"));
        QVERIFY(control->readOnlyTools().contains("read_docx"));
        QVERIFY(control->autonomousTools().contains("show_docx"));
        // A page drawn by screenshot, its tab left as it is; a region.
        r = call("screenshot", {{"path", file}, {"page", 3}});
        QVERIFY2(!failed(r), qPrintable(QucsControl::textOf(r)));
        QVERIFY(!picture(r).isNull());
        QVERIFY(QucsControl::textOf(r).contains("page 3 of 3"));
        QCOMPARE(doc->currentPage(), 1);
        QVERIFY(failed(call("screenshot", {{"path", file}, {"page", 4}})));
        // The pen: taken up, a stroke read, cleared.
        o = json(call("show_docx", {{"pen", true}}));
        QVERIFY(doc->view()->penActive());
        QVERIFY(o.value("pen").toString().contains("taken up"));
        markup::Stroke stroke;
        stroke.on = docx::PageView::partOf(1);
        stroke.points = QPolygonF{QPointF(80, 120), QPointF(300, 122)};
        stroke.color = Qt::red;
        stroke.width = 2;
        doc->view()->addStroke(stroke);
        o = json(call("read_drawings", {{"path", file}}));
        const QJsonObject one = o.value("documents").toArray().at(0).toObject();
        QCOMPARE(one.value("measures").toString(), QStringLiteral("points from the page's top left"));
        QCOMPARE(one.value("strokes").toArray().size(), 1);
        QCOMPARE(one.value("strokes").toArray().at(0).toObject().value("page").toInt(), 2);
        QVERIFY(json(call("show_docx", {})).contains("drawings"));
        o = json(call("show_docx", {{"drawings", "clear"}}));
        QVERIFY(doc->view()->drawing().isEmpty());
        // Drawn as the mouse draws, by send_input on page 2: under the
        // loss's line, read as read_drawings reads it.
        const QRectF loss = wordAt(*doc->document(), 1, QStringLiteral("loss"));
        QVERIFY(!loss.isEmpty());
        r = call("send_input", {{"target", "page"}, {"page", 2}, {"click", QJsonArray{loss.left(), loss.bottom() + 1}},
                                {"drag_to", QJsonArray{loss.right() + 60, loss.bottom() + 1}}});
        QVERIFY2(!failed(r), qPrintable(QucsControl::textOf(r)));
        o = json(r);
        QCOMPARE(o.value("on").toString(), QStringLiteral("page 2 of claude.docx"));
        const QJsonArray drawnByInput = o.value("drawn").toArray();
        QCOMPARE(drawnByInput.size(), 1);
        QCOMPARE(drawnByInput.at(0).toObject().value("page").toInt(), 2);
        QVERIFY2(QJsonDocument(drawnByInput).toJson().contains("loss"), QJsonDocument(drawnByInput).toJson().constData());
        QCOMPARE(doc->view()->drawing().count(docx::PageView::partOf(1)), 1);
        QVERIFY(QucsControl::textOf(r).contains("page 2 from"));
        QVERIFY(failed(call("send_input", {{"target", "page"}, {"page", 9}, {"click", QJsonArray{10, 10}}})));
        o = json(call("show_docx", {{"pen", false}, {"drawings", "clear"}}));
        QVERIFY(!doc->view()->penActive());
        QVERIFY(doc->view()->drawing().isEmpty());
        // The right-click menu on a page: all the ⋯ has; an entry chosen;
        // the ⋯ through set_ui.
        o = json(call("context_menu", {{"on", QJsonObject{{"page", 3}}}}));
        QStringList entries;
        for (const QJsonValue& v : o.value("menu").toArray()) entries << v.toObject().value("entry").toString();
        for (const char* e : {"Copy the Page as a Picture", "Copy the Page's Text", "Fit Width", "Fit Page", "Reload", "Show in File Manager", "Copy Path"})
            QVERIFY2(entries.contains(QString::fromLatin1(e)), qPrintable(entries.join(" | ")));
        QCOMPARE(doc->currentPage(), 2);
        QApplication::clipboard()->clear();
        r = call("context_menu", {{"on", QJsonObject{{"page", 3}}}, {"choose", "Copy the Page's Text"}});
        QVERIFY2(!failed(r), qPrintable(QucsControl::textOf(r)));
        QTRY_VERIFY(QApplication::clipboard()->text().contains("Discussion"));
        QVERIFY(failed(call("context_menu", {{"on", QJsonObject{{"page", 9}}}})));
        QVERIFY(QucsControl::textOf(call("set_ui", {{"area", "document"}, {"press", "More > Nothing"}})).contains("Reload"));
        // Written by export_image: the page shown as a picture; some pages,
        // numbered; all of them as a PDF, its text kept as text; refused
        // what a Word document has not.
        doc->goToPage(1);
        o = json(call("export_image", {{"save_as", "page.png"}}));
        QCOMPARE(o.value("pages").toArray(), QJsonArray{2});
        QImage written(dir.filePath("workspace/page.png"));
        QCOMPARE(written.size(), QSize(1224, 1584));
        o = json(call("export_image", {{"path", file}, {"save_as", "part.jpg"}, {"pages", "1-2"}, {"scale", 1}, {"colours", "grayscale"}}));
        QCOMPARE(o.value("written").toArray().size(), 2);
        QVERIFY(QFileInfo::exists(dir.filePath("workspace/part-1.jpg")) && QFileInfo::exists(dir.filePath("workspace/part-2.jpg")));
        QCOMPARE(QImage(dir.filePath("workspace/part-2.jpg")).width(), 612);
        o = json(call("export_image", {{"path", file}, {"save_as", "all.pdf"}}));
        QCOMPARE(o.value("pages").toArray().size(), 3);
        const QByteArray pdfBytes = readFile(dir.filePath("workspace/all.pdf"));
        QVERIFY(pdfBytes.startsWith("%PDF"));
        QCOMPARE(int(pdfBytes.count("/Type /Page\n") + pdfBytes.count("/Type /Page\r") + pdfBytes.count("/Type /Page ")
                     + pdfBytes.count("/Type /Page/") + pdfBytes.count("/Type /Page>")), 3);
        QVERIFY(pdfBytes.contains("/Font"));
        QVERIFY(QucsControl::textOf(call("export_image", {{"path", file}, {"save_as", "x.png"}, {"slides", 1}})).contains("'pages'"));
        QVERIFY(failed(call("export_image", {{"path", file}, {"save_as", "x.svg"}})));
        QVERIFY(failed(call("export_image", {{"path", file}, {"save_as", "x.png"}, {"pages", 9}})));
        // Opened at a page by open_document.
        app.closeAllFiles();
        QVERIFY(!control->inEveryTurn().contains("read_docx"));
        r = call("open_document", {{"path", file}, {"page", "Discussion"}});
        QVERIFY2(QucsControl::textOf(r).contains("At page 3 of 3"), qPrintable(QucsControl::textOf(r)));
        app.closeAllFiles();
        // A document not open written all the same.
        o = json(call("export_image", {{"path", "claude.docx"}, {"save_as", "closed.png"}, {"pages", 3}}));
        QVERIFY(QFileInfo::exists(dir.filePath("workspace/closed.png")));
        QCOMPARE(o.value("pages").toArray(), QJsonArray{3});
    }

    // The pen: drawn on a page, where it was drawn, read against the words
    // under it; undone, cleared, kept as the file is read again.
    void aPenDrawsOnThePage()
    {
        QucsApp app(false);
        MainGuard guard(&app);
        app.resize(1100, 800);
        app.show();
        QVERIFY(QTest::qWaitForWindowExposed(&app));
        Docx d;
        for (int i = 0; i < 3; ++i)
            d.body += para(QStringLiteral("Page %1 says something worth marking.").arg(i + 1), i == 0 ? QByteArray() : QByteArray("<w:pageBreakBefore/>"));
        const QString file = dir.filePath("workspace/pen.docx");
        QVERIFY(writeFile(file, d.build()));
        QVERIFY(app.gotoPage(file));
        auto* doc = qobject_cast<DocxDoc*>(app.DocumentTab->currentWidget());
        QVERIFY(doc != nullptr && doc->penButton() != nullptr);
        docx::PageView* view = doc->view();
        QWidget* port = view->viewport();
        const auto send = [port](QEvent::Type type, QPointF at, Qt::MouseButton button, Qt::MouseButtons held) {
            QMouseEvent e(type, at, port->mapToGlobal(at), button, held, Qt::NoModifier);
            QCoreApplication::sendEvent(port, &e);
        };
        const auto drag = [&send](QPointF from, QPointF to) {
            send(QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
            for (int i = 1; i <= 8; ++i) send(QEvent::MouseMove, from + (to - from) * (i / 8.0), Qt::NoButton, Qt::LeftButton);
            send(QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
        };
        const QColor green(0, 160, 0);
        markup::Pen pen;
        pen.color = green;
        pen.width = 6;
        markup::setCurrentPen(pen);
        view->setZoom(1.0);
        doc->goToPage(1);
        QApplication::processEvents();
        doc->penButton()->click();
        QVERIFY(view->penActive() && doc->penButton()->isChecked());
        const QRect r = view->pageRect(1);
        QCOMPARE(r.width(), 612);   // (a point a pixel)
        // Under the word "something": a line along its foot.
        const QRectF word = wordAt(*doc->document(), 1, QStringLiteral("something"));
        QVERIFY(!word.isEmpty());
        drag(r.topLeft() + QPointF(word.left(), word.bottom() + 1), r.topLeft() + QPointF(word.right(), word.bottom() + 1));
        QCOMPARE(view->drawing().strokes().size(), 1);
        const markup::Stroke s = view->drawing().strokes().first();
        QCOMPARE(s.on, QStringLiteral("2"));
        QVERIFY(QLineF(s.points.first(), QPointF(word.left(), word.bottom() + 1)).length() < 1e-6);
        QCOMPARE(s.width, 6.0);
        // On screen, where it was drawn.
        QApplication::processEvents();
        const QImage screen = port->grab().toImage();
        const qreal dpr = screen.devicePixelRatio();
        QVERIFY(near(screen.pixelColor(((r.topLeft() + QPointF(word.center().x(), word.bottom() + 1)) * dpr).toPoint()), green, 30));
        // In the page's picture at twice the size, too.
        const QImage twice = doc->pageImage(1, 2.0);
        QVERIFY(near(twice.pixelColor((QPointF(word.center().x(), word.bottom() + 1) * 2).toPoint()), green, 30));
        QVERIFY(!near(doc->pageImage(0, 2.0).pixelColor((QPointF(word.center().x(), word.bottom() + 1) * 2).toPoint()), green, 30));
        // Read as a line under "something", on page 2.
        const QJsonArray read = doc->readDrawing();
        QCOMPARE(read.size(), 1);
        QCOMPARE(read.at(0).toObject().value("page").toInt(), 2);
        const QString sentences = doc->drawingSentences();
        QVERIFY2(sentences.contains("page 2") && sentences.contains("something"), qPrintable(sentences));
        // Another on page 3; the pen's menu: this page's cleared, undone,
        // all cleared.
        doc->goToPage(2);
        QApplication::processEvents();
        const QRect r3 = view->pageRect(2);
        drag(r3.topLeft() + QPointF(100, 100), r3.topLeft() + QPointF(200, 140));
        QCOMPARE(view->drawing().strokes().size(), 2);
        QCOMPARE(view->drawing().count(QStringLiteral("3")), 1);
        emit doc->penButton()->clearPartRequested();
        QCOMPARE(view->drawing().count(QStringLiteral("3")), 0);
        QCOMPARE(view->drawing().strokes().size(), 1);
        emit doc->penButton()->undoRequested();
        QCOMPARE(view->drawing().strokes().size(), 2);
        // Kept as the file is read again.
        QVERIFY(doc->reload());
        QCOMPARE(view->drawing().strokes().size(), 2);
        emit doc->penButton()->clearAllRequested();
        QVERIFY(view->drawing().isEmpty());
        // Escape puts the pen down.
        QTest::keyClick(view, Qt::Key_Escape);
        QVERIFY(!view->penActive());
        QVERIFY(!doc->penButton()->isChecked());
    }
};

QTEST_MAIN(TestDocxDoc)
#include "test_docx_doc.moc"
