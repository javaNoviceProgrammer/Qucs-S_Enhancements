/*
 * docx.cpp - Word documents (.docx) read and laid out in pages
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * A Word document is a ZIP archive of XML parts (Office Open XML, ECMA-376
 * Part 1, WordprocessingML): word/document.xml holds the body - paragraphs
 * of runs, tables of rows of cells of paragraphs - and the properties of
 * each section (its page, its margins, its headers and footers);
 * word/styles.xml the styles a paragraph or a run takes what it does not
 * say itself from; word/numbering.xml the lists' levels. Each section is
 * read here into a QTextDocument of its own, paginated at its page size
 * within its margins: QTextDocument breaks it into pages as it lays it
 * out, and each page is drawn by clipping the layout to it. Headers and
 * footers are small documents of their own, drawn in the margins of each
 * page with its number.
 */

#include "docx.h"
#include "mathtypeset.h"
#include "zipfile.h"

#include <QAbstractTextDocumentLayout>
#include <QBuffer>
#include <QCache>
#include <QFileInfo>
#include <QHash>
#include <QImageReader>
#include <QMutex>
#include <QPainter>
#include <QRegularExpression>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextDocumentFragment>
#include <QTextFrame>
#include <QTextLayout>
#include <QTextList>
#include <QTextTable>
#include <QUrl>
#include <QXmlStreamReader>

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <vector>

Q_GUI_EXPORT int qt_defaultDpiY();   // (QtGui's: the platform's dots an inch)

namespace qucs_s::docx {

namespace {

constexpr qreal kEmuPerPoint = 12700.0;
// A page's sides, in points: Word's own are 0.1 to 22 inches; a document
// can say anything. Held within ten times that.
constexpr qreal kMinPageSide = 36;
constexpr qreal kMaxPageSide = 15840;
// How deep a part's elements may nest: the tree is walked by recursion
// (a table in a cell of a table, ~Node), and Word's own nest a few dozen
// deep.
constexpr std::size_t kMaxXmlDepth = 256;
// The most elements of a part read: a document's tree takes some fifty
// times its XML, and the text past what is laid out (kMaxCharacters) is
// not shown anyway.
constexpr qint64 kMaxElements = 2'500'000;
// The most text laid out, and the most paragraphs: the layout of a few
// million characters takes seconds; past that the rest is left out, and
// said.
constexpr qsizetype kMaxCharacters = 3'000'000;
constexpr int kMaxParagraphs = 150'000;
// The most sections, each laid out as a document of its own: past it, the
// rest of the text in the last.
constexpr int kMaxSections = 1'000;
// Tables in tables no deeper than this: past it a table's text is read as
// paragraphs.
constexpr int kMaxTableDepth = 8;
constexpr int kMaxColumns = 63;            // Word's own most
// The most cells of a table's grid (rows times columns, the empty ones
// too), and of all tables' together: Qt lays out a table's cell, empty or
// not, in some 100 microseconds. Past them the text of a table's rows is
// read as paragraphs.
constexpr int kMaxCellsInTable = 10'000;
constexpr qint64 kMaxCellsInAll = 20'000;
// The most tables in a document: Qt looks through all of a document's
// tables for each one put in, the square of their count in all. Past it,
// a table's text is read as paragraphs.
constexpr int kMaxTables = 3'000;
// Tab stops one paragraph's or style's properties keep (each one put in
// takes away any at its place: millions took long).
constexpr qsizetype kMaxTabStops = 64;
// Pictures: none decoded of more pixels than this whole, each decoded no
// larger than this a side, and all of them together in no more than this.
constexpr qint64 kMaxPicturePixels = 100'000'000;
constexpr int kMaxPictureSide = 4096;
constexpr qint64 kPictureBudget = 512ll * 1024 * 1024;
// A text box in a text box no deeper than this.
constexpr int kMaxBoxDepth = 4;
// Equations typeset in one document, and the TeX of one: past them, the
// equation's text.
constexpr int kMaxEquations = 5'000;
constexpr qsizetype kMaxEquationTex = 20'000;
// What a page drawn in one image may hold, pixels.
constexpr qint64 kMaxRenderPixels = 120'000'000;

/// Characters standing for a page's number and the count of pages in a
/// header or a footer, put in when it is drawn (Unicode's private use),
/// with kFieldProperty on their format: one is replaced only with it. (An
/// icon font's glyph there, in the header's own text, was taken for a
/// field - the page's number drawn in its place.)
constexpr char16_t kPageField = 0xE000;
constexpr char16_t kPagesField = 0xE001;

/// The image resources' names, and a picture's description kept on its
/// character format.
constexpr int kPictureNameProperty = QTextFormat::UserProperty + 1;
/// The field a character of a header or a footer stands for (kPageField,
/// kPagesField).
constexpr int kFieldProperty = QTextFormat::UserProperty + 2;

double number(QStringView s, double fallback = 0)
{
    bool ok = false;
    const double v = s.toDouble(&ok);
    return ok && std::isfinite(v) ? v : fallback;
}

// ---------------------------------------------------------------------------
// XML: a tree of elements by their local names (w:, wp:, a:, pic: left
// aside), mc:AlternateContent replaced by what its fallback holds, as an
// older reader takes it. Attributes by their local names too, but for the
// relationships' (r:id, r:embed), kept apart.

struct Node {
    QString name;
    /// Its attributes: local name (a relationship's "r:" and its own), value.
    std::vector<std::pair<QString, QString>> attrs;
    QString text;
    std::vector<std::unique_ptr<Node>> kids;

    QString attr(QStringView local, const QString& fallback = QString()) const
    {
        for (const auto& [k, v] : attrs)
            if (k == local) return v;
        return fallback;
    }
    bool has(QStringView local) const
    {
        for (const auto& a : attrs)
            if (a.first == local) return true;
        return false;
    }
    /// A number, held within \a lo and \a hi (and \a fallback where it is
    /// none).
    double num(QStringView local, double fallback = 0, double lo = -1e9, double hi = 1e9) const
    {
        return has(local) ? std::clamp(number(attr(local), fallback), lo, hi) : fallback;
    }
    /// A switch: on unless it says off ("0", "false", "off").
    bool on(QStringView local = u"val") const
    {
        if (!has(local)) return true;
        const QString v = attr(local);
        return !(v == QLatin1String("0") || v == QLatin1String("false") || v == QLatin1String("off") || v == QLatin1String("none"));
    }
    QString rel(QStringView local) const { return attr(QStringLiteral("r:") + local); }
    const Node* child(QStringView local) const
    {
        for (const auto& k : kids)
            if (k->name == local) return k.get();
        return nullptr;
    }
    QList<const Node*> children(QStringView local) const
    {
        QList<const Node*> out;
        for (const auto& k : kids)
            if (k->name == local) out << k.get();
        return out;
    }
    const Node* descendant(QStringView local, int depth = 0) const
    {
        if (depth > int(kMaxXmlDepth)) return nullptr;
        for (const auto& k : kids) {
            if (k->name == local) return k.get();
            if (const Node* d = k->descendant(local, depth + 1)) return d;
        }
        return nullptr;
    }
    /// The text of all w:t (and a:t, m:t) below, in order.
    QString allText(int depth = 0) const
    {
        if (name == QLatin1String("t")) return text;
        if (name == QLatin1String("tab")) return QStringLiteral("\t");
        if (depth > int(kMaxXmlDepth) || name == QLatin1String("delText") || name == QLatin1String("instrText")) return QString();
        QString out;
        for (const auto& k : kids) out += k->allText(depth + 1);
        if (name == QLatin1String("p") && !out.isEmpty()) out += QLatin1Char('\n');
        return out;
    }
};

struct Parsed {
    std::unique_ptr<Node> root;
    bool tooDeep = false;
    bool cut = false;   // more than kMaxElements: the rest not read
};

Parsed parseXml(const QByteArray& bytes)
{
    Parsed out;
    QXmlStreamReader xml(bytes);
    xml.setNamespaceProcessing(true);
    auto root = std::make_unique<Node>();
    root->name = QStringLiteral("#document");
    std::vector<Node*> stack{root.get()};
    QSet<QString> names;   // (the names shared, not one string an element)
    const auto interned = [&names](QStringView s) {
        const QString key = s.toString();
        auto it = names.constFind(key);
        if (it == names.cend()) it = names.insert(key);
        return *it;
    };
    qint64 elements = 0;
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isStartElement()) {
            if (stack.size() > kMaxXmlDepth) {
                out.tooDeep = true;
                return out;
            }
            if (++elements > kMaxElements) {
                out.cut = true;
                break;
            }
            auto n = std::make_unique<Node>();
            n->name = interned(xml.name());
            const QXmlStreamAttributes attributes = xml.attributes();
            n->attrs.reserve(attributes.size());
            for (const QXmlStreamAttribute& a : attributes) {
                const bool rel = a.namespaceUri().endsWith(QLatin1String("/relationships"));
                n->attrs.emplace_back(rel ? interned(QString(QStringLiteral("r:") + a.name())) : interned(a.name()), a.value().toString());
            }
            Node* raw = n.get();
            stack.back()->kids.push_back(std::move(n));
            stack.push_back(raw);
        } else if (xml.isEndElement()) {
            if (stack.size() > 1) stack.pop_back();
        } else if (xml.isCharacters()) {
            // (Only the text of the elements that hold it: the white space
            // between elements is not kept.)
            const QString& n = stack.back()->name;
            if (!xml.isWhitespace() || n == QLatin1String("t") || n == QLatin1String("instrText")) stack.back()->text += xml.text();
        }
    }
    if (xml.hasError() && root->kids.empty()) return out;
    // mc:AlternateContent: its fallback's elements in its place (else its
    // first choice's). Each element's children made again in one pass
    // (erasing and inserting in place took the square of their count);
    // iterative, the depth held above.
    const auto isAlternate = [](const Node* k) { return k->name == QLatin1String("AlternateContent"); };
    std::vector<Node*> todo{root.get()};
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (std::any_of(n->kids.cbegin(), n->kids.cend(), [&isAlternate](const auto& k) { return isAlternate(k.get()); })) {
            std::vector<std::unique_ptr<Node>> kept;
            kept.reserve(n->kids.size());
            // (What comes in for one is looked at in turn: a stack of what
            // is still to come, the next last.)
            std::vector<std::unique_ptr<Node>> pending;
            pending.reserve(n->kids.size());
            std::move(n->kids.rbegin(), n->kids.rend(), std::back_inserter(pending));
            n->kids.clear();
            while (!pending.empty()) {
                std::unique_ptr<Node> k = std::move(pending.back());
                pending.pop_back();
                if (!isAlternate(k.get())) {
                    kept.push_back(std::move(k));
                    continue;
                }
                Node* pick = nullptr;
                for (const auto& c : k->kids)
                    if (c->name == QLatin1String("Fallback")) pick = c.get();
                if (pick == nullptr)
                    for (const auto& c : k->kids)
                        if (c->name == QLatin1String("Choice") && pick == nullptr) pick = c.get();
                if (pick != nullptr) std::move(pick->kids.rbegin(), pick->kids.rend(), std::back_inserter(pending));
            }
            n->kids = std::move(kept);
        }
        for (const auto& k : n->kids) todo.push_back(k.get());
    }
    out.root = std::move(root);
    return out;
}

// ---------------------------------------------------------------------------
// The package: its parts, and the relationships of each.

struct Rel {
    QString id, type, target;
    bool external = false;
};

class Package
{
public:
    QHash<QString, QByteArray> parts;
    QStringList tooDeep;   // the parts not read for nesting too deep
    QStringList cut;       // those read in part

    bool has(const QString& part) const { return parts.contains(part); }
    QByteArray bytes(const QString& part) const { return parts.value(part); }

    const Node* xml(const QString& part) const
    {
        auto it = a_xml.find(part);
        if (it == a_xml.end()) {
            Parsed p;
            if (parts.contains(part)) p = parseXml(parts.value(part));
            if (p.tooDeep) const_cast<Package*>(this)->tooDeep << part;
            if (p.cut) const_cast<Package*>(this)->cut << part;
            it = a_xml.emplace(part, std::move(p.root)).first;
        }
        const Node* doc = it->second.get();
        return doc != nullptr && !doc->kids.empty() ? doc->kids.front().get() : nullptr;
    }

    std::optional<Rel> rel(const QString& part, const QString& id) const
    {
        if (id.isEmpty()) return std::nullopt;
        const auto& set = relSet(part);
        const auto it = set.find(id);
        return it == set.end() ? std::nullopt : std::optional<Rel>(it->second);
    }
    std::optional<Rel> relOfType(const QString& part, QStringView kind) const
    {
        for (const auto& [id, r] : relSet(part))
            if (r.type.endsWith(kind)) return r;
        return std::nullopt;
    }

private:
    const std::map<QString, Rel>& relSet(const QString& part) const
    {
        if (auto it = a_rels.find(part); it != a_rels.end()) return it->second;
        std::map<QString, Rel> set;
        const int slash = int(part.lastIndexOf(QLatin1Char('/')));
        const QString folder = slash < 0 ? QString() : part.left(slash);
        const QString relsPart = (folder.isEmpty() ? QString() : folder + QLatin1Char('/')) + QStringLiteral("_rels/") + part.mid(slash + 1)
                                 + QStringLiteral(".rels");
        if (const Node* root = xml(relsPart))
            for (const Node* r : root->children(u"Relationship")) {
                Rel rel;
                rel.id = r->attr(u"Id");
                rel.type = r->attr(u"Type");
                rel.external = r->attr(u"TargetMode") == QLatin1String("External");
                const QString target = r->attr(u"Target");
                rel.target = rel.external ? target : resolve(folder, target);
                set.emplace(rel.id, rel);   // (an id twice: the first)
            }
        return a_rels.emplace(part, std::move(set)).first->second;
    }
    static QString resolve(const QString& folder, const QString& target)
    {
        QString t = QUrl::fromPercentEncoding(target.toUtf8());
        if (t.startsWith(QLatin1Char('/'))) return cleaned(t.mid(1));
        return cleaned(folder.isEmpty() ? t : folder + QLatin1Char('/') + t);
    }
    static QString cleaned(const QString& path)
    {
        QStringList out;
        for (const QString& step : path.split(QLatin1Char('/'), Qt::SkipEmptyParts)) {
            if (step == QLatin1String(".")) continue;
            if (step == QLatin1String("..")) {
                if (!out.isEmpty()) out.removeLast();
                continue;
            }
            out << step;
        }
        return out.join(QLatin1Char('/'));
    }
    mutable std::map<QString, std::unique_ptr<Node>> a_xml;
    mutable std::map<QString, std::map<QString, Rel>> a_rels;
};

// ---------------------------------------------------------------------------
// The theme's colours and fonts.

struct Theme {
    QHash<QString, QColor> colors;
    QString major = QStringLiteral("Calibri Light"), minor = QStringLiteral("Calibri");
};

Theme readTheme(const Node* root)
{
    Theme t;
    if (root == nullptr) return t;
    if (const Node* scheme = root->descendant(u"clrScheme"))
        for (const auto& k : scheme->kids) {
            QColor c;
            if (const Node* srgb = k->child(u"srgbClr")) c = QColor(QLatin1Char('#') + srgb->attr(u"val"));
            else if (const Node* sys = k->child(u"sysClr")) c = QColor(QLatin1Char('#') + sys->attr(u"lastClr", QStringLiteral("000000")));
            if (c.isValid()) t.colors.insert(k->name, c);
        }
    if (const Node* fonts = root->descendant(u"fontScheme")) {
        if (const Node* major = fonts->child(u"majorFont"))
            if (const Node* latin = major->child(u"latin"); latin != nullptr && !latin->attr(u"typeface").isEmpty()) t.major = latin->attr(u"typeface");
        if (const Node* minor = fonts->child(u"minorFont"))
            if (const Node* latin = minor->child(u"latin"); latin != nullptr && !latin->attr(u"typeface").isEmpty()) t.minor = latin->attr(u"typeface");
    }
    return t;
}

QColor themeColor(const Theme& theme, const QString& name)
{
    static const QHash<QString, QString> aliases{{QStringLiteral("text1"), QStringLiteral("dk1")},
                                                 {QStringLiteral("dark1"), QStringLiteral("dk1")},
                                                 {QStringLiteral("background1"), QStringLiteral("lt1")},
                                                 {QStringLiteral("light1"), QStringLiteral("lt1")},
                                                 {QStringLiteral("text2"), QStringLiteral("dk2")},
                                                 {QStringLiteral("dark2"), QStringLiteral("dk2")},
                                                 {QStringLiteral("background2"), QStringLiteral("lt2")},
                                                 {QStringLiteral("light2"), QStringLiteral("lt2")},
                                                 {QStringLiteral("hyperlink"), QStringLiteral("hlink")},
                                                 {QStringLiteral("followedHyperlink"), QStringLiteral("folHlink")}};
    const QString key = aliases.value(name, name);
    if (theme.colors.contains(key)) return theme.colors.value(key);
    // Office's own theme, where the document has none.
    static const QHash<QString, QColor> office{{QStringLiteral("dk1"), QColor(0, 0, 0)},           {QStringLiteral("lt1"), QColor(255, 255, 255)},
                                               {QStringLiteral("dk2"), QColor(0x44, 0x54, 0x6a)},  {QStringLiteral("lt2"), QColor(0xe7, 0xe6, 0xe6)},
                                               {QStringLiteral("accent1"), QColor(0x44, 0x72, 0xc4)}, {QStringLiteral("accent2"), QColor(0xed, 0x7d, 0x31)},
                                               {QStringLiteral("accent3"), QColor(0xa5, 0xa5, 0xa5)}, {QStringLiteral("accent4"), QColor(0xff, 0xc0, 0x00)},
                                               {QStringLiteral("accent5"), QColor(0x5b, 0x9b, 0xd5)}, {QStringLiteral("accent6"), QColor(0x70, 0xad, 0x47)},
                                               {QStringLiteral("hlink"), QColor(0x05, 0x63, 0xc1)},   {QStringLiteral("folHlink"), QColor(0x95, 0x4f, 0x72)}};
    return office.value(key, QColor(0, 0, 0));
}

/// A colour as a w:color, w:shd or the like gives it: its val (or \a
/// attribute) in hex, or its theme's with its tint and shade; invalid for
/// "auto" and what cannot be read.
QColor colorOf(const Node* n, const Theme& theme, QStringView attribute = u"val")
{
    if (n == nullptr) return QColor();
    QColor c;
    if (n->has(u"themeColor") && attribute == u"val") {
        c = themeColor(theme, n->attr(u"themeColor"));
        const auto channel = [](int v, double f) { return std::clamp(int(std::lround(v * f)), 0, 255); };
        if (n->has(u"themeShade")) {
            const double f = std::clamp(n->attr(u"themeShade").toInt(nullptr, 16), 0, 255) / 255.0;
            c = QColor(channel(c.red(), f), channel(c.green(), f), channel(c.blue(), f));
        }
        if (n->has(u"themeTint")) {
            const double f = std::clamp(n->attr(u"themeTint").toInt(nullptr, 16), 0, 255) / 255.0;
            const auto tint = [f](int v) { return std::clamp(int(std::lround(255 - (255 - v) * f)), 0, 255); };
            c = QColor(tint(c.red()), tint(c.green()), tint(c.blue()));
        }
        return c;
    }
    const QString v = n->attr(attribute);
    if (v.isEmpty() || v == QLatin1String("auto")) return QColor();
    if (v.size() == 6) c = QColor(QLatin1Char('#') + v);
    return c.isValid() ? c : QColor();
}

