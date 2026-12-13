/*
 * qucscontrol_docx.cpp - read_docx and show_docx: a Word document's pages
 *                        read and shown; its tab driven as the user
 *                        drives it; its pages drawn for screenshot and
 *                        written by export_image
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "qucscontrol.h"
#include "qucscontrol_p.h"

#include "misc.h"
#include "docx.h"
#include "docxdoc.h"
#include "qucs.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QImageWriter>
#include <QJsonDocument>
#include <QPageSize>
#include <QPainter>
#include <QPdfWriter>
#include <QSaveFile>

#include <algorithm>
#include <cmath>
#include <optional>

using namespace qucs_s::control;
using qucs_s::docx::Document;

namespace {

/// The most pages one call reads.
constexpr int kMostPages = 500;

/// The pages a 'pages' argument names: 7, [3, 4], "2-5" (from 1), each
/// once, in order; "all" all of them; \a fallback when it names none. No
/// more than kMostPages of them: \a left takes how many were named beyond
/// that.
QList<int> pagesNamed(const QJsonValue& v, int count, const QList<int>& fallback, int* left = nullptr)
{
    QList<int> out;
    int over = 0;
    const auto add = [&out, &over, count](int n) {
        if (n < 1 || n > count || out.contains(n)) return;
        if (out.size() < kMostPages) out << n;
        else ++over;
    };
    if (v.isDouble()) add(v.toInt());
    else if (v.isArray())
        for (const QJsonValue& x : v.toArray()) add(x.toInt());
    else if (v.isString() && v.toString().trimmed().compare(QLatin1String("all"), Qt::CaseInsensitive) == 0)
        for (int n = 1; n <= count; ++n) add(n);
    else if (v.isString())
        for (const QString& part : v.toString().split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            const QStringList ends = part.split(QLatin1Char('-'));
            const int a = ends.value(0).trimmed().toInt(), b = ends.size() > 1 ? ends.at(1).trimmed().toInt() : a;
            // (A range far past the end stops at it.)
            for (int k = std::max(a, 1); k <= std::min(b, count); ++k) add(k);
        }
    else return fallback;
    if (left != nullptr) *left = over;
    return out;
}

/// A page's 'region': [x1, y1, x2, y2] in points from its top left, or
/// fractions of it (all four between 0 and 1); within the page.
bool pageRegion(const QJsonValue& v, QSizeF size, QRectF* out, QString* error)
{
    const QJsonArray a = v.toArray();
    bool numbers = a.size() == 4;
    for (const QJsonValue& x : a) numbers = numbers && x.isDouble();
    const QString what = tr("'region' is [x1, y1, x2, y2] of the page: points from its top left (it is %1 x %2), or fractions of it "
                            "([0, 0, 1, 0.5] its top half).")
                             .arg(qRound(size.width())).arg(qRound(size.height()));
    if (!numbers) {
        *error = what;
        return false;
    }
    double c[4];
    bool fractions = true;
    for (int i = 0; i < 4; ++i) {
        c[i] = a.at(i).toDouble();
        fractions = fractions && c[i] >= 0 && c[i] <= 1;
    }
    QRectF r(QPointF(std::min(c[0], c[2]), std::min(c[1], c[3])), QPointF(std::max(c[0], c[2]), std::max(c[1], c[3])));
    if (fractions) r = QRectF(r.left() * size.width(), r.top() * size.height(), r.width() * size.width(), r.height() * size.height());
    r = r.intersected(QRectF(QPointF(0, 0), size));
    if (r.width() < 1 || r.height() < 1) {
        *error = what;
        return false;
    }
    *out = r;
    return true;
}

/// Page \a index, or \a region of it (points; empty: all of it), drawn
/// sharp enough to read: a whole page's longer side 2000 pixels at most, a
/// region's some 1600 (1 to 8 a point); \a scale what it was drawn at.
/// With \a strokes over it: what the pen drew on it in its tab.
QImage drawnToRead(const Document& doc, int index, const QRectF& region, qreal* scale, const QList<qucs_s::markup::Stroke>& strokes = {})
{
    const QSizeF size = doc.pageSize(index);
    if (size.isEmpty()) return QImage();
    const auto inked = [&strokes](QImage image, qreal s, QPointF origin) {
        if (!image.isNull() && !strokes.isEmpty()) {
            QPainter p(&image);
            qucs_s::markup::paint(p, strokes, [s, origin](QPointF pt) { return pt * s - origin; }, s);
        }
        return image;
    };
    if (region.isEmpty()) {
        *scale = std::clamp(2000.0 / std::max(size.width(), size.height()), 0.25, 4.0);
        return inked(doc.render(index, *scale), *scale, QPointF());
    }
    // (Only the region is drawn: a page's part needs no whole page.)
    *scale = std::clamp(1600.0 / std::max(region.width(), region.height()), 1.0, 8.0);
    const QRect part = QRectF(region.topLeft() * *scale, region.size() * *scale).toAlignedRect();
    return inked(doc.render(index, *scale, part), *scale, part.topLeft());
}

QString regionText(const QRectF& r)
{
    return tr("the region %1, %2 - %3, %4 points")
        .arg(r.left(), 0, 'f', 0).arg(r.top(), 0, 'f', 0).arg(r.right(), 0, 'f', 0).arg(r.bottom(), 0, 'f', 0);
}

QString sizeText(QSizeF s)
{
    return tr("%1 x %2 points").arg(qRound(s.width())).arg(qRound(s.height()));
}

/// The heading a page is under: the last one on it or before it.
QString headingOf(const Document& doc, int page)
{
    QString under;
    for (const qucs_s::docx::Heading& h : doc.headings()) {
        if (h.page > page) break;
        under = h.text;
    }
    return under;
}


/// What an export of pages writes: the formats, by name and suffix.
struct PageFormat {
    const char* name;
    const char* suffix;
    const char* writer;   // QImageWriter's (empty: a PDF)
};
const PageFormat kPageFormats[] = {{"png", "png", "png"},  {"jpeg", "jpg", "jpeg"}, {"jpg", "jpg", "jpeg"}, {"bmp", "bmp", "bmp"},
                                   {"tiff", "tiff", "tiff"}, {"tif", "tif", "tiff"}, {"webp", "webp", "webp"}, {"pdf", "pdf", ""}};

/// What an export of pages is to write: its format, pages and files.
struct PageExport {
    const PageFormat* format = nullptr;
    QList<int> pages;   // from 1
    QStringList files;
    qreal scale = 2;
    int left = 0;   ///< pages named beyond kMostPages, said in the answer
};

/// The plan of export_image's \a args for \a doc (the page in sight
/// \a current, from 0); false, and why, when it cannot be.
bool planPageExport(const Document& doc, int current, const QJsonObject& args, PageExport* plan, QString* error)
{
    QString file = args.value(QLatin1String("save_as")).toString().trimmed();
    if (file.isEmpty()) {
        *error = tr("'save_as' names the file to write.");
        return false;
    }
    if (const QString bad = badFileName(QFileInfo(file).fileName()); !bad.isEmpty()) {
        *error = tr("'save_as': %1.").arg(bad);
        return false;
    }
    file = absolute(file);
    for (const char* key : {"diagram", "selection", "slides"})
        if (args.contains(QLatin1String(key))) {
            *error = tr("A Word document has no diagrams, selection or slides: 'pages' names the pages written.");
            return false;
        }
    // The format: as given, else the file's suffix.
    const QString name = args.value(QLatin1String("format")).toString().trimmed().toLower();
    const QString suffix = QFileInfo(file).suffix().toLower();
    for (const PageFormat& f : kPageFormats)
        if (name.isEmpty() ? suffix == QLatin1String(f.name) || suffix == QLatin1String(f.suffix) : name == QLatin1String(f.name)) {
            plan->format = &f;
            break;
        }
    if (plan->format == nullptr) {
        *error = name.isEmpty() || name == QLatin1String("svg") || name == QLatin1String("eps") || name == QLatin1String("pdf_tex")
                     ? tr("A Word document's pages are written as png, jpeg, bmp, tiff or webp pictures, or as one pdf: give 'format', or a "
                          "name ending so.")
                     : tr("'format' is png, jpeg, bmp, tiff, webp or pdf for a Word document's pages.");
        return false;
    }
    const bool pdf = QLatin1String(plan->format->writer).isEmpty();
    if (!pdf && !QImageWriter::supportedImageFormats().contains(QByteArray(plan->format->writer))) {
        *error = tr("This build of Qucs-S does not write %1 pictures.").arg(QString::fromLatin1(plan->format->name));
        return false;
    }
    if (suffix != QLatin1String(plan->format->suffix) && suffix != QLatin1String(plan->format->name)) file += QLatin1Char('.') + QLatin1String(plan->format->suffix);
    if (!QFileInfo(QFileInfo(file).absolutePath()).isDir()) {
        *error = tr("There is no folder %1.").arg(QDir::toNativeSeparators(QFileInfo(file).absolutePath()));
        return false;
    }
    const QString colours = args.value(QLatin1String("colours")).toString(QStringLiteral("colour")).trimmed().toLower();
    if (colours != QLatin1String("colour") && colours != QLatin1String("color") && (pdf || (colours != QLatin1String("grayscale") && colours != QLatin1String("greyscale")))) {
        *error = pdf ? tr("A Word document's PDF is written in colour.") : tr("'colours' is colour or grayscale for a Word document's pages.");
        return false;
    }
    // Pixels a point: 2 (a 612-point page 1224 pixels wide), a PDF's 4 (its
    // pictures' resolution).
    const QJsonValue scale = args.value(QLatin1String("scale"));
    if (!scale.isUndefined() && (!scale.isDouble() || scale.toDouble() < 0.1 || scale.toDouble() > 12)) {
        *error = tr("'scale' is a page's pixels a point, 0.1 to 12 (2: a 612-point page 1224 pixels wide).");
        return false;
    }
    plan->scale = scale.isDouble() ? scale.toDouble() : pdf ? 4.0 : 2.0;
    const QSizeF largest = doc.largestPageSize();
    if (!pdf && largest.width() * plan->scale * largest.height() * plan->scale > 120e6) {
        *error = tr("At 'scale' %1 a page would be %2 x %3 pixels: 120 million at most.").arg(plan->scale)
                     .arg(qRound(largest.width() * plan->scale)).arg(qRound(largest.height() * plan->scale));
        return false;
    }
    // The pages: as asked; a PDF all of them, a picture the page in sight.
    const int count = doc.pageCount();
    QList<int> all;
    for (int n = 1; n <= count; ++n) all << n;
    plan->pages = pagesNamed(args.value(QLatin1String("pages")), count, pdf ? all : QList<int>{std::clamp(current + 1, 1, std::max(1, count))}, &plan->left);
    if (count == 0 || plan->pages.isEmpty()) {
        *error = count == 0 ? tr("The document has no pages.") : tr("'pages': the document has pages 1 to %1.").arg(count);
        return false;
    }
    // One file; pictures of several pages numbered after its name
    // ("report.png": report-03.png, report-10.png).
    plan->files.clear();
    if (pdf || plan->pages.size() == 1) {
        plan->files << file;
    } else {
        const QFileInfo at(file);
        const int digits = int(QString::number(count).size());
        for (int n : plan->pages)
            plan->files << at.absoluteDir().filePath(QStringLiteral("%1-%2.%3").arg(at.completeBaseName()).arg(n, digits, 10, QLatin1Char('0')).arg(at.suffix()));
    }
    return true;
}

} // namespace

DocxDoc* QucsControl::wordDocument(const QJsonObject& args, bool open, QString* error)
{
    if (DocxDoc* doc = wordFound(args, error)) return doc;
    if (!error->isEmpty() || !open) return nullptr;
    const QString file = absolute(args.value(QLatin1String("path")).toString().trimmed());
    misc::ErrorCapture said;
    if (!a_app->gotoPage(file, false, false)) {
        *error = tr("%1 could not be opened: %2").arg(QDir::toNativeSeparators(file), said.errors().join(QLatin1Char(' ')));
        return nullptr;
    }
    auto* doc = dynamic_cast<DocxDoc*>(a_app->getDoc());
    if (doc == nullptr) *error = tr("%1 did not open as a Word document.").arg(QFileInfo(file).fileName());
    return doc;
}

DocxDoc* QucsControl::wordFound(const QJsonObject& args, QString* error) const
{
    QString file = args.value(QLatin1String("path")).toString().trimmed();
    if (file.isEmpty()) {
        auto* doc = dynamic_cast<DocxDoc*>(a_app->DocumentTab->count() > 0 ? a_app->getDoc() : nullptr);
        if (doc == nullptr) *error = tr("Which Word document? 'path' (the document in front is none).");
        return doc;
    }
    // Open: by its file, or its tab's title.
    QString none;
    if (auto* doc = dynamic_cast<DocxDoc*>(document(QJsonObject{{QStringLiteral("path"), file}}, &none))) return doc;
    file = absolute(file);
    for (QucsDoc* d : a_app->allDocuments())
        if (auto* doc = dynamic_cast<DocxDoc*>(d); doc != nullptr && sameFile(doc->getDocName(), file)) return doc;
    if (!QFileInfo(file).isFile()) {
        *error = tr("There is no file %1.").arg(QDir::toNativeSeparators(file));
        return nullptr;
    }
    if (!qucs_s::docx::isWordFile(file)) {
        *error = tr("%1 is no Word document (.docx, .docm, .dotx, .dotm): a Word 97 .doc is not read.").arg(QFileInfo(file).fileName());
        return nullptr;
    }
    return nullptr;   // (a Word document's file, not open)
}

std::shared_ptr<const Document> QucsControl::wordOf(const QJsonObject& args, QString* file, QString* error) const
{
    // An open one as its tab shows it, else its file read here.
    if (DocxDoc* open = wordFound(args, error)) {
        *file = open->getDocName();
        if (open->document() == nullptr) *error = open->problem().isEmpty() ? tr("%1 shows nothing.").arg(titleOf(open)) : open->problem();
        return open->document();
    }
    if (!error->isEmpty()) return nullptr;
    *file = absolute(args.value(QLatin1String("path")).toString().trimmed());
    QFile f(*file);
    if (!f.open(QIODevice::ReadOnly)) {
        *error = tr("%1 cannot be read: %2").arg(QDir::toNativeSeparators(*file), f.errorString());
        return nullptr;
    }
    QString why;
    auto doc = Document::read(f.readAll(), &why);
    if (doc == nullptr) *error = tr("%1 cannot be read as a Word document: %2").arg(QFileInfo(*file).fileName(), why);
    return doc;
}

QJsonObject QucsControl::readDocx(const QJsonObject& args)
{
    QString error, file;
    const std::shared_ptr<const Document> doc = wordOf(args, &file, &error);
    if (doc == nullptr) return errorResult(error);
    DocxDoc* open = wordFound(args, &error);
    const int count = doc->pageCount();
    const QString search = args.value(QLatin1String("search")).toString().trimmed();
    QList<int> all;
    for (int i = 1; i <= count; ++i) all << i;
    int leftOut = 0;
    const QList<int> pages = pagesNamed(args.value(QLatin1String("pages")), count, all, &leftOut);
    if (pages.isEmpty()) return errorResult(tr("%1 has pages 1 to %2.").arg(QFileInfo(file).fileName()).arg(count));
    QRectF region;
    if (args.contains(QLatin1String("region"))) {
        // (Of the first page asked: the pages may differ in size.)
        if (!pageRegion(args.value(QLatin1String("region")), doc->pageSize(pages.first() - 1), &region, &error)) return errorResult(error);
    }
    QJsonObject result{{QStringLiteral("file"), QDir::toNativeSeparators(file)}, {QStringLiteral("pages in all"), count}};
    // The page size: one for all, else each page's own below.
    bool oneSize = true;
    for (int i = 1; i < count; ++i) oneSize = oneSize && doc->pageSize(i) == doc->pageSize(0);
    if (oneSize) result.insert(QStringLiteral("page size"), sizeText(doc->pageSize(0)));
    if (!doc->title().isEmpty()) result.insert(QStringLiteral("title"), doc->title());
    if (!doc->notShown().isEmpty()) result.insert(QStringLiteral("not drawn as Word draws it"), QJsonArray::fromStringList(doc->notShown()));
    // Open: what its tab shows.
    if (open != nullptr) result.insert(QStringLiteral("its tab"), docxView(open));
    if (!search.isEmpty()) {
        // The lines that have it, on the pages asked.
        QJsonArray found;
        for (int n : pages)
            for (const QString& line : doc->pageText(n - 1).split(QLatin1Char('\n')))
                if (line.contains(search, Qt::CaseInsensitive) && found.size() < 80)
                    found.append(QJsonObject{{QStringLiteral("page"), n}, {QStringLiteral("text"), line}});
        result.insert(QStringLiteral("search"), search);
        result.insert(QStringLiteral("found"), found);
        if (found.isEmpty()) result.insert(QStringLiteral("note"), tr("Not found in the pages' text (text in a picture is not read)."));
    } else {
        // Its outline: the headings and their pages (200 at most).
        QJsonArray outline;
        for (const qucs_s::docx::Heading& h : doc->headings()) {
            if (outline.size() >= 200) break;
            outline.append(QJsonObject{{QStringLiteral("level"), h.level}, {QStringLiteral("text"), h.text}, {QStringLiteral("page"), h.page + 1}});
        }
        if (!outline.isEmpty()) result.insert(QStringLiteral("headings"), outline);
        if (doc->headings().size() > 200) result.insert(QStringLiteral("headings left out"), int(doc->headings().size()) - 200);
        // Each page: its text, line by line - as much as 40,000
        // characters, the rest named.
        constexpr int kMost = 40000;
        int used = 0;
        QJsonArray read;
        QStringList left;
        for (int n : pages) {
            const QString text = doc->pageText(n - 1);
            if (used + text.size() > kMost && !read.isEmpty()) {
                left << QString::number(n);
                continue;
            }
            used += int(text.size());
            QJsonObject o{{QStringLiteral("page"), n}, {QStringLiteral("text"), text}};
            if (!oneSize) o.insert(QStringLiteral("size"), sizeText(doc->pageSize(n - 1)));
            int pictures = 0;
            for (const qucs_s::docx::PagePart& p : doc->parts(n - 1)) pictures += p.kind == qucs_s::docx::PagePart::Picture ? 1 : 0;
            if (pictures > 0) o.insert(QStringLiteral("pictures"), pictures);
            read.append(o);
        }
        result.insert(QStringLiteral("pages"), read);
        QStringList over;
        if (!left.isEmpty()) over << tr("pages %1: too much text at once").arg(left.join(QStringLiteral(", ")));
        if (leftOut > 0) over << tr("%1 pages more, %2 at a time at most").arg(leftOut).arg(kMostPages);
        if (!over.isEmpty()) result.insert(QStringLiteral("left out"), over.join(QStringLiteral("; ")) + tr(" - ask for them by their numbers"));
    }
    // The pages drawn too (four at most), or 'region' of each.
    if (args.value(QLatin1String("image")).toBool()) {
        QJsonArray content{QJsonObject{{QStringLiteral("type"), QStringLiteral("text")},
                                       {QStringLiteral("text"), QString::fromUtf8(QJsonDocument(result).toJson(QJsonDocument::Compact))}}};
        QStringList drawn;
        for (int n : pages) {
            if (drawn.size() >= 4) break;
            qreal scale = 1;
            const QImage image = drawnToRead(*doc, n - 1, region.intersected(QRectF(QPointF(0, 0), doc->pageSize(n - 1))), &scale,
                                             open != nullptr ? open->view()->drawing().on(qucs_s::docx::PageView::partOf(n - 1))
                                                             : QList<qucs_s::markup::Stroke>());
            if (image.isNull()) continue;
            content.append(pngContent(fitted(image)));
            drawn << QString::number(n);
        }
        QString said = drawn.isEmpty() ? tr("No page could be drawn.") : tr("Pages %1 drawn").arg(drawn.join(QStringLiteral(", ")));
        if (!drawn.isEmpty() && !region.isEmpty()) said += QStringLiteral(", ") + regionText(region);
        if (!drawn.isEmpty()) said += pages.size() > drawn.size() ? tr(" (four at most: ask for the others).") : QStringLiteral(".");
        content.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("text")}, {QStringLiteral("text"), said}});
        return {{QStringLiteral("content"), content}, {QStringLiteral("isError"), false}};
    }
    if (!region.isEmpty()) result.insert(QStringLiteral("note"), tr("'region' is of the pictures 'image' draws."));
    return jsonResult(result);
}

QJsonObject QucsControl::docxView(DocxDoc* doc) const
{
    QJsonObject o;
    const auto word = doc->document();
    if (word == nullptr) {
        o.insert(QStringLiteral("problem"), doc->problem().isEmpty() ? tr("nothing is shown") : doc->problem());
        return o;
    }
    const int count = word->pageCount();
    o.insert(QStringLiteral("pages in all"), count);
    if (count == 0) return o;
    const int current = doc->currentPage();
    o.insert(QStringLiteral("page shown"), current + 1);
    if (const QString under = headingOf(*word, current); !under.isEmpty()) o.insert(QStringLiteral("under the heading"), under);
    using Fit = qucs_s::docx::PageView::Fit;
    o.insert(QStringLiteral("zoom"), doc->view()->fit() == Fit::Width  ? QStringLiteral("fit width")
                                     : doc->view()->fit() == Fit::Page ? QStringLiteral("fit page")
                                                                       : QStringLiteral("%1%").arg(qRound(doc->view()->zoom() * 100)));
    o.insert(QStringLiteral("sidebar shown"), doc->sidebarShown());
    // What the user drew with the pen, read stroke by stroke - what each is
    // and what it marks, its box in points from the page's top left - the
    // latest 40; and whether the pen is taken up.
    if (!doc->view()->drawing().isEmpty()) insertDrawings(o, doc->readDrawing(false));
    if (doc->view()->penActive()) o.insert(QStringLiteral("pen"), tr("taken up: a drag over a page draws on it"));
    if (doc->findShown()) {
        QJsonObject f{{QStringLiteral("text"), doc->findText()}};
        QJsonArray hits;
        for (int h : doc->hits()) hits.append(h + 1);
        f.insert(QStringLiteral("pages with it"), hits);
        if (doc->hitShown() >= 0 && doc->hitShown() < doc->hits().size()) {
            const int at = doc->hits().at(doc->hitShown());
            f.insert(at == doc->currentPage() ? QStringLiteral("shown") : QStringLiteral("next"),
                     tr("page %1, the %2 of %3").arg(at + 1).arg(doc->hitShown() + 1).arg(doc->hits().size()));
        }
        o.insert(QStringLiteral("find bar"), f);
    }
    return o;
}

bool QucsControl::viewDocx(DocxDoc* doc, const QJsonObject& args, QJsonObject* out, QString* error)
{
    // What is asked looked at before anything is done: none of it, or all.
    const QJsonValue page = args.value(QLatin1String("page"));
    const QString step = page.isString() ? page.toString().trimmed().toLower() : QString();
    const bool stepped = step == QLatin1String("next") || step == QLatin1String("previous") || step == QLatin1String("first") || step == QLatin1String("last");
    if (!page.isUndefined() && !page.isNull() && !page.isDouble() && !page.isString()) {
        *error = tr("'page' is a number (1 the first), a heading (or its start), or next, previous, first or last.");
        return false;
    }
    const QString findNext = args.value(QLatin1String("find_next")).toString().trimmed().toLower();
    if (args.contains(QLatin1String("find_next")) && findNext != QLatin1String("next") && findNext != QLatin1String("previous")) {
        *error = tr("'find_next' is next or previous: the next page with the find bar's text, or the one before.");
        return false;
    }
    const QString copy = args.value(QLatin1String("copy")).toString().trimmed().toLower();
    if (args.contains(QLatin1String("copy")) && copy != QLatin1String("picture") && copy != QLatin1String("text")) {
        *error = tr("'copy' is picture (the page shown, at 150 dots an inch) or text (its text): to the clipboard.");
        return false;
    }
    const QJsonValue pen = args.value(QLatin1String("pen"));
    const QString drawings = args.value(QLatin1String("drawings")).toString().trimmed().toLower();
    if (args.contains(QLatin1String("drawings")) && drawings != QLatin1String("clear")) {
        *error = tr("'drawings' is clear: what the pen drew on the pages taken away (the pen's Undo gives it back).");
        return false;
    }
    const QJsonValue zoom = args.value(QLatin1String("zoom"));
    std::optional<qucs_s::docx::PageView::Fit> fit;
    double scale = 0;
    if (zoom.isDouble()) {
        scale = zoom.toDouble() / 100;
    } else if (zoom.isString() && !zoom.toString().trimmed().isEmpty()) {
        const QString z = zoom.toString().trimmed().toLower();
        if (z.contains(QLatin1String("width"))) fit = qucs_s::docx::PageView::Fit::Width;
        else if (z.contains(QLatin1String("page")) || z.contains(QLatin1String("all"))) fit = qucs_s::docx::PageView::Fit::Page;
        else scale = QString(z).remove(QLatin1Char('%')).toDouble() / 100;
    }
    if (args.contains(QLatin1String("zoom")) && !fit && !(scale > 0)) {
        *error = tr("'zoom' is a percentage (150) or \"fit width\" / \"fit page\".");
        return false;
    }

    // Read again first: what follows is of what is read then.
    if (args.value(QLatin1String("reload")).toBool() && !doc->reload()) {
        *error = doc->problem();
        return false;
    }
    const auto word = doc->document();
    if (word == nullptr) {
        *error = doc->problem().isEmpty() ? tr("%1 shows nothing.").arg(titleOf(doc)) : doc->problem();
        return false;
    }
    const int count = word->pageCount();
    QStringList done;

    // 'page': a number, a heading's start, or a step.
    int target = -1;
    if (!page.isUndefined() && !page.isNull() && count > 0) {
        if (page.isDouble()) {
            const int n = page.toInt();
            if (n < 1 || n > count) {
                *error = tr("%1 has pages 1 to %2.").arg(titleOf(doc)).arg(count);
                return false;
            }
            target = n - 1;
        } else if (!stepped && !page.toString().trimmed().isEmpty()) {
            const QString wanted = page.toString().trimmed();
            bool ok = false;
            const int n = wanted.toInt(&ok);
            if (ok && n >= 1 && n <= count) target = n - 1;
            const QList<qucs_s::docx::Heading>& headings = word->headings();
            for (int i = 0; i < headings.size() && target < 0; ++i)
                if (headings.at(i).text.startsWith(wanted, Qt::CaseInsensitive)) target = headings.at(i).page;
            for (int i = 0; i < headings.size() && target < 0; ++i)
                if (headings.at(i).text.contains(wanted, Qt::CaseInsensitive)) target = headings.at(i).page;
            if (target < 0) {
                QStringList titles;
                for (int i = 0; i < headings.size() && titles.size() < 40; ++i)
                    titles << QStringLiteral("%1 (page %2)").arg(headings.at(i).text).arg(headings.at(i).page + 1);
                *error = titles.isEmpty() ? tr("No heading is %1: the document has no headings.").arg(wanted)
                                          : tr("No heading is %1. The headings: %2").arg(wanted, titles.join(QStringLiteral("; ")));
                return false;
            }
        }
    }
    // 'region' of the page asked for, or the one shown.
    QRectF region;
    const int regionPage = target >= 0 ? target : doc->currentPage();
    if (args.contains(QLatin1String("region")) && !pageRegion(args.value(QLatin1String("region")), word->pageSize(regionPage), &region, error)) return false;
    if (!page.isUndefined() && !page.isNull() && count > 0) {
        const int was = doc->currentPage();
        if (step == QLatin1String("next")) doc->nextPage();
        else if (step == QLatin1String("previous")) doc->previousPage();
        else if (step == QLatin1String("first")) doc->firstPage();
        else if (step == QLatin1String("last")) doc->lastPage();
        else if (target >= 0) doc->goToPage(target);
        // A step that moved nothing is said, so a step at an end is not read
        // as one that moved.
        if (!step.isEmpty() && stepped && doc->currentPage() == was)
            done << (step == QLatin1String("next") || step == QLatin1String("last") ? tr("Already the last page (%1).").arg(was + 1)
                                                                                    : tr("Already the first page."));
    }
    // 'find': the find bar with it, the first page with it from the one
    // shown on (as typed there); "" closes the bar. 'find_next' goes on.
    if (args.contains(QLatin1String("find"))) {
        const QString text = args.value(QLatin1String("find")).toString();
        if (text.trimmed().isEmpty()) {
            doc->hideSearch();
        } else {
            doc->setFindText(text);
            QJsonArray hits;
            for (const auto& [i, n] : word->find(text)) hits.append(QJsonObject{{QStringLiteral("page"), i + 1}, {QStringLiteral("times"), n}});
            out->insert(QStringLiteral("hits"), hits);
            if (hits.isEmpty()) done << tr("%1 is not in the pages' text (text in a picture is not read).").arg(text.trimmed());
        }
    }
    if (args.contains(QLatin1String("find_next"))) {
        if (!doc->findShown() || doc->hits().isEmpty()) {
            *error = tr("Nothing found to go on from: 'find' a text first.");
            return false;
        }
        doc->findNext(findNext == QLatin1String("previous"));
    }
    // 'zoom', then 'region'.
    if (fit) doc->view()->setFit(*fit);
    else if (scale > 0) doc->view()->setZoom(scale);
    if (!region.isEmpty()) {
        doc->view()->showRegion(regionPage, region);
        done << tr("Page %1, %2, as large as the tab takes it.").arg(regionPage + 1).arg(regionText(region));
    }
    if (args.contains(QLatin1String("sidebar"))) doc->setSidebarShown(args.value(QLatin1String("sidebar")).toBool());
    // 'copy': the page shown to the clipboard.
    if (copy == QLatin1String("picture")) {
        doc->copyPage();
        done << tr("Page %1 copied as a picture, at 150 dots an inch.").arg(doc->currentPage() + 1);
    } else if (copy == QLatin1String("text")) {
        doc->copyPageText();
        done << tr("Page %1's text copied.").arg(doc->currentPage() + 1);
    }
    // The pen taken up or put down, and what it drew taken away.
    if (pen.isBool()) {
        doc->penButton()->setChecked(pen.toBool());
        done << (pen.toBool() ? tr("The pen taken up: a drag over a page draws on it.") : tr("The pen put down."));
    }
    if (drawings == QLatin1String("clear"))
        done << (doc->view()->clearDrawing(-1) ? tr("What the pen drew taken away (the pen's Undo gives it back).") : tr("Nothing was drawn."));
    if (args.value(QLatin1String("reload")).toBool()) done.prepend(tr("Read again from its file."));
    const QJsonObject view = docxView(doc);
    for (auto it = view.begin(); it != view.end(); ++it) out->insert(it.key(), it.value());
    if (!done.isEmpty()) out->insert(QStringLiteral("done"), done.join(QLatin1Char(' ')));
    return true;
}

QJsonObject QucsControl::showDocx(const QJsonObject& args)
{
    QString error;
    DocxDoc* doc = wordDocument(args, true, &error);
    if (doc == nullptr) return errorResult(error);
    a_app->showDocument(QucsApp::documentWidget(doc));
    QJsonObject o{{QStringLiteral("file"), QDir::toNativeSeparators(doc->getDocName())}};
    if (!viewDocx(doc, args, &o, &error)) return errorResult(error);
    o.insert(QStringLiteral("note"), tr("read_docx reads the pages' text and headings (and draws them with 'image'); screenshot takes a picture "
                                        "of the tab, or of a page with 'page'; get_ui and set_ui with area \"document\" use the tab's bar, context_menu {\"page\": n} its right-click menu"));
    return jsonResult(o);
}

QJsonObject QucsControl::wordPagePicture(DocxDoc* doc, const QJsonObject& args)
{
    const auto word = doc->document();
    if (word == nullptr) return errorResult(doc->problem().isEmpty() ? tr("%1 shows nothing.").arg(titleOf(doc)) : doc->problem());
    const int count = word->pageCount();
    const int page = args.contains(QLatin1String("page")) ? args.value(QLatin1String("page")).toInt() : doc->currentPage() + 1;
    if (page < 1 || page > count) return errorResult(tr("%1 has pages 1 to %2.").arg(titleOf(doc)).arg(count));
    QRectF region;
    QString error;
    if (args.contains(QLatin1String("region")) && !pageRegion(args.value(QLatin1String("region")), word->pageSize(page - 1), &region, &error))
        return errorResult(error);
    qreal scale = 1;
    const QImage image = drawnToRead(*word, page - 1, region, &scale, doc->view()->drawing().on(qucs_s::docx::PageView::partOf(page - 1)));
    if (image.isNull()) return errorResult(tr("Page %1 of %2 could not be drawn.").arg(page).arg(titleOf(doc)));
    const QString what = region.isEmpty() ? tr("page %1 of %2").arg(page).arg(count) : tr("page %1 of %2, %3").arg(page).arg(count).arg(regionText(region));
    return {{QStringLiteral("content"),
             QJsonArray{pngContent(fitted(image)),
                        QJsonObject{{QStringLiteral("type"), QStringLiteral("text")},
                                    {QStringLiteral("text"), tr("%1, %2 - drawn at %3 pixels a point, %4 x %5 pixels; its tab left as it is.")
                                                                 .arg(titleOf(doc), what).arg(scale, 0, 'g', 3).arg(image.width()).arg(image.height())}}}},
            {QStringLiteral("isError"), false}};
}

bool QucsControl::isWordExport(const QJsonObject& args) const
{
    const QString path = args.value(QLatin1String("path")).toString().trimmed();
    if (path.isEmpty()) return dynamic_cast<DocxDoc*>(a_app->DocumentTab->count() > 0 ? a_app->getDoc() : nullptr) != nullptr;
    // (Open by its tab's title, or a Word document's file.)
    QString error;
    return wordFound(args, &error) != nullptr || qucs_s::docx::isWordFile(path);
}

QStringList QucsControl::wordExportFiles(const QJsonObject& args) const
{
    QString error, file;
    const auto doc = wordOf(args, &file, &error);
    PageExport plan;
    const DocxDoc* open = wordFound(args, &error);
    const int current = open != nullptr ? open->currentPage() : 0;
    if (doc == nullptr || !planPageExport(*doc, current, args, &plan, &error)) return {};
    return plan.files;
}

QJsonObject QucsControl::exportWordPages(const QJsonObject& args)
{
    QString error, file;
    const auto doc = wordOf(args, &file, &error);
    if (doc == nullptr) return errorResult(error);
    const DocxDoc* open = wordFound(args, &error);
    const int current = open != nullptr ? open->currentPage() : 0;
    PageExport plan;
    if (!planPageExport(*doc, current, args, &plan, &error)) return errorResult(error);
    for (const QString& f : std::as_const(plan.files))
        if (const QString no = aboutToWrite(f); !no.isEmpty()) return errorResult(no);
    const bool pdf = QLatin1String(plan.format->writer).isEmpty();
    const bool grey = args.value(QLatin1String("colours")).toString().trimmed().toLower().startsWith(QLatin1String("gr"));
    if (pdf) {
        // A page a page, each its own size; its text drawn as text.
        QPdfWriter writer(plan.files.first());
        writer.setCreator(QStringLiteral("Qucs-S"));
        writer.setTitle(doc->title().isEmpty() ? QFileInfo(file).completeBaseName() : doc->title());
        writer.setPageMargins(QMarginsF(0, 0, 0, 0));
        writer.setResolution(std::max(1, qRound(72 * plan.scale)));
        writer.setPageSize(QPageSize(doc->pageSize(plan.pages.first() - 1), QPageSize::Point));
        QPainter painter;
        if (!painter.begin(&writer)) return errorResult(tr("%1 could not be written.").arg(QDir::toNativeSeparators(plan.files.first())));
        for (int i = 0; i < plan.pages.size(); ++i) {
            if (i > 0) {
                writer.setPageSize(QPageSize(doc->pageSize(plan.pages.at(i) - 1), QPageSize::Point));
                writer.newPage();
            }
            doc->render(plan.pages.at(i) - 1, &painter, QRectF(painter.viewport()));
        }
        painter.end();
    } else {
        for (int i = 0; i < plan.pages.size(); ++i) {
            QImage image = doc->render(plan.pages.at(i) - 1, plan.scale);
            if (image.isNull()) return errorResult(tr("Page %1 could not be drawn.").arg(plan.pages.at(i)));
            if (grey) image = image.convertToFormat(QImage::Format_Grayscale8);
            QSaveFile out(plan.files.at(i));
            QImageWriter writer(&out, QByteArray(plan.format->writer));
            if (!out.open(QIODevice::WriteOnly) || !writer.write(image) || !out.commit())
                return errorResult(tr("%1 was not written: %2").arg(QDir::toNativeSeparators(plan.files.at(i)), writer.errorString()));
        }
    }
    QJsonArray written, pages;
    qint64 bytes = 0;
    for (const QString& f : std::as_const(plan.files)) {
        written.append(QDir::toNativeSeparators(f));
        bytes += QFileInfo(f).size();
    }
    for (int n : std::as_const(plan.pages)) pages.append(n);
    QJsonObject result{{QStringLiteral("written"), written},
                       {QStringLiteral("format"), QString::fromLatin1(plan.format->name)},
                       {QStringLiteral("pages"), pages},
                       {QStringLiteral("bytes"), bytes}};
    const QSizeF first = doc->pageSize(plan.pages.first() - 1);
    if (pdf) {
        result.insert(QStringLiteral("first page in points"), QJsonArray{qRound(first.width()), qRound(first.height())});
        result.insert(QStringLiteral("note"), tr("Each page its own size, its text drawn as text."));
    } else {
        result.insert(QStringLiteral("pixels of the first"), QJsonArray{qRound(first.width() * plan.scale), qRound(first.height() * plan.scale)});
    }
    if (plan.left > 0)
        result.insert(QStringLiteral("left out"),
                      tr("%1 pages more were asked for: %2 at a time at most - ask for the rest by their numbers").arg(plan.left).arg(kMostPages));
    if (args.value(QLatin1String("transparent")).toBool()) result.insert(QStringLiteral("transparent"), tr("no: a page keeps its white"));
    return jsonResult(result);
}
