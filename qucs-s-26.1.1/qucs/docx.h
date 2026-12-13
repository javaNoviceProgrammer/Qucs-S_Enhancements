/*
 * docx.h - Word documents (.docx) read and laid out in pages: paragraphs
 *          and their runs, styles and headings, lists, tables, pictures,
 *          page breaks, each section's page and margins, its headers and
 *          footers
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_DOCX_H
#define QUCS_DOCX_H

#include <QImage>
#include <QList>
#include <QPolygonF>
#include <QRectF>
#include <QSizeF>
#include <QString>
#include <QStringList>

#include <memory>

class QPainter;

namespace qucs_s::docx {

/// Whether a file of that name is a Word document read here: Office Open
/// XML's (.docx, .docm, .dotx, .dotm). Not Word 97's binary .doc.
bool isWordFile(const QString& name);

/// \a tex (an equation's TeX) in the pieces a line may break between, as
/// Word breaks an equation wider than its line: each but the first
/// starting with an operator (=, +, -, <, ...) outside any group,
/// delimiters or environment, and not a sign (one after an operator, an
/// opening bracket, a comma or a script's ^ or _).
QStringList equationPieces(const QString& tex);

/// A heading of the document: its level (1 the highest), its text and the
/// page it is on (from 0).
struct Heading {
    int level = 1;
    QString text;
    int page = 0;
};

/// A part of a page where it is drawn, in points from the page's top left:
/// a paragraph (or the piece of it on that page), a table's cell's
/// paragraph, a picture. What a mark drawn on the page is read against
/// (markup.h).
struct PagePart {
    enum Kind { Paragraph, Cell, Picture };
    Kind kind = Paragraph;
    QPolygonF outline;
    /// A paragraph's text (its lines on the page); a picture's description,
    /// else its name.
    QString text;
    /// A paragraph's words, each where it is drawn.
    QList<std::pair<QString, QPolygonF>> words;
};

/// A Word document read and laid out: its pages, drawn on demand.
class Document
{
public:
    /// \a bytes (a .docx file's) read and laid out; null and why when they
    /// are not a Word document (not a ZIP archive, no document part, one
    /// nesting its elements too deep).
    static std::shared_ptr<Document> read(const QByteArray& bytes, QString* error = nullptr);
    ~Document();
    Document(const Document&) = delete;
    Document& operator=(const Document&) = delete;

    int pageCount() const;
    /// Page \a index's size, in points (an A4 page 595 x 842); its
    /// section's. An empty size for a page that is not there.
    QSizeF pageSize(int index) const;
    /// The widest and the tallest of the pages, in points.
    QSizeF largestPageSize() const;
    /// Its title, as its file's properties give it (empty: none).
    QString title() const;
    /// The text on page \a index, line by line.
    QString pageText(int index) const;
    /// Its headings, in order.
    const QList<Heading>& headings() const;
    /// What is not drawn as Word draws it, or not at all: a chart, a
    /// picture in EMF, text in columns, the rest of a document too large.
    const QStringList& notShown() const;

    /// Page \a index drawn \a scale pixels a point (1: 72 pixels an inch),
    /// on white. A null image for a page that is not there.
    QImage render(int index, qreal scale) const;
    /// The part \a area of page \a index drawn \a scale pixels a point (in
    /// pixels from that drawing's top left; what falls off the page left
    /// out). A null image where none of it is left, or it is more than 120
    /// million pixels.
    QImage render(int index, qreal scale, const QRect& area) const;
    /// Page \a index drawn \a scale pixels a point: its size in pixels.
    QSize pixels(int index, qreal scale) const;
    /// Page \a index drawn by \a painter into \a target (in its
    /// coordinates; the page's aspect kept, in the middle - placed()).
    void render(int index, QPainter* painter, const QRectF& target) const;
    /// Where page \a index drawn into \a target lands: its aspect kept, in
    /// the middle.
    QRectF placed(int index, const QRectF& target) const;
    /// Page \a index's parts, where they are drawn: its paragraphs and
    /// their words, its tables' cells' paragraphs, its pictures.
    QList<PagePart> parts(int index) const;

    /// The pages whose text has \a text (case aside), and how often each.
    QList<std::pair<int, int>> find(const QString& text) const;

    struct Data;

private:
    Document();
    std::unique_ptr<Data> d;
};

} // namespace qucs_s::docx

#endif // QUCS_DOCX_H
