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
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>

#include "config.h"
#include "docx.h"
#include "docxdoc.h"
#include "main.h"
#include "mathtypeset.h"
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

/// A build with the address sanitizer: everything some times slower.
bool sanitized()
{
#if defined(__SANITIZE_ADDRESS__)
    return true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return true;
#endif
#endif
    return false;
}

std::shared_ptr<docx::Document> readDocx(const QByteArray& bytes, QString* error = nullptr)
{
    return docx::Document::read(bytes, error);
}

/// An equation's run (m:r) of \a text.
QByteArray mr(const char* text)
{
    return "<m:r><m:t>" + QByteArray(text) + "</m:t></m:r>";
}

/// Every word of page \a page whose text is \a text: where each is.
QList<QRectF> wordsAt(const docx::Document& d, int page, const QString& text)
{
    QList<QRectF> out;
    for (const docx::PagePart& p : d.parts(page))
        for (const auto& [w, outline] : p.words)
            if (w == text) out << outline.boundingRect();
    return out;
}

/// The smallest rectangle holding the inked pixels of \a region.
QRect inkBox(const QImage& image, const QRect& region)
{
    QRect box;
    const QRect r = region & image.rect();
    for (int y = r.top(); y <= r.bottom(); ++y)
        for (int x = r.left(); x <= r.right(); ++x)
            if (qGray(image.pixel(x, y)) < 200) box |= QRect(x, y, 1, 1);
    return box;
}