QColor highlightColor(const QString& name)
{
    static const QHash<QString, QColor> colors{
        {QStringLiteral("yellow"), QColor(255, 255, 0)},     {QStringLiteral("green"), QColor(0, 255, 0)},
        {QStringLiteral("cyan"), QColor(0, 255, 255)},       {QStringLiteral("magenta"), QColor(255, 0, 255)},
        {QStringLiteral("blue"), QColor(0, 0, 255)},         {QStringLiteral("red"), QColor(255, 0, 0)},
        {QStringLiteral("darkBlue"), QColor(0, 0, 128)},     {QStringLiteral("darkCyan"), QColor(0, 128, 128)},
        {QStringLiteral("darkGreen"), QColor(0, 128, 0)},    {QStringLiteral("darkMagenta"), QColor(128, 0, 128)},
        {QStringLiteral("darkRed"), QColor(128, 0, 0)},      {QStringLiteral("darkYellow"), QColor(128, 128, 0)},
        {QStringLiteral("darkGray"), QColor(128, 128, 128)}, {QStringLiteral("lightGray"), QColor(192, 192, 192)},
        {QStringLiteral("black"), QColor(0, 0, 0)},          {QStringLiteral("white"), QColor(255, 255, 255)}};
    return colors.value(name);
}

// ---------------------------------------------------------------------------
// Properties: a run's and a paragraph's, each as the defaults, the styles
// and the element itself say them in turn - the later over the earlier.

struct RunProps {
    std::optional<bool> bold, italic, strike, caps, smallCaps, hidden;
    std::optional<QString> underline;   // its kind; "none": none
    std::optional<qreal> size;          // points
    std::optional<QColor> color, highlight, shading;
    std::optional<QString> font;
    std::optional<int> vertAlign;       // 1 superscript, 2 subscript, 0 neither
    std::optional<qreal> spacing;       // points between letters
};

struct ParaProps {
    std::optional<QString> jc;
    std::optional<qreal> left, right, firstLine, hanging;   // points
    std::optional<qreal> before, after;
    std::optional<qreal> line;
    std::optional<QString> lineRule;
    std::optional<bool> pageBreakBefore, contextual, bidi;
    std::optional<QColor> shading;
    std::optional<int> numId, ilvl, outline;
    std::optional<QString> style;
    QList<std::pair<qreal, QString>> tabs;   // position (points), kind ("left", "center", "right", "decimal", "clear")
};

void applyRun(RunProps& r, const Node* rPr, const Theme& theme)
{
    if (rPr == nullptr) return;
    for (const auto& k : rPr->kids) {
        const QString& n = k->name;
        if (n == QLatin1String("b")) r.bold = k->on();
        else if (n == QLatin1String("i")) r.italic = k->on();
        else if (n == QLatin1String("strike") || n == QLatin1String("dstrike")) r.strike = k->on();
        else if (n == QLatin1String("caps")) r.caps = k->on();
        else if (n == QLatin1String("smallCaps")) r.smallCaps = k->on();
        else if (n == QLatin1String("vanish") || n == QLatin1String("specVanish")) r.hidden = k->on();
        else if (n == QLatin1String("u")) r.underline = k->attr(u"val", QStringLiteral("single"));
        else if (n == QLatin1String("sz")) r.size = k->num(u"val", 22, 2, 3276) / 2.0;
        else if (n == QLatin1String("color")) {
            const QColor c = colorOf(k.get(), theme);
            r.color = c.isValid() ? c : QColor(0, 0, 0);
        } else if (n == QLatin1String("highlight")) {
            const QColor c = highlightColor(k->attr(u"val"));
            r.highlight = c;   // (invalid: "none")
        } else if (n == QLatin1String("shd")) {
            r.shading = colorOf(k.get(), theme, u"fill");
        } else if (n == QLatin1String("rFonts")) {
            QString f = k->attr(u"ascii");
            if (f.isEmpty()) f = k->attr(u"hAnsi");
            const QString themed = k->attr(u"asciiTheme").isEmpty() ? k->attr(u"hAnsiTheme") : k->attr(u"asciiTheme");
            if (!themed.isEmpty()) f = themed.startsWith(QLatin1String("major")) ? theme.major : theme.minor;
            if (!f.isEmpty()) r.font = f;
        } else if (n == QLatin1String("vertAlign")) {
            const QString v = k->attr(u"val");
            r.vertAlign = v == QLatin1String("superscript") ? 1 : v == QLatin1String("subscript") ? 2 : 0;
        } else if (n == QLatin1String("spacing")) {
            r.spacing = k->num(u"val", 0, -31680, 31680) / 20.0;
        }
    }
}

void applyPara(ParaProps& p, const Node* pPr, const Theme& theme)
{
    if (pPr == nullptr) return;
    for (const auto& k : pPr->kids) {
        const QString& n = k->name;
        if (n == QLatin1String("jc")) p.jc = k->attr(u"val");
        else if (n == QLatin1String("ind")) {
            constexpr double lim = 31680;
            if (k->has(u"left")) p.left = k->num(u"left", 0, -lim, lim) / 20.0;
            if (k->has(u"start")) p.left = k->num(u"start", 0, -lim, lim) / 20.0;
            if (k->has(u"right")) p.right = k->num(u"right", 0, -lim, lim) / 20.0;
            if (k->has(u"end")) p.right = k->num(u"end", 0, -lim, lim) / 20.0;
            if (k->has(u"firstLine")) {
                p.firstLine = k->num(u"firstLine", 0, -lim, lim) / 20.0;
                p.hanging = 0;
            }
            if (k->has(u"hanging")) {
                p.hanging = k->num(u"hanging", 0, -lim, lim) / 20.0;
                p.firstLine = 0;
            }
        } else if (n == QLatin1String("spacing")) {
            if (k->has(u"before")) p.before = k->num(u"before", 0, 0, 31680) / 20.0;
            if (k->has(u"after")) p.after = k->num(u"after", 0, 0, 31680) / 20.0;
            if (k->has(u"beforeAutospacing") && k->on(u"beforeAutospacing")) p.before = 14;
            if (k->has(u"afterAutospacing") && k->on(u"afterAutospacing")) p.after = 14;
            if (k->has(u"line")) p.line = k->num(u"line", 240, 0, 31680);
            if (k->has(u"lineRule")) p.lineRule = k->attr(u"lineRule");
        } else if (n == QLatin1String("pageBreakBefore")) p.pageBreakBefore = k->on();
        else if (n == QLatin1String("contextualSpacing")) p.contextual = k->on();
        else if (n == QLatin1String("bidi")) p.bidi = k->on();
        else if (n == QLatin1String("shd")) p.shading = colorOf(k.get(), theme, u"fill");
        else if (n == QLatin1String("outlineLvl")) p.outline = int(k->num(u"val", 9, 0, 9));
        else if (n == QLatin1String("pStyle")) p.style = k->attr(u"val");
        else if (n == QLatin1String("numPr")) {
            if (const Node* id = k->child(u"numId")) p.numId = int(id->num(u"val", 0, 0, 1e6));
            if (const Node* lvl = k->child(u"ilvl")) p.ilvl = int(lvl->num(u"val", 0, 0, 8));
        } else if (n == QLatin1String("tabs")) {
            for (const Node* t : k->children(u"tab")) {
                if (p.tabs.size() >= kMaxTabStops) break;
                p.tabs << std::make_pair(t->num(u"pos", 0, -31680, 31680) / 20.0, t->attr(u"val"));
            }
        }
    }
}

void merge(ParaProps& into, const ParaProps& over)
{
    const auto take = [](auto& a, const auto& b) {
        if (b) a = b;
    };
    take(into.jc, over.jc);
    take(into.left, over.left);
    take(into.right, over.right);
    take(into.firstLine, over.firstLine);
    take(into.hanging, over.hanging);
    take(into.before, over.before);
    take(into.after, over.after);
    take(into.line, over.line);
    take(into.lineRule, over.lineRule);
    take(into.pageBreakBefore, over.pageBreakBefore);
    take(into.contextual, over.contextual);
    take(into.bidi, over.bidi);
    take(into.shading, over.shading);
    take(into.numId, over.numId);
    take(into.ilvl, over.ilvl);
    take(into.outline, over.outline);
    take(into.style, over.style);
    // Tab stops add up: a "clear" takes one away.
    for (const auto& t : over.tabs) {
        into.tabs.erase(std::remove_if(into.tabs.begin(), into.tabs.end(), [&t](const auto& was) { return std::abs(was.first - t.first) < 0.5; }),
                        into.tabs.end());
        if (t.second != QLatin1String("clear")) into.tabs << t;
    }
}

// ---------------------------------------------------------------------------
// Styles.

struct Style {
    QString id, name, type, basedOn;
    const Node* pPr = nullptr;
    const Node* rPr = nullptr;
    const Node* tblPr = nullptr;
};

struct Styles {
    QHash<QString, Style> byId;
    const Node* defaultP = nullptr;
    const Node* defaultR = nullptr;
    QString defaultParagraph, defaultTable;

    /// \a id's chain of styles, the one it is based on first (no further
    /// than a few dozen: a chain going round stops).
    QList<const Style*> chain(const QString& id) const
    {
        QList<const Style*> out;
        QString at = id;
        for (int i = 0; i < 32 && !at.isEmpty(); ++i) {
            const auto it = byId.constFind(at);
            if (it == byId.cend()) break;
            if (std::any_of(out.cbegin(), out.cend(), [&it](const Style* s) { return s == &*it; })) break;
            out.prepend(&*it);
            at = it->basedOn;
        }
        return out;
    }
};

Styles readStyles(const Node* root)
{
    Styles s;
    if (root == nullptr) return s;
    if (const Node* defaults = root->child(u"docDefaults")) {
        if (const Node* r = defaults->child(u"rPrDefault")) s.defaultR = r->child(u"rPr");
        if (const Node* p = defaults->child(u"pPrDefault")) s.defaultP = p->child(u"pPr");
    }
    for (const Node* n : root->children(u"style")) {
        Style st;
        st.id = n->attr(u"styleId");
        st.type = n->attr(u"type", QStringLiteral("paragraph"));
        if (const Node* name = n->child(u"name")) st.name = name->attr(u"val");
        if (const Node* based = n->child(u"basedOn")) st.basedOn = based->attr(u"val");
        st.pPr = n->child(u"pPr");
        st.rPr = n->child(u"rPr");
        st.tblPr = n->child(u"tblPr");
        if (n->has(u"default") && n->on(u"default")) {
            if (st.type == QLatin1String("paragraph")) s.defaultParagraph = st.id;
            else if (st.type == QLatin1String("table")) s.defaultTable = st.id;
        }
        if (!st.id.isEmpty() && !s.byId.contains(st.id)) s.byId.insert(st.id, st);
    }
    return s;
}