/// \a r in points to pixels at \a scale, a pixel wider each side.
QRect atScale(const QRectF& r, qreal scale)
{
    return QRectF(r.topLeft() * scale, r.size() * scale).toAlignedRect().adjusted(-1, -1, 1, 1);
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
                 + item("Again", 1, 1) + item("Dot", 2, 0) + item("Seventh", 3, 0);
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        const QString text = doc->pageText(0);
        // (A level within starts over after an item of the level above.)
        for (const char* line : {"1.\tFirst", "2.\tSecond", "a)\tInner", "b)\tInner2", "2.b.I\tDeep", "3.\tThird", "a)\tAgain", "•\tDot", "7.\tSeventh"})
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

    // How Word lays a page out, rule by rule: a heading by its outline
    // level; the space after a paragraph and the next one's before added
    // up, none between paragraphs of one style that say so; tab stops from
    // the margin, not the indent; a cell merged down three rows; a picture
    // fitted to the text's height; margins wider than the page squeezed;
    // notes after the last section's text.
    void layoutRulesHold()
    {
        Docx d;
        d.styles = QByteArray(kStyles) + "<w:style w:type=\"paragraph\" w:styleId=\"Ctx\"><w:name w:val=\"Ctx\"/><w:basedOn w:val=\"Normal\"/>"
                                         "<w:pPr><w:contextualSpacing/><w:spacing w:before=\"240\" w:after=\"480\"/></w:pPr></w:style>";
        const auto cell = [](const QString& text, const QByteArray& tcPr = QByteArray()) {
            return "<w:tc><w:tcPr><w:tcW w:w=\"2880\" w:type=\"dxa\"/>" + tcPr + "</w:tcPr>" + para(text) + "</w:tc>";
        };
        const QByteArray down = "<w:vMerge/>";
        d.body = para("Outlined", "<w:outlineLvl w:val=\"2\"/>") + para("Gamma") + para("Delta") + para("Alpha", "<w:spacing w:after=\"480\"/>")
                 + para("Beta", "<w:spacing w:before=\"240\"/>") + para("Eta", "<w:pStyle w:val=\"Ctx\"/>") + para("Theta", "<w:pStyle w:val=\"Ctx\"/>")
                 + para("Iota")
                 + para(run("a") + "<w:r><w:tab/></w:r>" + run("Tabbed"), "<w:ind w:left=\"1440\"/><w:tabs><w:tab w:val=\"left\" w:pos=\"2880\"/></w:tabs>")
                 + "<w:tbl><w:tblPr><w:tblStyle w:val=\"Grid\"/></w:tblPr><w:tblGrid><w:gridCol w:w=\"2880\"/><w:gridCol w:w=\"2880\"/></w:tblGrid>"
                   "<w:tr>" + cell("Top") + cell("Tall", "<w:vMerge w:val=\"restart\"/><w:vAlign w:val=\"bottom\"/>") + "</w:tr>"
                   "<w:tr>" + cell("Mid") + cell("", down) + "</w:tr><w:tr>" + cell("Low") + cell("", down) + "</w:tr>"
                   "<w:tr>" + cell("Under") + cell("Next") + "</w:tr></w:tbl>"
                 + para(pictureRun("rIdP1", 100, 2000, "A tall one"), "<w:pageBreakBefore/>");
        d.rels = rel("rIdP1", "image", "media/image1.png");
        d.extra << zip::Entry{QStringLiteral("word/media/image1.png"), png(Qt::red, QSize(10, 200))};
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        QCOMPARE(doc->pageCount(), 2);
        // A paragraph of outline level 2 (from 0): a heading of level 3.
        QCOMPARE(doc->headings().size(), 1);
        QCOMPARE(doc->headings().at(0).text, QStringLiteral("Outlined"));
        QCOMPARE(doc->headings().at(0).level, 3);
        // One line to the next with no space between them; 24 points after
        // and 12 before: 36 more; Ctx's 12 before and 24 after: none
        // between two of them, 24 (Theta's after) to the next of another.
        const auto top = [&doc](const char* w) { return wordAt(*doc, 0, QLatin1String(w)).top(); };
        const qreal line = top("Delta") - top("Gamma");
        QVERIFY2(line > 10 && line < 16, qPrintable(QString::number(line)));
        QVERIFY2(std::abs(top("Beta") - top("Alpha") - line - 36) < 1, qPrintable(QString::number(top("Beta") - top("Alpha") - line)));
        QVERIFY2(std::abs(top("Theta") - top("Eta") - line) < 1, qPrintable(QString::number(top("Theta") - top("Eta") - line)));
        QVERIFY2(std::abs(top("Iota") - top("Theta") - line - 24) < 1, qPrintable(QString::number(top("Iota") - top("Theta") - line)));
        // A tab stop at two inches from the margin, in a paragraph indented
        // one: there, not two inches past the indent.
        const qreal tabbed = wordAt(*doc, 0, QStringLiteral("Tabbed")).left();
        QVERIFY2(std::abs(tabbed - (72 + 144)) < 1.5, qPrintable(QString::number(tabbed)));
        // Merged down three rows, its text at the foot: level with the
        // third row's.
        const QRectF tall = wordAt(*doc, 0, QStringLiteral("Tall"));
        QVERIFY2(std::abs(tall.top() - top("Low")) < 1.5, qPrintable(QStringLiteral("%1 %2 %3").arg(tall.top()).arg(top("Mid")).arg(top("Low"))));
        QVERIFY2(std::abs(top("Next") - top("Under")) < 1.5 && top("Under") > top("Low") + 5, qPrintable(QString::number(top("Next"))));
        // 100 x 2000 points: fitted to the 648 points of text's height.
        QRectF picture;
        for (const docx::PagePart& part : doc->parts(1))
            if (part.kind == docx::PagePart::Picture) picture = part.outline.boundingRect();
        QVERIFY2(std::abs(picture.height() - 648) < 2 && std::abs(picture.width() - 32.4) < 1,
                 qPrintable(QStringLiteral("%1 x %2").arg(picture.width()).arg(picture.height())));

        // Margins of 400 points on a 612 x 792 page: squeezed to leave the
        // text 18 points each way, in their proportion.
        Docx squeezed;
        squeezed.body = para("I");
        squeezed.lastSection = sectPr(612, 792, 400);
        const auto narrow = readDocx(squeezed.build());
        QVERIFY(narrow != nullptr);
        const QRectF word = wordAt(*narrow, 0, QStringLiteral("I"));
        QVERIFY2(std::abs(word.left() - 400 * 594.0 / 800) < 1.5 && std::abs(word.top() - 400 * 774.0 / 800) < 1.5,
                 qPrintable(QStringLiteral("%1 %2").arg(word.left()).arg(word.top())));

        // A note referred to in the first of two sections: after the last
        // one's text.
        Docx noted;
        noted.body = para(run("Noted") + "<w:r><w:footnoteReference w:id=\"2\"/></w:r>") + para(run("First section ends."), sectPr())
                     + para("Second section.");
        noted.rels = rel("rIdFn", "footnotes", "footnotes.xml");
        noted.extra << zip::Entry{QStringLiteral("word/footnotes.xml"),
                                  "<?xml version=\"1.0\"?><w:footnotes " + QByteArray(kNs) + "><w:footnote w:id=\"2\">" + para(run("The note's text."))
                                      + "</w:footnote></w:footnotes>"};
        const auto notes = readDocx(noted.build());
        QVERIFY(notes != nullptr);
        QCOMPARE(notes->pageCount(), 2);
        QVERIFY2(!notes->pageText(0).contains("note's text"), qPrintable(notes->pageText(0)));
        const QString last = notes->pageText(1);
        QVERIFY2(last.indexOf("The note's text.") > last.indexOf("Second section."), qPrintable(last));
    }

    // Headers on even pages their own where the settings say so; a page's
    // number and the count of pages in fields with and without a result,
    // drawn as the same text written out is.
    void evenHeadersAndFields()
    {
        const auto build = [](const QByteArray& footer) {
            Docx d;
            d.settings = "<w:evenAndOddHeaders/>";
            d.body = para("One") + para(run("Two"), "<w:pageBreakBefore/>") + para(run("Three"), "<w:pageBreakBefore/>");
            d.lastSection = sectPr(612, 792, 72,
                                   "<w:headerReference w:type=\"default\" r:id=\"rIdH1\"/><w:headerReference w:type=\"even\" r:id=\"rIdH2\"/>"
                                   "<w:footerReference w:type=\"default\" r:id=\"rIdF1\"/><w:footerReference w:type=\"even\" r:id=\"rIdF1\"/>");
            d.rels = rel("rIdH1", "header", "header1.xml") + rel("rIdH2", "header", "header2.xml") + rel("rIdF1", "footer", "footer1.xml");
            d.extra << zip::Entry{QStringLiteral("word/header1.xml"), headerPart("hdr", para("ODD PAGES HAVE THIS LONG HEADER"))};
            d.extra << zip::Entry{QStringLiteral("word/header2.xml"), headerPart("hdr", para("E"))};
            d.extra << zip::Entry{QStringLiteral("word/footer1.xml"), headerPart("ftr", para(footer))};
            return readDocx(d.build());
        };
        const QByteArray fields = run("Page ")
                                  + "<w:r><w:fldChar w:fldCharType=\"begin\"/></w:r><w:r><w:instrText> PAGE </w:instrText></w:r>"
                                    "<w:r><w:fldChar w:fldCharType=\"separate\"/></w:r><w:r><w:t>9</w:t></w:r><w:r><w:fldChar w:fldCharType=\"end\"/></w:r>"
                                  + run(" of ") + "<w:r><w:fldChar w:fldCharType=\"begin\"/></w:r><w:r><w:instrText> NUMPAGES </w:instrText></w:r>"
                                                  "<w:r><w:fldChar w:fldCharType=\"end\"/></w:r>";
        const auto doc = build(fields);
        QVERIFY(doc != nullptr);
        QCOMPARE(doc->pageCount(), 3);
        const QRect head(72 * 2, 36 * 2, 468 * 2, 30 * 2);
        const QRect foot(0, (792 - 36 - 20) * 2, 612 * 2, 20 * 2);
        QList<QImage> pages;
        for (int p = 0; p < 3; ++p) pages << doc->render(p, 2.0);
        // Pages 1 and 3 the long header, page 2 the short one.
        QVERIFY2(inked(pages.at(0), head) > 3 * inked(pages.at(1), head) && inked(pages.at(1), head) > 0,
                 qPrintable(QStringLiteral("%1 %2").arg(inked(pages.at(0), head)).arg(inked(pages.at(1), head))));
        QCOMPARE(inked(pages.at(2), head), inked(pages.at(0), head));
        // Each footer as "Page n of 3" written out.
        for (int p = 0; p < 3; ++p) {
            const auto written = build(run(QStringLiteral("Page %1 of 3").arg(p + 1)));
            QVERIFY(written != nullptr);
            const QImage want = written->render(p, 2.0).copy(foot), got = pages.at(p).copy(foot);
            int differ = 0;
            for (int y = 0; y < foot.height(); ++y)
                for (int x = 0; x < foot.width(); ++x) differ += near(want.pixelColor(x, y), got.pixelColor(x, y), 24) ? 0 : 1;
            QVERIFY2(inked(want, want.rect()) > 100 && differ < 20, qPrintable(QStringLiteral("page %1: %2 pixels differ").arg(p + 1).arg(differ)));
        }
    }

    // A header's or a footer's own characters of the private use area - an
    // icon font's glyphs - stay as they are beside a page's number and the
    // count of pages: those fields stood in for by U+E000 and U+E001 until
    // the page is drawn, and every such character was replaced, the icon
    // drawn as the page's number.
    void iconsBesideFieldsStay()
    {
        const auto build = [](const QByteArray& footer) {
            Docx d;
            d.body = para("One") + para(run("Two"), "<w:pageBreakBefore/>");
            d.lastSection = sectPr(612, 792, 72, "<w:footerReference w:type=\"default\" r:id=\"rIdF1\"/>");
            d.rels = rel("rIdF1", "footer", "footer1.xml");
            d.extra << zip::Entry{QStringLiteral("word/footer1.xml"), headerPart("ftr", para(footer))};
            return readDocx(d.build());
        };
        const QString icons = QStringLiteral("%1%2 ").arg(QChar(0xE000), QChar(0xE001));
        // (Both kinds of field: a complex one, and a simple one.)
        const QByteArray fields = run(icons + "Page ")
                                  + "<w:r><w:fldChar w:fldCharType=\"begin\"/></w:r><w:r><w:instrText> PAGE </w:instrText></w:r>"
                                    "<w:r><w:fldChar w:fldCharType=\"separate\"/></w:r><w:r><w:t>9</w:t></w:r><w:r><w:fldChar w:fldCharType=\"end\"/></w:r>"
                                  + run(" of " + icons) + "<w:fldSimple w:instr=\" NUMPAGES \"><w:r><w:t>9</w:t></w:r></w:fldSimple>" + run(" " + icons);
        const auto doc = build(fields);
        QVERIFY(doc != nullptr);
        QCOMPARE(doc->pageCount(), 2);
        const QRect foot(0, (792 - 36 - 20) * 2, 612 * 2, 20 * 2);
        for (int p = 0; p < 2; ++p) {
            const auto written = build(run(QStringLiteral("%1Page %2 of %1%3 %1").arg(icons).arg(p + 1).arg(2)));
            QVERIFY(written != nullptr);
            const QImage want = written->render(p, 2.0).copy(foot), got = doc->render(p, 2.0).copy(foot);
            int differ = 0;
            for (int y = 0; y < foot.height(); ++y)
                for (int x = 0; x < foot.width(); ++x) differ += near(want.pixelColor(x, y), got.pixelColor(x, y), 24) ? 0 : 1;
            QVERIFY2(inked(want, want.rect()) > 100 && differ < 20, qPrintable(QStringLiteral("page %1: %2 pixels differ").arg(p + 1).arg(differ)));
        }
    }

    // What is read once and kept is laid out as each place needs it: one
    // header on pages of two widths, centred on each; one paragraph style
    // in and out of a table whose style sets paragraphs' properties; a
    // footer of several lines, above the page's foot.
    void sharedPartsLaidOutForEach()
    {
        // Where the ink of \a area of \a image starts and ends across.
        const auto inkedAcross = [](const QImage& image, const QRect& area) {
            int left = image.width(), right = -1;
            for (int x = area.left(); x <= area.right(); ++x)
                if (inked(image, QRect(x, area.top(), 1, area.height())) > 0) {
                    left = std::min(left, x);
                    right = std::max(right, x);
                }
            return std::make_pair(left, right);
        };
        Docx d;
        const QByteArray refs = "<w:headerReference w:type=\"default\" r:id=\"rIdH1\"/><w:footerReference w:type=\"default\" r:id=\"rIdF1\"/>";
        d.body = para(run("Narrow"), sectPr(612, 792, 72, refs)) + para("Wide");
        d.lastSection = sectPr(1224, 792, 72, refs);
        d.rels = rel("rIdH1", "header", "header1.xml") + rel("rIdF1", "footer", "footer1.xml");
        d.extra << zip::Entry{QStringLiteral("word/header1.xml"), headerPart("hdr", para("CENTRED", "<w:jc w:val=\"center\"/>"))};
        QByteArray lines;
        for (int i = 0; i < 4; ++i) lines += para("Footer line");
        d.extra << zip::Entry{QStringLiteral("word/footer1.xml"), headerPart("ftr", lines)};
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        QCOMPARE(doc->pageCount(), 2);
        for (int p = 0; p < 2; ++p) {
            const QImage page = doc->render(p, 1.0);
            const qreal middle = page.width() / 2.0;
            const auto [left, right] = inkedAcross(page, QRect(0, 36, page.width(), 30));
            QVERIFY2(right > left && std::abs((left + right) / 2.0 - middle) < 6,
                     qPrintable(QStringLiteral("page %1: %2 to %3, not about %4").arg(p + 1).arg(left).arg(right).arg(middle)));
            // The footer's four lines (some 50 points) up from its distance
            // from the foot, none of them below it.
            QCOMPARE(inked(page, QRect(0, 792 - 36 + 2, page.width(), 34)), 0);
            QVERIFY2(inked(page, QRect(0, 792 - 36 - 50, page.width(), 12)) > 20, qPrintable(QString::number(p + 1)));
        }

        // A table style's paragraphs centred: one style's paragraph in the
        // table centred, before and after it not.
        Docx styled;
        styled.styles = QByteArray(kStyles)
                        + "<w:style w:type=\"paragraph\" w:styleId=\"Plain\"><w:name w:val=\"Plain\"/><w:basedOn w:val=\"Normal\"/></w:style>"
                          "<w:style w:type=\"table\" w:styleId=\"Centred\"><w:name w:val=\"Centred\"/><w:pPr><w:jc w:val=\"center\"/></w:pPr></w:style>";
        const QByteArray plain = "<w:pStyle w:val=\"Plain\"/>";
        styled.body = para("Before", plain)
                      + "<w:tbl><w:tblPr><w:tblStyle w:val=\"Centred\"/></w:tblPr><w:tblGrid><w:gridCol w:w=\"4320\"/></w:tblGrid><w:tr><w:tc>"
                      + para("Inside", plain) + "</w:tc></w:tr></w:tbl>" + para("After", plain);
        const auto table = readDocx(styled.build());
        QVERIFY(table != nullptr);
        const QRectF inside = wordAt(*table, 0, QStringLiteral("Inside"));
        // (The cell three inches wide from the margin.)
        QVERIFY2(std::abs(inside.center().x() - (72 + 108)) < 8, qPrintable(QString::number(inside.center().x())));
        for (const char* w : {"Before", "After"}) {
            const qreal left = wordAt(*table, 0, QLatin1String(w)).left();
            QVERIFY2(std::abs(left - 72) < 1.5, qPrintable(QStringLiteral("%1 at %2").arg(QLatin1String(w)).arg(left)));
        }
    }

    // Tab stops of each kind, a word tabbed to each: left at one inch from
    // the margin, centred at three, right at five. A paragraph's 64th stop
    // kept; a 65th not, the tab past the 64th going on to the next of the
    // default stops.
    void tabStopsOfEachKind()
    {
        Docx d;
        const QByteArray tab = "<w:r><w:tab/></w:r>";
        d.body = para(run("a") + tab + run("Left") + tab + run("Middle") + tab + run("Right"),
                      "<w:tabs><w:tab w:val=\"left\" w:pos=\"1440\"/><w:tab w:val=\"center\" w:pos=\"4320\"/><w:tab w:val=\"right\" w:pos=\"7200\"/></w:tabs>");
        // (65 stops 4 points apart: the 64th at 256, the 65th at 260; the
        // default stops every 36.)
        QByteArray stops, tabs;
        for (int t = 1; t <= 65; ++t) stops += "<w:tab w:val=\"left\" w:pos=\"" + QByteArray::number(t * 80) + "\"/>";
        for (int t = 0; t < 64; ++t) tabs += tab;
        d.body += para(tabs + run("Sixty"), "<w:tabs>" + stops + "</w:tabs>") + para(tabs + tab + run("Past"), "<w:tabs>" + stops + "</w:tabs>");
        // (Numbers at a decimal stop: their points at it.)
        const QByteArray decimal = "<w:tabs><w:tab w:val=\"decimal\" w:pos=\"4320\"/></w:tabs>";
        d.body += para(tab + run("12.5"), decimal) + para(tab + run("1234.75"), decimal);
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        const QRectF left = wordAt(*doc, 0, QStringLiteral("Left")), middle = wordAt(*doc, 0, QStringLiteral("Middle")), right = wordAt(*doc, 0, QStringLiteral("Right"));
        QVERIFY2(std::abs(left.left() - 144) < 1.5, qPrintable(QString::number(left.left())));
        QVERIFY2(std::abs(middle.center().x() - 288) < 1.5, qPrintable(QString::number(middle.center().x())));
        QVERIFY2(std::abs(right.right() - 432) < 1.5, qPrintable(QString::number(right.right())));
        const qreal sixty = wordAt(*doc, 0, QStringLiteral("Sixty")).left(), past = wordAt(*doc, 0, QStringLiteral("Past")).left();
        QVERIFY2(std::abs(sixty - (72 + 256)) < 1, qPrintable(QString::number(sixty)));
        QVERIFY2(std::abs(past - (72 + 288)) < 1, qPrintable(QString::number(past)));
        const QRectF shortOne = wordAt(*doc, 0, QStringLiteral("12.5")), longOne = wordAt(*doc, 0, QStringLiteral("1234.75"));
        QVERIFY2(shortOne.left() < 285 && shortOne.right() > 290 && longOne.left() < shortOne.left() - 8 && longOne.right() > shortOne.right() + 4,
                 qPrintable(QStringLiteral("%1-%2, %3-%4").arg(shortOne.left()).arg(shortOne.right()).arg(longOne.left()).arg(longOne.right())));
    }

    // Text read in its order where the reader takes a short way: the
    // elements of an alternative's fallback (or, with none, its choice),
    // a table's rows past its cells' cap after it, a note referred to
    // twice put after the body once.
    void cutAndAlternateTextInOrder()
    {
        const auto allText = [](const docx::Document& doc) {
            QString text;
            for (int p = 0; p < doc.pageCount(); ++p) text += doc.pageText(p) + QLatin1Char('\n');
            return text;
        };
        const auto inOrder = [](const QString& text, const QStringList& words) {
            qsizetype at = -1;
            for (const QString& w : words) {
                const qsizetype next = text.indexOf(w);
                if (next <= at) return false;
                at = next;
            }
            return true;
        };
        Docx d;
        d.body = "<mc:AlternateContent><mc:Choice Requires=\"wps\">" + para("Chosen")
                 + "</mc:Choice><mc:Fallback>" + para("One") + para("Two") + para("Three") + "</mc:Fallback></mc:AlternateContent>"
                 + "<mc:AlternateContent><mc:Choice Requires=\"wps\">" + para("Four") + para("Five") + "</mc:Choice></mc:AlternateContent>"
                 + para("<mc:AlternateContent><mc:Fallback>" + run("Six ") + run("seven") + "</mc:Fallback></mc:AlternateContent>");
        const auto alternate = readDocx(d.build());
        QVERIFY(alternate != nullptr);
        const QString text = allText(*alternate);
        QVERIFY2(!text.contains("Chosen") && inOrder(text, {"One", "Two", "Three", "Four", "Five", "Six seven"}), qPrintable(text));

        // 50 columns: 200 rows in the table, the rest after it.
        Docx cut;
        QByteArray grid, rows;
        for (int c = 0; c < 50; ++c) grid += "<w:gridCol w:w=\"100\"/>";
        for (int r = 0; r < 200; ++r) rows += "<w:tr/>";
        rows += "<w:tr><w:tc>" + para("Past") + "</w:tc><w:tc>" + para("the cap") + "</w:tc></w:tr><w:tr><w:tc>" + para("Last row") + "</w:tc></w:tr>";
        cut.body = para("Before the table.") + "<w:tbl><w:tblGrid>" + grid + "</w:tblGrid>" + rows + "</w:tbl>" + para("After the table.");
        const auto table = readDocx(cut.build());
        QVERIFY(table != nullptr);
        QVERIFY2(table->notShown().join(QLatin1Char(' ')).contains("the rows of a table past"), qPrintable(table->notShown().join(QLatin1Char(' '))));
        const QString after = allText(*table);
        QVERIFY2(inOrder(after, {"Before the table.", "Past", "the cap", "Last row", "After the table."}), qPrintable(after.right(400)));

        // Notes 2, 2 again and 3: numbered 1, 1 and 2, the first put after
        // the body once.
        Docx noted;
        const QByteArray two = "<w:r><w:footnoteReference w:id=\"2\"/></w:r>";
        noted.body = para(run("A") + two + run(" B") + two + run(" C") + "<w:r><w:footnoteReference w:id=\"3\"/></w:r>");
        noted.rels = rel("rIdFn", "footnotes", "footnotes.xml");
        noted.extra << zip::Entry{QStringLiteral("word/footnotes.xml"),
                                  "<?xml version=\"1.0\"?><w:footnotes " + QByteArray(kNs) + "><w:footnote w:id=\"2\">" + para(run("Note two."))
                                      + "</w:footnote><w:footnote w:id=\"3\">" + para(run("Note three.")) + "</w:footnote></w:footnotes>"};
        const auto notes = readDocx(noted.build());
        QVERIFY(notes != nullptr);
        const QString said = allText(*notes);
        QVERIFY2(said.contains("A1 B1 C2") && said.count("Note two.") == 1 && inOrder(said, {"1 Note two.", "2 Note three."}), qPrintable(said));
        // Endnotes so too, numbered i, ii in the text and before each.
        Docx ended;
        const QByteArray endTwo = "<w:r><w:endnoteReference w:id=\"2\"/></w:r>";
        ended.body = para(run("D") + endTwo + run(" E") + endTwo + run(" F") + "<w:r><w:endnoteReference w:id=\"3\"/></w:r>");
        ended.rels = rel("rIdEn", "endnotes", "endnotes.xml");
        ended.extra << zip::Entry{QStringLiteral("word/endnotes.xml"),
                                  "<?xml version=\"1.0\"?><w:endnotes " + QByteArray(kNs) + "><w:endnote w:id=\"2\">" + para(run("End two."))
                                      + "</w:endnote><w:endnote w:id=\"3\">" + para(run("End three.")) + "</w:endnote></w:endnotes>"};
        const auto endnotes = readDocx(ended.build());
        QVERIFY(endnotes != nullptr);
        const QString atEnd = allText(*endnotes);
        QVERIFY2(atEnd.contains("Di Ei Fii") && atEnd.count("End two.") == 1 && inOrder(atEnd, {"i End two.", "ii End three."}), qPrintable(atEnd));
    }

    // Equations (OMML) written as TeX, structure by structure: the page's
    // text gives each between dollars.
    void equationsAsTex_data()
    {
        QTest::addColumn<QByteArray>("omml");   // in an m:oMath
        QTest::addColumn<QString>("tex");
        const QByteArray upright = "<m:rPr><m:sty m:val=\"p\"/></m:rPr>";
        QTest::newRow("fraction, root, subscript")
            << QByteArray("<m:sSub><m:e>" + mr("f") + "</m:e><m:sub>" + mr("r") + "</m:sub></m:sSub>" + mr("=") + "<m:f><m:num>" + mr("1") + "</m:num><m:den>"
                          + mr("2π") + "<m:rad><m:radPr><m:degHide m:val=\"1\"/></m:radPr><m:deg>" + mr("9") + "</m:deg><m:e>" + mr("LC") + "</m:e></m:rad></m:den></m:f>")
            << QStringLiteral("f_r=\\frac{1}{2π\\sqrt{LC}}");
        QTest::newRow("root of a degree, scripts")
            << QByteArray("<m:rad><m:deg>" + mr("3") + "</m:deg><m:e><m:sSubSup><m:e>" + mr("x") + "</m:e><m:sub>" + mr("1") + "</m:sub><m:sup>" + mr("2")
                          + "</m:sup></m:sSubSup>" + mr("+") + "<m:sSup><m:e>" + mr("y") + "</m:e><m:sup>" + mr("3") + "</m:sup></m:sSup></m:e></m:rad>")
            << QStringLiteral("\\sqrt[{3}]{x_1^2+y^3}");
        QTest::newRow("sum") << QByteArray("<m:nary><m:naryPr><m:chr m:val=\"∑\"/></m:naryPr><m:sub>" + mr("n=0") + "</m:sub><m:sup>" + mr("N-1")
                                           + "</m:sup><m:e>" + mr("x") + "</m:e></m:nary>")
                             << QStringLiteral("\\sum_{n=0}^{N-1}{x}");
        QTest::newRow("integral, no limit above")
            << QByteArray("<m:nary><m:naryPr><m:supHide m:val=\"1\"/></m:naryPr><m:sub>" + mr("0") + "</m:sub><m:sup/><m:e>" + mr("f") + "</m:e></m:nary>")
            << QStringLiteral("\\int_{0}{f}");
        QTest::newRow("matrix in brackets")
            << QByteArray("<m:d><m:dPr><m:begChr m:val=\"[\"/><m:endChr m:val=\"]\"/></m:dPr><m:e><m:m><m:mr><m:e>" + mr("1") + "</m:e><m:e>" + mr("0")
                          + "</m:e></m:mr><m:mr><m:e>" + mr("0") + "</m:e><m:e>" + mr("-1") + "</m:e></m:mr></m:m></m:e></m:d>")
            << QStringLiteral("\\left[\\begin{matrix}1 & 0 \\\\ 0 & -1\\end{matrix}\\right]");
        QTest::newRow("cases") << QByteArray("<m:d><m:dPr><m:begChr m:val=\"{\"/><m:endChr m:val=\"\"/></m:dPr><m:e><m:eqArr><m:e>" + mr("1,&amp;t≥0")
                                             + "</m:e><m:e>" + mr("0,&amp;t&lt;0") + "</m:e></m:eqArr></m:e></m:d>")
                               << QStringLiteral("\\begin{cases}1,&t≥0 \\\\ 0,&t<0\\end{cases}");
        QTest::newRow("delimiters of two") << QByteArray("<m:d><m:e>" + mr("a") + "</m:e><m:e>" + mr("b") + "</m:e></m:d>")
                                           << QStringLiteral("\\left(a \\middle| b\\right)");
        QTest::newRow("aligned lines") << QByteArray("<m:eqArr><m:e>" + mr("x&amp;=1") + "</m:e><m:e>" + mr("y&amp;=2") + "</m:e></m:eqArr>")
                                       << QStringLiteral("\\begin{aligned}x&=1 \\\\ y&=2\\end{aligned}");
        QTest::newRow("accents") << QByteArray("<m:acc><m:e>" + mr("x") + "</m:e></m:acc>" + mr("+") + "<m:acc><m:accPr><m:chr m:val=\"̄\"/></m:accPr><m:e>" + mr("y")
                                               + "</m:e></m:acc>")
                                 << QStringLiteral("\\hat{x}+\\bar{y}");
        QTest::newRow("limit") << QByteArray("<m:func><m:fName><m:limLow><m:e><m:r>" + upright + "<m:t>lim</m:t></m:r></m:e><m:lim>" + mr("n→∞")
                                             + "</m:lim></m:limLow></m:fName><m:e>" + mr("a") + "</m:e></m:func>")
                               << QStringLiteral("\\lim\\limits_{n→∞}{a}");
        QTest::newRow("function") << QByteArray("<m:func><m:fName><m:r>" + upright + "<m:t>sin</m:t></m:r></m:fName><m:e>" + mr("x") + "</m:e></m:func>")
                                  << QStringLiteral("\\sin {x}");
        QTest::newRow("brace with its label")
            << QByteArray("<m:limLow><m:e><m:groupChr><m:e>" + mr("a+…+a") + "</m:e></m:groupChr></m:e><m:lim><m:r><m:rPr><m:nor/></m:rPr><m:t>k times</m:t></m:r></m:lim></m:limLow>")
            << QStringLiteral("\\underbrace{a+\\dots +a}_{\\text{k times}}");
        QTest::newRow("scripts before, a box")
            << QByteArray("<m:sPre><m:sub>" + mr("6") + "</m:sub><m:sup>" + mr("14") + "</m:sup><m:e><m:r>" + upright + "<m:t>C</m:t></m:r></m:e></m:sPre>" + mr(",")
                          + "<m:borderBox><m:e>" + mr("E=m") + "<m:sSup><m:e>" + mr("c") + "</m:e><m:sup>" + mr("2") + "</m:sup></m:sSup></m:e></m:borderBox>")
            << QStringLiteral("{}_6^{14}{\\mathrm{C}},\\boxed{E=mc^2}");
        QTest::newRow("fractions written in a line, bars")
            << QByteArray("<m:f><m:fPr><m:type m:val=\"lin\"/></m:fPr><m:num>" + mr("L") + "</m:num><m:den>" + mr("C") + "</m:den></m:f>" + "<m:bar><m:e>" + mr("z")
                          + "</m:e></m:bar><m:bar><m:barPr><m:pos m:val=\"top\"/></m:barPr><m:e>" + mr("w") + "</m:e></m:bar>")
            << QStringLiteral("L/C\\underline{z}\\overline{w}");
        QTest::newRow("Greek, alphabets, TeX's own characters")
            << QByteArray(mr("Φ=Δt") + "<m:r><m:rPr><m:scr m:val=\"double-struck\"/><m:sty m:val=\"p\"/></m:rPr><m:t>R</m:t></m:r>" + mr("a_b {c} 50% &amp; $"))
            << QStringLiteral("\\Phi =\\Delta t\\mathbb{R}a\\_b\\ \\{c\\}\\ 50\\%\\ \\&\\ \\$");
        QTest::newRow("braces, fractions skewed and of no bar")
            << QByteArray("<m:d><m:dPr><m:begChr m:val=\"{\"/><m:endChr m:val=\"}\"/></m:dPr><m:e>" + mr("a") + "</m:e></m:d>"
                          + "<m:f><m:fPr><m:type m:val=\"skw\"/></m:fPr><m:num>" + mr("1") + "</m:num><m:den>" + mr("2") + "</m:den></m:f>"
                          + "<m:f><m:fPr><m:type m:val=\"noBar\"/></m:fPr><m:num>" + mr("n") + "</m:num><m:den>" + mr("k") + "</m:den></m:f>")
            << QStringLiteral("\\left\\{a\\right\\}{}^{1}\\!/\\!{}_{2}{{n} \\atop {k}}");
        QTest::newRow("brackets of a space, a letter, a backslash")
            << QByteArray("<m:d><m:dPr><m:begChr m:val=\" \"/><m:endChr m:val=\"\u00a0\"/></m:dPr><m:e>" + mr("x+y") + "</m:e></m:d>" + mr("+2")
                          + "<m:d><m:dPr><m:begChr m:val=\"a\"/><m:endChr m:val=\"\\\"/></m:dPr><m:e>" + mr("z") + "</m:e></m:d>")
            << QStringLiteral("\\left.x+y\\right.+2\\left az\\right\\backslash");   // (its last space, the text's end, trimmed)
        QTest::newRow("a backslash bracket before a letter, one past U+FFFF")
            << QByteArray("<m:d><m:dPr><m:begChr m:val=\"\\\"/><m:endChr m:val=\"\\\"/></m:dPr><m:e>" + mr("x") + "</m:e></m:d>" + mr("y")
                          + "<m:d><m:dPr><m:begChr m:val=\"\U0001D400\"/><m:endChr m:val=\"\U0001D401\"/></m:dPr><m:e>" + mr("z") + "</m:e></m:d>" + mr("w"))
            << QStringLiteral("\\left\\backslash x\\right\\backslash y\\left \U0001D400z\\right \U0001D401w");
        QTest::newRow("wide accent, a limit over, a phantom")
            << QByteArray("<m:acc><m:e>" + mr("xy") + "</m:e></m:acc><m:limUpp><m:e>" + mr("=") + "</m:e><m:lim>" + mr("def") + "</m:lim></m:limUpp>"
                          + "<m:phant><m:phantPr><m:show m:val=\"0\"/></m:phantPr><m:e>" + mr("q") + "</m:e></m:phant>")
            << QStringLiteral("\\widehat{xy}\\overset{def}{=}\\phantom{q}");
        QTest::newRow("spaces at its ends") << QByteArray("<m:r><m:t xml:space=\"preserve\">  x + y </m:t></m:r>") << QStringLiteral("x\\ +\\ y");
        QTest::newRow("normal text as written")
            << QByteArray("<m:r><m:rPr><m:nor/></m:rPr><m:t>{a} $5 ~ c--d^\\</m:t></m:r>")
            << QStringLiteral("\\text{\\{a\\} \\$5 \\textasciitilde{} c-{}-d\\textasciicircum{}\\textbackslash{}}");
        QTest::newRow("a caret") << QByteArray(mr("a^b")) << QStringLiteral("a\\text{^}b");
        QTest::newRow("tracked changes")
            << QByteArray(mr("x") + "<w:del><m:r><m:t>DEL</m:t></m:r></w:del><w:moveFrom><m:r><m:t>MOVED</m:t></m:r></w:moveFrom><w:ins><m:r><m:t>+y</m:t></m:r></w:ins>")
            << QStringLiteral("x+y");
        QTest::newRow("lines with nothing to align")
            << QByteArray("<m:eqArr><m:e>" + mr("a") + "</m:e><m:e>" + mr("b") + "</m:e></m:eqArr>") << QStringLiteral("\\begin{gathered}a \\\\ b\\end{gathered}");
        QTest::newRow("a function not known")
            << QByteArray("<m:func><m:fName><m:r>" + upright + "<m:t>sinc</m:t></m:r></m:fName><m:e>" + mr("x") + "</m:e></m:func>")
            << QStringLiteral("\\operatorname{sinc}{x}");
        QTest::newRow("group characters")
            << QByteArray("<m:groupChr><m:groupChrPr><m:chr m:val=\"→\"/><m:pos m:val=\"top\"/></m:groupChrPr><m:e>" + mr("x") + "</m:e></m:groupChr>"
                          + "<m:groupChr><m:groupChrPr><m:chr m:val=\"→\"/></m:groupChrPr><m:e>" + mr("y") + "</m:e></m:groupChr>"
                          + "<m:groupChr><m:groupChrPr><m:chr m:val=\"⏞\"/><m:pos m:val=\"top\"/></m:groupChrPr><m:e>" + mr("z") + "</m:e></m:groupChr>")
            << QStringLiteral("\\overset{→}{x}\\underset{→}{y}\\overbrace{z}");
        QTest::newRow("a phantom shown") << QByteArray(mr("a") + "<m:phant><m:e>" + mr("q") + "</m:e></m:phant>") << QStringLiteral("aq");
        QTest::newRow("sum, no limit under")
            << QByteArray("<m:nary><m:naryPr><m:chr m:val=\"∑\"/><m:subHide m:val=\"1\"/></m:naryPr><m:sub>" + mr("9") + "</m:sub><m:sup>" + mr("N")
                          + "</m:sup><m:e>" + mr("x") + "</m:e></m:nary>")
            << QStringLiteral("\\sum^{N}{x}");
        QTest::newRow("n-ary sign not known")
            << QByteArray("<m:nary><m:naryPr><m:chr m:val=\"⨉\"/><m:subHide m:val=\"1\"/><m:supHide m:val=\"1\"/></m:naryPr><m:sub/><m:sup/><m:e>" + mr("x")
                          + "</m:e></m:nary>")
            << QStringLiteral("\\mathop{⨉}{x}");
        QTest::newRow("bold, script, a backslash")
            << QByteArray("<m:r><m:rPr><m:sty m:val=\"b\"/></m:rPr><m:t>v</m:t></m:r><m:r><m:rPr><m:scr m:val=\"script\"/></m:rPr><m:t>L</m:t></m:r>" + mr("A\\B"))
            << QStringLiteral("\\mathbf{v}\\mathcal{L}A\\backslash B");
        QTest::newRow("structures deleted whole")
            << QByteArray(mr("A") + "<m:f><m:fPr><m:ctrlPr><w:del w:id=\"1\" w:author=\"x\"><w:rPr/></w:del></m:ctrlPr></m:fPr><m:num><w:del w:id=\"2\" w:author=\"x\">"
                          + mr("1") + "</w:del></m:num><m:den><w:del w:id=\"3\" w:author=\"x\">" + mr("2") + "</w:del></m:den></m:f>"
                          + "<m:rad><m:radPr><m:degHide m:val=\"1\"/><m:ctrlPr><w:rPr><w:moveFrom w:id=\"4\" w:author=\"x\"/></w:rPr></m:ctrlPr></m:radPr><m:deg/><m:e>"
                          + mr("q") + "</m:e></m:rad>" + mr("+x"))
            << QStringLiteral("A+x");
        QTest::newRow("a structure inserted")
            << QByteArray(mr("A") + "<m:f><m:fPr><m:ctrlPr><w:ins w:id=\"1\" w:author=\"x\"><w:rPr/></w:ins></m:ctrlPr></m:fPr><m:num><w:ins w:id=\"2\" w:author=\"x\">"
                          + mr("1") + "</w:ins></m:num><m:den>" + mr("2") + "</m:den></m:f>")
            << QStringLiteral("A\\frac{1}{2}");
        QTest::newRow("not known: its text") << QByteArray("<m:unknownThing>" + mr("q") + "</m:unknownThing>") << QStringLiteral("q");
    }
    void equationsAsTex()
    {
        QFETCH(QByteArray, omml);
        QFETCH(QString, tex);
        Docx d;
        d.body = para(run("Where ") + "<m:oMath>" + omml + "</m:oMath>" + run(" holds."));
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        const QString text = doc->pageText(0).trimmed();
        QCOMPARE(text, QStringLiteral("Where $") + tex + QStringLiteral("$ holds."));
        QVERIFY2(doc->notShown().filter(QStringLiteral("equation")).isEmpty(), qPrintable(doc->notShown().join(QLatin1Char(' '))));
        QVERIFY(!doc->find(tex.left(4)).isEmpty());
    }

    // An equation on a line of its own: an integral's limits beside it, a
    // sum's under and over it, as Word sets them.
    void displayEquationsAsTex_data()
    {
        QTest::addColumn<QByteArray>("omml");
        QTest::addColumn<QString>("tex");
        QTest::newRow("integral") << QByteArray("<m:nary><m:sub>" + mr("0") + "</m:sub><m:sup>" + mr("1") + "</m:sup><m:e>" + mr("f") + "</m:e></m:nary>")
                                  << QStringLiteral("\\int\\nolimits_{0}^{1}{f}");
        QTest::newRow("sum") << QByteArray("<m:nary><m:naryPr><m:chr m:val=\"∑\"/></m:naryPr><m:sub>" + mr("0") + "</m:sub><m:sup>" + mr("1") + "</m:sup><m:e>"
                                           + mr("f") + "</m:e></m:nary>")
                             << QStringLiteral("\\sum\\limits_{0}^{1}{f}");
    }
    void displayEquationsAsTex()
    {
        QFETCH(QByteArray, omml);
        QFETCH(QString, tex);
        Docx d;
        d.body = "<w:p><m:oMathPara><m:oMath>" + omml + "</m:oMath></m:oMathPara></w:p>";
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        QCOMPARE(doc->pageText(0).trimmed(), QStringLiteral("$$") + tex + QStringLiteral("$$"));
    }

    // Equations in a paragraph of their own: each on its line, put to the
    // side its paragraph says. An equation's look its own: inline and on a
    // line of its own, in two colours, at its run's size (not raised or
    // lowered), each drawn as itself. Its baseline the text's.
    void equationsOwnLook()
    {
        Docx d;
        const QByteArray frac = "<m:f><m:num>" + mr("p") + "</m:num><m:den>" + mr("q") + "</m:den></m:f>";
        const auto coloured = [](const char* colour, const char* text) {
            return "<m:oMath><m:r><w:rPr><w:color w:val=\"" + QByteArray(colour) + "\"/></w:rPr><m:t>" + QByteArray(text) + "</m:t></m:r></m:oMath>";
        };
        const auto sized = [](const QByteArray& rPr, const char* text) {
            return "<m:oMath><m:r><w:rPr>" + rPr + "</w:rPr><m:t>" + QByteArray(text) + "</m:t></m:r></m:oMath>";
        };
        d.body = para(run("Inline ") + "<m:oMath>" + frac + "</m:oMath>") + "<w:p><m:oMathPara><m:oMath>" + frac + "</m:oMath></m:oMathPara></w:p>"
                 + para(coloured("FF0000", "u+v")) + para(coloured("0000FF", "u+v"))
                 + para(sized("<w:sz w:val=\"48\"/>", "m+n")) + para(sized("<w:i/>", "m+n")) + para(sized("<w:vertAlign w:val=\"superscript\"/>", "m+n"))
                 + "<w:p><m:oMathPara><m:oMathParaPr><m:jc m:val=\"right\"/></m:oMathParaPr><m:oMath>" + mr("a=1") + "</m:oMath><m:oMath>" + mr("b=2")
                 + "</m:oMath></m:oMathPara></w:p>"
                 + para(run("x", "<w:sz w:val=\"48\"/>") + sized("<w:sz w:val=\"48\"/>", "x") + run(" x", "<w:sz w:val=\"48\"/>"))
                 + para(run("w ") + "<m:oMath><m:m>" + QByteArray("<m:mr><m:e>" + mr("7") + "</m:e></m:mr>").repeated(12) + "</m:m></m:oMath>");
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        constexpr qreal scale = 4;
        const QImage page = doc->render(0, scale);

        // The same fraction inline and on a line of its own.
        const QRectF inlineFrac = wordAt(*doc, 0, QStringLiteral("$\\frac{p}{q}$")), displayFrac = wordAt(*doc, 0, QStringLiteral("$$\\frac{p}{q}$$"));
        QVERIFY(!inlineFrac.isEmpty() && !displayFrac.isEmpty());
        const QRect small = inkBox(page, atScale(inlineFrac, scale)), large = inkBox(page, atScale(displayFrac, scale));
        QVERIFY2(large.height() > small.height() * 1.2 && large.width() > small.width() * 1.1,
                 qPrintable(QStringLiteral("%1x%2 inline, %3x%4 on its own").arg(small.width()).arg(small.height()).arg(large.width()).arg(large.height())));

        // The same sum in red and in blue.
        const QList<QRectF> sums = wordsAt(*doc, 0, QStringLiteral("$u+v$"));
        QCOMPARE(sums.size(), 2);
        const int red = count(page, atScale(sums.at(0), scale), QColor(255, 0, 0)), blue = count(page, atScale(sums.at(1), scale), QColor(0, 0, 255));
        QVERIFY2(red > 100 && blue > 100, qPrintable(QStringLiteral("%1 red, %2 blue").arg(red).arg(blue)));
        QCOMPARE(count(page, atScale(sums.at(1), scale), QColor(255, 0, 0)), 0);

        // 24 points, 11 (the run italic: the equation as it is), 11 (the
        // run raised: the equation not).
        const QList<QRectF> mn = wordsAt(*doc, 0, QStringLiteral("$m+n$"));
        QCOMPARE(mn.size(), 3);
        QVERIFY2(mn.at(0).width() > mn.at(1).width() * 1.8, qPrintable(QStringLiteral("%1 against %2").arg(mn.at(0).width()).arg(mn.at(1).width())));
        QVERIFY2(std::abs(mn.at(2).width() - mn.at(1).width()) < 0.5, qPrintable(QStringLiteral("%1 against %2").arg(mn.at(2).width()).arg(mn.at(1).width())));

        // Two equations of one paragraph: on two lines, at its right.
        const QRectF a = wordAt(*doc, 0, QStringLiteral("$$a=1$$")), b = wordAt(*doc, 0, QStringLiteral("$$b=2$$"));
        QVERIFY(!a.isEmpty() && !b.isEmpty());
        QVERIFY2(b.top() >= a.bottom() - 0.5, qPrintable(QStringLiteral("%1 under %2").arg(b.top()).arg(a.bottom())));
        QVERIFY2(std::abs(a.right() - 540) < 1.5 && std::abs(b.right() - 540) < 1.5, qPrintable(QStringLiteral("%1, %2").arg(a.right()).arg(b.right())));

        // An x in an equation sits on the line as the text's x does.
        const QRectF eq = wordAt(*doc, 0, QStringLiteral("$x$"));
        const QList<QRectF> xs = wordsAt(*doc, 0, QStringLiteral("x"));
        QVERIFY(!eq.isEmpty() && xs.size() == 2);
        // (The x after the space: the one before ends where the
        // equation's box starts.)
        const int textFoot = inkBox(page, atScale(xs.at(1), scale)).bottom(), eqFoot = inkBox(page, atScale(eq, scale).adjusted(1, 0, -1, 0)).bottom();
        // A matrix of twelve rows: on its middle (the axis, a little
        // above the text's baseline).
        const QRectF w = wordAt(*doc, 0, QStringLiteral("w")), matrix = wordAt(*doc, 0, QStringLiteral("$\\begin{matrix}") + QStringLiteral("7 \\\\ ").repeated(11) + QStringLiteral("7\\end{matrix}$"));
        QVERIFY(!w.isEmpty() && !matrix.isEmpty());
        const QRect wInk = inkBox(page, atScale(w, scale)), mInk = inkBox(page, atScale(matrix, scale).adjusted(1, 0, -1, 0));
        const qreal axisAbove = (wInk.bottom() - mInk.center().y()) / scale;
        QVERIFY2(axisAbove > 1 && axisAbove < 4, qPrintable(QStringLiteral("its middle %1 points above the text's foot").arg(axisAbove)));
        QVERIFY2(std::abs(eqFoot - textFoot) <= 0.5 * scale, qPrintable(QStringLiteral("%1 against %2 pixels").arg(eqFoot).arg(textFoot)));
    }

    // An equation drawn on whole pixels (its picture's pixels the page's,
    // wherever the page is drawn), and no finer than 16 million pixels
    // however large the page is drawn.
    void equationsDrawnSharp()
    {
        Docx d;
        d.body = para(run("Then ") + "<m:oMath>" + mr("y=") + "<m:f><m:num>" + mr("a") + "</m:num><m:den>" + mr("b") + "</m:den></m:f></m:oMath>");
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        const QRectF eq = wordAt(*doc, 0, QStringLiteral("$y=\\frac{a}{b}$"));
        QVERIFY(!eq.isEmpty());
        constexpr qreal scale = 5;
        const QSizeF size = doc->pageSize(0) * scale;
        const auto greys = [&](QPointF shift) {
            QImage image(size.toSize() + QSize(2, 2), QImage::Format_ARGB32);
            image.fill(Qt::white);
            QPainter painter(&image);
            doc->render(0, &painter, QRectF(shift, size));
            painter.end();
            const QRect r = atScale(eq.translated(shift / scale), scale);
            int n = 0;
            for (int y = r.top(); y <= r.bottom(); ++y)
                for (int x = r.left(); x <= r.right(); ++x) {
                    const int g = qGray(image.pixel(x, y));
                    n += g > 20 && g < 235 ? 1 : 0;
                }
            return n;
        };
        const int whole = greys(QPointF(0, 0)), quarter = greys(QPointF(0.25, 0.25)), half = greys(QPointF(0.5, 0.5));
        QVERIFY2(whole > 50 && std::abs(quarter - whole) <= whole / 50 && std::abs(half - whole) <= whole / 50,
                 qPrintable(QStringLiteral("%1, %2, %3 grey pixels").arg(whole).arg(quarter).arg(half)));

        // Drawn at 1200 pixels a point: a picture of 16 million pixels made
        // larger, its edges soft (its grey across an edge many pixels
        // wide), where at 100 its own (sharp).
        const auto edge = [&](qreal at) {
            // (Across the middle of the y, its first letter.)
            const QRect whole = atScale(eq, at);
            const QRect area(whole.left(), whole.center().y() - 400, std::min(whole.width() * 2 / 5, 12000), 800);
            const QImage part = doc->render(0, at, area);
            int runs = 0, greys = 0, run = 0;
            for (int y = 0; y < part.height(); y += 16)
                for (int x = 0; x < part.width(); ++x) {
                    const int g = qGray(part.pixel(x, y));
                    if (g > 20 && g < 235) {
                        ++run;
                    } else if (run > 0) {
                        ++runs;
                        greys += run;
                        run = 0;
                    }
                }
            return runs > 0 ? qreal(greys) / runs : 0.0;
        };
        const qreal sharp = edge(100), soft = edge(1200);
        QVERIFY2(sharp > 0 && soft > 3 * sharp, qPrintable(QStringLiteral("%1 grey pixels across an edge at 1200, %2 at 100").arg(soft).arg(sharp)));
    }

    // A heading's equation in its text; an equation too deep to typeset
    // said; one past the equations typeset in italics, as its text.
    void equationsAtTheEdges()
    {
        Docx d;
        QByteArray deep = mr("z");
        for (int i = 0; i < 80; ++i) deep = "<m:box><m:e>" + deep + "</m:e></m:box>";
        d.body = para(run("Ohm: ") + "<m:oMath>" + mr("V=IR") + "</m:oMath>", "<w:outlineLvl w:val=\"0\"/>") + para("<m:oMath>" + deep + "</m:oMath>");
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        QVERIFY(!doc->headings().isEmpty());
        QCOMPARE(doc->headings().first().text, QStringLiteral("Ohm: $V=IR$"));
        QVERIFY2(doc->notShown().join(QLatin1Char(' ')).contains(QStringLiteral("equations not read whole")), qPrintable(doc->notShown().join(QLatin1Char(' '))));
    }

    // Equations drawn as TeX draws them: one on a line of its own centred,
    // in display style (a sum's limits over and under it, a fraction
    // taller than a line); one in a line of text, between its words;
    // sharp when the page is drawn large; in a header with fields too.
    void equationsTypeset()
    {
        const QByteArray sum = "<m:nary><m:naryPr><m:chr m:val=\"∑\"/></m:naryPr><m:sub>" + mr("n=0") + "</m:sub><m:sup>" + mr("N") + "</m:sup><m:e>"
                               + "<m:f><m:num>" + mr("1") + "</m:num><m:den>" + mr("n") + "</m:den></m:f></m:e></m:nary>";
        const QByteArray inline_ = "<m:sSub><m:e>" + mr("Z") + "</m:e><m:sub>" + mr("0") + "</m:sub></m:sSub>" + mr("=")
                                   + "<m:rad><m:radPr><m:degHide m:val=\"1\"/></m:radPr><m:deg/><m:e>" + mr("L/C") + "</m:e></m:rad>";
        Docx d;
        d.body = para("Before") + "<w:p><m:oMathPara><m:oMath>" + sum + "</m:oMath></m:oMathPara></w:p>" + para(run("where ") + "<m:oMath>" + inline_ + "</m:oMath>" + run(" is"))
                 + "<w:p><m:oMathPara><m:oMathParaPr><m:jc m:val=\"left\"/></m:oMathParaPr><m:oMath>" + mr("y=1") + "</m:oMath></m:oMathPara></w:p>" + para("After");
        d.lastSection = sectPr(612, 792, 72, "<w:headerReference w:type=\"default\" r:id=\"rIdH1\"/>");
        d.rels = rel("rIdH1", "header", "header1.xml");
        d.extra << zip::Entry{QStringLiteral("word/header1.xml"),
                              headerPart("hdr", para(run("P") + "<w:fldSimple w:instr=\" PAGE \"><w:r><w:t>1</w:t></w:r></w:fldSimple>" + "<m:oMath>" + mr("WWWWWWWW")
                                                     + "</m:oMath>"))};
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        QVERIFY2(doc->notShown().filter(QStringLiteral("equation")).isEmpty(), qPrintable(doc->notShown().join(QLatin1Char(' '))));
        const QString display = QStringLiteral("$$\\sum\\limits_{n=0}^{N}{\\frac{1}{n}}$$");
        const QString text = doc->pageText(0);
        QVERIFY2(text.contains(QStringLiteral("where $Z_0=\\sqrt{L/C}$ is")) && text.contains(display + QLatin1Char('\n')), qPrintable(text));
        const QRectF before = wordAt(*doc, 0, QStringLiteral("Before"));
        const QRectF shown = wordAt(*doc, 0, display);
        // Centred; its limits over and under, the fraction: far taller
        // than a line.
        QVERIFY2(std::abs(shown.center().x() - 306) < 2 && shown.width() > 10, qPrintable(QStringLiteral("%1 %2").arg(shown.center().x()).arg(shown.width())));
        QVERIFY2(shown.height() > 2.2 * before.height() && shown.top() >= before.bottom() - 0.5,
                 qPrintable(QStringLiteral("%1 against %2").arg(shown.height()).arg(before.height())));
        // One its paragraph's equations' properties put on the left.
        QVERIFY2(std::abs(wordAt(*doc, 0, QStringLiteral("$$y=1$$")).left() - 72) < 2, qPrintable(QString::number(wordAt(*doc, 0, QStringLiteral("$$y=1$$")).left())));
        const QRectF where = wordAt(*doc, 0, QStringLiteral("where")), is = wordAt(*doc, 0, QStringLiteral("is"));
        const QRectF z = wordAt(*doc, 0, QStringLiteral("$Z_0=\\sqrt{L/C}$"));
        QVERIFY2(z.left() >= where.right() && is.left() >= z.right() && z.width() > 30, qPrintable(QStringLiteral("%1 %2 %3").arg(where.right()).arg(z.left()).arg(is.left())));
        const QImage page = doc->render(0, 2.0);
        // Drawn as large as it was measured: its ink within its place in
        // the line (typeset larger, over the lines above and below).
        int inkTop = 9999, inkBottom = -1;
        for (int y = qRound(before.bottom() * 2) + 1; y < qRound(where.top() * 2) - 1; ++y)
            if (inked(page, QRect(qRound(shown.left() * 2), y, qRound(shown.width() * 2), 1)) > 0) {
                inkTop = std::min(inkTop, y);
                inkBottom = std::max(inkBottom, y);
            }
        QVERIFY2(inkTop >= shown.top() * 2 - 1 && inkBottom <= shown.bottom() * 2 + 1,
                 qPrintable(QStringLiteral("ink %1 to %2, its place %3 to %4").arg(inkTop / 2.0).arg(inkBottom / 2.0).arg(shown.top()).arg(shown.bottom())));
        // Drawn: ink where each is, a line of text's worth and more for
        // the sum.
        const auto at2 = [](const QRectF& r) { return QRectF(r.topLeft() * 2, r.size() * 2).toAlignedRect(); };
        QVERIFY2(inked(page, at2(shown)) > 400, qPrintable(QString::number(inked(page, at2(shown)))));
        QVERIFY2(inked(page, at2(z)) > 150, qPrintable(QString::number(inked(page, at2(z)))));
        // Drawn 12 times larger: typeset at that size, its edges sharp (an
        // image drawn larger blurs them: grey all along).
        const QImage large = doc->render(0, 12.0, QRectF(z.topLeft() * 12, z.size() * 12).toAlignedRect());
        int ink = 0, grey = 0;
        for (int y = 0; y < large.height(); ++y)
            for (int x = 0; x < large.width(); ++x) {
                const int g = qGray(large.pixel(x, y));
                ink += g < 128 ? 1 : 0;
                grey += g >= 40 && g <= 215 ? 1 : 0;
            }
        QVERIFY2(ink > 2000 && grey < ink / 2, qPrintable(QStringLiteral("%1 dark, %2 grey").arg(ink).arg(grey)));
        // Deep in its subscripts, on the line's baseline: its x on the
        // text's.
        Docx deep;
        const QByteArray subs = "<m:sSub><m:e>" + mr("x") + "</m:e><m:sub><m:sSub><m:e>" + mr("i") + "</m:e><m:sub><m:sSub><m:e>" + mr("j") + "</m:e><m:sub><m:sSub><m:e>"
                                + mr("k") + "</m:e><m:sub>" + mr("l") + "</m:sub></m:sSub></m:sub></m:sSub></m:sub></m:sSub>";
        deep.body = para(run("x ") + "<m:oMath>" + subs + "</m:oMath>");
        const auto low = readDocx(deep.build());
        QVERIFY(low != nullptr);
        const QRectF tx = wordAt(*low, 0, QStringLiteral("x")), mx = wordAt(*low, 0, QStringLiteral("$x_{i_{j_{k_l}}}$"));
        QVERIFY(!tx.isEmpty() && !mx.isEmpty());
        const QImage lowPage = low->render(0, 4.0);
        const auto lowestInk = [&lowPage](qreal left, qreal right, qreal top, qreal bottom) {
            for (int y = qRound(bottom * 4); y >= qRound(top * 4); --y)
                if (inked(lowPage, QRect(qRound(left * 4), y, std::max(1, qRound((right - left) * 4)), 1)) > 0) return y / 4.0;
            return -1.0;
        };
        const qreal textBase = lowestInk(tx.left(), tx.right(), tx.top(), tx.bottom());
        const qreal mathBase = lowestInk(mx.left(), mx.left() + 3, mx.top(), mx.bottom());
        QVERIFY2(textBase > 0 && std::abs(textBase - mathBase) <= 0.5, qPrintable(QStringLiteral("text %1, equation %2").arg(textBase).arg(mathBase)));
        // A fraction of fractions on a line of its own larger than in a line
        // of text, as Word sets them.
        Docx sizes;
        const QByteArray half = "<m:f><m:num>" + mr("1") + "</m:num><m:den>" + mr("2") + "</m:den></m:f>";
        const QByteArray nested = "<m:oMath><m:f><m:num>" + half + "</m:num><m:den>" + half + "</m:den></m:f></m:oMath>";
        sizes.body = "<w:p><m:oMathPara>" + nested + "</m:oMathPara></w:p>" + para(run("a ") + nested);
        const auto sized = readDocx(sizes.build());
        QVERIFY(sized != nullptr);
        const QString tex = QStringLiteral("\\frac{\\frac{1}{2}}{\\frac{1}{2}}");
        const QRectF big = wordAt(*sized, 0, QStringLiteral("$$") + tex + QStringLiteral("$$")), small = wordAt(*sized, 0, QLatin1Char('$') + tex + QLatin1Char('$'));
        QVERIFY2(big.height() > 1.25 * small.height() && big.width() > 1.15 * small.width(),
                 qPrintable(QStringLiteral("%1 x %2 against %3 x %4").arg(big.width()).arg(big.height()).arg(small.width()).arg(small.height())));
        // The header's equation after its page's number.
        const QRect head(72 * 2, 36 * 2, 468 * 2, 30 * 2);
        int right = 0;
        for (int x = head.left(); x <= head.right(); ++x)
            if (inked(page, QRect(x, head.top(), 1, head.height())) > 0) right = x;
        QVERIFY2(right > (72 + 60) * 2, qPrintable(QString::number(right / 2.0)));
    }

    // Text in an equation drawn as written: braces, a dollar, a tilde and
    // a caret its own characters, two hyphens not a dash (the typesetter's
    // \text, the Markdown viewer's too).
    void equationTextAsWritten()
    {
        QFont font(QStringLiteral("Times New Roman"));
        font.setPixelSize(40);
        const auto width = [&font](const char* tex) { return qucs_s::math::measure(QString::fromUtf8(tex), font, false).width; };
        const qreal a = width("\\text{a}"), none = width("\\text{}");
        QVERIFY2(width("\\text{\\{a\\}}") > a + 10, qPrintable(QStringLiteral("%1 against %2").arg(width("\\text{\\{a\\}}")).arg(a)));
        // An escaped character and its name: the same character.
        for (const auto& [escaped, named] : {std::make_pair("\\text{\\{a\\}}", "\\text{\\textbraceleft{}a\\textbraceright{}}"),
                                             std::make_pair("\\text{\\$}", "\\text{\\textdollar{}}"), std::make_pair("\\text{^}", "\\text{\\textasciicircum{}}")})
            QVERIFY2(std::abs(width(escaped) - width(named)) < 0.01, qPrintable(QStringLiteral("%1: %2, %3").arg(QLatin1String(named)).arg(width(escaped)).arg(width(named))));
        for (const char* one : {"\\text{\\$}", "\\text{\\textasciitilde{}}", "\\text{\\textasciicircum{}}", "\\text{\\textbackslash{}}", "\\text{^}"})
            QVERIFY2(width(one) > none + 5, one);
        // (A dollar as written: none, as TeX's text drops it.)
        QVERIFY2(std::abs(width("\\text{a$b}") - width("\\text{ab}")) < 0.01, qPrintable(QString::number(width("\\text{a$b}"))));
        // (A dash, and two hyphens: not as wide.)
        QVERIFY2(std::abs(width("\\text{a-{}-b}") - width("\\text{a--b}")) > 1, qPrintable(QString::number(width("\\text{a--b}"))));
        // Grouping braces and a tilde as TeX reads them, as before.
        QVERIFY2(std::abs(width("\\text{{a}}") - a) < 0.5, qPrintable(QString::number(width("\\text{{a}}"))));
        QVERIFY2(std::abs(width("\\text{a~b}") - width("\\text{a b}")) < 0.5, qPrintable(QString::number(width("\\text{a~b}"))));
    }

    // An equation wider than its line broken before its operators, as
    // Word breaks it: on line after line, none of it past the margin, its
    // text whole once. One with nowhere to break it: said.
    void longEquationsBroken()
    {
        Docx d;
        // (Operators in a fraction and in delimiters: not broken there.)
        const QByteArray frac = "<m:f><m:num>" + mr("a+1") + "</m:num><m:den>" + mr("b") + "</m:den></m:f>";
        const QByteArray pair = "<m:d><m:e>" + mr("c-d") + "</m:e></m:d>";
        QByteArray terms;
        for (int i = 0; i < 300; ++i) terms += (i % 10 == 9 ? pair : frac) + mr("+");
        d.body = para(run("Sum: ") + "<m:oMath>" + terms + mr("z") + "</m:oMath>") + "<w:p><m:oMathPara><m:oMath>" + mr("y=") + terms + mr("z")
                 + "</m:oMath></m:oMathPara></w:p>";
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        QVERIFY2(doc->notShown().filter(QStringLiteral("equation")).isEmpty(), qPrintable(doc->notShown().join(QLatin1Char(' '))));
        QString tex;
        for (int i = 0; i < 300; ++i) tex += i % 10 == 9 ? QStringLiteral("\\left(c-d\\right)+") : QStringLiteral("\\frac{a+1}{b}+");
        tex += QLatin1Char('z');
        QString all;
        for (int p = 0; p < doc->pageCount(); ++p) all += doc->pageText(p);
        QVERIFY2(all.count(QLatin1Char('$') + tex + QLatin1Char('$')) == 1 && all.count(QStringLiteral("$$y=") + tex + QStringLiteral("$$")) == 1, qPrintable(all.left(300)));
        // Its pieces' words: the first alone, none empty.
        int words = 0;
        for (const docx::PagePart& part : doc->parts(0))
            for (const auto& w : part.words) {
                words += w.first.startsWith(QLatin1Char('$')) ? 1 : 0;
                QVERIFY2(!w.first.isEmpty(), qPrintable(w.first));
            }
        QCOMPARE(words, 2);
        // On some ten lines and more, each drawn within the margins.
        const QImage page = doc->render(0, 1.0);
        QCOMPARE(inked(page, QRect(541, 0, 71, 792)), 0);
        int lines = 0;
        bool was = false;
        for (int y = 72; y < 720; ++y) {
            const bool any = inked(page, QRect(72, y, 468, 1)) > 0;
            lines += any && !was ? 1 : 0;
            was = any;
        }
        QVERIFY2(lines > 10, qPrintable(QString::number(lines)));

        // Each piece's operator spaced as within the equation: a gap on
        // either side of each + (set first, with nothing before it, a
        // sign: none after it).
        Docx plus;
        QByteArray sums;
        for (int i = 0; i < 200; ++i) sums += mr("a+");
        plus.body = para("<m:oMath>" + sums + mr("a") + "</m:oMath>");
        const auto plain = readDocx(plus.build());
        QVERIFY(plain != nullptr);
        const QImage first = plain->render(0, 4.0);
        // (The first line: its first piece's, the equation's word.)
        QString pluses = QStringLiteral("$");
        for (int i = 0; i < 200; ++i) pluses += QStringLiteral("a+");
        const QRectF line = wordAt(*plain, 0, pluses + QStringLiteral("a$"));
        QVERIFY2(!line.isEmpty(), qPrintable(plain->pageText(0).left(100)));
        const QRect band(72 * 4, qRound(line.top() * 4) + 1, 468 * 4, qRound(line.height() * 4) - 2);
        int gaps = 0, narrowest = 9999, blank = 0;
        bool inkBefore = false;
        for (int x = band.left(); x <= band.right(); ++x) {
            const bool any = inked(first, QRect(x, band.top(), 1, band.height())) > 0;
            if (any && inkBefore && blank > 0) {
                ++gaps;
                narrowest = std::min(narrowest, blank);
            }
            if (any) inkBefore = true, blank = 0;
            else ++blank;
        }
        QVERIFY2(gaps > 20 && narrowest >= 8, qPrintable(QStringLiteral("%1 gaps, the narrowest %2 pixels").arg(gaps).arg(narrowest)));

        Docx wide;
        wide.body = para("<m:oMath><m:f><m:num>" + terms + mr("z") + "</m:num><m:den>" + mr("2") + "</m:den></m:f></m:oMath>");
        const auto unbroken = readDocx(wide.build());
        QVERIFY(unbroken != nullptr);
        QVERIFY2(unbroken->notShown().join(QLatin1Char(' ')).contains(QStringLiteral("wider than their line")), qPrintable(unbroken->notShown().join(QLatin1Char(' '))));
    }

    // Where a long equation may break: before an operator outside its
    // groups, delimiters and environments, not before a sign.
    void equationPieces_data()
    {
        QTest::addColumn<QString>("tex");
        QTest::addColumn<QStringList>("pieces");
        QTest::newRow("operators") << QStringLiteral("a+b=c") << QStringList{QStringLiteral("a"), QStringLiteral("+b"), QStringLiteral("=c")};
        QTest::newRow("minus signs") << QStringLiteral("a\u2212b-c") << QStringList{QStringLiteral("a"), QStringLiteral("\u2212b"), QStringLiteral("-c")};
        QTest::newRow("a sign after an operator") << QStringLiteral("x=\u2212b+-c")
                                                  << QStringList{QStringLiteral("x"), QStringLiteral("=\u2212b"), QStringLiteral("+-c")};
        QTest::newRow("a script's sign") << QStringLiteral("x^-1+y_+") << QStringList{QStringLiteral("x^-1"), QStringLiteral("+y_+")};
        QTest::newRow("after brackets and commas") << QStringLiteral("+(\u2212a)+f(b,\u2212c)+[-d]")
                                                   << QStringList{QStringLiteral("+(\u2212a)"), QStringLiteral("+f(b,\u2212c)"), QStringLiteral("+[-d]")};
        QTest::newRow("groups, delimiters, environments")
            << QStringLiteral("{a+b}+\\left(c+d\\right)+\\begin{matrix}e+f\\end{matrix}+g")
            << QStringList{QStringLiteral("{a+b}"), QStringLiteral("+\\left(c+d\\right)"), QStringLiteral("+\\begin{matrix}e+f\\end{matrix}"), QStringLiteral("+g")};
        QTest::newRow("escaped braces, one unmatched")
            << QStringLiteral("\\{a+b\\}+\\{-c+d") << QStringList{QStringLiteral("\\{a"), QStringLiteral("+b\\}"), QStringLiteral("+\\{-c"), QStringLiteral("+d")};
        QTest::newRow("after a semicolon, typed brackets") << QStringLiteral("f(a;-b)+\u27E8-c\u27E9+\u230A-d\u230B+\u2308-e\u2309")
                                                           << QStringList{QStringLiteral("f(a;-b)"), QStringLiteral("+\u27E8-c\u27E9"), QStringLiteral("+\u230A-d\u230B"),
                                                                          QStringLiteral("+\u2308-e\u2309")};
        QTest::newRow("bars, double brackets")
            << QStringLiteral("|-x|+1-|y|+\u2329-a\u232A+\u27E6-b\u27E7+\\|-c\\|+\\lvert -d\\rvert+\\lVert -e\\rVert")
            << QStringList{QStringLiteral("|-x|"), QStringLiteral("+1"), QStringLiteral("-|y|"), QStringLiteral("+\u2329-a\u232A"), QStringLiteral("+\u27E6-b\u27E7"),
                           QStringLiteral("+\\|-c\\|"), QStringLiteral("+\\lvert -d\\rvert"), QStringLiteral("+\\lVert -e\\rVert")};
        QTest::newRow("bars after a term, double bars, named")
            << QStringLiteral("|\u2016-v\u2016|+2|-x|+\u2016-y\u2016+\\vert -z\\vert+\\Vert -w\\Vert+\\lfloor -a\\rfloor+\\langle -b\\rangle+\\lceil -c\\rceil+\\lbrack -d\\rbrack"
                              "+\\llbracket -e\\rrbracket")
            << QStringList{QStringLiteral("|\u2016-v\u2016|"), QStringLiteral("+2|-x|"), QStringLiteral("+\u2016-y\u2016"), QStringLiteral("+\\vert -z\\vert"), QStringLiteral("+\\Vert -w\\Vert"),
                           QStringLiteral("+\\lfloor -a\\rfloor"), QStringLiteral("+\\langle -b\\rangle"), QStringLiteral("+\\lceil -c\\rceil"),
                           QStringLiteral("+\\lbrack -d\\rbrack"), QStringLiteral("+\\llbracket -e\\rrbracket")};
        QTest::newRow("brackets of none") << QStringLiteral("\\left.x+y\\right.+2") << QStringList{QStringLiteral("\\left.x+y\\right."), QStringLiteral("+2")};
        QTest::newRow("Word's absolute value") << QStringLiteral("\\left| x \\right| + 2") << QStringList{QStringLiteral("\\left| x \\right| "), QStringLiteral("+ 2")};
        QTest::newRow("Word's norm") << QStringLiteral("\\left\\| x \\right\\| + 2") << QStringList{QStringLiteral("\\left\\| x \\right\\| "), QStringLiteral("+ 2")};
        QTest::newRow("Word's absolute value, then bars")
            << QStringLiteral("\\left|a\\right|+|b|-1") << QStringList{QStringLiteral("\\left|a\\right|"), QStringLiteral("+|b|"), QStringLiteral("-1")};
        QTest::newRow("bars after Word's absolute value")
            << QStringLiteral("a+\\left|x\\right|-|y|+1")
            << QStringList{QStringLiteral("a"), QStringLiteral("+\\left|x\\right|"), QStringLiteral("-|y|"), QStringLiteral("+1")};
        QTest::newRow("a bar in braces, bars nested")
            << QStringLiteral("\\left\\{a|b\\right\\}+|c|-1+|\\|-d\\||+|\\Vert -e\\Vert|")
            << QStringList{QStringLiteral("\\left\\{a|b\\right\\}"), QStringLiteral("+|c|"), QStringLiteral("-1"), QStringLiteral("+|\\|-d\\||"),
                           QStringLiteral("+|\\Vert -e\\Vert|")};
        // (A delimiter past U+FFFF is taken whole: half of one left a
        // character, a term, before the sign.)
        QTest::newRow("an unmatched \\right, then \\left of a bracket past U+FFFF")
            << QStringLiteral("\\right)\\left") + QString::fromUcs4(U"\U0001D400") + QStringLiteral("-x")
            << QStringList{QStringLiteral("\\right)\\left") + QString::fromUcs4(U"\U0001D400") + QStringLiteral("-x")};
        QTest::newRow("none") << QStringLiteral("xyz") << QStringList{QStringLiteral("xyz")};
    }
    void equationPieces()
    {
        QFETCH(QString, tex);
        QFETCH(QStringList, pieces);
        QCOMPARE(docx::equationPieces(tex), pieces);
    }

    // An equation wider than its own line, not the page's, broken: in a
    // paragraph indented 3 inches, in a table's cell 2 inches wide, one
    // only a little wider than its line.
    void longEquationsInNarrowLines()
    {
        const QByteArray frac = "<m:f><m:num>" + mr("a") + "</m:num><m:den>" + mr("b") + "</m:den></m:f>";
        const auto terms = [&frac](int n) {
            QByteArray out;
            for (int i = 0; i < n; ++i) out += frac + mr("+");
            return "<m:oMath>" + out + mr("z") + "</m:oMath>";
        };
        Docx d;
        d.body = para(terms(14), "<w:ind w:left=\"4320\"/>")
                 + "<w:tbl><w:tblPr><w:tblW w:w=\"5760\" w:type=\"dxa\"/></w:tblPr><w:tblGrid><w:gridCol w:w=\"2880\"/><w:gridCol w:w=\"2880\"/></w:tblGrid><w:tr><w:tc>"
                 + para(terms(12)) + "</w:tc><w:tc>" + para("NEXT") + "</w:tc></w:tr></w:tbl>" + para(terms(8));
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        QVERIFY2(doc->notShown().filter(QStringLiteral("equation")).isEmpty(), qPrintable(doc->notShown().join(QLatin1Char(' '))));
        constexpr qreal scale = 2;
        const QImage page = doc->render(0, scale);
        QCOMPARE(inked(page, QRect(qRound(541 * scale), 0, page.width(), page.height())), 0);
        // (Right of the cell, only its neighbour's word.)
        const QRectF next = wordAt(*doc, 0, QStringLiteral("NEXT"));
        QVERIFY(!next.isEmpty());
        const QRectF eq = wordsAt(*doc, 0, QStringLiteral("$") + QString(QStringLiteral("\\frac{a}{b}+")).repeated(12) + QStringLiteral("z$")).value(0);
        QVERIFY(!eq.isEmpty());
        // (Down to the equation after the table.)
        const QRectF below = wordAt(*doc, 0, QStringLiteral("$") + QString(QStringLiteral("\\frac{a}{b}+")).repeated(8) + QStringLiteral("z$"));
        QVERIFY(below.top() > eq.top());
        const QRect right(qRound(216 * scale), qRound(eq.top() * scale), qRound(324 * scale), qRound((below.top() - eq.top()) * scale) - 2);
        QCOMPARE(inked(page, right) - inked(page, atScale(next, scale) & right), 0);

        // One a little wider than its line: its line made 4 points
        // narrower than it.
        Docx plain;
        plain.body = para(terms(8));
        const auto one = readDocx(plain.build());
        QVERIFY(one != nullptr);
        const QString tex = QStringLiteral("$") + QString(QStringLiteral("\\frac{a}{b}+")).repeated(8) + QStringLiteral("z$");
        const qreal wide = wordAt(*one, 0, tex).width();
        QVERIFY(wide > 100 && wide < 400);
        Docx narrow;
        narrow.body = para(terms(8), "<w:ind w:right=\"" + QByteArray::number(qRound((468 - wide + 4) * 20)) + "\"/>");
        const auto cut = readDocx(narrow.build());
        QVERIFY(cut != nullptr);
        const qreal first = wordAt(*cut, 0, tex).width();
        QVERIFY2(first > 0 && first < wide - 4, qPrintable(QStringLiteral("%1 of %2").arg(first).arg(wide)));
        // (After the table, the page's width again: not broken.)
        const qreal after = wordAt(*doc, 0, tex).width();
        QVERIFY2(std::abs(after - wide) < 0.5, qPrintable(QStringLiteral("%1 of %2").arg(after).arg(wide)));
    }

    // An equation held to its line's own width, however it is given: a
    // first line's indent, a table's cell (its columns, a cell spanning
    // two; its margins, the table's or its own; its width with no grid).
    // Each equation made as wide as falls between its line's width and a
    // width read wrong, so that only the right one breaks it or not.
    void equationsHeldToTheirLine()
    {
        // (x+ n times and k a's, on the page's width: how wide.)
        const auto equation = [](int n, int k) {
            return "<m:oMath>" + mr("x+").repeated(n) + "<m:r><m:t>" + QByteArray(k, 'a') + "</m:t></m:r></m:oMath>";
        };
        const auto texOf = [](int n, int k) { return QLatin1Char('$') + QStringLiteral("x+").repeated(n) + QString(k, QLatin1Char('a')) + QLatin1Char('$'); };
        Docx sizes;
        for (int n = 1; n <= 30; ++n)
            for (int k = 0; k <= 4; ++k) sizes.body += para(equation(n, k));
        const auto measured = readDocx(sizes.build());
        QVERIFY(measured != nullptr);
        QHash<std::pair<int, int>, qreal> widths;
        for (int p = 0; p < measured->pageCount(); ++p)
            for (int n = 1; n <= 30; ++n)
                for (int k = 0; k <= 4; ++k)
                    if (const QRectF r = wordAt(*measured, p, texOf(n, k)); !r.isEmpty()) widths.insert({n, k}, r.width());
        // (One between the line's width and a width read wrong, a point
        // to spare each side: the nearest the line's, that any width read
        // wrong the same way finds it so.)
        const auto between = [&widths](qreal room, qreal wrong) {
            std::pair<int, int> best(0, 0);
            qreal off = 1e9;
            for (auto it = widths.cbegin(); it != widths.cend(); ++it) {
                const qreal w = it.value();
                const bool inside = wrong > room ? w > room + 1 && w < wrong - 1 : w < room - 1 && w > wrong + 1;
                if (inside && (std::abs(w - room) < off || (std::abs(w - room) == off && it.key() < best))) {
                    off = std::abs(w - room);
                    best = it.key();
                }
            }
            return best;
        };
        const auto cell = [](const QByteArray& tcPr, const QByteArray& content) { return "<w:tc><w:tcPr>" + tcPr + "</w:tcPr>" + para(content) + "</w:tc>"; };
        const auto grid = [](std::initializer_list<int> twips) {
            QByteArray g = "<w:tblGrid>";
            for (const int t : twips) g += "<w:gridCol w:w=\"" + QByteArray::number(t) + "\"/>";
            return g + "</w:tblGrid>";
        };
        struct Case {
            const char* what;
            qreal room, wrong;   // (its line's width; one read wrong)
            std::function<QByteArray(const QByteArray&)> body;
        };
        const QList<Case> cases = {
            {"a first line indented 2 inches", 468 - 144, 468,
             [](const QByteArray& eq) { return para(eq, "<w:ind w:firstLine=\"2880\"/>"); }},
            {"a cell 2 inches wide, its padding", 144 - 10.8, 144,
             [&](const QByteArray& eq) { return "<w:tbl>" + grid({2880, 2880}) + "<w:tr>" + cell({}, eq) + cell({}, run("NEXT")) + "</w:tr></w:tbl>"; }},
            {"a cell spanning two columns of 1 inch", 144 - 10.8, 72 - 10.8,
             [&](const QByteArray& eq) {
                 return "<w:tbl>" + grid({1440, 1440, 1440}) + "<w:tr>" + cell("<w:gridSpan w:val=\"2\"/>", eq) + cell({}, run("NEXT")) + "</w:tr></w:tbl>";
             }},
            {"a cell's own margins of half an inch", 144 - 72, 144 - 10.8,
             [&](const QByteArray& eq) {
                 return "<w:tbl>" + grid({2880, 2880}) + "<w:tr>"
                        + cell("<w:tcMar><w:left w:w=\"720\" w:type=\"dxa\"/><w:right w:w=\"720\" w:type=\"dxa\"/></w:tcMar>", eq) + cell({}, run("NEXT"))
                        + "</w:tr></w:tbl>";
             }},
            {"a cell 2 inches wide with no grid", 144 - 10.8, 468,
             [&](const QByteArray& eq) {
                 return "<w:tbl><w:tr>" + cell("<w:tcW w:w=\"2880\" w:type=\"dxa\"/>", eq) + cell("<w:tcW w:w=\"2880\" w:type=\"dxa\"/>", run("NEXT"))
                        + "</w:tr></w:tbl>";
             }},
        };
        for (const Case& c : cases) {
            const auto [n, k] = between(c.room, c.wrong);
            QVERIFY2(n > 0, c.what);
            const qreal wide = widths.value({n, k});
            Docx d;
            d.body = c.body(equation(n, k));
            const auto doc = readDocx(d.build());
            QVERIFY(doc != nullptr);
            // Broken (its first piece narrower than it) when wider than
            // its line, else whole.
            const qreal first = wordAt(*doc, 0, texOf(n, k)).width();
            QVERIFY2(first > 0 && (wide > c.room ? first < wide - 1 : std::abs(first - wide) < 0.5),
                     qPrintable(QStringLiteral("%1: %2 of %3 on a line of %4").arg(QLatin1String(c.what)).arg(first).arg(wide).arg(c.room)));
        }

        // The cell's own margins drawn, and the width of a cell with no
        // grid: its text half an inch in; the next cell 2 inches on.
        Docx drawn;
        drawn.body = cases.at(3).body(run("IN")) + cases.at(4).body(run("ON"));
        const auto laid = readDocx(drawn.build());
        QVERIFY(laid != nullptr);
        const QRectF in = wordAt(*laid, 0, QStringLiteral("IN")), next = wordsAt(*laid, 0, QStringLiteral("NEXT")).value(1);
        QVERIFY2(std::abs(in.left() - 108) < 1, qPrintable(QString::number(in.left())));
        QVERIFY2(std::abs(next.left() - (216 + 5.4)) < 1, qPrintable(QString::number(next.left())));

        // Widths read as Word reads them: a cell's start and end margins
        // (as left and right); its own right margin; a cell spanning two
        // columns gives neither its width; the grid's width over a cell's;
        // a width in fiftieths of a percent, or as "50%", of the width the
        // table stands in; a cell's own top and bottom margins.
        const auto table = [&](const QByteArray& gridOrNone, const QList<QByteArray>& rows) {
            QByteArray t = "<w:tbl>" + gridOrNone;
            for (const QByteArray& r : rows) t += "<w:tr>" + r + "</w:tr>";
            return t + "</w:tbl>";
        };
        const QByteArray margins = "<w:tcMar><w:start w:w=\"720\" w:type=\"dxa\"/><w:end w:w=\"720\" w:type=\"dxa\"/></w:tcMar>";
        QByteArray ws;
        for (int i = 0; i < 60; ++i) ws += run("W ");
        Docx kinds;
        kinds.body = table(grid({2880, 2880}), {cell(margins, run("STARTS")) + cell({}, run("NEXT"))})
                     + table(grid({4320, 4320}), {cell("<w:tcMar><w:right w:w=\"2880\" w:type=\"dxa\"/></w:tcMar>", ws) + cell({}, run("NEXT"))})
                     + table({}, {cell("<w:gridSpan w:val=\"2\"/><w:tcW w:w=\"5760\" w:type=\"dxa\"/>", run("SPAN")),
                                  cell("<w:tcW w:w=\"1440\" w:type=\"dxa\"/>", run("FIRST")) + cell("<w:tcW w:w=\"1440\" w:type=\"dxa\"/>", run("SECOND"))})
                     + table(grid({2880, 2880}), {cell("<w:tcW w:w=\"1440\" w:type=\"dxa\"/>", run("ONE")) + cell("<w:tcW w:w=\"1440\" w:type=\"dxa\"/>", run("GRIDS"))})
                     + table({}, {cell("<w:tcW w:w=\"2500\" w:type=\"pct\"/>", run("ONE")) + cell("<w:tcW w:w=\"2500\" w:type=\"pct\"/>", run("FIFTIETHS"))})
                     + table({}, {cell("<w:tcW w:w=\"50%\" w:type=\"pct\"/>", run("ONE")) + cell("<w:tcW w:w=\"50%\" w:type=\"pct\"/>", run("PERCENT"))})
                     + table(grid({2880, 2880}), {cell("<w:tcMar><w:top w:w=\"1440\" w:type=\"dxa\"/></w:tcMar>", run("LOW")) + cell({}, run("HIGH"))})
                     + para(run("AFTER"))
                     + table(grid({2880, 2880}), {cell("<w:tcMar><w:bottom w:w=\"1440\" w:type=\"dxa\"/></w:tcMar>", run("RAISED")) + cell({}, run("LEVEL"))})
                     + para(run("BELOW"));
        const auto read = readDocx(kinds.build());
        QVERIFY(read != nullptr);
        const auto left = [&read](const char* word) { return wordAt(*read, 0, QLatin1String(word)).left(); };
        QVERIFY2(std::abs(left("STARTS") - 108) < 1, qPrintable(QString::number(left("STARTS"))));
        qreal rightmost = 0;
        for (const QRectF& w : wordsAt(*read, 0, QStringLiteral("W"))) rightmost = std::max(rightmost, w.right());
        QVERIFY2(rightmost > 100 && rightmost <= 144 + 0.5, qPrintable(QString::number(rightmost)));
        QVERIFY2(std::abs(left("SECOND") - (144 + 5.4)) < 1, qPrintable(QString::number(left("SECOND"))));
        QVERIFY2(std::abs(left("GRIDS") - (216 + 5.4)) < 1, qPrintable(QString::number(left("GRIDS"))));
        QVERIFY2(std::abs(left("FIFTIETHS") - (72 + 234 + 5.4)) < 1, qPrintable(QString::number(left("FIFTIETHS"))));
        QVERIFY2(std::abs(left("PERCENT") - (72 + 234 + 5.4)) < 1, qPrintable(QString::number(left("PERCENT"))));
        // (A top margin only: its text an inch lower, the table no deeper
        // below it; a bottom margin only, the other way round.)
        const QRectF low = wordAt(*read, 0, QStringLiteral("LOW")), high = wordAt(*read, 0, QStringLiteral("HIGH")), after = wordAt(*read, 0, QStringLiteral("AFTER"));
        QVERIFY2(std::abs(low.top() - high.top() - 72) < 1, qPrintable(QStringLiteral("%1 below").arg(low.top() - high.top())));
        QVERIFY2(after.top() - low.bottom() < 20, qPrintable(QStringLiteral("%1 below").arg(after.top() - low.bottom())));
        const QRectF raised = wordAt(*read, 0, QStringLiteral("RAISED")), level = wordAt(*read, 0, QStringLiteral("LEVEL")), below = wordAt(*read, 0, QStringLiteral("BELOW"));
        QVERIFY2(std::abs(raised.top() - level.top()) < 1, qPrintable(QStringLiteral("%1 below").arg(raised.top() - level.top())));
        QVERIFY2(below.top() - raised.bottom() > 72 - 1, qPrintable(QStringLiteral("%1 below").arg(below.top() - raised.bottom())));

        // A percent of the table's own width (tblW, in points or itself a
        // percent), of the cell a table stands in; over 100 not read; a
        // row's past 100 in all scaled to 100, one under it not; spaces
        // around it read past; a table's width with no type in points.
        const auto halves = [&](const QByteArray& value, const char* word) {
            return cell("<w:tcW w:w=\"" + value + "\" w:type=\"pct\"/>", run("ONE")) + cell("<w:tcW w:w=\"" + value + "\" w:type=\"pct\"/>", run(word));
        };
        const auto sized = [&](const QByteArray& tblW, const QByteArray& row) { return "<w:tbl><w:tblPr>" + tblW + "</w:tblPr><w:tr>" + row + "</w:tr></w:tbl>"; };
        Docx percents;
        percents.body = sized("<w:tblW w:w=\"4320\" w:type=\"dxa\"/>", halves("2500", "POINTS"))
                        + sized("<w:tblW w:w=\"2500\" w:type=\"pct\"/>", halves("2500", "HALVED"))
                        + "<w:tbl>" + grid({5760}) + "<w:tr><w:tc><w:tcPr/>" + table({}, {halves("2500", "NEST")}) + para(run("OUTER")) + "</w:tc></w:tr></w:tbl>"
                        + table({}, {halves("6000", "OVER")})
                        + table({}, {halves("50.5%", "SCALED")})
                        + table({}, {halves(" 50 % ", "SPACED")})
                        + sized("<w:tblW w:w=\"4320\"/>", halves("2500", "UNTYPED"))
                        + table({}, {halves("1250", "QUARTER")})
                        + "<w:tbl>" + grid({5760}) + "<w:tr><w:tc><w:tcPr/>" + sized("<w:tblW w:w=\"2500\" w:type=\"pct\"/>", halves("2500", "INNER"))
                        + para(run("OUTER")) + "</w:tc></w:tr></w:tbl>";
        const auto shares = readDocx(percents.build());
        QVERIFY(shares != nullptr);
        const auto at = [&shares](const char* word) { return wordAt(*shares, 0, QLatin1String(word)).left(); };
        QVERIFY2(std::abs(at("POINTS") - (72 + 108 + 5.4)) < 1, qPrintable(QString::number(at("POINTS"))));
        QVERIFY2(std::abs(at("HALVED") - (72 + 117 + 5.4)) < 1, qPrintable(QString::number(at("HALVED"))));
        QVERIFY2(std::abs(at("NEST") - (72 + 5.4 + (288 - 10.8) / 2 + 5.4)) < 1, qPrintable(QString::number(at("NEST"))));
        QVERIFY2(at("OVER") > 72 && at("OVER") < 200, qPrintable(QString::number(at("OVER"))));
        QVERIFY2(std::abs(at("SCALED") - (72 + 234 + 5.4)) < 1, qPrintable(QString::number(at("SCALED"))));
        QVERIFY2(std::abs(at("SPACED") - (72 + 234 + 5.4)) < 1, qPrintable(QString::number(at("SPACED"))));
        QVERIFY2(std::abs(at("UNTYPED") - (72 + 108 + 5.4)) < 1, qPrintable(QString::number(at("UNTYPED"))));
        QVERIFY2(std::abs(at("QUARTER") - (72 + 117 + 5.4)) < 1, qPrintable(QString::number(at("QUARTER"))));
        QVERIFY2(std::abs(at("INNER") - (72 + 5.4 + (288 - 10.8) / 4 + 5.4)) < 1, qPrintable(QString::number(at("INNER"))));
    }

    // Equations by the thousand read in time; past 5000, and one too long
    // to typeset, their text - and said.
    void equationsHeld()
    {
        Docx d;
        const QByteArray frac = "<m:oMath><m:f><m:num>" + mr("a") + "</m:num><m:den>" + mr("b") + "</m:den></m:f></m:oMath>";
        QByteArray longOne;
        for (int i = 0; i < 2500; ++i) longOne += mr("x+y+z+");
        d.body = para("<m:oMath>" + longOne + "</m:oMath>");
        for (int i = 0; i < 1001; ++i) d.body += para(frac + frac + frac + frac + frac);
        d.body += para(run("bbbbbaaaaa", "<w:i/>")) + para(run("bbbbbaaaaa"));
        QElapsedTimer clock;
        clock.start();
        const auto doc = readDocx(d.build());
        QVERIFY(doc != nullptr);
        QVERIFY2(clock.elapsed() < (sanitized() ? 60000 : 8000), qPrintable(QString::number(clock.elapsed())));
        const QString said = doc->notShown().join(QLatin1Char(' '));
        QVERIFY2(said.contains(QStringLiteral("equations past 5000")) && said.contains(QStringLiteral("too long")), qPrintable(said));
        // The five fractions past 5000 as their text, "ab"; the long one's.
        int asText = 0;
        for (const auto& [page, n] : doc->find(QStringLiteral("ab"))) asText += n;
        QCOMPARE(asText, 5);
        // (In italics: its b's stems leaning as the italic ones, not
        // upright.)
        const int last = doc->pageCount() - 1;
        const QRectF fallback = wordAt(*doc, last, QStringLiteral("ababababab"));
        const QList<QRectF> both = wordsAt(*doc, last, QStringLiteral("bbbbbaaaaa"));
        QVERIFY2(!fallback.isEmpty() && both.size() == 2, qPrintable(doc->pageText(last).right(100)));
        const auto lean = [&doc, last](const QRectF& word) {
            // (Above the a's: the first b's stem, its top against lower
            // down.)
            constexpr qreal at = 16;
            const QImage part = doc->render(last, at, atScale(word, at));
            const QRect ink = inkBox(part, part.rect());
            const auto first = [&](int y) {
                for (int x = ink.left(); x <= ink.right(); ++x)
                    if (qGray(part.pixel(x, y)) < 200) return x;
                return ink.right();
            };
            return first(ink.top() + 1) - first(ink.top() + ink.height() / 6);
        };
        const qreal leans = lean(fallback), italic = lean(both.at(0)), upright = lean(both.at(1));
        QVERIFY2(italic > upright + 2 && std::abs(leans - italic) < 1.5 && std::abs(leans - italic) < std::abs(leans - upright),
                 qPrintable(QStringLiteral("leaning %1, italic %2, upright %3 pixels").arg(leans).arg(italic).arg(upright)));
        const QString first = doc->pageText(0);
        QVERIFY2(first.startsWith(QStringLiteral("x+y+z+x+y")) && !first.left(1000).contains(QLatin1Char('$')), qPrintable(first.left(200)));
        QVERIFY(!doc->render(doc->pageCount() - 1, 1.0).isNull());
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
    // boxes, content controls, fields' results, footnotes; an equation, its
    // TeX.
    void whatIsNotDrawnFallsBackToItsText()
    {
        Docx d;
        d.body = para(run("Before the box.")
                      + "<w:r><mc:AlternateContent><mc:Choice Requires=\"wps\"><w:drawing/></mc:Choice><mc:Fallback><w:pict><v:shape><v:textbox>"
                        "<w:txbxContent>" + para("Text in a box.") + "</w:txbxContent></v:textbox></v:shape></w:pict></mc:Fallback></mc:AlternateContent></w:r>")
                 + para(run("E = ") + "<m:oMath><m:r><m:t>m</m:t></m:r><m:sSup><m:e><m:r><m:t>c</m:t></m:r></m:e><m:sup><m:r><m:t>2</m:t></m:r></m:sup></m:sSup></m:oMath>")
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
        for (const char* t : {"Text in a box.", "E = $mc^2$", "Inside a control.", "Date: 1 May", "Noted1 here.", "The note's text.", "Odd text.", "Kept added"})
            QVERIFY2(text.contains(QLatin1String(t)), qPrintable(QLatin1String(t) + QLatin1String(" in ") + text));
        QVERIFY(!text.contains("DATE") && !text.contains("Gone"));
        const QString said = doc->notShown().join(QLatin1Char('\n'));
        QVERIFY2(said.contains("text boxes") && !said.contains("equations") && said.contains("footnotes"), qPrintable(said));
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

    // Small files that ask for much - alternatives by the hundred
    // thousand, rows with no cells, tables by the ten thousand, sections
    // by the ten thousand naming the same headers, a style's many tab
    // stops for every paragraph, a note referred to again and again in
    // one run - each read in seconds, not minutes. (Each took from 18 s
    // to minutes, or 6 GB, read as it came; the slowest now 3 to 5 s.)
    void smallFilesReadInReason_data()
    {
        QTest::addColumn<QByteArray>("bytes");
        QTest::addColumn<QString>("said");   // in notShown, if anything
        QTest::addColumn<QString>("text");   // on the last page
        {
            Docx d;
            QByteArray runs;
            for (int i = 0; i < 200000; ++i) runs += "<mc:AlternateContent><mc:Fallback><w:r><w:t>x</w:t></w:r></mc:Fallback></mc:AlternateContent>";
            d.body = para(runs + run("Last"));
            QTest::newRow("alternatives") << d.build() << QString() << QStringLiteral("Last");
        }
        {
            Docx d;
            QByteArray grid;
            for (int c = 0; c < 63; ++c) grid += "<w:gridCol w:w=\"100\"/>";
            QByteArray rows;
            for (int r = 0; r < 4000; ++r) rows += "<w:tr/>";
            d.body = "<w:tbl><w:tblGrid>" + grid + "</w:tblGrid>" + rows + "</w:tbl>" + para("After the table.");
            QTest::newRow("empty rows") << d.build() << QStringLiteral("the rows of a table past") << QStringLiteral("After the table.");
            // As many under the cap, table after table.
            Docx many;
            rows.clear();
            for (int r = 0; r < 158; ++r) rows += "<w:tr/>";
            for (int t = 0; t < 40; ++t) many.body += "<w:tbl><w:tblGrid>" + grid + "</w:tblGrid>" + rows + "</w:tbl>";
            many.body += para("After the tables.");
            QTest::newRow("tables of empty rows") << many.build() << QStringLiteral("cells in all") << QStringLiteral("After the tables.");
        }
        {
            Docx d;
            for (int t = 0; t < 20000; ++t)
                d.body += "<w:tbl><w:tblGrid><w:gridCol w:w=\"2000\"/></w:tblGrid><w:tr><w:tc>" + para(QStringLiteral("Cell %1").arg(t + 1)) + "</w:tc></w:tr></w:tbl>";
            QTest::newRow("tables") << d.build() << QStringLiteral("tables past") << QStringLiteral("Cell 20000");
        }
        {
            Docx d;
            const QByteArray refs = "<w:headerReference w:type=\"default\" r:id=\"rIdH\"/><w:headerReference w:type=\"first\" r:id=\"rIdH\"/>"
                                    "<w:headerReference w:type=\"even\" r:id=\"rIdH\"/><w:footerReference w:type=\"default\" r:id=\"rIdF\"/>"
                                    "<w:footerReference w:type=\"first\" r:id=\"rIdF\"/><w:footerReference w:type=\"even\" r:id=\"rIdF\"/>";
            for (int i = 0; i < 40000; ++i) d.body += para(QStringLiteral("Section %1").arg(i + 1), "<w:sectPr>" + refs + "</w:sectPr>");
            d.body += para("The end.");
            d.rels = rel("rIdH", "header", "header1.xml") + rel("rIdF", "footer", "footer1.xml");
            // (Headers of 50 paragraphs: read for every section, more
            // paragraphs than are read in all.)
            QByteArray head;
            for (int i = 0; i < 50; ++i) head += para("Head");
            d.extra << zip::Entry{QStringLiteral("word/header1.xml"), headerPart("hdr", head)};
            d.extra << zip::Entry{QStringLiteral("word/footer1.xml"), headerPart("ftr", para("Foot"))};
            QTest::newRow("sections") << d.build() << QStringLiteral("sections past") << QStringLiteral("The end.");
        }
        {
            Docx d;
            // Styles 32 deep, each of 64 tab stops of its own: all of them
            // merged for each paragraph, were they not kept.
            d.styles = kStyles;
            for (int s = 0; s < 32; ++s) {
                QByteArray tabs;
                for (int t = 0; t < 64; ++t) tabs += "<w:tab w:val=\"left\" w:pos=\"" + QByteArray::number(100 + (s * 64 + t) * 4) + "\"/>";
                d.styles += "<w:style w:type=\"paragraph\" w:styleId=\"" + (s == 31 ? QByteArray("Tabbed") : "T" + QByteArray::number(s))
                            + "\"><w:name w:val=\"T" + QByteArray::number(s) + "\"/><w:basedOn w:val=\"" + (s == 0 ? QByteArray("Normal") : "T" + QByteArray::number(s - 1))
                            + "\"/><w:pPr><w:tabs>" + tabs + "</w:tabs></w:pPr></w:style>";
            }
            for (int i = 0; i < 100000; ++i) d.body += para("a", "<w:pStyle w:val=\"Tabbed\"/>");
            d.body += para("Tabbed to the end.", "<w:pStyle w:val=\"Tabbed\"/>");
            QTest::newRow("tab stops") << d.build() << QString() << QStringLiteral("Tabbed to the end.");
        }
        {
            Docx d;
            QByteArray refs;
            for (int i = 0; i < 20000; ++i) refs += "<w:footnoteReference w:id=\"2\"/>";
            d.body = para(run("Noted") + "<w:r>" + refs + "</w:r>");
            d.rels = rel("rIdFn", "footnotes", "footnotes.xml");
            d.extra << zip::Entry{QStringLiteral("word/footnotes.xml"),
                                  "<?xml version=\"1.0\"?><w:footnotes " + QByteArray(kNs) + "><w:footnote w:id=\"2\">" + para(run("The note.")) + "</w:footnote></w:footnotes>"};
            QTest::newRow("note references") << d.build() << QStringLiteral("footnotes") << QStringLiteral("The note.");
            // A note of more empty paragraphs than are read in all.
            QByteArray empty;
            for (int i = 0; i < 200000; ++i) empty += "<w:p/>";
            d.extra.last().data = "<?xml version=\"1.0\"?><w:footnotes " + QByteArray(kNs) + "><w:footnote w:id=\"2\">" + para(run("The long note.")) + empty
                                  + "</w:footnote></w:footnotes>";
            QTest::newRow("a long note's references") << d.build() << QStringLiteral("footnotes") << QStringLiteral("The long note.");
        }
        {
            // One paragraph's own tab stops by the million, at 1200 places
            // across the page: each taking away any at its place before it.
            Docx d;
            QByteArray tabs;
            for (int t = 0; t < 2400000; ++t) tabs += "<w:tab w:pos=\"" + QByteArray::number(-31000 + t % 1200 * 52) + "\"/>";
            d.body = para(run("a") + "<w:r><w:tab/></w:r>" + run("Tabbed once."), "<w:tabs>" + tabs + "</w:tabs>");
            QTest::newRow("own tab stops") << d.build() << QString() << QStringLiteral("Tabbed once.");
        }
    }
    void smallFilesReadInReason()
    {
        QFETCH(QByteArray, bytes);
        QFETCH(QString, said);
        QFETCH(QString, text);
        QVERIFY2(bytes.size() < 1024 * 1024, qPrintable(QString::number(bytes.size())));
        QElapsedTimer clock;
        clock.start();
        QString why;
        const auto doc = readDocx(bytes, &why);
        const qint64 took = clock.elapsed();
        QVERIFY2(doc != nullptr, qPrintable(why));
        // (Its time said, to see how near the limit it runs: twice the
        // slowest's on a Mac busy with other builds.)
        qInfo("%s: %lld ms", QTest::currentDataTag(), static_cast<long long>(took));
        QVERIFY2(took < (sanitized() ? 40000 : 12000), qPrintable(QStringLiteral("%1 ms").arg(took)));
        if (!said.isEmpty()) QVERIFY2(doc->notShown().join(QLatin1Char(' ')).contains(said), qPrintable(doc->notShown().join(QLatin1Char(' '))));
        // (Not the last page where the paragraphs read in all ran out.)
        QVERIFY2(!doc->find(text).isEmpty(), qPrintable(doc->pageText(doc->pageCount() - 1).left(400)));
        QVERIFY(!doc->render(doc->pageCount() - 1, 0.5).isNull());
    }

    // The reader's own limits, each reached: the elements of a part read,
    // the characters laid out, the bytes of pictures decoded - the rest
    // left out, and said.
    void readerLimitsHold_data()
    {
        QTest::addColumn<QByteArray>("bytes");
        QTest::addColumn<QString>("said");
        QTest::addColumn<QString>("past");   // text not read
        {
            Docx d;
            d.body.reserve(2'600'000 * 6 + 100);
            for (int i = 0; i < 2'600'000; ++i) d.body += "<w:x/>";
            d.body += para("Past the cut.");
            QTest::newRow("elements") << d.build() << QStringLiteral("first 2.5 million elements") << QStringLiteral("Past the cut.");
        }
        {
            Docx d;
            const QString words = QStringLiteral("xxxxxxxxx ").repeated(100);
            for (int i = 0; i < 3100; ++i) d.body += para(words);
            d.body += para("Past the cut.");
            QTest::newRow("characters") << d.build() << QStringLiteral("3 million characters") << QStringLiteral("Past the cut.");
        }
        {
            // Nine pictures of 4096 x 4096 pixels decoded, 64 MB each.
            Docx d;
            for (int i = 0; i < 9; ++i) d.body += para(pictureRun("rIdP1", 1024 - i * 0.25, 1024 - i * 0.25, "Big"));
            d.lastSection = sectPr(1100, 1100, 36);
            d.rels = rel("rIdP1", "image", "media/image1.png");
            d.extra << zip::Entry{QStringLiteral("word/media/image1.png"), png(Qt::red, QSize(4097, 4097))};
            QTest::newRow("pictures") << d.build() << QStringLiteral("pictures past 512 MB") << QString();
        }
    }
    void readerLimitsHold()
    {
        QFETCH(QByteArray, bytes);
        QFETCH(QString, said);
        QFETCH(QString, past);
        QElapsedTimer clock;
        clock.start();
        QString why;
        const auto doc = readDocx(bytes, &why);
        QVERIFY2(doc != nullptr, qPrintable(why));
        QVERIFY2(doc->notShown().join(QLatin1Char(' ')).contains(said), qPrintable(doc->notShown().join(QLatin1Char(' '))));
        if (!past.isEmpty())
            for (int p = 0; p < doc->pageCount(); ++p) QVERIFY2(!doc->pageText(p).contains(past), qPrintable(QString::number(p)));
        QVERIFY2(clock.elapsed() < (sanitized() ? 120000 : 20000), qPrintable(QStringLiteral("%1 ms").arg(clock.elapsed())));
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
        const QImage grey(dir.filePath("workspace/part-2.jpg"));
        QCOMPARE(grey.width(), 612);
        QVERIFY(grey.allGray());   // (the red picture on it too)
        QVERIFY(!QImage(dir.filePath("workspace/page.png")).allGray());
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

    // The thumbnails of a long document drawn a few at a time, the tab
    // open at once: one turn of the event loop draws some of them, not
    // all; then all of them.
    void thumbnailsDrawnAFewAtATime()
    {
        QucsApp app(false);
        MainGuard guard(&app);
        app.resize(1100, 800);
        app.show();
        Docx d;
        for (int i = 0; i < 300; ++i)
            d.body += para(QStringLiteral("Page %1 of words. ").arg(i + 1).repeated(100), i == 0 ? QByteArray() : QByteArray("<w:pageBreakBefore/>"));
        const QString file = dir.filePath("workspace/thumbnails.docx");
        QVERIFY(writeFile(file, d.build()));
        QVERIFY(app.gotoPage(file));
        auto* doc = qobject_cast<DocxDoc*>(app.DocumentTab->currentWidget());
        QVERIFY(doc != nullptr);
        auto* list = doc->findChild<QListWidget*>(QStringLiteral("docxThumbnails"));
        QVERIFY(list != nullptr);
        QCOMPARE(list->count(), 300);
        const auto drawn = [list] {
            int n = 0;
            for (int i = 0; i < list->count(); ++i) {
                const QImage icon = list->item(i)->icon().pixmap(list->iconSize()).toImage();
                n += !icon.isNull() && qAlpha(icon.pixel(icon.width() / 2, icon.height() / 2)) > 0 ? 1 : 0;
            }
            return n;
        };
        QTimer* slices = nullptr;
        for (QTimer* t : doc->findChildren<QTimer*>())
            if (t->isActive() && t->interval() == 0) slices = t;
        QVERIFY(slices != nullptr);
        const int before = drawn();
        QVERIFY(QMetaObject::invokeMethod(slices, "timeout"));
        const int after = drawn();
        QVERIFY2(after > before && after < 300, qPrintable(QStringLiteral("%1 then %2").arg(before).arg(after)));
        QTRY_COMPARE_WITH_TIMEOUT(drawn(), 300, 60000);
    }

    // What the tools give at once, each reached: 500 pages, 40,000
    // characters of text, four pages drawn, a picture of 120 million
    // pixels.
    void claudesToolsLimitsHold()
    {
        QucsApp app(false);
        MainGuard guard(&app);
        auto* control = app.findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        const auto call = [control](const QString& tool, const QJsonObject& args) { return control->callNow(tool, args, 60000); };
        const auto json = [](const QJsonObject& r) { return QJsonDocument::fromJson(QucsControl::textOf(r).section(QLatin1Char('\n'), 0, 0).toUtf8()).object(); };
        Docx many;
        for (int i = 0; i < 510; ++i) many.body += para(QStringLiteral("Page %1.").arg(i + 1), i == 0 ? QByteArray() : QByteArray("<w:pageBreakBefore/>"));
        QVERIFY(writeFile(dir.filePath("workspace/many.docx"), many.build()));
        QJsonObject o = json(call("read_docx", {{"path", "many.docx"}, {"pages", "all"}}));
        QCOMPARE(o.value("pages in all").toInt(), 510);
        QCOMPARE(o.value("pages").toArray().size(), 500);
        QVERIFY2(o.value("left out").toString().contains("10 pages more, 500 at a time"), qPrintable(o.value("left out").toString()));
        // Four pages drawn of the six asked for.
        const QJsonObject r = call("read_docx", {{"path", "many.docx"}, {"pages", "1-6"}, {"image", true}});
        int images = 0;
        for (const QJsonValue& v : r.value("content").toArray()) images += v.toObject().value("type").toString() == "image" ? 1 : 0;
        QCOMPARE(images, 4);
        QVERIFY(QucsControl::textOf(r).contains("four at most"));
        // Thirty pages of 2,500 characters: as many as 40,000 hold, the
        // rest named.
        Docx wordy;
        for (int i = 0; i < 30; ++i)
            wordy.body += para(QStringLiteral("word ").repeated(500), i == 0 ? QByteArray() : QByteArray("<w:pageBreakBefore/>"));
        QVERIFY(writeFile(dir.filePath("workspace/wordy.docx"), wordy.build()));
        o = json(call("read_docx", {{"path", "wordy.docx"}, {"pages", "all"}}));
        QCOMPARE(o.value("pages in all").toInt(), 30);
        const int read = int(o.value("pages").toArray().size());
        QVERIFY2(read >= 14 && read <= 16, qPrintable(QString::number(read)));
        QVERIFY2(o.value("left out").toString().contains("too much text at once"), qPrintable(o.value("left out").toString()));
        // A page of 1000 x 1000 points at 12 pixels a point: past 120
        // million pixels, refused.
        Docx big;
        big.body = para("Big page.");
        big.lastSection = sectPr(1000, 1000, 72);
        QVERIFY(writeFile(dir.filePath("workspace/big.docx"), big.build()));
        const QString refused = QucsControl::textOf(call("export_image", {{"path", "big.docx"}, {"save_as", "big.png"}, {"scale", 12}}));
        QVERIFY2(refused.contains("120 million at most"), qPrintable(refused));
        QVERIFY(!QFileInfo::exists(dir.filePath("workspace/big.png")));
        QVERIFY(json(call("export_image", {{"path", "big.docx"}, {"save_as", "big.png"}, {"scale", 1}})).value("pages").toArray() == QJsonArray{1});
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
        // The eraser takes what it passes over on its own page: a stroke at
        // the same place on the next page left.
        markup::Stroke same;
        for (const markup::Stroke& k : view->drawing().strokes())
            if (k.on == QLatin1String("2")) same = k;
        QVERIFY(!same.points.isEmpty());
        same.on = docx::PageView::partOf(2);
        view->addStroke(same);
        QCOMPARE(view->drawing().count(QStringLiteral("3")), 2);
        markup::Pen eraser = pen;
        eraser.tool = markup::Tool::Eraser;
        markup::setCurrentPen(eraser);
        doc->goToPage(1);
        QApplication::processEvents();
        QVERIFY(view->penActive());
        const QRect r2 = view->pageRect(1);
        drag(r2.topLeft() + QPointF(word.left() - 4, word.bottom() + 1), r2.topLeft() + QPointF(word.right() + 4, word.bottom() + 1));
        QCOMPARE(view->drawing().count(QStringLiteral("2")), 0);
        QCOMPARE(view->drawing().count(QStringLiteral("3")), 2);
        markup::setCurrentPen(pen);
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