/// A heading's level as its style names it ("heading 2", "Title"), else 0.
int headingOfStyle(const Style* s)
{
    if (s == nullptr) return 0;
    static const QRegularExpression heading(QStringLiteral("^heading\\s*([1-9])$"), QRegularExpression::CaseInsensitiveOption);
    for (const QString& n : {s->name, s->id}) {
        const QRegularExpressionMatch m = heading.match(n);
        if (m.hasMatch()) return m.captured(1).toInt();
        if (n.compare(QLatin1String("Title"), Qt::CaseInsensitive) == 0) return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Numbering: lists' levels, and their counters as the document goes.

struct Level {
    QString format = QStringLiteral("decimal");
    QString text = QStringLiteral("%1.");
    int start = 1;
    QString suffix = QStringLiteral("tab");
    QString jc;
    const Node* pPr = nullptr;
    const Node* rPr = nullptr;
};

struct Numbering {
    QHash<int, std::array<Level, 9>> abstracts;
    struct Num {
        int abstract = -1;
        QHash<int, int> startOverride;
        QHash<int, Level> levelOverride;
    };
    QHash<int, Num> nums;
    // The counters, an abstract list's (as Word continues a list across
    // the lists that share it), and which lists restarted already.
    QHash<int, std::array<int, 9>> counters;
    QSet<int> restarted;

    const Level* level(int numId, int ilvl) const
    {
        const auto n = nums.constFind(numId);
        if (n == nums.cend()) return nullptr;
        if (n->levelOverride.contains(ilvl)) return &*n->levelOverride.constFind(ilvl);
        const auto a = abstracts.constFind(n->abstract);
        if (a == abstracts.cend()) return nullptr;
        return &(*a)[std::size_t(std::clamp(ilvl, 0, 8))];
    }
};

Level readLevel(const Node* lvl)
{
    Level l;
    if (const Node* f = lvl->child(u"numFmt")) l.format = f->attr(u"val", l.format);
    if (const Node* t = lvl->child(u"lvlText")) l.text = t->attr(u"val");
    if (const Node* s = lvl->child(u"start")) l.start = int(s->num(u"val", 1, -1e6, 1e6));
    if (const Node* s = lvl->child(u"suff")) l.suffix = s->attr(u"val", l.suffix);
    if (const Node* j = lvl->child(u"lvlJc")) l.jc = j->attr(u"val");
    l.pPr = lvl->child(u"pPr");
    l.rPr = lvl->child(u"rPr");
    return l;
}

Numbering readNumbering(const Node* root)
{
    Numbering n;
    if (root == nullptr) return n;
    for (const Node* a : root->children(u"abstractNum")) {
        std::array<Level, 9> levels;
        for (int i = 0; i < 9; ++i) levels[std::size_t(i)].text = QStringLiteral("%%1.").arg(i + 1);
        for (const Node* lvl : a->children(u"lvl")) {
            const int i = int(lvl->num(u"ilvl", 0, 0, 8));
            levels[std::size_t(i)] = readLevel(lvl);
        }
        n.abstracts.insert(int(a->num(u"abstractNumId", -1, -1, 1e6)), levels);
    }
    for (const Node* num : root->children(u"num")) {
        Numbering::Num entry;
        if (const Node* a = num->child(u"abstractNumId")) entry.abstract = int(a->num(u"val", -1, -1, 1e6));
        for (const Node* over : num->children(u"lvlOverride")) {
            const int i = int(over->num(u"ilvl", 0, 0, 8));
            if (const Node* s = over->child(u"startOverride")) entry.startOverride.insert(i, int(s->num(u"val", 1, -1e6, 1e6)));
            if (const Node* lvl = over->child(u"lvl")) entry.levelOverride.insert(i, readLevel(lvl));
        }
        n.nums.insert(int(num->num(u"numId", 0, 0, 1e6)), entry);
    }
    return n;
}

QString roman(int v, bool upper)
{
    if (v <= 0 || v >= 4000) return QString::number(v);
    static const std::pair<int, const char*> table[] = {{1000, "m"}, {900, "cm"}, {500, "d"}, {400, "cd"}, {100, "c"}, {90, "xc"}, {50, "l"},
                                                        {40, "xl"},  {10, "x"},   {9, "ix"},  {5, "v"},   {4, "iv"},  {1, "i"}};
    QString out;
    for (const auto& [n, s] : table)
        while (v >= n) {
            out += QLatin1String(s);
            v -= n;
        }
    return upper ? out.toUpper() : out;
}

QString letters(int v, bool upper)
{
    // a..z, then aa..zz, as Word counts.
    if (v <= 0) return QString::number(v);
    const QChar c(char16_t((upper ? 'A' : 'a') + (v - 1) % 26));
    return QString(std::min(1 + (v - 1) / 26, 10), c);
}

QString formatted(int v, const QString& format)
{
    if (format == QLatin1String("lowerRoman")) return roman(v, false);
    if (format == QLatin1String("upperRoman")) return roman(v, true);
    if (format == QLatin1String("lowerLetter")) return letters(v, false);
    if (format == QLatin1String("upperLetter")) return letters(v, true);
    if (format == QLatin1String("decimalZero")) return v < 10 && v >= 0 ? QStringLiteral("0%1").arg(v) : QString::number(v);
    if (format == QLatin1String("none")) return QString();
    if (format == QLatin1String("ordinal")) {
        const int t = v % 100, u = v % 10;
        const char* s = (t >= 11 && t <= 13) ? "th" : u == 1 ? "st" : u == 2 ? "nd" : u == 3 ? "rd" : "th";
        return QString::number(v) + QLatin1String(s);
    }
    return QString::number(v);   // decimal, and what is not known
}

/// A character of the Symbol or Wingdings fonts (Word puts them at
/// U+F000 on) as the character it stands for, where it is a common one.
QString symbolChar(char16_t c, const QString& font)
{
    const char16_t low = c >= 0xF000 && c <= 0xF0FF ? char16_t(c - 0xF000) : c;
    if (font.contains(QLatin1String("Wingdings"), Qt::CaseInsensitive)) {
        switch (low) {
        case 0xA7: return QStringLiteral("▪");
        case 0xA8: return QStringLiteral("◻");
        case 0xD8: return QStringLiteral("➢");
        case 0xFC: return QStringLiteral("✔");
        case 0xFB: return QStringLiteral("✘");
        case 0x6C: return QStringLiteral("●");
        case 0x6E: return QStringLiteral("■");
        case 0x71: return QStringLiteral("❒");
        case 0x76: return QStringLiteral("❖");
        default: return QStringLiteral("•");
        }
    }
    if (font.contains(QLatin1String("Symbol"), Qt::CaseInsensitive) || (c >= 0xF000 && c <= 0xF0FF)) {
        // The Symbol font's Greek letters and its usual signs.
        static const char16_t upper[] = {u'Α', u'Β', u'Χ', u'Δ', u'Ε', u'Φ', u'Γ', u'Η', u'Ι', u'ϑ', u'Κ', u'Λ', u'Μ',
                                         u'Ν', u'Ο', u'Π', u'Θ', u'Ρ', u'Σ', u'Τ', u'Υ', u'ς', u'Ω', u'Ξ', u'Ψ', u'Ζ'};
        static const char16_t lower[] = {u'α', u'β', u'χ', u'δ', u'ε', u'φ', u'γ', u'η', u'ι', u'ϕ', u'κ', u'λ', u'μ',
                                         u'ν', u'ο', u'π', u'θ', u'ρ', u'σ', u'τ', u'υ', u'ϖ', u'ω', u'ξ', u'ψ', u'ζ'};
        if (low >= 0x41 && low <= 0x5A) return QString(QChar(upper[low - 0x41]));
        if (low >= 0x61 && low <= 0x7A) return QString(QChar(lower[low - 0x61]));
        switch (low) {
        case 0xB7: return QStringLiteral("•");
        case 0xB0: return QStringLiteral("°");
        case 0xB1: return QStringLiteral("±");
        case 0xA3: return QStringLiteral("≤");
        case 0xB3: return QStringLiteral("≥");
        case 0xB4: return QStringLiteral("×");
        case 0xB8: return QStringLiteral("÷");
        case 0xB9: return QStringLiteral("≠");
        case 0xBB: return QStringLiteral("≈");
        case 0xA5: return QStringLiteral("∞");
        case 0xAE: return QStringLiteral("→");
        case 0xAC: return QStringLiteral("←");
        case 0xD6: return QStringLiteral("√");
        case 0xE5: return QStringLiteral("∑");
        case 0xF2: return QStringLiteral("∫");
        case 0xB6: return QStringLiteral("∂");
        default: return QStringLiteral("•");
        }
    }
    return QString(QChar(c));
}

// ---------------------------------------------------------------------------
// A section: its page, its margins, its headers and footers, its body.

struct HeaderFooter {
    std::shared_ptr<QTextDocument> doc;
    bool fields = false;   // it has a page's number or the count of pages
};

struct Section {
    QSizeF page = QSizeF(612, 792);   // points
    qreal top = 72, bottom = 72, left = 72, right = 72, header = 36, footer = 36;   // points
    bool titlePage = false;
    int numberStart = -1;   // the first page's number, -1: on from the section before
    int columns = 1;
    /// The default, the first page's and the even pages', by the type the
    /// document gives them.
    std::array<HeaderFooter, 3> headers, footers;
    std::shared_ptr<QTextDocument> body;
    int firstPage = 0;   // the document's page it starts on
    int pages = 1;
    int firstNumber = 1;   // its first page's number, as shown
};

// ---------------------------------------------------------------------------
// Equations: Word's (OMML) written as TeX, typeset as the app's other math.

/// OMML's elements, written as TeX: what each structure is (a fraction, a
/// root, scripts, a sum's limits, delimiters, a matrix, aligned lines,
/// accents), the runs' text as it is (letters italic, a run Word sets
/// upright in \mathrm, normal text in \text). What is not known, its
/// text, so nothing is lost.
class OmmlTex
{
public:
    /// \a display: limits over and under a sum, as Word sets them in an
    /// equation on its own line (beside it, in a line of text).
    explicit OmmlTex(bool display) : a_display(display) {}

    QString of(const Node* n) { return kids(n, 0, false); }
    /// It was more than kMaxEquationTex: cut.
    bool tooLong() const { return a_used > kMaxEquationTex; }

private:
    bool a_display;
    qsizetype a_used = 0;

    /// \a tex as one argument: braces where it is more than a character.
    static QString braced(const QString& tex)
    {
        if (tex.size() == 1 && (tex.at(0).isLetterOrNumber())) return tex;
        return QLatin1Char('{') + tex + QLatin1Char('}');
    }
    QString arg(const Node* n, QStringView name, int depth, bool align = false)
    {
        const Node* k = n->child(name);
        return k != nullptr ? kids(k, depth + 1, align) : QString();
    }
    /// A property of \a n's \a pr: its m:val, else \a fallback (also where
    /// the property is there with no value: an empty one, "none").
    static QString prop(const Node* n, QStringView pr, QStringView name, const QString& fallback)
    {
        const Node* p = n->child(pr);
        const Node* v = p != nullptr ? p->child(name) : nullptr;
        if (v == nullptr) return fallback;
        return v->attr(u"val", QString());
    }
    static bool flag(const Node* n, QStringView pr, QStringView name)
    {
        const Node* p = n->child(pr);
        const Node* v = p != nullptr ? p->child(name) : nullptr;
        return v != nullptr && v->on();
    }

    QString kids(const Node* n, int depth, bool align)
    {
        QString out;
        for (const auto& k : n->kids) {
            if (tooLong()) break;
            out += element(k.get(), depth, align);
        }
        return out;
    }

    /// Whether \a n's own properties' controls (m:fPr/m:ctrlPr and kin)
    /// are marked deleted or moved away.
    static bool deletedWhole(const Node* n)
    {
        const auto gone = [](const Node* p) { return p != nullptr && (p->child(u"del") != nullptr || p->child(u"moveFrom") != nullptr); };
        for (const auto& k : n->kids) {
            if (!k->name.endsWith(QLatin1String("Pr")) || k->name == QLatin1String("rPr")) continue;
            if (const Node* ctrl = k->child(u"ctrlPr"); ctrl != nullptr && (gone(ctrl) || gone(ctrl->child(u"rPr")))) return true;
        }
        return false;
    }

    QString element(const Node* n, int depth, bool align)
    {
        if (depth > int(kMaxXmlDepth) || tooLong()) return {};
        a_used += 8;
        const QString& name = n->name;
        if (name.endsWith(QLatin1String("Pr"))) return {};   // properties (m:fPr, m:ctrlPr, w:rPr, ...)
        // Tracked deletions: gone, as outside an equation; a structure
        // (a fraction, a root, ...) deleted whole by its controls'
        // properties saying so, as Word shows it.
        if (name == QLatin1String("del") || name == QLatin1String("moveFrom") || deletedWhole(n)) return {};
        if (name == QLatin1String("r")) return run(n, align);
        if (name == QLatin1String("t")) return text(n->text, QString(), false, QString(), align);
        if (name == QLatin1String("f")) {
            const QString type = prop(n, u"fPr", u"type", QStringLiteral("bar"));
            const QString num = arg(n, u"num", depth), den = arg(n, u"den", depth);
            if (type == QLatin1String("lin")) return braced(num) + QLatin1Char('/') + braced(den);
            if (type == QLatin1String("skw")) return QStringLiteral("{}^{") + num + QStringLiteral("}\\!/\\!{}_{") + den + QLatin1Char('}');
            if (type == QLatin1String("noBar")) return QStringLiteral("{{") + num + QStringLiteral("} \\atop {") + den + QStringLiteral("}}");
            return QStringLiteral("\\frac{") + num + QStringLiteral("}{") + den + QLatin1Char('}');
        }
        if (name == QLatin1String("sSub")) return braced(arg(n, u"e", depth)) + QLatin1Char('_') + braced(arg(n, u"sub", depth));
        if (name == QLatin1String("sSup")) return braced(arg(n, u"e", depth)) + QLatin1Char('^') + braced(arg(n, u"sup", depth));
        if (name == QLatin1String("sSubSup"))
            return braced(arg(n, u"e", depth)) + QLatin1Char('_') + braced(arg(n, u"sub", depth)) + QLatin1Char('^') + braced(arg(n, u"sup", depth));
        if (name == QLatin1String("sPre"))
            return QStringLiteral("{}_") + braced(arg(n, u"sub", depth)) + QLatin1Char('^') + braced(arg(n, u"sup", depth)) + braced(arg(n, u"e", depth));
        if (name == QLatin1String("rad")) {
            const QString deg = flag(n, u"radPr", u"degHide") ? QString() : arg(n, u"deg", depth);
            return QStringLiteral("\\sqrt") + (deg.isEmpty() ? QString() : QStringLiteral("[{") + deg + QStringLiteral("}]")) + QLatin1Char('{')
                   + arg(n, u"e", depth) + QLatin1Char('}');
        }
        if (name == QLatin1String("nary")) return nary(n, depth);
        if (name == QLatin1String("d")) return delimited(n, depth);
        if (name == QLatin1String("m")) {
            QStringList rows;
            for (const Node* mr : n->children(u"mr")) {
                QStringList cells;
                for (const Node* e : mr->children(u"e")) cells << kids(e, depth + 1, false);
                rows << cells.join(QStringLiteral(" & "));
            }
            return QStringLiteral("\\begin{matrix}") + rows.join(QStringLiteral(" \\\\ ")) + QStringLiteral("\\end{matrix}");
        }
        if (name == QLatin1String("eqArr")) {
            QStringList rows;
            bool aligned = false;
            for (const Node* e : n->children(u"e")) {
                rows << kids(e, depth + 1, true);
                aligned = aligned || rows.last().contains(QLatin1Char('&'));
            }
            const QString env = aligned ? QStringLiteral("aligned") : QStringLiteral("gathered");
            return QStringLiteral("\\begin{") + env + QLatin1Char('}') + rows.join(QStringLiteral(" \\\\ ")) + QStringLiteral("\\end{") + env + QLatin1Char('}');
        }
        if (name == QLatin1String("func")) {
            const Node* fName = n->child(u"fName");
            QString f;
            const QString plain = fName != nullptr ? fName->allText().trimmed() : QString();
            static const QStringList known = {"sin",  "cos", "tan", "cot",  "sec", "csc", "arcsin", "arccos", "arctan", "sinh", "cosh", "tanh", "coth",
                                              "log",  "ln",  "lg",  "exp",  "det", "dim", "gcd",    "deg",    "hom",    "ker",  "lim",  "max",  "min",
                                              "sup",  "inf", "Pr",  "arg"};
            const bool letters = !plain.isEmpty() && std::all_of(plain.cbegin(), plain.cend(), [](QChar c) { return c.isLetter(); });
            if (letters && fName->descendant(u"limLow") == nullptr && fName->descendant(u"limUpp") == nullptr)
                f = known.contains(plain) ? QLatin1Char('\\') + plain + QLatin1Char(' ') : QStringLiteral("\\operatorname{") + plain + QLatin1Char('}');
            else if (fName != nullptr) f = kids(fName, depth + 1, false);
            return f + QLatin1Char('{') + arg(n, u"e", depth) + QLatin1Char('}');
        }
        if (name == QLatin1String("limLow") || name == QLatin1String("limUpp")) {
            const bool low = name == QLatin1String("limLow");
            const Node* e = n->child(u"e");
            const QString lim = arg(n, u"lim", depth);
            const QString plain = e != nullptr ? e->allText().trimmed() : QString();
            static const QStringList limits = {"lim", "max", "min", "sup", "inf", "liminf", "limsup"};
            if (low && limits.contains(plain) && e->descendant(u"groupChr") == nullptr)
                return QLatin1Char('\\') + plain + QStringLiteral("\\limits_{") + lim + QLatin1Char('}');
            // A brace with its label: the label under (over) the brace.
            if (e != nullptr && e->kids.size() == 1 && e->kids.front()->name == QLatin1String("groupChr")) {
                const QString group = element(e->kids.front().get(), depth + 1, false);
                if (group.startsWith(low ? QLatin1String("\\underbrace") : QLatin1String("\\overbrace")))
                    return group + (low ? QStringLiteral("_{") : QStringLiteral("^{")) + lim + QLatin1Char('}');
            }
            return (low ? QStringLiteral("\\underset{") : QStringLiteral("\\overset{")) + lim + QStringLiteral("}{") + (e != nullptr ? kids(e, depth + 1, false) : QString())
                   + QLatin1Char('}');
        }
        if (name == QLatin1String("acc")) {
            const QString chr = prop(n, u"accPr", u"chr", QString(QChar(0x0302)));
            const char16_t c = chr.isEmpty() ? char16_t(0x0302) : chr.at(0).unicode();
            const QString e = arg(n, u"e", depth);
            const bool wide = e.size() > 1;
            QString accent;
            switch (c) {
            case 0x0303: case 0x02DC: case 0x007E: accent = wide ? QStringLiteral("widetilde") : QStringLiteral("tilde"); break;
            case 0x0304: case 0x0305: case 0x00AF: accent = wide ? QStringLiteral("overline") : QStringLiteral("bar"); break;
            case 0x0307: case 0x02D9: accent = QStringLiteral("dot"); break;
            case 0x0308: case 0x00A8: accent = QStringLiteral("ddot"); break;
            case 0x20DB: accent = QStringLiteral("dddot"); break;
            case 0x20D7: case 0x20D1: accent = wide ? QStringLiteral("overrightarrow") : QStringLiteral("vec"); break;
            case 0x20D6: case 0x20D0: accent = QStringLiteral("overleftarrow"); break;
            case 0x20E1: accent = QStringLiteral("overleftrightarrow"); break;
            case 0x030C: case 0x02C7: accent = QStringLiteral("check"); break;
            case 0x0306: case 0x02D8: accent = QStringLiteral("breve"); break;
            case 0x0301: case 0x00B4: accent = QStringLiteral("acute"); break;
            case 0x0300: case 0x0060: accent = QStringLiteral("grave"); break;
            case 0x030A: case 0x02DA: accent = QStringLiteral("mathring"); break;
            default: accent = wide ? QStringLiteral("widehat") : QStringLiteral("hat"); break;
            }
            return QLatin1Char('\\') + accent + QLatin1Char('{') + e + QLatin1Char('}');
        }
        if (name == QLatin1String("bar")) {
            // (ECMA-376: with no position given, under.)
            const bool top = prop(n, u"barPr", u"pos", QStringLiteral("bot")) == QLatin1String("top");
            return (top ? QStringLiteral("\\overline{") : QStringLiteral("\\underline{")) + arg(n, u"e", depth) + QLatin1Char('}');
        }
        if (name == QLatin1String("groupChr")) {
            const QString chr = prop(n, u"groupChrPr", u"chr", QString(QChar(0x23DF)));
            const bool top = prop(n, u"groupChrPr", u"pos", QStringLiteral("bot")) == QLatin1String("top");
            const QString e = arg(n, u"e", depth);
            if (chr == QString(QChar(0x23DF))) return QStringLiteral("\\underbrace{") + e + QLatin1Char('}');
            if (chr == QString(QChar(0x23DE))) return QStringLiteral("\\overbrace{") + e + QLatin1Char('}');
            return (top ? QStringLiteral("\\overset{") : QStringLiteral("\\underset{")) + text(chr, QString(), false, QString(), false) + QStringLiteral("}{") + e
                   + QLatin1Char('}');
        }
        if (name == QLatin1String("borderBox")) return QStringLiteral("\\boxed{") + arg(n, u"e", depth) + QLatin1Char('}');
        if (name == QLatin1String("box")) return QLatin1Char('{') + arg(n, u"e", depth) + QLatin1Char('}');
        if (name == QLatin1String("phant")) {
            const Node* pr = n->child(u"phantPr");
            const Node* show = pr != nullptr ? pr->child(u"show") : nullptr;
            const QString e = arg(n, u"e", depth);
            return show == nullptr || show->on() ? e : QStringLiteral("\\phantom{") + e + QLatin1Char('}');
        }
        // The arguments (m:e, m:num, ...), m:oMath, and what is not known:
        // what they hold.
        return kids(n, depth + 1, align);
    }

    QString nary(const Node* n, int depth)
    {
        const QString chr = prop(n, u"naryPr", u"chr", QString(QChar(0x222B)));
        static const std::map<char16_t, const char*> ops = {
            {0x2211, "sum"},    {0x220F, "prod"},   {0x2210, "coprod"},  {0x222B, "int"},       {0x222C, "iint"},      {0x222D, "iiint"},
            {0x222E, "oint"},   {0x222F, "oiint"},  {0x2230, "oiiint"},  {0x22C3, "bigcup"},    {0x22C2, "bigcap"},    {0x22C1, "bigvee"},
            {0x22C0, "bigwedge"}, {0x2A01, "bigoplus"}, {0x2A02, "bigotimes"}, {0x2A00, "bigodot"}, {0x2A04, "biguplus"}, {0x2A06, "bigsqcup"}};
        const char16_t c = chr.isEmpty() ? char16_t(0x222B) : chr.at(0).unicode();
        const auto op = ops.find(c);
        QString out = op != ops.end() ? QLatin1Char('\\') + QLatin1String(op->second)
                                      : QStringLiteral("\\mathop{") + text(chr, QString(), false, QString(), false) + QLatin1Char('}');
        const bool integral = c >= 0x222B && c <= 0x2233;
        // Word's own: an integral's limits beside it, a sum's under and over
        // (in a line of text, beside both).
        const QString loc = prop(n, u"naryPr", u"limLoc", integral ? QStringLiteral("subSup") : QStringLiteral("undOvr"));
        if (a_display) out += loc == QLatin1String("undOvr") ? QStringLiteral("\\limits") : QStringLiteral("\\nolimits");
        if (!flag(n, u"naryPr", u"subHide")) out += QStringLiteral("_{") + arg(n, u"sub", depth) + QLatin1Char('}');
        if (!flag(n, u"naryPr", u"supHide")) out += QStringLiteral("^{") + arg(n, u"sup", depth) + QLatin1Char('}');
        return out + QLatin1Char('{') + arg(n, u"e", depth) + QLatin1Char('}');
    }

    /// A delimiter character as \left and \right take it ("." none: a
    /// space too, which they would read past, taking what follows; a
    /// letter apart from them, not run into their names).
    static QString delimiter(const QString& c)
    {
        if (c.isEmpty() || c.at(0).isSpace()) return QStringLiteral(".");
        switch (c.at(0).unicode()) {
        case '{': return QStringLiteral("\\{");
        case '}': return QStringLiteral("\\}");
        case 0x27E8: case 0x2329: return QStringLiteral("\\langle ");
        case 0x27E9: case 0x232A: return QStringLiteral("\\rangle ");
        case 0x230A: return QStringLiteral("\\lfloor ");
        case 0x230B: return QStringLiteral("\\rfloor ");
        case 0x2308: return QStringLiteral("\\lceil ");
        case 0x2309: return QStringLiteral("\\rceil ");
        case 0x2016: return QStringLiteral("\\| ");
        case '\\': return QStringLiteral("\\backslash ");
        default: {
            // (One character: a pair of surrogates past U+FFFF whole.)
            const QString one = c.left(c.at(0).isHighSurrogate() && c.size() > 1 && c.at(1).isLowSurrogate() ? 2 : 1);
            return QChar::isLetter(one.toUcs4().value(0)) ? QLatin1Char(' ') + one : one;
        }
        }
    }

    QString delimited(const Node* n, int depth)
    {
        const QString beg = prop(n, u"dPr", u"begChr", QStringLiteral("("));
        const QString end = prop(n, u"dPr", u"endChr", QStringLiteral(")"));
        const QString sep = prop(n, u"dPr", u"sepChr", QStringLiteral("|"));
        const QList<const Node*> es = n->children(u"e");
        // Cases: a brace on the left of lines.
        if (beg == QLatin1String("{") && end.isEmpty() && es.size() == 1 && es.front()->kids.size() == 1
            && es.front()->kids.front()->name == QLatin1String("eqArr")) {
            QStringList rows;
            for (const Node* e : es.front()->kids.front()->children(u"e")) rows << kids(e, depth + 2, true);
            return QStringLiteral("\\begin{cases}") + rows.join(QStringLiteral(" \\\\ ")) + QStringLiteral("\\end{cases}");
        }
        QStringList parts;
        for (const Node* e : es) parts << kids(e, depth + 1, false);
        return QStringLiteral("\\left") + delimiter(beg) + parts.join(QStringLiteral(" \\middle") + delimiter(sep) + QLatin1Char(' ')) + QStringLiteral("\\right")
               + delimiter(end);
    }

    QString run(const Node* r, bool align)
    {
        QString sty, scr;
        bool normal = false;
        for (const Node* pr : r->children(u"rPr")) {
            if (const Node* s = pr->child(u"sty")) sty = s->attr(u"val");
            if (const Node* s = pr->child(u"scr")) scr = s->attr(u"val");
            if (const Node* s = pr->child(u"nor")) normal = s->on();
        }
        QString t;
        for (const auto& k : r->kids)
            if (k->name == QLatin1String("t")) t += k->text;
        return text(t, sty, normal, scr, align);
    }

    /// A run's \a t: \a sty "p" upright, "b" bold, "bi" bold italic;
    /// \a normal as text; \a scr an alphabet ("double-struck", "script",
    /// "fraktur", ...); \a align in aligned lines, where "&" aligns them.
    QString text(const QString& t, const QString& sty, bool normal, const QString& scr, bool align)
    {
        a_used += t.size();
        if (t.isEmpty() || tooLong()) return {};
        if (normal) {
            // Each character as itself (\\text undoes these escapes; "-{}-"
            // two hyphens, not a dash).
            QString plain;
            for (qsizetype k = 0; k < t.size(); ++k) {
                const QChar c = t.at(k);
                if (QStringLiteral("{}$%&#_").contains(c)) plain += QLatin1Char('\\') + c;
                else if (c == QLatin1Char('~')) plain += QStringLiteral("\\textasciitilde{}");
                else if (c == QLatin1Char('^')) plain += QStringLiteral("\\textasciicircum{}");
                else if (c == QLatin1Char('\\')) plain += QStringLiteral("\\textbackslash{}");
                else if (c == QLatin1Char('-') && k > 0 && t.at(k - 1) == QLatin1Char('-')) plain += QStringLiteral("{}-");
                else plain += c;
            }
            return QStringLiteral("\\text{") + plain + QLatin1Char('}');
        }
        QString out;
        for (const QChar c : t) {
            switch (c.unicode()) {
            case ' ': out += QStringLiteral("\\ "); break;
            case '{': out += QStringLiteral("\\{"); break;
            case '}': out += QStringLiteral("\\}"); break;
            case '_': out += QStringLiteral("\\_"); break;
            case '%': out += QStringLiteral("\\%"); break;
            case '$': out += QStringLiteral("\\$"); break;
            case '#': out += align ? QStringLiteral("\\qquad ") : QStringLiteral("\\#"); break;
            case '&': out += align ? QStringLiteral("&") : QStringLiteral("\\&"); break;
            case '^': out += QStringLiteral("\\text{^}"); break;   // a caret, as Word draws it
            case '~': out += QStringLiteral("\\sim "); break;
            case '\\': out += QStringLiteral("\\backslash "); break;
            case 0x2026: out += QStringLiteral("\\dots "); break;
            case 0x22EF: out += QStringLiteral("\\cdots "); break;
            default: {
                // Upper-case Greek upright, as Word sets it.
                static const std::map<char16_t, const char*> upper = {{0x0393, "Gamma"}, {0x0394, "Delta"}, {0x0398, "Theta"}, {0x039B, "Lambda"},
                                                                      {0x039E, "Xi"},    {0x03A0, "Pi"},    {0x03A3, "Sigma"}, {0x03A5, "Upsilon"},
                                                                      {0x03A6, "Phi"},   {0x03A8, "Psi"},   {0x03A9, "Omega"}};
                const auto g = upper.find(c.unicode());
                if (g != upper.end()) out += QLatin1Char('\\') + QLatin1String(g->second) + QLatin1Char(' ');
                else out += c;
            }
            }
        }
        QString wrap;
        if (scr == QLatin1String("double-struck")) wrap = QStringLiteral("mathbb");
        else if (scr == QLatin1String("script")) wrap = QStringLiteral("mathcal");
        else if (scr == QLatin1String("fraktur")) wrap = QStringLiteral("mathfrak");
        else if (scr == QLatin1String("sans-serif")) wrap = QStringLiteral("mathsf");
        else if (scr == QLatin1String("monospace")) wrap = QStringLiteral("mathtt");
        else if (sty == QLatin1String("p")) wrap = QStringLiteral("mathrm");
        else if (sty == QLatin1String("b")) wrap = QStringLiteral("mathbf");
        else if (sty == QLatin1String("bi")) wrap = QStringLiteral("boldsymbol");
        // (Upright letters only where there are letters to set upright; an
        // "&" kept outside, where the lines align at it.)
        const bool anyLetter = std::any_of(t.cbegin(), t.cend(), [](QChar c) { return c.isLetter() && c.unicode() < 0x80; });
        if (wrap.isEmpty() || !anyLetter || out.contains(QLatin1Char('&'))) return out;
        return QLatin1Char('\\') + wrap + QLatin1Char('{') + out + QLatin1Char('}');
    }
};

/// The equations' objects in a page's documents: typeset again at the
/// pixels they are drawn at (sharp at any zoom), the images kept a while.
constexpr int kEquationObject = QTextFormat::UserObject + 78;
enum EquationProperty {
    kEquationTex = QTextFormat::UserProperty + 780,
    kEquationDisplay,
    kEquationFont,
    kEquationColour,
    kEquationSize,
    kEquationShown,   // the text it gives: its TeX between dollars (a broken one's pieces after the first, none)
};

/// An equation as the page's text gives it: its TeX between dollars.
QString equationText(const QTextFormat& f)
{
    return f.property(kEquationShown).toString();
}

QImage equationImage(const QTextFormat& f, qreal ratio)
{
    static QMutex lock;
    static QCache<QString, QImage> kept(128 * 1024);   // KiB
    const QString tex = f.property(kEquationTex).toString();
    const bool display = f.boolProperty(kEquationDisplay);
    const QFont font = qvariant_cast<QFont>(f.property(kEquationFont));
    const QColor colour = f.colorProperty(kEquationColour);
    const QString key = tex + QChar(0) + font.toString() + QChar(0) + colour.name(QColor::HexArgb) + QChar(0) + QString::number(ratio, 'g', 12)
                        + (display ? QLatin1Char('d') : QLatin1Char('t'));
    {
        QMutexLocker held(&lock);
        if (const QImage* image = kept.object(key)) return *image;
    }
    const QImage image = qucs_s::math::typeset(tex, font, colour.isValid() ? colour : QColor(Qt::black), display, ratio).image;
    QMutexLocker held(&lock);
    kept.insert(key, new QImage(image), std::max<qsizetype>(1, image.sizeInBytes() / 1024));
    return image;
}

class EquationHandler final : public qucs_s::math::MathObject
{
public:
    using MathObject::MathObject;

    QSizeF intrinsicSize(QTextDocument*, int, const QTextFormat& format) override { return format.property(kEquationSize).toSizeF(); }
    void drawObject(QPainter* painter, const QRectF& rect, QTextDocument*, int, const QTextFormat& format) override
    {
        const QTransform t = painter->deviceTransform();
        const QSizeF size = format.property(kEquationSize).toSizeF();
        // At the device's pixels, no more than 16 million of them.
        qreal ratio = std::sqrt(std::abs(t.determinant()));
        if (!(ratio > 0) || !std::isfinite(ratio)) ratio = 1;
        ratio = std::min(ratio, std::sqrt(16e6 / std::max(1.0, size.width() * size.height())));
        const QImage image = equationImage(format, ratio);
        if (image.isNull()) return;
        const QPointF at = rect.topLeft();
        painter->save();
        // A pixel of it to each of the device's, on whole pixels (as
        // MathObject draws).
        if (!t.isRotating() && std::abs(t.m11() - ratio) < 1e-9 && std::abs(t.m22() - ratio) < 1e-9) {
            const QPointF p = t.map(at);
            painter->drawImage(QPointF((std::round(p.x()) - t.dx()) / t.m11(), (std::round(p.y()) - t.dy()) / t.m22()), image);
        } else {
            painter->setRenderHint(QPainter::SmoothPixmapTransform);
            painter->drawImage(QRectF(at, image.deviceIndependentSize()), image);
        }
        painter->restore();
    }
};

/// \a doc draws equations.
void drawsEquations(QTextDocument* doc)
{
    QAbstractTextDocumentLayout* layout = doc->documentLayout();
    if (layout->handlerForObject(kEquationObject) == nullptr) layout->registerHandler(kEquationObject, new EquationHandler(doc));
}

/// The text of \a length characters of \a b from \a start, its equations
/// as their TeX.
QString shownText(const QTextBlock& b, int start, int length)
{
    const QString all = b.text();
    const QString text = all.mid(start, length);
    if (!text.contains(QChar::ObjectReplacementCharacter)) return text;
    QString out;
    for (QTextBlock::iterator it = b.begin(); !it.atEnd(); ++it) {
        const QTextFragment fr = it.fragment();
        if (!fr.isValid()) continue;
        const int from = std::max(start, fr.position() - b.position());
        const int to = std::min(start + length, fr.position() - b.position() + fr.length());
        if (to <= from) continue;
        if (fr.charFormat().objectType() == kEquationObject) {
            for (int k = from; k < to; ++k) out += equationText(fr.charFormat());
        } else {
            out += all.mid(from, to - from);
        }
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------------------

struct Document::Data {
    QList<Section> sections;
    QList<int> pageSection;   // each page's section
    QString title;
    QList<Heading> headings;
    QStringList notShown;
    QList<QString> pageText;
    QSizeF largest;
    qreal unit = 1;   // the layout's units a point
    bool evenAndOdd = false;
    int pages = 0;

    const Section* sectionOf(int page, int* local) const
    {
        if (page < 0 || page >= pageSection.size()) return nullptr;
        const Section& s = sections.at(pageSection.at(page));
        if (local != nullptr) *local = page - s.firstPage;
        return &s;
    }
};

namespace {

using Data = Document::Data;

// ---------------------------------------------------------------------------
// Reading: the body, paragraph by paragraph, into a QTextDocument.

class Builder
{
public:
    Builder(const Package& pkg, const Styles& styles, Numbering& numbering, const Theme& theme, Data& d, qreal unit)
        : a_pkg(pkg), a_styles(styles), a_numbering(numbering), a_theme(theme), a_d(d), a_unit(unit)
    {
    }

    /// The text width of the section being read, points: pictures no
    /// wider.
    qreal textWidth = 468;
    qreal textHeight = 648;
    qreal defaultTab = 36;
    /// Reading a header or a footer: a page's number a field of its own.
    bool inHeaderFooter = false;
    bool sawFields = false;
    /// The part whose relationships the pictures are looked up in.
    QString part;

    /// A new document to read into.
    std::shared_ptr<QTextDocument> newDocument() const
    {
        auto doc = std::make_shared<QTextDocument>();
        doc->setUndoRedoEnabled(false);
        drawsEquations(doc.get());
        doc->setUseDesignMetrics(true);
        doc->setDocumentMargin(0);
        QTextOption option = doc->defaultTextOption();
        option.setTabStopDistance(defaultTab * a_unit);
        option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        doc->setDefaultTextOption(option);
        doc->setDefaultFont(fontOf(baseRun()));
        return doc;
    }

    /// Reads the block-level elements of \a nodes into \a doc from its
    /// cursor on.
    void start(QTextDocument* doc)
    {
        a_cursor = QTextCursor(doc);
        a_cursor.movePosition(QTextCursor::End);
        a_first = doc->isEmpty();
        a_prevAfter = 0;
        a_prevStyle.clear();
        // All of it one edit, laid out once at its end: a cursor otherwise
        // lays out its paragraph again for each piece of text put in it,
        // the square of a long one's pieces.
        a_cursor.beginEditBlock();
        a_editing = doc;
    }
    /// The end of what start() began.
    void finish()
    {
        if (a_editing != nullptr) QTextCursor(a_editing).endEditBlock();
        a_editing = nullptr;
    }
    void blocks(const QList<const Node*>& nodes, int tableDepth = 0)
    {
        for (const Node* n : nodes) block(n, tableDepth);
    }
    void block(const Node* n, int tableDepth)
    {
        if (a_full) return;
        const QString& name = n->name;
        if (name == QLatin1String("p")) paragraph(n, tableDepth);
        else if (name == QLatin1String("tbl")) table(n, tableDepth);
        else if (name == QLatin1String("sdt")) {
            if (const Node* content = n->child(u"sdtContent")) blocks(kidsOf(content), tableDepth);
        } else if (name == QLatin1String("customXml") || name == QLatin1String("ins") || name == QLatin1String("moveTo")
                   || name == QLatin1String("smartTag")) {
            blocks(kidsOf(n), tableDepth);
        } else if (name == QLatin1String("sectPr") || name == QLatin1String("bookmarkStart") || name == QLatin1String("bookmarkEnd")
                   || name == QLatin1String("del") || name == QLatin1String("moveFrom") || name == QLatin1String("proofErr")
                   || name.startsWith(QLatin1String("commentRange")) || name.startsWith(QLatin1String("permStart"))
                   || name.startsWith(QLatin1String("permEnd"))) {
            // (Nothing shown.)
        } else {
            // Not known: its text, as paragraphs.
            const QString text = n->allText().trimmed();
            if (text.isEmpty()) return;
            if (name == QLatin1String("altChunk")) a_d.notShown << QObject::tr("a part of another kind put in the document (shown as its text, if any)");
            for (const QString& line : text.split(QLatin1Char('\n'))) {
                startBlock(QTextBlockFormat(), charFormat(baseRun()));
                insert(line, charFormat(baseRun()));
            }
        }
    }

    /// The footnotes or endnotes referred to, in order: their numbers and
    /// their parts' elements.
    struct Note {
        int number = 0;
        const Node* node = nullptr;
    };
    QList<Note> footnotes, endnotes;

    /// The notes put after the body: a short rule, then each note.
    /// (\a asRoman: numbered i, ii, ..., as endnotes' references are.)
    void notes(const QList<Note>& list, bool asRoman)
    {
        if (list.isEmpty()) return;
        QTextBlockFormat rule;
        rule.setTopMargin(12 * a_unit);
        QTextCharFormat grey = charFormat(baseRun());
        grey.setForeground(QColor(128, 128, 128));
        startBlock(rule, grey);
        insert(QStringLiteral("——————"), grey);
        for (const Note& note : list) {
            a_noteNumber = note.number;
            a_noteRoman = asRoman;
            blocks(kidsOf(note.node));
        }
        a_noteNumber = 0;
    }

    bool full() const { return a_full; }
    int paragraphs() const { return a_paragraphs; }

private:
    static QList<const Node*> kidsOf(const Node* n)
    {
        QList<const Node*> out;
        if (n == nullptr) return out;
        out.reserve(qsizetype(n->kids.size()));
        for (const auto& k : n->kids) out << k.get();
        return out;
    }

    RunProps baseRun() const
    {
        RunProps r;
        r.size = 10;   // (ECMA-376's when nothing says: Word's own documents say 11)
        r.font = QStringLiteral("Times New Roman");
        applyRun(r, a_styles.defaultR, a_theme);
        if (!a_styles.defaultParagraph.isEmpty())
            for (const Style* s : a_styles.chain(a_styles.defaultParagraph)) applyRun(r, s->rPr, a_theme);
        return r;
    }

    QFont fontOf(const RunProps& r) const
    {
        QFont f(r.font.value_or(QStringLiteral("Times New Roman")));
        f.setPointSizeF(std::clamp(r.size.value_or(10.0) * (r.vertAlign.value_or(0) != 0 ? 0.65 : 1.0), 1.0, 1638.0));
        f.setBold(r.bold.value_or(false));
        f.setItalic(r.italic.value_or(false));
        return f;
    }

    QTextCharFormat charFormat(const RunProps& r) const
    {
        QTextCharFormat f;
        const QFont font = fontOf(r);
        f.setFontFamilies(font.families());
        f.setFontPointSize(font.pointSizeF());
        f.setFontWeight(r.bold.value_or(false) ? QFont::Bold : QFont::Normal);
        f.setFontItalic(r.italic.value_or(false));
        f.setFontStrikeOut(r.strike.value_or(false));
        const QString u = r.underline.value_or(QStringLiteral("none"));
        if (u != QLatin1String("none")) {
            f.setFontUnderline(true);
            if (u.startsWith(QLatin1String("wav"))) f.setUnderlineStyle(QTextCharFormat::WaveUnderline);
            else if (u.startsWith(QLatin1String("dotDash"))) f.setUnderlineStyle(QTextCharFormat::DashDotLine);
            else if (u.startsWith(QLatin1String("dotted"))) f.setUnderlineStyle(QTextCharFormat::DotLine);
            else if (u.startsWith(QLatin1String("dash"))) f.setUnderlineStyle(QTextCharFormat::DashUnderline);
        }
        if (r.caps.value_or(false)) f.setFontCapitalization(QFont::AllUppercase);
        else if (r.smallCaps.value_or(false)) f.setFontCapitalization(QFont::SmallCaps);
        f.setForeground(r.color.value_or(QColor(0, 0, 0)));
        if (r.highlight && r.highlight->isValid()) f.setBackground(*r.highlight);
        else if (r.shading && r.shading->isValid()) f.setBackground(*r.shading);
        const int v = r.vertAlign.value_or(0);
        if (v == 1) f.setVerticalAlignment(QTextCharFormat::AlignSuperScript);
        else if (v == 2) f.setVerticalAlignment(QTextCharFormat::AlignSubScript);
        if (r.spacing && std::abs(*r.spacing) > 0.01) {
            f.setFontLetterSpacingType(QFont::AbsoluteSpacing);
            f.setFontLetterSpacing(*r.spacing * a_unit);
        }
        return f;
    }

    /// The properties of paragraph \a pPr (with its style, the defaults
    /// and \a tableStyle under it).
    ParaProps paraProps(const Node* pPr) const
    {
        ParaProps own;
        applyPara(own, pPr, a_theme);
        const QString style = own.style.value_or(a_styles.defaultParagraph);
        // The defaults, the table's style and the paragraph's: once for
        // each pair (merged for every paragraph, a style's many tab stops
        // took long).
        const QString key = a_tableStyle + QChar(0) + style;
        auto it = a_styled.constFind(key);
        if (it == a_styled.cend()) {
            ParaProps base;
            applyPara(base, a_styles.defaultP, a_theme);
            for (const Style* s : a_styles.chain(a_tableStyle)) applyPara(base, s->pPr, a_theme);
            for (const Style* s : a_styles.chain(style)) {
                ParaProps st;
                applyPara(st, s->pPr, a_theme);
                merge(base, st);
            }
            it = a_styled.insert(key, base);
        }
        ParaProps p = *it;
        // A list's level's indents over the style's, the paragraph's own
        // over both.
        const int numId = own.numId.value_or(p.numId.value_or(0));
        if (numId > 0)
            if (const Level* l = a_numbering.level(numId, own.ilvl.value_or(p.ilvl.value_or(0)))) {
                ParaProps lp;
                applyPara(lp, l->pPr, a_theme);
                lp.numId.reset();
                lp.ilvl.reset();
                lp.style.reset();
                merge(p, lp);
            }
        merge(p, own);
        p.style = style;
        return p;
    }

    /// A run's properties: the defaults, the table's style, the
    /// paragraph's style, the run's style and its own.
    RunProps runProps(const QString& paraStyle, const Node* rPr) const
    {
        RunProps r;
        r.size = 10;
        r.font = QStringLiteral("Times New Roman");
        applyRun(r, a_styles.defaultR, a_theme);
        for (const Style* s : a_styles.chain(a_tableStyle)) applyRun(r, s->rPr, a_theme);
        for (const Style* s : a_styles.chain(paraStyle)) applyRun(r, s->rPr, a_theme);
        if (rPr != nullptr)
            if (const Node* rs = rPr->child(u"rStyle"))
                for (const Style* s : a_styles.chain(rs->attr(u"val"))) applyRun(r, s->rPr, a_theme);
        applyRun(r, rPr, a_theme);
        return r;
    }

    void startBlock(const QTextBlockFormat& bf, const QTextCharFormat& mark)
    {
        if (a_first) {
            // A QTextDocument drops the first block's space above it (in a
            // document or a cell): a line of nothing as tall stands for it.
            if (bf.topMargin() > 0.01 && bf.pageBreakPolicy() == QTextFormat::PageBreak_Auto) {
                QTextBlockFormat spacer;
                spacer.setLineHeight(bf.topMargin(), QTextBlockFormat::FixedHeight);
                a_cursor.setBlockFormat(spacer);
                QTextBlockFormat rest = bf;
                rest.setTopMargin(0);
                a_cursor.insertBlock(rest, mark);
                a_first = false;
                return;
            }
            a_cursor.setBlockFormat(bf);
            // A cell's first mark is where it keeps its merge's spans.
            const QTextCharFormat was = a_cursor.blockCharFormat();
            QTextCharFormat kept = mark;
            for (const int p : {int(QTextFormat::TableCellRowSpan), int(QTextFormat::TableCellColumnSpan)})
                if (was.hasProperty(p)) kept.setProperty(p, was.property(p));
            a_cursor.setBlockCharFormat(kept);
            a_first = false;
        } else {
            a_cursor.insertBlock(bf, mark);
        }
    }

    void insert(const QString& text, const QTextCharFormat& f)
    {
        if (text.isEmpty() || a_full) return;
        a_chars += text.size();
        if (a_chars > kMaxCharacters) {
            a_full = true;
            return;
        }
        a_cursor.insertText(text, f);
    }

    QTextBlockFormat blockFormat(const ParaProps& p, bool heading, int headingLevel) const
    {
        QTextBlockFormat bf;
        const QString jc = p.jc.value_or(QStringLiteral("left"));
        const bool rtl = p.bidi.value_or(false);
        if (jc == QLatin1String("center")) bf.setAlignment(Qt::AlignHCenter);
        else if (jc == QLatin1String("right") || jc == QLatin1String("end")) bf.setAlignment(rtl ? Qt::AlignLeft : Qt::AlignRight);
        else if (jc == QLatin1String("both") || jc == QLatin1String("distribute") || jc.startsWith(QLatin1String("thai")))
            bf.setAlignment(Qt::AlignJustify);
        else bf.setAlignment(rtl ? Qt::AlignRight : Qt::AlignLeft);
        if (rtl) bf.setLayoutDirection(Qt::RightToLeft);
        const qreal limit = std::max(36.0, textWidth - 18);
        const qreal left = std::clamp(p.left.value_or(0), -limit, limit);
        const qreal right = std::clamp(p.right.value_or(0), -limit, limit - std::max(0.0, left));
        const qreal first = std::clamp(p.firstLine.value_or(0) - p.hanging.value_or(0), -limit, limit);
        bf.setLeftMargin(left * a_unit);
        bf.setRightMargin(right * a_unit);
        bf.setTextIndent(first * a_unit);
        if (p.line) {
            const QString rule = p.lineRule.value_or(QStringLiteral("auto"));
            if (rule == QLatin1String("exact")) bf.setLineHeight(std::max(1.0, *p.line / 20.0) * a_unit, QTextBlockFormat::FixedHeight);
            else if (rule == QLatin1String("atLeast")) bf.setLineHeight(*p.line / 20.0 * a_unit, QTextBlockFormat::MinimumHeight);
            else if (std::abs(*p.line - 240) > 1) bf.setLineHeight(std::clamp(*p.line / 240.0 * 100.0, 10.0, 1000.0), QTextBlockFormat::ProportionalHeight);
        }
        if (p.shading && p.shading->isValid()) bf.setBackground(*p.shading);
        if (p.pageBreakBefore.value_or(false)) bf.setPageBreakPolicy(QTextFormat::PageBreak_AlwaysBefore);
        // Tab stops, in Word's from the paragraph's left edge (its
        // margin); in a QTextLayout's from where its line starts - the
        // first line's (a list's label, a hanging indent).
        QList<QTextOption::Tab> tabs;
        const qreal lineStart = left + first;
        for (const auto& [pos, kind] : p.tabs) {
            if (kind == QLatin1String("clear") || kind == QLatin1String("bar")) continue;
            const qreal at = pos - lineStart;
            if (at <= 0) continue;
            QTextOption::TabType type = QTextOption::LeftTab;
            if (kind == QLatin1String("center")) type = QTextOption::CenterTab;
            else if (kind == QLatin1String("right") || kind == QLatin1String("end")) type = QTextOption::RightTab;
            else if (kind == QLatin1String("decimal")) type = QTextOption::DelimiterTab;
            tabs << QTextOption::Tab(at * a_unit, type, type == QTextOption::DelimiterTab ? QLatin1Char('.') : QChar());
        }
        // (A hanging indent is a tab stop of its own, where the text goes on.)
        if (first < 0) tabs << QTextOption::Tab(-first * a_unit, QTextOption::LeftTab);
        std::sort(tabs.begin(), tabs.end(), [](const QTextOption::Tab& a, const QTextOption::Tab& b) { return a.position < b.position; });
        if (!tabs.isEmpty()) bf.setTabPositions(tabs);
        if (heading) bf.setHeadingLevel(std::clamp(headingLevel, 1, 9));
        return bf;
    }

    /// The label of a list's paragraph: its number as the level says, or
    /// its bullet; the counters moved on.
    QString listLabel(int numId, int ilvl, const Level& l)
    {
        const auto n = a_numbering.nums.constFind(numId);
        const int key = n != a_numbering.nums.cend() ? n->abstract : -numId;
        auto& counters = a_numbering.counters[key];
        if (!a_numbering.counters.contains(key) || !a_seen.contains(key)) {
            a_seen.insert(key);
            for (int i = 0; i < 9; ++i) {
                const Level* li = a_numbering.level(numId, i);
                counters[std::size_t(i)] = (li != nullptr ? li->start : 1) - 1;
            }
        }
        // A list starting over where it says so, the first time it is used.
        if (n != a_numbering.nums.cend() && !n->startOverride.isEmpty() && !a_numbering.restarted.contains(numId)) {
            a_numbering.restarted.insert(numId);
            for (auto it = n->startOverride.cbegin(); it != n->startOverride.cend(); ++it)
                counters[std::size_t(std::clamp(it.key(), 0, 8))] = it.value() - 1;
        }
        counters[std::size_t(ilvl)] += 1;
        for (int i = ilvl + 1; i < 9; ++i) {
            const Level* li = a_numbering.level(numId, i);
            counters[std::size_t(i)] = (li != nullptr ? li->start : 1) - 1;
        }
        if (l.format == QLatin1String("bullet")) {
            const QString t = l.text;
            RunProps lr;
            applyRun(lr, l.rPr, a_theme);
            if (t.isEmpty()) return QString();
            const char16_t c = t.at(0).unicode();
            if (c >= 0xF000 || lr.font.value_or(QString()).contains(QLatin1String("Symbol")) || lr.font.value_or(QString()).contains(QLatin1String("Wingdings")))
                return symbolChar(c, lr.font.value_or(QString()));
            return t;
        }
        QString out = l.text;
        for (int i = 8; i >= 0; --i) {
            const QString mark = QStringLiteral("%%1").arg(i + 1);
            if (!out.contains(mark)) continue;
            const Level* li = a_numbering.level(numId, i);
            out.replace(mark, formatted(std::max(counters[std::size_t(i)], li != nullptr ? li->start : 1), li != nullptr ? li->format : l.format));
        }
        return out;
    }

    void paragraph(const Node* p, int tableDepth)
    {
        if (++a_paragraphs > kMaxParagraphs) {
            a_full = true;
            return;
        }
        const Node* pPr = p->child(u"pPr");
        const ParaProps props = paraProps(pPr);
        const QString style = props.style.value_or(QString());
        // The paragraph mark's run: what an empty paragraph is as tall as.
        const RunProps markRun = runProps(style, pPr != nullptr ? pPr->child(u"rPr") : nullptr);
        const QTextCharFormat mark = charFormat(markRun);
        // A heading: its outline level, else its style's name.
        int level = props.outline && *props.outline < 9 ? *props.outline + 1 : 0;
        if (level == 0)
            for (const Style* s : a_styles.chain(style)) level = std::max(level, headingOfStyle(s));
        // Word adds a paragraph's space before to the one before's space
        // after (a QTextDocument takes the larger): the sum on top. Not
        // between paragraphs of one style that say so.
        qreal before = props.before.value_or(0), after = props.after.value_or(0);
        if (props.contextual.value_or(false) && style == a_prevStyle) before = 0;
        const qreal prevAfter = a_prevContextual && style == a_prevStyle ? 0 : a_prevAfter;
        QTextBlockFormat bf = blockFormat(props, level > 0, level);
        bf.setTopMargin((before + prevAfter) * a_unit);
        bf.setBottomMargin(0);
        if (a_breakPending) {
            bf.setPageBreakPolicy(QTextFormat::PageBreak_AlwaysBefore);
            a_breakPending = false;
        }
        a_blockFormat = bf;
        a_blockFormat.setTopMargin(0);
        a_blockFormat.setPageBreakPolicy(QTextFormat::PageBreak_Auto);
        a_blockFormat.setHeadingLevel(0);
        startBlock(bf, mark);
        a_prevAfter = after;
        a_prevStyle = style;
        a_prevContextual = props.contextual.value_or(false);
        // A list's label, then a tab (or a space) to its text.
        const int numId = props.numId.value_or(0);
        if (numId > 0)
            if (const Level* l = a_numbering.level(numId, props.ilvl.value_or(0))) {
                RunProps lr = markRun;
                lr.underline.reset();
                applyRun(lr, l->rPr, a_theme);
                QString label = listLabel(numId, props.ilvl.value_or(0), *l);
                if (!label.isEmpty()) {
                    label += l->suffix == QLatin1String("space") ? QStringLiteral(" ") : l->suffix == QLatin1String("nothing") ? QString()
                                                                                                                       : QStringLiteral("\t");
                    if (l->format == QLatin1String("bullet")) lr.font.reset();   // (the bullet as it is, in the text's font)
                    insert(label, charFormat(lr));
                }
            }
        // A footnote's own number first.
        if (a_noteNumber > 0) {
            RunProps r = markRun;
            r.vertAlign = 1;
            insert((a_noteRoman ? roman(a_noteNumber, false) : QString::number(a_noteNumber)) + QLatin1Char(' '), charFormat(r));
            a_noteNumber = 0;
        }
        a_fields.clear();
        a_boxes.clear();
        inlines(p, style, 0);
        // Text boxes in it, after it, as paragraphs.
        const QList<const Node*> boxes = a_boxes;
        a_boxes.clear();
        if (!boxes.isEmpty() && a_boxDepth < kMaxBoxDepth) {
            ++a_boxDepth;
            for (const Node* box : boxes) blocks(kidsOf(box), tableDepth);
            --a_boxDepth;
        }
    }

    /// Equation \a m (an m:oMath): typeset as TeX typesets it, \a display
    /// on a line of its own. Past the equations typeset in a document, or
    /// too long, its text in italics.
    void equation(const Node* m, const QString& style, bool display)
    {
        // Its size and colour: its first run's (or its controls'), else the
        // paragraph's.
        const Node* rPr = nullptr;
        if (const Node* ctrl = m->descendant(u"ctrlPr")) rPr = ctrl->child(u"rPr");
        if (rPr == nullptr)
            if (const Node* r = m->descendant(u"r"))
                for (const Node* p : r->children(u"rPr")) rPr = p;
        RunProps r = runProps(style, rPr);
        r.vertAlign.reset();
        OmmlTex omml(display);
        const QString tex = withoutEndSpaces(omml.of(m));
        if (tex.isEmpty()) return;
        if (omml.tooLong() || a_equations >= kMaxEquations) {
            const QString why = omml.tooLong() ? QObject::tr("equations too long to typeset (shown as their text)")
                                               : QObject::tr("equations past %1 (shown as their text)").arg(kMaxEquations);
            if (!a_d.notShown.contains(why)) a_d.notShown << why;
            r.italic = true;
            insert(m->allText(), charFormat(r));
            return;
        }
        ++a_equations;
        QTextCharFormat f = charFormat(r);
        f.setFontUnderline(false);
        f.setFontStrikeOut(false);
        // Typeset in the layout's units: its pixels as the text's.
        QFont font = fontOf(r);
        font.setBold(false);
        font.setItalic(false);
        font.setPixelSize(std::max(1, qRound(font.pointSizeF() * a_unit)));
        const qucs_s::math::Typeset whole = qucs_s::math::measure(tex, font, display);
        if (!whole.ok && !a_saidMath) {
            a_saidMath = true;
            a_d.notShown << QObject::tr("equations not read whole (drawn as far as they were)");
        }
        // Wider than the text: broken before its operators, as Word breaks
        // it, into pieces (objects side by side: a line breaks between
        // them). The first piece gives the whole equation's text, the
        // others none.
        // (The line's: the page's text or its table cell's, less the
        // paragraph's indents.)
        const QTextBlockFormat line = a_cursor.blockFormat();
        const qreal room = (a_cellWidth > 0 ? a_cellWidth : textWidth) * a_unit - line.leftMargin() - line.rightMargin() - std::max(0.0, line.textIndent());
        const QStringList pieces = whole.width > room ? equationPieces(tex) : QStringList{tex};
        for (qsizetype i = 0; i < pieces.size(); ++i) {
            const QString piece = i == 0 ? pieces.at(i) : QStringLiteral("{}") + pieces.at(i);   // (an operator first spaced as within)
            const qucs_s::math::Typeset size = pieces.size() == 1 ? whole : qucs_s::math::measure(piece, font, display);
            if (size.width > room && !a_saidWide) {
                a_saidWide = true;
                a_d.notShown << QObject::tr("equations wider than their line, with nowhere to break them (cut at the page's edge)");
            }
            // On the line's baseline: AlignBaseline gives an object its
            // format's font's descent below the baseline (QFontMetricsF's,
            // a fraction of a unit as Qt lays it out), the rest above, its
            // picture drawn from its top. Room below makes up the
            // equation's own descent to that; a font large enough holds a
            // deeper one. (AlignMiddle centres an object in its line,
            // wherever the line's baseline is.)
            QTextCharFormat place = f;
            qreal below = QFontMetricsF(place.font()).descent();
            for (int grow = 0; below < size.descent && grow < 64; ++grow) {
                place.setFontPointSize(place.fontPointSize() * std::max(1.05, size.descent / std::max(0.5, below)));
                below = QFontMetricsF(place.font()).descent();
            }
            const qreal bottom = std::max(0.0, below - size.descent);
            f.setFontPointSize(place.fontPointSize());
            f.setObjectType(kEquationObject);
            f.setVerticalAlignment(QTextCharFormat::AlignBaseline);
            f.setProperty(kEquationTex, piece);
            f.setProperty(kEquationShown, i > 0 ? QString() : display ? QStringLiteral("$$") + tex + QStringLiteral("$$") : QLatin1Char('$') + tex + QLatin1Char('$'));
            f.setProperty(kEquationDisplay, display);
            f.setProperty(kEquationFont, font);
            f.setProperty(kEquationColour, r.color.value_or(QColor(0, 0, 0)));
            f.setProperty(kEquationSize, QSizeF(size.width, size.ascent + size.descent + bottom));
            insert(QString(QChar::ObjectReplacementCharacter), f);
        }
    }

    /// \a tex without the spaces at its ends (a run's, written "\ "):
    /// trimmed, "x\ " ended in a lone backslash, the dollar after it
    /// escaped.
    static QString withoutEndSpaces(QString tex)
    {
        for (;;) {
            if (tex.startsWith(QLatin1String("\\ "))) tex.remove(0, 2);
            else if (!tex.isEmpty() && tex.front().isSpace()) tex.remove(0, 1);
            else break;
        }
        for (;;) {
            if (tex.endsWith(QLatin1String("\\ ")) && !tex.endsWith(QLatin1String("\\\\ "))) tex.chop(2);
            else if (!tex.isEmpty() && tex.back().isSpace() && !tex.endsWith(QLatin1String("\\ "))) tex.chop(1);
            else break;
        }
        return tex;
    }

    /// The runs and what holds them (links, insertions, fields, content
    /// controls) of \a n.
    void inlines(const Node* n, const QString& style, int depth)
    {
        if (depth > 64) return;
        for (const auto& k : n->kids) {
            if (a_full) return;
            const QString& name = k->name;
            if (name == QLatin1String("r")) run(k.get(), style);
            else if (name == QLatin1String("hyperlink") || name == QLatin1String("ins") || name == QLatin1String("moveTo")
                     || name == QLatin1String("smartTag") || name == QLatin1String("customXml") || name == QLatin1String("bdo")
                     || name == QLatin1String("dir")) {
                inlines(k.get(), style, depth + 1);
            } else if (name == QLatin1String("sdt")) {
                if (const Node* content = k->child(u"sdtContent")) inlines(content, style, depth + 1);
            } else if (name == QLatin1String("fldSimple")) {
                const QString instr = k->attr(u"instr").trimmed();
                if (inHeaderFooter && fieldMark(instr) != 0) {
                    sawFields = true;
                    insertField(fieldMark(instr), charFormat(runProps(style, firstRunProps(k.get()))));
                } else {
                    inlines(k.get(), style, depth + 1);
                }
            } else if (name == QLatin1String("oMath")) {
                equation(k.get(), style, false);
            } else if (name == QLatin1String("oMathPara")) {
                // Equations on a line of their own each, centred (or as
                // the paragraph's equations' properties say).
                QString jc = QStringLiteral("centerGroup");
                if (const Node* pr = k->child(u"oMathParaPr"))
                    if (const Node* j = pr->child(u"jc")) jc = j->attr(u"val", jc);
                QTextBlockFormat bf = a_cursor.blockFormat();
                bf.setAlignment(jc == QLatin1String("left") ? Qt::AlignLeft : jc == QLatin1String("right") ? Qt::AlignRight : Qt::AlignHCenter);
                a_cursor.setBlockFormat(bf);
                bool first = true;
                for (const Node* m : k->children(u"oMath")) {
                    if (!first) insert(QString(QChar::LineSeparator), charFormat(runProps(style, nullptr)));
                    first = false;
                    equation(m, style, true);
                }
            } else if (name == QLatin1String("pPr") || name == QLatin1String("del") || name == QLatin1String("moveFrom")
                       || name == QLatin1String("bookmarkStart") || name == QLatin1String("bookmarkEnd") || name == QLatin1String("proofErr")
                       || name.startsWith(QLatin1String("commentRange")) || name.startsWith(QLatin1String("perm"))) {
                // (Nothing shown.)
            } else {
                const QString text = k->allText();
                if (!text.trimmed().isEmpty()) insert(text.trimmed(), charFormat(runProps(style, nullptr)));
            }
        }
    }

    static const Node* firstRunProps(const Node* n)
    {
        const Node* r = n->descendant(u"r");
        return r != nullptr ? r->child(u"rPr") : nullptr;
    }

    /// The character standing for a field of a page's number or the count
    /// of pages, by its instruction; else none.
    static char16_t fieldMark(const QString& instr)
    {
        const QString word = instr.trimmed().section(QLatin1Char(' '), 0, 0).toUpper();
        if (word == QLatin1String("PAGE")) return kPageField;
        if (word == QLatin1String("NUMPAGES") || word == QLatin1String("SECTIONPAGES")) return kPagesField;
        return 0;
    }

    /// The character standing for the field \a mark, in \a f.
    void insertField(char16_t mark, QTextCharFormat f)
    {
        f.setProperty(kFieldProperty, int(mark));
        insert(QString(QChar(mark)), f);
    }

    void run(const Node* r, const QString& style)
    {
        const Node* rPr = r->child(u"rPr");
        const RunProps props = runProps(style, rPr);
        const bool hidden = props.hidden.value_or(false);
        const QTextCharFormat f = charFormat(props);
        for (const auto& k : r->kids) {
            if (a_full) return;
            const QString& name = k->name;
            // Complex fields: their instruction left out, their result shown
            // (a page's number in a header or a footer: its own, when it is
            // drawn).
            if (name == QLatin1String("fldChar")) {
                const QString type = k->attr(u"fldCharType");
                if (type == QLatin1String("begin")) a_fields.push_back({QString(), false, false});
                else if (type == QLatin1String("separate") && !a_fields.empty()) {
                    a_fields.back().result = true;
                    const char16_t m = fieldMark(a_fields.back().instr);
                    if (inHeaderFooter && m != 0) {
                        sawFields = true;
                        a_fields.back().replaced = true;
                        insertField(m, f);
                    }
                } else if (type == QLatin1String("end") && !a_fields.empty()) {
                    const Field done = a_fields.back();
                    a_fields.pop_back();
                    // (One without a result: a page's number all the same.)
                    const char16_t m = fieldMark(done.instr);
                    if (!done.result && inHeaderFooter && m != 0) {
                        sawFields = true;
                        insertField(m, f);
                    }
                }
                continue;
            }
            if (name == QLatin1String("instrText")) {
                if (!a_fields.empty()) a_fields.back().instr += k->text;
                continue;
            }
            const bool inInstruction = !a_fields.empty() && (!a_fields.back().result || a_fields.back().replaced);
            if (inInstruction || hidden) continue;
            if (name == QLatin1String("t")) insert(k->text, f);
            else if (name == QLatin1String("tab") || name == QLatin1String("ptab")) insert(QStringLiteral("\t"), f);
            else if (name == QLatin1String("br")) {
                const QString type = k->attr(u"type");
                if (type == QLatin1String("page")) {
                    // The rest of the paragraph on the next page.
                    QTextBlockFormat bf = a_blockFormat;
                    bf.setPageBreakPolicy(QTextFormat::PageBreak_AlwaysBefore);
                    a_cursor.insertBlock(bf, a_cursor.blockCharFormat());
                } else if (type == QLatin1String("column")) {
                    insert(QString(QChar::LineSeparator), f);
                } else {
                    insert(QString(QChar::LineSeparator), f);
                }
            } else if (name == QLatin1String("cr")) insert(QString(QChar::LineSeparator), f);
            else if (name == QLatin1String("noBreakHyphen")) insert(QStringLiteral("‑"), f);
            else if (name == QLatin1String("softHyphen")) insert(QStringLiteral("­"), f);
            else if (name == QLatin1String("sym")) {
                const char16_t c = char16_t(k->attr(u"char").toUInt(nullptr, 16) & 0xffff);
                if (c != 0) insert(symbolChar(c, k->attr(u"font")), f);
            } else if (name == QLatin1String("drawing")) drawing(k.get(), f);
            else if (name == QLatin1String("pict") || name == QLatin1String("object")) vml(k.get(), f);
            else if (name == QLatin1String("footnoteReference") || name == QLatin1String("endnoteReference")) {
                const bool foot = name == QLatin1String("footnoteReference");
                QList<Note>& list = foot ? footnotes : endnotes;
                const Node* note = noteNode(foot, k->attr(u"id"));
                // A note referred to again keeps its first number, and is
                // put after the body once.
                int number = int(list.size()) + 1;
                if (note != nullptr) {
                    if (const auto was = a_noteNumbers.constFind(note); was != a_noteNumbers.cend()) number = *was;
                    else {
                        a_noteNumbers.insert(note, number);
                        list << Note{number, note};
                    }
                }
                QTextCharFormat sup = f;
                sup.setVerticalAlignment(QTextCharFormat::AlignSuperScript);
                insert(foot ? QString::number(number) : roman(number, false), sup);
            } else if (name == QLatin1String("footnoteRef") || name == QLatin1String("endnoteRef") || name == QLatin1String("rPr")
                       || name == QLatin1String("lastRenderedPageBreak") || name == QLatin1String("delText")
                       || name == QLatin1String("annotationRef") || name == QLatin1String("commentReference")
                       || name == QLatin1String("separator") || name == QLatin1String("continuationSeparator")) {
                // (Nothing shown: a note's own number is put before it.)
            } else {
                const QString text = k->allText();
                if (!text.isEmpty()) insert(text, f);
            }
        }
    }

public:
    QHash<QString, const Node*> footnoteNodes, endnoteNodes;

private:
    const Node* noteNode(bool foot, const QString& id) const { return (foot ? footnoteNodes : endnoteNodes).value(id); }

    /// A picture put in at the cursor, \a size points: \a part's, decoded
    /// as large as it is drawn (else a grey box saying what it is).
    void picture(const QString& relId, QSizeF size, const QString& description, const QTextCharFormat& f)
    {
        if (!(size.width() > 0) || !(size.height() > 0)) size = QSizeF(72, 72);
        // No wider than the text, no taller than the page's text.
        const qreal fit = std::min({1.0, textWidth / size.width(), textHeight / size.height()});
        size *= fit;
        size = QSizeF(std::max(1.0, size.width()), std::max(1.0, size.height()));
        const auto rel = a_pkg.rel(part, relId);
        QImage image;
        QString why;
        if (!rel || rel->external) why = QObject::tr("a linked picture");
        else image = decode(rel->target, size, &why);
        if (image.isNull()) {
            if (!why.isEmpty() && !a_d.notShown.contains(why)) a_d.notShown << why;
            image = placeholder(size, description);
        }
        const QString name = QStringLiteral("docx-picture-%1").arg(++a_pictures);
        a_cursor.document()->addResource(QTextDocument::ImageResource, QUrl(name), image);
        QTextImageFormat img;
        img.merge(f);
        img.setName(name);
        img.setWidth(size.width() * a_unit);
        img.setHeight(size.height() * a_unit);
        img.setProperty(kPictureNameProperty, description);
        if (a_full) return;
        a_chars += 1;
        a_cursor.insertImage(img);
    }

    QImage decode(const QString& target, QSizeF size, QString* why)
    {
        const QByteArray bytes = a_pkg.bytes(target);
        if (bytes.isEmpty()) {
            *why = QObject::tr("a picture missing from the file");
            return QImage();
        }
        const QString suffix = QFileInfo(target).suffix().toLower();
        if (suffix == QLatin1String("emf") || suffix == QLatin1String("wmf") || suffix == QLatin1String("emz") || suffix == QLatin1String("wmz")) {
            *why = QObject::tr("pictures in EMF or WMF (boxes in their place)");
            return QImage();
        }
        // Wanted: four pixels a point of it as laid out, no more than it has.
        const QSize want = (size * 4).toSize().boundedTo(QSize(kMaxPictureSide, kMaxPictureSide)).expandedTo(QSize(1, 1));
        const QString key = QStringLiteral("%1@%2x%3").arg(target).arg(want.width()).arg(want.height());
        if (const auto it = a_decoded.constFind(key); it != a_decoded.cend()) return *it;
        QBuffer buffer;
        buffer.setData(bytes);
        buffer.open(QIODevice::ReadOnly);
        QImageReader reader(&buffer);
        reader.setAutoTransform(true);
        const QSize full = reader.size();
        if (!full.isValid() || full.isEmpty()) {
            *why = QObject::tr("pictures of a kind not read (boxes in their place)");
            return QImage();
        }
        if (qint64(full.width()) * full.height() > kMaxPicturePixels) {
            *why = QObject::tr("pictures of more than %1 million pixels (boxes in their place)").arg(kMaxPicturePixels / 1000000);
            return QImage();
        }
        if (full.width() > want.width() || full.height() > want.height()) reader.setScaledSize(full.scaled(want, Qt::KeepAspectRatio).expandedTo(QSize(1, 1)));
        QImage image = reader.read();
        if (image.isNull()) {
            *why = QObject::tr("pictures that could not be read (boxes in their place)");
            return QImage();
        }
        if (a_pictureBytes + image.sizeInBytes() > kPictureBudget) {
            *why = QObject::tr("pictures past %1 MB of them (boxes in their place)").arg(kPictureBudget / (1024 * 1024));
            return QImage();
        }
        a_pictureBytes += image.sizeInBytes();
        a_decoded.insert(key, image);
        return image;
    }

    static QImage placeholder(QSizeF size, const QString& description)
    {
        const QSize px = (size * 2).toSize().boundedTo(QSize(1200, 1200)).expandedTo(QSize(8, 8));
        QImage image(px, QImage::Format_ARGB32_Premultiplied);
        image.fill(QColor(236, 236, 236));
        QPainter p(&image);
        p.setPen(QColor(160, 160, 160));
        p.drawRect(image.rect().adjusted(0, 0, -1, -1));
        if (!description.isEmpty() && px.height() >= 16) {
            p.setPen(QColor(110, 110, 110));
            QFont font;
            font.setPixelSize(std::clamp(px.height() / 8, 8, 18));
            p.setFont(font);
            p.drawText(image.rect().adjusted(4, 4, -4, -4), Qt::AlignCenter | Qt::TextWordWrap, description);
        }
        return image;
    }

    /// A DrawingML object: a picture; a chart (a box); a shape with text
    /// (its text after the paragraph).
    void drawing(const Node* n, const QTextCharFormat& f)
    {
        const Node* holder = n->child(u"inline");
        const bool anchored = holder == nullptr;
        if (holder == nullptr) holder = n->child(u"anchor");
        if (holder == nullptr) return;
        QSizeF size;
        if (const Node* extent = holder->child(u"extent"))
            size = QSizeF(extent->num(u"cx", 0, 0, 1e12) / kEmuPerPoint, extent->num(u"cy", 0, 0, 1e12) / kEmuPerPoint);
        QString description;
        if (const Node* doc = holder->child(u"docPr")) description = doc->attr(u"descr").isEmpty() ? doc->attr(u"name") : doc->attr(u"descr");
        const Node* data = holder->descendant(u"graphicData");
        const QString uri = data != nullptr ? data->attr(u"uri") : QString();
        if (anchored && !a_saidAnchored) {
            a_saidAnchored = true;
            a_d.notShown << QObject::tr("pictures and shapes placed on the page, shown where they are anchored in the text");
        }
        if (uri.contains(QLatin1String("/chart"))) {
            if (!a_saidChart) {
                a_saidChart = true;
                a_d.notShown << QObject::tr("charts (boxes in their place)");
            }
            picture(QString(), size, description.isEmpty() ? QObject::tr("Chart") : description, f);
            return;
        }
        if (uri.contains(QLatin1String("/diagram"))) {
            if (!a_saidDiagram) {
                a_saidDiagram = true;
                a_d.notShown << QObject::tr("SmartArt diagrams (boxes in their place)");
            }
            picture(QString(), size, description.isEmpty() ? QObject::tr("Diagram") : description, f);
            return;
        }
        if (const Node* blip = holder->descendant(u"blip")) {
            picture(blip->rel(u"embed").isEmpty() ? blip->rel(u"link") : blip->rel(u"embed"), size, description, f);
            return;
        }
        // A shape or a group: its text boxes' paragraphs after this one.
        collectBoxes(holder, 0);
    }

    void collectBoxes(const Node* n, int depth)
    {
        if (depth > 64) return;
        for (const auto& k : n->kids) {
            if (k->name == QLatin1String("txbxContent")) {
                a_boxes << k.get();
                if (!a_saidBoxes) {
                    a_saidBoxes = true;
                    a_d.notShown << QObject::tr("text boxes, their text shown after the paragraph they are anchored in");
                }
            } else {
                collectBoxes(k.get(), depth + 1);
            }
        }
    }

    /// A VML picture (w:pict, w:object): its imagedata's picture, at the
    /// size its style says; its text boxes after the paragraph.
    void vml(const Node* n, const QTextCharFormat& f)
    {
        if (const Node* data = n->descendant(u"imagedata")) {
            QSizeF size(72, 72);
            if (const Node* shape = n->descendant(u"shape")) size = vmlSize(shape->attr(u"style"), size);
            if (n->name == QLatin1String("object") && n->has(u"dxaOrig"))
                size = QSizeF(n->num(u"dxaOrig", 1440, 1, 1e7) / 20.0, n->num(u"dyaOrig", 1440, 1, 1e7) / 20.0);
            picture(data->rel(u"id").isEmpty() ? data->rel(u"pict") : data->rel(u"id"), size, data->attr(u"title"), f);
            return;
        }
        collectBoxes(n, 0);
    }

    static QSizeF vmlSize(const QString& style, QSizeF fallback)
    {
        qreal w = -1, h = -1;
        for (const QString& item : style.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
            const QString key = item.section(QLatin1Char(':'), 0, 0).trimmed().toLower();
            const QString value = item.section(QLatin1Char(':'), 1).trimmed().toLower();
            static const QRegularExpression length(QStringLiteral("^([-0-9.]+)\\s*(pt|in|cm|mm|px|pc)?$"));
            const QRegularExpressionMatch m = length.match(value);
            if (!m.hasMatch()) continue;
            qreal v = number(m.captured(1));
            const QString u = m.captured(2);
            if (u == QLatin1String("in")) v *= 72;
            else if (u == QLatin1String("cm")) v *= 72 / 2.54;
            else if (u == QLatin1String("mm")) v *= 72 / 25.4;
            else if (u == QLatin1String("px")) v *= 0.75;
            else if (u == QLatin1String("pc")) v *= 12;
            if (key == QLatin1String("width")) w = v;
            else if (key == QLatin1String("height")) h = v;
        }
        return w > 0 && h > 0 ? QSizeF(w, h) : fallback;
    }

    // -----------------------------------------------------------------------
    // Tables.

    struct CellSpec {
        const Node* node = nullptr;
        int column = 0, span = 1, rows = 1;
        bool continued = false;   // a vertical merge's cell below its first
    };

    void table(const Node* tbl, int tableDepth)
    {
        // Too deep, or too many: its cells' paragraphs one after the
        // other.
        const auto asParagraphs = [&] {
            for (const Node* tr : rowsOf(tbl))
                for (const Node* tc : cellsOf(tr)) blocks(kidsOf(tc), tableDepth);
        };
        if (tableDepth >= kMaxTableDepth) return asParagraphs();
        if (a_tables >= kMaxTables) {
            if (!a_saidTables) {
                a_saidTables = true;
                a_d.notShown << QObject::tr("tables past %1 (their text as paragraphs)").arg(kMaxTables);
            }
            return asParagraphs();
        }
        const Node* tblPr = tbl->child(u"tblPr");
        QString styleId = a_styles.defaultTable;
        if (tblPr != nullptr)
            if (const Node* s = tblPr->child(u"tblStyle")) styleId = s->attr(u"val");
        // The grid's columns, points.
        QList<qreal> grid;
        if (const Node* g = tbl->child(u"tblGrid"))
            for (const Node* c : g->children(u"gridCol")) grid << c->num(u"w", 0, 0, 31680) / 20.0;
        // Its rows' cells, where each starts in the grid: as many rows as
        // the grid's cells allow (rows times columns, the empty rows' too),
        // the rest read after the table as paragraphs.
        QList<QList<CellSpec>> rows;
        int columns = int(grid.size());
        const QList<const Node*> allRows = rowsOf(tbl);
        qsizetype taken = 0;
        for (; taken < allRows.size(); ++taken) {
            const Node* tr = allRows.at(taken);
            QList<CellSpec> row;
            int at = 0;
            if (const Node* trPr = tr->child(u"trPr"))
                if (const Node* before = trPr->child(u"gridBefore")) at = int(before->num(u"val", 0, 0, kMaxColumns));
            for (const Node* tc : cellsOf(tr)) {
                CellSpec c;
                c.node = tc;
                c.column = at;
                if (const Node* tcPr = tc->child(u"tcPr")) {
                    if (const Node* span = tcPr->child(u"gridSpan")) c.span = int(span->num(u"val", 1, 1, kMaxColumns));
                    if (const Node* v = tcPr->child(u"vMerge")) c.continued = v->attr(u"val", QStringLiteral("continue")) != QLatin1String("restart");
                }
                at += c.span;
                if (at > kMaxColumns) break;
                row << c;
            }
            const qint64 cells = qint64(rows.size() + 1) * std::clamp(std::max(columns, at), 1, kMaxColumns);
            if (cells > kMaxCellsInTable && !rows.isEmpty()) {
                if (!a_saidBigTable) {
                    a_saidBigTable = true;
                    a_d.notShown << QObject::tr("the rows of a table past %1 cells (their text as paragraphs)").arg(kMaxCellsInTable);
                }
                break;
            }
            columns = std::max(columns, at);
            rows << row;
        }
        columns = std::clamp(columns, 1, kMaxColumns);
        if (rows.isEmpty()) return;
        if (a_cells + qint64(rows.size()) * columns > kMaxCellsInAll) {
            if (!a_saidCells) {
                a_saidCells = true;
                a_d.notShown << QObject::tr("tables past %1 cells in all (their text as paragraphs)").arg(kMaxCellsInAll);
            }
            return asParagraphs();
        }
        a_cells += qint64(rows.size()) * columns;
        // A continuing cell with no cell above it to continue stands on
        // its own.
        for (int r = 0; r < rows.size(); ++r)
            for (CellSpec& c : rows[r]) {
                if (!c.continued) continue;
                bool above = false;
                if (r > 0)
                    for (const CellSpec& a : rows.at(r - 1))
                        if (a.column == c.column) above = true;
                if (!above) c.continued = false;
            }
        // Vertical merges: the first cell spans the ones continuing it.
        for (int r = 0; r < rows.size(); ++r)
            for (CellSpec& c : rows[r]) {
                if (c.continued) continue;
                for (int below = r + 1; below < rows.size(); ++below) {
                    bool continues = false;
                    for (const CellSpec& b : rows.at(below))
                        if (b.column == c.column && b.continued) continues = true;
                    if (!continues) break;
                    ++c.rows;
                }
            }
        // Columns the grid gives no width (or a table with no grid): a cell
        // of one column's own width (tcW: in twentieths of a point, or a
        // percent of the table's own width, in fiftieths or as "50%"; a
        // row's percents past 100 in all scaled to 100). The table's width
        // (tblW: the same kinds, a percent of the width it stands in; with
        // no type, points, as a cell's), or that width.
        while (grid.size() < columns) grid << 0;
        const auto percentOf = [](const Node* w) {
            const QString value = w->attr(u"w").trimmed();
            bool ok = false;
            const qreal percent = value.endsWith(QLatin1Char('%')) ? value.chopped(1).trimmed().toDouble(&ok) : value.toDouble(&ok) / 50;
            return ok && percent > 0 && percent <= 100 ? percent : 0.0;
        };
        const qreal standsIn = a_cellWidth > 0 ? a_cellWidth : textWidth;
        qreal tableWidth = standsIn;
        if (const Node* w = tblPr != nullptr ? tblPr->child(u"tblW") : nullptr) {
            const QString type = w->attr(u"type");
            if ((type.isEmpty() || type == QLatin1String("dxa")) && w->num(u"w", 0, 0, 31680) > 0) tableWidth = w->num(u"w", 0, 0, 31680) / 20.0;
            else if (type == QLatin1String("pct") && percentOf(w) > 0) tableWidth = standsIn * percentOf(w) / 100;
        }
        for (const QList<CellSpec>& row : rows) {
            QList<std::pair<int, qreal>> percents;   // (column, percent)
            qreal inAll = 0;
            for (const CellSpec& c : row) {
                if (c.span != 1 || c.column >= columns || grid.at(c.column) > 0) continue;
                const Node* tcPr = c.node->child(u"tcPr");
                const Node* w = tcPr != nullptr ? tcPr->child(u"tcW") : nullptr;
                if (w == nullptr) continue;
                const QString type = w->attr(u"type");
                if (type.isEmpty() || type == QLatin1String("dxa")) grid[c.column] = w->num(u"w", 0, 0, 31680) / 20.0;
                else if (type == QLatin1String("pct") && percentOf(w) > 0) {
                    percents << std::make_pair(c.column, percentOf(w));
                    inAll += percentOf(w);
                }
            }
            for (const auto& [column, percent] : percents) grid[column] = tableWidth * percent / std::max(100.0, inAll);
        }
        // The table's format: its columns' widths, its borders, where it
        // stands.
        QTextTableFormat tf;
        tf.setCellSpacing(0);
        tf.setCellPadding(0);
        QList<QTextLength> widths;
        qreal total = 0;
        for (int c = 0; c < columns; ++c) total += c < grid.size() ? grid.at(c) : 0;
        const qreal scale = total > textWidth * 1.5 && total > 0 ? textWidth / total : 1;   // (a table far wider than the page: fitted)
        for (int c = 0; c < columns; ++c) {
            const qreal w = c < grid.size() ? grid.at(c) * scale : 0;
            widths << (w > 0 ? QTextLength(QTextLength::FixedLength, w * a_unit) : QTextLength(QTextLength::VariableLength, 0));
        }
        tf.setColumnWidthConstraints(widths);
        bool borders = false;
        qreal padLeft = 5.4, padRight = 5.4, padTop = 0, padBottom = 0;
        QString jc;
        qreal indent = 0;
        const auto readTblPr = [&](const Node* pr) {
            if (pr == nullptr) return;
            if (const Node* b = pr->child(u"tblBorders")) {
                borders = false;
                for (const auto& side : b->kids)
                    if (side->attr(u"val") != QLatin1String("nil") && side->attr(u"val") != QLatin1String("none") && !side->attr(u"val").isEmpty())
                        borders = true;
            }
            if (const Node* m = pr->child(u"tblCellMar")) {
                for (const auto& side : m->kids) {
                    const qreal v = side->num(u"w", 0, 0, 31680) / 20.0;
                    if (side->name == QLatin1String("left") || side->name == QLatin1String("start")) padLeft = v;
                    else if (side->name == QLatin1String("right") || side->name == QLatin1String("end")) padRight = v;
                    else if (side->name == QLatin1String("top")) padTop = v;
                    else if (side->name == QLatin1String("bottom")) padBottom = v;
                }
            }
            if (const Node* j = pr->child(u"jc")) jc = j->attr(u"val");
            if (const Node* ind = pr->child(u"tblInd")) indent = ind->num(u"w", 0, -31680, 31680) / 20.0;
        };
        for (const Style* s : a_styles.chain(styleId)) readTblPr(s->tblPr);
        readTblPr(tblPr);
        if (borders) {
            // (Collapsed borders lay out some four times slower: only
            // where there are lines.)
            tf.setBorderCollapse(true);
            tf.setBorder(0.5 * a_unit);
            tf.setBorderBrush(QColor(0, 0, 0));
            tf.setBorderStyle(QTextFrameFormat::BorderStyle_Solid);
        } else {
            tf.setBorder(0);
        }
        if (jc == QLatin1String("center")) tf.setAlignment(Qt::AlignHCenter);
        else if (jc == QLatin1String("right") || jc == QLatin1String("end")) tf.setAlignment(Qt::AlignRight);
        else tf.setLeftMargin(std::clamp(indent, 0.0, textWidth / 2) * a_unit);
        // The space after the paragraph before it, above it.
        tf.setTopMargin(a_prevAfter * a_unit);
        if (a_breakPending) {
            tf.setPageBreakPolicy(QTextFormat::PageBreak_AlwaysBefore);
            a_breakPending = false;
        }
        ++a_tables;
        QTextTable* table = a_cursor.insertTable(int(rows.size()), columns, tf);
        // Merged first, filled after.
        for (int r = 0; r < rows.size(); ++r)
            for (const CellSpec& c : rows.at(r))
                if (!c.continued && (c.span > 1 || c.rows > 1) && c.column < columns)
                    table->mergeCells(r, c.column, std::min(c.rows, int(rows.size()) - r), std::min(c.span, columns - c.column));
        const Saved saved = save();
        const QString outerStyle = a_tableStyle;
        const qreal outerWidth = a_cellWidth;
        a_tableStyle = styleId;
        for (int r = 0; r < rows.size(); ++r)
            for (const CellSpec& c : rows.at(r)) {
                if (c.continued || c.column >= columns || a_full) continue;
                QTextTableCell cell = table->cellAt(r, c.column);
                if (!cell.isValid()) continue;
                a_cursor = cell.firstCursorPosition();
                a_first = true;
                a_prevAfter = 0;
                a_prevStyle.clear();
                a_prevContextual = false;
                a_breakPending = false;
                // Its margins: its own (tcMar), else the table's.
                qreal left = padLeft, right = padRight, top = padTop, bottom = padBottom;
                if (const Node* tcPr = c.node->child(u"tcPr"))
                    if (const Node* m = tcPr->child(u"tcMar"))
                        for (const auto& side : m->kids) {
                            const qreal v = side->num(u"w", 0, 0, 31680) / 20.0;
                            if (side->name == QLatin1String("left") || side->name == QLatin1String("start")) left = v;
                            else if (side->name == QLatin1String("right") || side->name == QLatin1String("end")) right = v;
                            else if (side->name == QLatin1String("top")) top = v;
                            else if (side->name == QLatin1String("bottom")) bottom = v;
                        }
                // Its width: its columns' (one not given: the table's
                // outside's), less its margins.
                qreal across = 0;
                for (int k = c.column; k < std::min(columns, c.column + c.span) && across >= 0; ++k)
                    across = k < grid.size() && grid.at(k) > 0 ? across + grid.at(k) * scale : -1;
                a_cellWidth = across > 0 ? std::max(1.0, across - left - right) : outerWidth;
                blocks(kidsOf(c.node), tableDepth + 1);
                // Its format after its text: its first paragraph's mark
                // is where a cell keeps it.
                cell = table->cellAt(r, c.column);
                QTextTableCellFormat cf = cell.format().toTableCellFormat();
                cf.setLeftPadding(left * a_unit);
                cf.setRightPadding(right * a_unit);
                cf.setTopPadding(top * a_unit);
                cf.setBottomPadding(bottom * a_unit);
                // (Collapsed, a table's lines inside are its cells'.)
                if (borders) {
                    cf.setBorder(0.5 * a_unit);
                    cf.setBorderBrush(QColor(0, 0, 0));
                    cf.setBorderStyle(QTextFrameFormat::BorderStyle_Solid);
                }
                if (const Node* tcPr = c.node->child(u"tcPr")) {
                    if (const Node* shd = tcPr->child(u"shd"); shd != nullptr && colorOf(shd, a_theme, u"fill").isValid())
                        cf.setBackground(colorOf(shd, a_theme, u"fill"));
                    if (const Node* v = tcPr->child(u"vAlign")) {
                        const QString va = v->attr(u"val");
                        if (va == QLatin1String("center")) cf.setVerticalAlignment(QTextCharFormat::AlignMiddle);
                        else if (va == QLatin1String("bottom")) cf.setVerticalAlignment(QTextCharFormat::AlignBottom);
                    }
                }
                cell.setFormat(cf);
            }
        a_tableStyle = outerStyle;
        a_cellWidth = outerWidth;
        restore(saved);
        // On after the table: the block that follows it.
        a_cursor.setPosition(table->lastPosition());
        a_cursor.movePosition(QTextCursor::NextBlock);
        a_first = true;
        a_prevAfter = 0;
        a_prevStyle.clear();
        a_prevContextual = false;
        for (qsizetype r = taken; r < allRows.size(); ++r)
            for (const Node* tc : cellsOf(allRows.at(r))) blocks(kidsOf(tc), tableDepth);
    }

    static QList<const Node*> rowsOf(const Node* tbl)
    {
        // (Rows in content controls and custom XML too.)
        QList<const Node*> out;
        for (const auto& k : tbl->kids) {
            if (k->name == QLatin1String("tr")) out << k.get();
            else if (k->name == QLatin1String("sdt") || k->name == QLatin1String("customXml")) {
                const Node* in = k->name == QLatin1String("sdt") ? k->child(u"sdtContent") : k.get();
                if (in != nullptr)
                    for (const Node* tr : in->children(u"tr")) out << tr;
            }
        }
        return out;
    }
    static QList<const Node*> cellsOf(const Node* tr)
    {
        QList<const Node*> out;
        for (const auto& k : tr->kids) {
            if (k->name == QLatin1String("tc")) out << k.get();
            else if (k->name == QLatin1String("sdt") || k->name == QLatin1String("customXml")) {
                const Node* in = k->name == QLatin1String("sdt") ? k->child(u"sdtContent") : k.get();
                if (in != nullptr)
                    for (const Node* tc : in->children(u"tc")) out << tc;
            }
        }
        return out;
    }

    struct Saved {
        QTextCursor cursor;
        bool first;
        qreal prevAfter;
        QString prevStyle;
        bool prevContextual;
        QTextBlockFormat blockFormat;
    };
    Saved save() const { return {a_cursor, a_first, a_prevAfter, a_prevStyle, a_prevContextual, a_blockFormat}; }
    void restore(const Saved& s)
    {
        a_cursor = s.cursor;
        a_first = s.first;
        a_prevAfter = s.prevAfter;
        a_prevStyle = s.prevStyle;
        a_prevContextual = s.prevContextual;
        a_blockFormat = s.blockFormat;
    }

    struct Field {
        QString instr;
        bool result = false;     // past its separator
        bool replaced = false;   // its result drawn as a page's number
    };

    const Package& a_pkg;
    const Styles& a_styles;
    Numbering& a_numbering;
    const Theme& a_theme;
    Data& a_d;
    qreal a_unit;
    QTextCursor a_cursor;
    QTextDocument* a_editing = nullptr;
    bool a_first = true;
    qreal a_prevAfter = 0;
    QString a_prevStyle;
    bool a_prevContextual = false;
    bool a_breakPending = false;
    QTextBlockFormat a_blockFormat;
    QString a_tableStyle;
    std::vector<Field> a_fields;
    QList<const Node*> a_boxes;
    int a_boxDepth = 0;
    int a_noteNumber = 0;
    bool a_noteRoman = false;
    int a_equations = 0;
    qreal a_cellWidth = -1;   // the table cell's text being read, its width (points; none: the page's)
    bool a_saidWide = false;
    QSet<int> a_seen;   // the lists whose counters are set
    qsizetype a_chars = 0;
    int a_paragraphs = 0;
    bool a_full = false;
    int a_pictures = 0;
    int a_tables = 0;
    qint64 a_cells = 0;   // the tables' grids' cells so far
    qint64 a_pictureBytes = 0;
    QHash<QString, QImage> a_decoded;
    mutable QHash<QString, ParaProps> a_styled;   // (paraProps()'s)
    QHash<const Node*, int> a_noteNumbers;        // each note's number
    bool a_saidMath = false, a_saidAnchored = false, a_saidChart = false, a_saidDiagram = false, a_saidBoxes = false, a_saidBigTable = false, a_saidTables = false, a_saidCells = false;
};

/// A section's properties, \a sectPr's, over \a was (the section before's
/// headers and footers carry on where it names none of its own).
Section readSection(const Node* sectPr, const Section& was)
{
    Section s;
    s.headers = was.headers;
    s.footers = was.footers;
    if (sectPr == nullptr) return s;
    if (const Node* size = sectPr->child(u"pgSz")) {
        s.page = QSizeF(size->num(u"w", 12240, 0, 1e7) / 20.0, size->num(u"h", 15840, 0, 1e7) / 20.0);
        if (size->attr(u"orient") == QLatin1String("landscape") && s.page.width() < s.page.height()) s.page.transpose();
    }
    s.page = QSizeF(std::clamp(s.page.width(), kMinPageSide, kMaxPageSide), std::clamp(s.page.height(), kMinPageSide, kMaxPageSide));
    if (const Node* m = sectPr->child(u"pgMar")) {
        const double lim = 1e7;
        s.top = std::abs(m->num(u"top", 1440, -lim, lim)) / 20.0;
        s.bottom = std::abs(m->num(u"bottom", 1440, -lim, lim)) / 20.0;
        s.left = m->num(u"left", 1440, 0, lim) / 20.0 + m->num(u"gutter", 0, 0, lim) / 20.0;
        s.right = m->num(u"right", 1440, 0, lim) / 20.0;
        s.header = m->num(u"header", 720, 0, lim) / 20.0;
        s.footer = m->num(u"footer", 720, 0, lim) / 20.0;
    }
    // Margins that leave the text no room: held to leave it some.
    const qreal w = s.page.width(), h = s.page.height();
    if (s.left + s.right > w - 18) {
        const qreal k = (w - 18) / std::max(1.0, s.left + s.right);
        s.left *= k;
        s.right *= k;
    }
    if (s.top + s.bottom > h - 18) {
        const qreal k = (h - 18) / std::max(1.0, s.top + s.bottom);
        s.top *= k;
        s.bottom *= k;
    }
    s.header = std::min(s.header, s.top);
    s.footer = std::min(s.footer, s.bottom);
    if (const Node* t = sectPr->child(u"titlePg")) s.titlePage = t->on();
    if (const Node* n = sectPr->child(u"pgNumType"); n != nullptr && n->has(u"start")) s.numberStart = int(n->num(u"start", 1, 0, 1e6));
    if (const Node* c = sectPr->child(u"cols")) s.columns = int(c->num(u"num", 1, 1, 45));
    return s;
}

int hfIndex(const QString& type)
{
    return type == QLatin1String("first") ? 1 : type == QLatin1String("even") ? 2 : 0;
}

} // namespace

// ---------------------------------------------------------------------------

QStringList equationPieces(const QString& tex)
{
    static const QString operators = QStringLiteral("=+-\u2212<>\u2264\u2265\u2260\u2248\u00B1\u2213\u00D7\u22C5\u2192\u2190\u21D2\u21D4\u2261\u221D");
    QStringList out;
    qsizetype from = 0;
    int depth = 0;
    bool afterOperator = true;   // (none at the start, none just after one)
    // Bars at the top level, single and double, so far: an even count, the
    // next one opens (|-x|, 2|-x|); an odd one, it closes.
    int bars[2] = {0, 0};
    const auto bar = [&](int kind) {
        if (depth == 0) afterOperator = bars[kind]++ % 2 == 0;
    };
    for (qsizetype i = 0; i < tex.size(); ++i) {
        const QChar c = tex.at(i);
        if (c == QLatin1Char('\\')) {
            qsizetype j = i + 1;
            while (j < tex.size() && tex.at(j).isLetter()) ++j;
            const QStringView name = QStringView(tex).mid(i + 1, j - i - 1);
            // The delimiter after \left or \right is the group's own (a
            // bar there neither counted nor read as one): after \left's,
            // a term begins; after \right's, one has ended.
            if (name == u"left" || name == u"right") {
                depth += name == u"left" ? 1 : -1;
                qsizetype k = j;
                while (k < tex.size() && tex.at(k).isSpace()) ++k;
                if (k < tex.size() && tex.at(k) == QLatin1Char('\\')) {
                    ++k;
                    if (k < tex.size() && tex.at(k).isLetter())
                        while (k < tex.size() && tex.at(k).isLetter()) ++k;
                    else ++k;
                } else if (k < tex.size()) {
                    k += tex.at(k).isHighSurrogate() && k + 1 < tex.size() && tex.at(k + 1).isLowSurrogate() ? 2 : 1;
                }
                afterOperator = name == u"left";
                i = k - 1;
                continue;
            }
            if (name == u"begin") ++depth;
            else if (name == u"end") --depth;
            // (After \{ or \lvert and its kin, as after an opening
            // bracket: a sign, not an operator. \| and \Vert are double
            // bars, \vert a single one.)
            static const QStringList named{QStringLiteral("lvert"), QStringLiteral("lVert"), QStringLiteral("langle"), QStringLiteral("lfloor"),
                                           QStringLiteral("lceil"), QStringLiteral("lbrack"), QStringLiteral("llbracket")};
            if (name.isEmpty() && j < tex.size() && tex.at(j) == QLatin1Char('|')) bar(1);
            else if (name.isEmpty()) afterOperator = j < tex.size() && tex.at(j) == QLatin1Char('{');
            else if (name == u"vert") bar(0);
            else if (name == u"Vert") bar(1);
            else afterOperator = named.contains(name);
            i = name.isEmpty() ? i + 1 : j - 1;   // (\{ and kin: the character after)
            continue;
        }
        if (c == QLatin1Char('{')) ++depth;
        else if (c == QLatin1Char('}')) --depth;
        else if (c == QLatin1Char('^') || c == QLatin1Char('_')) {
            afterOperator = true;   // (a script's sign is the script's)
            continue;
        }
        if (c.isSpace()) continue;
        // After an opening bracket (a run's ⟨, ⟦, ⌊ and ⌈ too) or a comma,
        // as TeX reads it: a sign, not an operator, and nowhere to break. A
        // bar where a term begins opens (|-x|); after a term, it closes.
        static const QString openings = QStringLiteral("([,;\u27E8\u2329\u27E6\u230A\u2308");
        if (openings.contains(c)) {
            afterOperator = true;
            continue;
        }
        if (c == QLatin1Char('|') || c == QChar(0x2016)) {
            bar(c == QChar(0x2016) ? 1 : 0);
            continue;
        }
        const bool op = operators.contains(c);
        if (op && depth == 0 && !afterOperator && i > from) {
            out << tex.mid(from, i - from);
            from = i;
        }
        afterOperator = op;
    }
    out << tex.mid(from);
    return out;
}

bool isWordFile(const QString& name)
{
    static const QStringList suffixes{QStringLiteral("docx"), QStringLiteral("docm"), QStringLiteral("dotx"), QStringLiteral("dotm")};
    return suffixes.contains(QFileInfo(name).suffix().toLower());
}

Document::Document() : d(std::make_unique<Data>()) {}
Document::~Document() = default;

std::shared_ptr<Document> Document::read(const QByteArray& bytes, QString* error)
{
    const auto fail = [error](const QString& why) {
        if (error != nullptr) *error = why;
        return std::shared_ptr<Document>();
    };
    if (bytes.isEmpty()) return fail(QObject::tr("the file is empty (one kept online, not downloaded?)"));
    QString zipError;
    const QList<zip::Entry> entries = zip::read(bytes, &zipError);
    if (entries.isEmpty()) return fail(zipError.isEmpty() ? QObject::tr("it is not a ZIP archive") : zipError);
    Package pkg;
    for (const zip::Entry& e : entries)
        if (!e.name.endsWith(QLatin1Char('/'))) pkg.parts.insert(e.name, e.data);
    QString main = QStringLiteral("word/document.xml");
    if (const auto r = pkg.relOfType(QString(), u"/officeDocument"); r && pkg.has(r->target)) main = r->target;
    const Node* document = pkg.xml(main);
    if (!pkg.tooDeep.isEmpty())
        return fail(QObject::tr("%1 nests its elements more than %2 deep (Word's own nest a few dozen)").arg(pkg.tooDeep.first()).arg(kMaxXmlDepth));
    if (document == nullptr || document->name != QLatin1String("document"))
        return fail(QObject::tr("it has no Word document in it (a presentation or a workbook?)"));
    const Node* body = document->child(u"body");

    std::shared_ptr<Document> out(new Document());
    Data& d = *out->d;
    d.unit = qt_defaultDpiY() / 72.0;
    if (pkg.cut.contains(main)) d.notShown << QObject::tr("the rest of the document, past its first %1 million elements").arg(kMaxElements / 1000000.0);

    // Its parts: the theme, the styles, the lists, the settings, the notes.
    const auto partOf = [&pkg, &main](QStringView kind) {
        const auto r = pkg.relOfType(main, kind);
        return r ? r->target : QString();
    };
    const Theme theme = readTheme(pkg.xml(partOf(u"/theme")));
    const Styles styles = readStyles(pkg.xml(partOf(u"/styles")));
    Numbering numbering = readNumbering(pkg.xml(partOf(u"/numbering")));
    qreal defaultTab = 36;
    if (const Node* settings = pkg.xml(partOf(u"/settings"))) {
        if (const Node* tab = settings->child(u"defaultTabStop")) defaultTab = std::clamp(tab->num(u"val", 720, 0, 31680) / 20.0, 6.0, 720.0);
        if (const Node* eo = settings->child(u"evenAndOddHeaders")) d.evenAndOdd = eo->on();
    }
    if (const Node* core = pkg.xml(QStringLiteral("docProps/core.xml")))
        if (const Node* t = core->child(u"title")) d.title = t->text.trimmed();

    Builder builder(pkg, styles, numbering, theme, d, d.unit);
    builder.defaultTab = defaultTab;
    for (const auto& [kind, nodes] : {std::make_pair(QStringView(u"/footnotes"), &builder.footnoteNodes), std::make_pair(QStringView(u"/endnotes"), &builder.endnoteNodes)})
        if (const Node* notes = pkg.xml(partOf(kind)))
            for (const auto& k : notes->kids) nodes->insert(k->attr(u"id"), k.get());

    // The body's elements by section: a paragraph whose properties hold a
    // section's ends it; the body's own last properties are the last's.
    struct Span {
        QList<const Node*> nodes;
        const Node* sectPr = nullptr;
    };
    QList<Span> spans{Span()};
    bool saidSections = false;
    if (body != nullptr)
        for (const auto& k : body->kids) {
            if (k->name == QLatin1String("sectPr")) {
                spans.last().sectPr = k.get();
                continue;
            }
            spans.last().nodes << k.get();
            const Node* pPr = k->name == QLatin1String("p") ? k->child(u"pPr") : nullptr;
            if (const Node* s = pPr != nullptr ? pPr->child(u"sectPr") : nullptr) {
                spans.last().sectPr = s;
                if (spans.size() < kMaxSections) spans << Span();
                else if (!saidSections) {
                    saidSections = true;
                    d.notShown << QObject::tr("sections past %1 (their text in the last)").arg(kMaxSections);
                }
            }
        }
    // (Nothing after the last break: no section of its own, its properties
    // the last one's.)
    if (spans.size() > 1 && spans.last().nodes.isEmpty()) {
        if (spans.last().sectPr != nullptr) spans[spans.size() - 2].sectPr = spans.last().sectPr;
        spans.removeLast();
    }

    Section was;
    bool saidColumns = false;
    // Each header and footer read once for each width it is laid out at:
    // sections by the thousand may all name the same few.
    QHash<QString, HeaderFooter> built;
    for (int i = 0; i < spans.size(); ++i) {
        const Span& span = spans.at(i);
        Section s = readSection(span.sectPr, was);
        // Its headers and footers, by their types.
        if (span.sectPr != nullptr) {
            for (const auto& [element, list] : {std::make_pair(QStringView(u"headerReference"), &s.headers), std::make_pair(QStringView(u"footerReference"), &s.footers)})
                for (const Node* ref : span.sectPr->children(element)) {
                    const auto rel = pkg.rel(main, ref->rel(u"id"));
                    if (!rel || !pkg.has(rel->target)) continue;
                    const Node* root = pkg.xml(rel->target);
                    if (root == nullptr) continue;
                    builder.textWidth = s.page.width() - s.left - s.right;
                    builder.textHeight = std::max(18.0, s.top);
                    const QString key = rel->target + QChar(0) + QString::number(builder.textWidth) + QChar(0) + QString::number(builder.textHeight);
                    if (const auto it = built.constFind(key); it != built.cend()) {
                        (*list)[std::size_t(hfIndex(ref->attr(u"type")))] = *it;
                        continue;
                    }
                    builder.part = rel->target;
                    builder.inHeaderFooter = true;
                    builder.sawFields = false;
                    HeaderFooter hf;
                    hf.doc = builder.newDocument();
                    hf.doc->setTextWidth(builder.textWidth * d.unit);
                    builder.start(hf.doc.get());
                    QList<const Node*> kids;
                    for (const auto& k : root->kids) kids << k.get();
                    builder.blocks(kids);
                    builder.finish();
                    hf.fields = builder.sawFields;
                    built.insert(key, hf);
                    (*list)[std::size_t(hfIndex(ref->attr(u"type")))] = hf;
                }
        }
        if (s.columns > 1 && !saidColumns) {
            saidColumns = true;
            d.notShown << QObject::tr("text in columns (laid out in one)");
        }
        // The body.
        builder.inHeaderFooter = false;
        builder.part = main;
        builder.textWidth = s.page.width() - s.left - s.right;
        builder.textHeight = s.page.height() - s.top - s.bottom;
        s.body = builder.newDocument();
        builder.start(s.body.get());
        builder.blocks(span.nodes);
        // The notes, after the last section's text.
        if (i == spans.size() - 1) {
            const bool any = !builder.footnotes.isEmpty() || !builder.endnotes.isEmpty();
            builder.notes(builder.footnotes, false);
            builder.notes(builder.endnotes, true);
            if (any) d.notShown << QObject::tr("footnotes and endnotes, shown at the end of the document");
        }
        builder.finish();
        was = s;
        d.sections << s;
        if (builder.full()) break;
    }
    if (builder.full())
        d.notShown << QObject::tr("the rest of the document, past %1 million characters or %2 paragraphs")
                          .arg(kMaxCharacters / 1000000.0)
                          .arg(kMaxParagraphs);

    // Laid out in pages, each section on its own.
    const qreal u = d.unit;
    for (Section& s : d.sections) {
        QTextDocument* doc = s.body.get();
        QTextFrameFormat ff = doc->rootFrame()->frameFormat();
        ff.setTopMargin(s.top * u);
        ff.setBottomMargin(s.bottom * u);
        ff.setLeftMargin(s.left * u);
        ff.setRightMargin(s.right * u);
        ff.setBorder(0);
        ff.setPadding(0);
        doc->rootFrame()->setFrameFormat(ff);
        doc->setPageSize(s.page * u);
        s.pages = std::max(1, doc->pageCount());
        s.firstPage = d.pages;
        for (int p = 0; p < s.pages; ++p) d.pageSection << int(&s - d.sections.data());
        d.pages += s.pages;
        d.largest = QSizeF(std::max(d.largest.width(), s.page.width()), std::max(d.largest.height(), s.page.height()));
    }
    // The pages' numbers, as headers and footers show them.
    int next = 1;
    for (Section& s : d.sections) {
        s.firstNumber = s.numberStart >= 0 ? s.numberStart : next;
        next = s.firstNumber + s.pages;
    }
    // Each page's text, line by line, and its headings.
    d.pageText.resize(d.pages);
    for (const Section& s : d.sections) {
        QTextDocument* doc = s.body.get();
        QAbstractTextDocumentLayout* layout = doc->documentLayout();
        const qreal pageHeight = s.page.height() * u;
        for (QTextBlock b = doc->begin(); b.isValid(); b = b.next()) {
            const QTextLayout* tl = b.layout();
            if (tl == nullptr || tl->lineCount() == 0) continue;
            const QPointF origin = layout->blockBoundingRect(b).topLeft();
            int firstPage = -1;
            for (int l = 0; l < tl->lineCount(); ++l) {
                const QTextLine line = tl->lineAt(l);
                const int local = std::clamp(int((origin.y() + line.y()) / pageHeight), 0, s.pages - 1);
                if (firstPage < 0) firstPage = local;
                QString& text = d.pageText[s.firstPage + local];
                text += shownText(b, line.textStart(), line.textLength()).replace(QChar::LineSeparator, QLatin1Char(' '));
                if (l == tl->lineCount() - 1) text += QLatin1Char('\n');
            }
            const int level = b.blockFormat().headingLevel();
            const QString shown = shownText(b, 0, b.length() - 1).trimmed();
            if (level > 0 && !shown.isEmpty())
                d.headings << Heading{level, QString(shown).replace(QChar::LineSeparator, QLatin1Char(' ')), s.firstPage + std::max(0, firstPage)};
        }
    }
    if (d.largest.isEmpty()) d.largest = QSizeF(612, 792);
    return out;
}

int Document::pageCount() const
{
    return d->pages;
}

QSizeF Document::pageSize(int index) const
{
    const Section* s = d->sectionOf(index, nullptr);
    return s != nullptr ? s->page : QSizeF();
}

QSizeF Document::largestPageSize() const
{
    return d->largest;
}

QString Document::title() const
{
    return d->title;
}

QString Document::pageText(int index) const
{
    return index >= 0 && index < d->pageText.size() ? d->pageText.at(index) : QString();
}

const QList<Heading>& Document::headings() const
{
    return d->headings;
}

const QStringList& Document::notShown() const
{
    return d->notShown;
}

QSize Document::pixels(int index, qreal scale) const
{
    const QSizeF s = pageSize(index) * scale;
    return QSize(std::max(1, int(std::ceil(s.width() - 1e-6))), std::max(1, int(std::ceil(s.height() - 1e-6))));
}

namespace {

/// A header's or a footer's document with \a number and \a count for its
/// fields (a copy; the document itself where it has none).
std::shared_ptr<QTextDocument> withFields(const HeaderFooter& hf, int number, int count)
{
    if (!hf.fields) return hf.doc;
    std::shared_ptr<QTextDocument> doc(hf.doc->clone());
    drawsEquations(doc.get());
    for (const auto& [mark, value] : {std::make_pair(kPageField, number), std::make_pair(kPagesField, count)}) {
        QTextCursor c(doc.get());
        while (true) {
            c = doc->find(QString(QChar(mark)), c);
            if (c.isNull()) break;
            // (The same character in the text itself: as it is.)
            if (c.charFormat().intProperty(kFieldProperty) != int(mark)) {
                c.clearSelection();
                continue;
            }
            c.insertText(QString::number(value));
        }
    }
    return doc;
}

void drawDocument(QPainter* p, QTextDocument* doc, const QRectF& clip)
{
    QAbstractTextDocumentLayout::PaintContext ctx;
    ctx.clip = clip;
    ctx.palette.setColor(QPalette::Text, Qt::black);
    p->save();
    p->setClipRect(clip, Qt::IntersectClip);
    doc->documentLayout()->draw(p, ctx);
    p->restore();
}

} // namespace

/// Page \a index drawn by \a p, its top left at the painter's origin, \a
/// scale pixels a point.
static void drawPage(const Document::Data& d, int index, QPainter* p, qreal scale)
{
    int local = 0;
    const Section* s = d.sectionOf(index, &local);
    if (s == nullptr) return;
    const qreal u = d.unit;
    p->save();
    p->setRenderHint(QPainter::Antialiasing);
    p->setRenderHint(QPainter::TextAntialiasing);
    p->setRenderHint(QPainter::SmoothPixmapTransform);
    p->scale(scale / u, scale / u);
    const QSizeF page = s->page * u;
    // The body: its layout's page \a local, moved up to the top.
    p->save();
    p->translate(0, -local * page.height());
    drawDocument(p, s->body.get(), QRectF(0, local * page.height(), page.width(), page.height()));
    p->restore();
    // The header and the footer: the first page's, an even page's or the
    // default.
    const int number = s->firstNumber + local;
    const auto pick = [&](const std::array<HeaderFooter, 3>& list) -> const HeaderFooter* {
        if (s->titlePage && local == 0) return list[1].doc ? &list[1] : nullptr;
        if (d.evenAndOdd && number % 2 == 0) return list[2].doc ? &list[2] : nullptr;
        return list[0].doc ? &list[0] : nullptr;
    };
    if (const HeaderFooter* h = pick(s->headers)) {
        const auto doc = withFields(*h, number, d.pages);
        p->save();
        p->translate(s->left * u, s->header * u);
        // (No further down than the page's middle.)
        drawDocument(p, doc.get(), QRectF(0, 0, page.width(), page.height() / 2));
        p->restore();
    }
    if (const HeaderFooter* f = pick(s->footers)) {
        const auto doc = withFields(*f, number, d.pages);
        const qreal height = doc->documentLayout()->documentSize().height();
        p->save();
        p->translate(s->left * u, std::max(page.height() / 2, page.height() - s->footer * u - height));
        drawDocument(p, doc.get(), QRectF(0, 0, page.width(), page.height() / 2));
        p->restore();
    }
    p->restore();
}

QImage Document::render(int index, qreal scale) const
{
    const QSize px = pixels(index, scale);
    return render(index, scale, QRect(QPoint(0, 0), px));
}

QImage Document::render(int index, qreal scale, const QRect& wanted) const
{
    if (index < 0 || index >= d->pages || !(scale > 0) || !std::isfinite(scale)) return QImage();
    const QRect area = wanted & QRect(QPoint(0, 0), pixels(index, scale));
    if (area.isEmpty() || qint64(area.width()) * area.height() > kMaxRenderPixels) return QImage();
    QImage image(area.size(), QImage::Format_ARGB32_Premultiplied);
    if (image.isNull()) return QImage();
    image.fill(Qt::white);
    QPainter p(&image);
    p.translate(-area.topLeft());
    drawPage(*d, index, &p, scale);
    return image;
}

QRectF Document::placed(int index, const QRectF& target) const
{
    const QSizeF s = pageSize(index);
    if (s.isEmpty() || target.isEmpty()) return QRectF();
    const qreal k = std::min(target.width() / s.width(), target.height() / s.height());
    const QSizeF shown = s * k;
    return QRectF(target.left() + (target.width() - shown.width()) / 2, target.top() + (target.height() - shown.height()) / 2, shown.width(),
                  shown.height());
}

void Document::render(int index, QPainter* painter, const QRectF& target) const
{
    if (painter == nullptr) return;
    const QRectF at = placed(index, target);
    if (at.isEmpty()) return;
    painter->save();
    painter->translate(at.topLeft());
    painter->fillRect(QRectF(QPointF(0, 0), at.size()), Qt::white);
    drawPage(*d, index, painter, at.width() / pageSize(index).width());
    painter->restore();
}

QList<PagePart> Document::parts(int index) const
{
    QList<PagePart> out;
    int local = 0;
    const Section* s = d->sectionOf(index, &local);
    if (s == nullptr) return out;
    const qreal u = d->unit;
    const qreal top = local * s->page.height() * u;
    const qreal bottom = top + s->page.height() * u;
    QTextDocument* doc = s->body.get();
    QAbstractTextDocumentLayout* layout = doc->documentLayout();
    const auto toPage = [u, top](QRectF r) { return QRectF(r.x() / u, (r.y() - top) / u, r.width() / u, r.height() / u); };
    for (QTextBlock b = doc->begin(); b.isValid(); b = b.next()) {
        const QTextLayout* tl = b.layout();
        if (tl == nullptr || tl->lineCount() == 0) continue;
        const QRectF box = layout->blockBoundingRect(b);
        if (box.bottom() < top || box.top() > bottom) continue;
        const QPointF origin = box.topLeft();
        PagePart part;
        part.kind = QTextCursor(b).currentTable() != nullptr ? PagePart::Cell : PagePart::Paragraph;
        QRectF lines;
        const QString text = b.text();
        // Its equations, by their places in it.
        QHash<int, QString> equations;
        if (text.contains(QChar::ObjectReplacementCharacter))
            for (QTextBlock::iterator it = b.begin(); !it.atEnd(); ++it)
                if (it.fragment().isValid() && it.fragment().charFormat().objectType() == kEquationObject)
                    for (int k = 0; k < it.fragment().length(); ++k) equations.insert(it.fragment().position() - b.position() + k, equationText(it.fragment().charFormat()));
        for (int l = 0; l < tl->lineCount(); ++l) {
            const QTextLine line = tl->lineAt(l);
            const QRectF r = line.naturalTextRect().translated(origin);
            if (r.center().y() < top || r.center().y() >= bottom) continue;
            lines = lines.isNull() ? r : lines.united(r);
            if (!part.text.isEmpty()) part.text += QLatin1Char(' ');
            part.text += shownText(b, line.textStart(), line.textLength()).replace(QChar::LineSeparator, QLatin1Char(' ')).trimmed();
            // Its words, each where it is drawn.
            const int end = line.textStart() + line.textLength();
            int i = line.textStart();
            while (i < end) {
                // An equation: a word of its own, its TeX.
                if (const auto eq = equations.constFind(i); eq != equations.cend()) {
                    const qreal x1 = line.cursorToX(i), x2 = line.cursorToX(i + 1);
                    const QRectF w(origin.x() + std::min(x1, x2), origin.y() + line.y(), std::abs(x2 - x1), line.height());
                    if (!eq->isEmpty()) part.words << std::make_pair(*eq, QPolygonF(toPage(w)));
                    ++i;
                    continue;
                }
                const auto apart = [&text](int at) { return text.at(at).isSpace() || text.at(at) == QChar::ObjectReplacementCharacter; };
                while (i < end && apart(i)) {
                    ++i;
                    if (equations.contains(i)) break;
                }
                int j = i;
                while (j < end && !apart(j)) ++j;
                if (j > i) {
                    const qreal x1 = line.cursorToX(i), x2 = line.cursorToX(j);
                    const QRectF w(origin.x() + std::min(x1, x2), origin.y() + line.y(), std::abs(x2 - x1), line.height());
                    part.words << std::make_pair(text.mid(i, j - i), QPolygonF(toPage(w)));
                }
                i = j;
            }
            // Its pictures.
        }
        for (QTextBlock::iterator it = b.begin(); !it.atEnd(); ++it) {
            const QTextFragment fragment = it.fragment();
            if (!fragment.isValid() || !fragment.charFormat().isImageFormat()) continue;
            const QTextImageFormat img = fragment.charFormat().toImageFormat();
            for (int k = 0; k < fragment.length(); ++k) {
                const int at = fragment.position() - b.position() + k;
                const QTextLine line = tl->lineForTextPosition(at);
                if (!line.isValid()) continue;
                const qreal x = line.cursorToX(at);
                const QRectF r(origin.x() + x, origin.y() + line.y() + line.ascent() - img.height(), img.width(), img.height());
                if (r.center().y() < top || r.center().y() >= bottom) continue;
                PagePart picture;
                picture.kind = PagePart::Picture;
                picture.outline = QPolygonF(toPage(r));
                picture.text = img.property(kPictureNameProperty).toString();
                out << picture;
            }
        }
        if (lines.isNull() || part.text.trimmed().isEmpty()) continue;
        part.outline = QPolygonF(toPage(lines));
        out << part;
    }
    return out;
}

QList<std::pair<int, int>> Document::find(const QString& text) const
{
    QList<std::pair<int, int>> out;
    const QString needle = text.trimmed();
    if (needle.isEmpty()) return out;
    for (int i = 0; i < d->pageText.size(); ++i) {
        const QString& page = d->pageText.at(i);
        int n = 0;
        for (qsizetype at = page.indexOf(needle, 0, Qt::CaseInsensitive); at >= 0; at = page.indexOf(needle, at + needle.size(), Qt::CaseInsensitive)) ++n;
        if (n > 0) out << std::make_pair(i, n);
    }
    return out;
}

} // namespace qucs_s::docx
