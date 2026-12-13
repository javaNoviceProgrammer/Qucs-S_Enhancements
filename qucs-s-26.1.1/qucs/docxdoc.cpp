/*
 * docxdoc.cpp - a Word document (.docx) in a tab
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "docxdoc.h"

#include "apptheme.h"
#include "docx.h"
#include "layoutdoc.h"
#include "links.h"
#include "main.h"
#include "misc.h"
#include "popupmenu.h"
#include "qucs.h"
#include "settings.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QColorDialog>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDesktopServices>
#include <QDir>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QIconEngine>
#include <QImageWriter>
#include <QJsonArray>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QNativeGestureEvent>
#include <QPainter>
#include <QPrinter>
#include <QSaveFile>
#include <QScrollBar>
#include <QSplitter>
#include <QStackedWidget>
#include <QStatusBar>
#include <QTabWidget>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

using qucs_s::docx::Document;
using qucs_s::docx::PageView;
namespace markup = qucs_s::markup;

namespace {

constexpr int ThumbnailWidth = 120;
constexpr int Gap = 16;   // around and between pages (pixels)
// A page drawn larger than this many pixels is drawn in tiles, those in
// sight (as a presentation's slides are: pptxdoc.cpp).
constexpr qint64 WholePagePixels = 16ll * 1000 * 1000;
constexpr int Tile = 1024;   // a tile's side (pixels)
const char* const kSidebarKey = "Viewers/docxSidebar";

/// \a v as a scroll bar takes it: held within an int.
int held(qreal v)
{
    return std::isfinite(v) ? int(std::clamp(v, -2.0e9, 2.0e9)) : 0;
}

// The toolbar's icons, drawn in the text's colour of the moment.
class Glyph : public QIconEngine
{
public:
    enum Kind { Sidebar, Previous, Next, Minus, Plus, FitPage, Info, Find, More, Close };
    explicit Glyph(Kind kind) : a_kind(kind) {}
    QIconEngine* clone() const override { return new Glyph(a_kind); }
    void paint(QPainter* p, const QRect& rect, QIcon::Mode mode, QIcon::State) override
    {
        const QColor c =
            QApplication::palette().color(mode == QIcon::Disabled ? QPalette::Disabled : QPalette::Active, QPalette::WindowText);
        p->save();
        p->setRenderHint(QPainter::Antialiasing);
        const qreal s = std::min(rect.width(), rect.height());
        p->translate(rect.center().x() - s / 2 + 0.5, rect.center().y() - s / 2 + 0.5);
        p->scale(s / 16.0, s / 16.0);
        p->setPen(QPen(c, 1.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p->setBrush(Qt::NoBrush);
        switch (a_kind) {
        case Sidebar:
            p->drawRoundedRect(QRectF(2.5, 3.5, 11, 9), 1.2, 1.2);
            p->drawLine(QPointF(6, 3.5), QPointF(6, 12.5));
            break;
        case Previous: p->drawPolyline(QPolygonF{QPointF(4, 10), QPointF(8, 6), QPointF(12, 10)}); break;
        case Next: p->drawPolyline(QPolygonF{QPointF(4, 6), QPointF(8, 10), QPointF(12, 6)}); break;
        case Minus: p->drawLine(QPointF(4, 8), QPointF(12, 8)); break;
        case Plus:
            p->drawLine(QPointF(4, 8), QPointF(12, 8));
            p->drawLine(QPointF(8, 4), QPointF(8, 12));
            break;
        case FitPage:
            // A page, its corners pointing out.
            p->drawRect(QRectF(5, 4.5, 6, 7));
            p->drawPolyline(QPolygonF{QPointF(1.5, 4), QPointF(1.5, 1.5), QPointF(4, 1.5)});
            p->drawPolyline(QPolygonF{QPointF(12, 1.5), QPointF(14.5, 1.5), QPointF(14.5, 4)});
            p->drawPolyline(QPolygonF{QPointF(1.5, 12), QPointF(1.5, 14.5), QPointF(4, 14.5)});
            p->drawPolyline(QPolygonF{QPointF(12, 14.5), QPointF(14.5, 14.5), QPointF(14.5, 12)});
            break;
        case Info:
            p->drawEllipse(QPointF(8, 8), 6, 6);
            p->drawLine(QPointF(8, 7.2), QPointF(8, 11.5));
            p->setBrush(c);
            p->setPen(Qt::NoPen);
            p->drawEllipse(QPointF(8, 4.8), 0.9, 0.9);
            break;
        case Find:
            p->drawEllipse(QPointF(7, 7), 3.8, 3.8);
            p->drawLine(QPointF(9.8, 9.8), QPointF(13, 13));
            break;
        case More:
            p->setBrush(c);
            p->setPen(Qt::NoPen);
            for (qreal x : {4.0, 8.0, 12.0}) p->drawEllipse(QPointF(x, 8), 1.2, 1.2);
            break;
        case Close:
            p->drawLine(QPointF(4.5, 4.5), QPointF(11.5, 11.5));
            p->drawLine(QPointF(11.5, 4.5), QPointF(4.5, 11.5));
            break;
        }
        p->restore();
    }
    QPixmap pixmap(const QSize& size, QIcon::Mode mode, QIcon::State state) override
    {
        QPixmap pm(size);
        pm.fill(Qt::transparent);
        QPainter p(&pm);
        paint(&p, QRect(QPoint(0, 0), size), mode, state);
        return pm;
    }

private:
    Kind a_kind;
};

QIcon glyph(Glyph::Kind kind)
{
    return QIcon(new Glyph(kind));
}

QToolButton* toolButton(QWidget* parent, const QIcon& icon, const QString& tip)
{
    auto* b = new QToolButton(parent);
    b->setIcon(icon);
    b->setToolTip(tip);
    b->setAutoRaise(true);
    b->setIconSize(QSize(16, 16));
    b->setFocusPolicy(Qt::NoFocus);
    b->setProperty("docxTool", true);
    return b;
}

// The usual scales, as the zoom box lists them.
const QList<int> kScales{10, 25, 50, 75, 100, 125, 150, 200, 300, 400, 600, 800};

} // namespace

// ---------------------------------------------------------------------------
// PageView

namespace qucs_s::docx {

PageView::PageView(QWidget* parent) : QAbstractScrollArea(parent)
{
    setObjectName(QStringLiteral("docxPages"));
    setFrameShape(QFrame::NoFrame);
    setFocusPolicy(Qt::StrongFocus);
    // (Some 300 MB of drawn pages at most, the least recent let go.)
    a_cache.setMaxCost(300 * 1024);
    viewport()->setAutoFillBackground(false);
    verticalScrollBar()->setSingleStep(24);
    horizontalScrollBar()->setSingleStep(24);
}

void PageView::setDocument(std::shared_ptr<const Document> document)
{
    a_document = std::move(document);
    a_tops.clear();
    qreal y = 0;
    for (int i = 0; i < pageCount(); ++i) {
        a_tops << y;
        y += a_document->pageSize(i).height();
    }
    a_tops << y;   // (the end of the last)
    clearCache();
    restore(ViewState());
}

int PageView::pageCount() const
{
    return a_document != nullptr ? a_document->pageCount() : 0;
}

QSizeF PageView::sizeOf(int index) const
{
    return a_document != nullptr ? a_document->pageSize(index) : QSizeF();
}

PageView::ViewState PageView::state() const
{
    ViewState s;
    s.fit = a_fit;
    s.zoom = a_zoom;
    s.page = a_current;
    const QRectF r = contentRect(a_current);
    if (r.height() > 0) s.down = (verticalScrollBar()->value() - r.top()) / r.height();
    s.across = horizontalScrollBar()->maximum() > 0 ? qreal(horizontalScrollBar()->value()) / horizontalScrollBar()->maximum() : 0;
    return s;
}

void PageView::restore(const ViewState& s)
{
    const qreal zoomWas = a_zoom;
    a_fit = s.fit;
    if (s.fit == Fit::None) a_zoom = std::clamp(s.zoom, MinZoom, MaxZoom);
    const int page = std::clamp(s.page, 0, std::max(0, pageCount() - 1));
    a_current = page;   // (Fit Page fits the page that will be shown)
    relayout();
    const QRectF r = contentRect(page);
    verticalScrollBar()->setValue(held(std::round(r.top() + s.down * r.height())));
    horizontalScrollBar()->setValue(held(std::round(s.across * horizontalScrollBar()->maximum())));
    emit currentPageChanged(page);
    if (!qFuzzyCompare(a_zoom, zoomWas)) emit zoomChanged(a_zoom);
    viewport()->update();
}

void PageView::clearCache()
{
    a_cache.clear();
}

void PageView::setPenActive(bool active)
{
    if (active == a_pen) return;
    a_pen = active;
    // Put down mid-stroke: the stroke let go, what an eraser took kept.
    if (!active && (a_inking || a_erasing)) {
        if (a_erasing && a_erased) a_drawing.changed(a_beforeErase);
        a_inking = a_erasing = a_erased = false;
        a_stroke = markup::Stroke();
        a_inkPage = -1;
        emit drawingChanged();
    }
    viewport()->setCursor(active ? Qt::CrossCursor : Qt::ArrowCursor);
    viewport()->update();
    emit penActiveChanged(active);
}

void PageView::addStroke(const markup::Stroke& stroke)
{
    if (stroke.points.isEmpty()) return;
    a_drawing.add(stroke);
    viewport()->update();
    emit drawingChanged();
}

bool PageView::undoDrawing()
{
    if (!a_drawing.undo()) return false;
    viewport()->update();
    emit drawingChanged();
    return true;
}

bool PageView::clearDrawing(int index)
{
    if (!a_drawing.clear(index < 0 ? QString() : partOf(index))) return false;
    viewport()->update();
    emit drawingChanged();
    return true;
}

QPointF PageView::toPage(int index, QPointF pos) const
{
    const QRectF r(pageRect(index));
    const qreal w = sizeOf(index).width();
    const qreal scale = w > 0 ? r.width() / w : 1;
    return (pos - r.topLeft()) / scale;
}

QPointF PageView::toViewport(int index, QPointF point) const
{
    const QRectF r(pageRect(index));
    const qreal w = sizeOf(index).width();
    const qreal scale = w > 0 ? r.width() / w : 1;
    return r.topLeft() + point * scale;
}

QRectF PageView::contentRect(int index) const
{
    if (index < 0 || index >= pageCount() || index >= a_tops.size()) return QRectF();
    const QSizeF s = sizeOf(index) * a_zoom;
    const qreal x = std::max(qreal(Gap), (a_content.width() - s.width()) / 2);
    return QRectF(x, Gap + index * Gap + a_tops.at(index) * a_zoom, s.width(), s.height());
}

QRect PageView::pageRect(int index) const
{
    const QRectF r = contentRect(index).translated(-horizontalScrollBar()->value(), -verticalScrollBar()->value());
    // (Held within an int, for a page far out of sight.)
    return QRectF(std::clamp(r.x(), -2.0e9, 2.0e9), std::clamp(r.y(), -2.0e9, 2.0e9), std::min(r.width(), 1.0e9), std::min(r.height(), 1.0e9))
        .toAlignedRect();
}

int PageView::firstBelow(qreal y) const
{
    // The pages' bottoms grow with their index: the first below y, by
    // halves.
    int lo = 0, hi = pageCount() - 1;
    while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if (contentRect(mid).bottom() < y) lo = mid + 1;
        else hi = mid;
    }
    return std::max(0, lo);
}

int PageView::pageAt(QPoint pos) const
{
    if (pageCount() == 0) return -1;
    const int near = firstBelow(pos.y() + verticalScrollBar()->value());
    for (int i = std::max(0, near - 1); i <= std::min(pageCount() - 1, near + 1); ++i)
        if (pageRect(i).contains(pos)) return i;
    return -1;
}

void PageView::relayout()
{
    if (a_relaying) return;
    a_relaying = true;
    const QSize view = viewport()->size();
    const int n = pageCount();
    if (n > 0 && a_fit != Fit::None) {
        const QSizeF widest = a_document->largestPageSize();
        const qreal width = std::max(40, view.width() - 2 * Gap);
        qreal zoom = width / std::max(1.0, widest.width());
        if (a_fit == Fit::Page) {
            const QSizeF s = sizeOf(std::clamp(a_current, 0, n - 1));
            zoom = std::min(width / std::max(1.0, s.width()), std::max(40, view.height() - 2 * Gap) / std::max(1.0, s.height()));
        }
        zoom = std::clamp(zoom, MinZoom, MaxZoom);
        if (!qFuzzyCompare(zoom, a_zoom)) {
            a_zoom = zoom;
            emit zoomChanged(a_zoom);
        }
    }
    const qreal widest = n > 0 ? a_document->largestPageSize().width() * a_zoom : 0;
    const qreal tall = n > 0 && !a_tops.isEmpty() ? a_tops.last() * a_zoom : 0;
    a_content = QSize(std::max(view.width(), held(std::ceil(widest)) + 2 * Gap), held(Gap + std::ceil(tall + n * Gap)));
    horizontalScrollBar()->setRange(0, std::max(0, a_content.width() - view.width()));
    horizontalScrollBar()->setPageStep(view.width());
    verticalScrollBar()->setRange(0, std::max(0, a_content.height() - view.height()));
    verticalScrollBar()->setPageStep(view.height());
    a_relaying = false;
}

void PageView::setZoom(qreal zoom)
{
    zoom = std::clamp(zoom, MinZoom, MaxZoom);
    const int keep = a_current;
    // The page in sight kept in sight, where it was.
    const QRect before = pageRect(keep);
    const qreal offset = before.isValid() && before.height() > 0 ? qreal(-before.top()) / before.height() : 0;
    a_fit = Fit::None;
    const bool changed = !qFuzzyCompare(zoom, a_zoom);
    a_zoom = zoom;
    relayout();
    const QRectF after = contentRect(keep);
    verticalScrollBar()->setValue(held(std::max(after.top() - Gap, after.top() + offset * after.height())));
    // (And it stays the page shown, wherever a third of the view is.)
    if (a_current != keep && keep < pageCount()) {
        a_current = keep;
        emit currentPageChanged(keep);
    }
    if (changed) emit zoomChanged(a_zoom);
    viewport()->update();
}

void PageView::zoomStep(bool in)
{
    const qreal now = a_zoom * 100;
    int next = in ? kScales.last() : kScales.first();
    if (in) {
        for (int s : kScales)
            if (s > now + 0.5) {
                next = s;
                break;
            }
    } else {
        for (int i = int(kScales.size()) - 1; i >= 0; --i)
            if (kScales.at(i) < now - 0.5) {
                next = kScales.at(i);
                break;
            }
    }
    setZoom(next / 100.0);
}

void PageView::setFit(Fit fit)
{
    a_fit = fit;
    const int keep = a_current;
    relayout();
    goToPage(keep);
    viewport()->update();
}

void PageView::goToPage(int index)
{
    if (pageCount() == 0) return;
    index = std::clamp(index, 0, pageCount() - 1);
    // (Fit Page: as large as this page goes.)
    if (a_fit == Fit::Page && index != a_current) {
        a_current = index;
        relayout();
    }
    verticalScrollBar()->setValue(held(contentRect(index).top() - Gap));
    if (a_current != index) a_current = index;
    emit currentPageChanged(index);
    viewport()->update();
}

void PageView::centerOn(int index, QPointF point)
{
    if (pageCount() == 0) return;
    index = std::clamp(index, 0, pageCount() - 1);
    // (Fit Page: as large as this page goes.)
    if (a_fit == Fit::Page && index != a_current) {
        a_current = index;
        relayout();
    }
    const QSize view = viewport()->size();
    const QPointF at = contentRect(index).topLeft() + point * a_zoom;
    horizontalScrollBar()->setValue(held(std::round(at.x() - view.width() / 2.0)));
    verticalScrollBar()->setValue(held(std::round(at.y() - view.height() / 2.0)));
    // (The page asked is the current one, wherever the view's middle is.)
    if (a_current != index) {
        a_current = index;
        emit currentPageChanged(index);
    }
    viewport()->update();
}

void PageView::showRegion(int index, const QRectF& region)
{
    if (pageCount() == 0 || region.isEmpty()) return;
    index = std::clamp(index, 0, pageCount() - 1);
    const QSize view = viewport()->size();
    const qreal zoom = std::clamp(std::min((view.width() - 2.0 * Gap) / region.width(), (view.height() - 2.0 * Gap) / region.height()), MinZoom, MaxZoom);
    a_fit = Fit::None;
    const bool changed = !qFuzzyCompare(zoom, a_zoom);
    a_zoom = zoom;
    relayout();
    const QPointF middle = contentRect(index).topLeft() + region.center() * a_zoom;
    horizontalScrollBar()->setValue(held(std::round(middle.x() - view.width() / 2.0)));
    verticalScrollBar()->setValue(held(std::round(middle.y() - view.height() / 2.0)));
    if (a_current != index) {
        a_current = index;
        emit currentPageChanged(index);
    }
    if (changed) emit zoomChanged(a_zoom);
    viewport()->update();
}

void PageView::updateCurrent()
{
    if (pageCount() == 0) return;
    const int y = verticalScrollBar()->value() + viewport()->height() / 3;
    const int index = std::clamp(firstBelow(y - Gap / 2.0), 0, pageCount() - 1);
    if (index != a_current) {
        a_current = index;
        emit currentPageChanged(index);
    }
}

QString PageView::keyOf(int index, qreal scale, const QRect& piece)
{
    return QStringLiteral("%1:%2:%3:%4").arg(index).arg(scale, 0, 'f', 4).arg(piece.x()).arg(piece.y());
}

QImage PageView::drawn(int index, qreal scale, const QRect& piece)
{
    const QString key = keyOf(index, scale, piece);
    if (QImage* kept = a_cache.object(key)) return *kept;
    QImage image = a_document->render(index, scale, piece);
    ++a_drawn;
    if (!image.isNull()) a_cache.insert(key, new QImage(image), std::max<qsizetype>(1, image.sizeInBytes() / 1024));
    return image;
}

QList<QRect> PageView::piecesOf(const QRect& r, const QSize& full) const
{
    if (qint64(full.width()) * full.height() <= WholePagePixels) return {QRect(QPoint(0, 0), full)};
    const QRectF seen = QRectF(r).intersected(QRectF(viewport()->rect()));
    if (seen.isEmpty() || r.width() <= 0 || r.height() <= 0) return {};
    const qreal kx = full.width() / qreal(r.width()), ky = full.height() / qreal(r.height());
    const QRect part = QRectF((seen.left() - r.left()) * kx, (seen.top() - r.top()) * ky, seen.width() * kx, seen.height() * ky).toAlignedRect()
                       & QRect(QPoint(0, 0), full);
    QList<QRect> out;
    for (int y = part.top() / Tile; y <= part.bottom() / Tile; ++y)
        for (int x = part.left() / Tile; x <= part.right() / Tile; ++x) out << (QRect(x * Tile, y * Tile, Tile, Tile) & QRect(QPoint(0, 0), full));
    return out;
}

void PageView::paintEvent(QPaintEvent*)
{
    QPainter p(viewport());
    const QColor back = palette().color(QPalette::Window).darker(palette().color(QPalette::Window).lightness() > 128 ? 112 : 70);
    p.fillRect(viewport()->rect(), back);
    if (pageCount() == 0) return;
    const qreal dpr = devicePixelRatioF();
    const qreal scale = a_zoom * dpr;
    QElapsedTimer clock;
    clock.start();
    bool later = false;
    for (int i = firstBelow(verticalScrollBar()->value()); i < pageCount(); ++i) {
        const QRect r = pageRect(i);
        if (r.bottom() < 0) continue;
        if (r.top() > viewport()->height()) break;
        // A shadow, the page on it.
        p.fillRect(r.translated(2, 3), QColor(0, 0, 0, 50));
        p.fillRect(r, Qt::white);
        const QSize full = a_document->pixels(i, scale);
        const qreal kx = full.width() / qreal(std::max(1, r.width())), ky = full.height() / qreal(std::max(1, r.height()));
        for (const QRect& piece : piecesOf(r, full)) {
            // (A quarter second of drawing at most a frame: the rest the
            // next.)
            if (!a_cache.contains(keyOf(i, scale, piece)) && clock.elapsed() >= 250) {
                later = true;
                continue;
            }
            const QImage image = drawn(i, scale, piece);
            if (image.isNull()) continue;
            p.drawImage(QRectF(r.left() + piece.left() / kx, r.top() + piece.top() / ky, piece.width() / kx, piece.height() / ky), image);
        }
        // What the pen drew on it, and the stroke being drawn there - no
        // further than its edges.
        QList<markup::Stroke> strokes = a_drawing.on(partOf(i));
        if (a_inking && a_inkPage == i) strokes << a_stroke;
        if (!strokes.isEmpty()) {
            const QRectF shown(r);
            const qreal k = shown.width() / std::max(1.0, sizeOf(i).width());
            p.save();
            p.setClipRect(shown);
            markup::paint(p, strokes, [&shown, k](QPointF pt) { return shown.topLeft() + pt * k; }, k);
            p.restore();
        }
    }
    if (later) QTimer::singleShot(0, viewport(), qOverload<>(&QWidget::update));
}

void PageView::resizeEvent(QResizeEvent* event)
{
    // The page in sight kept, where it was in the view, whatever the zoom.
    const ViewState was = state();
    QAbstractScrollArea::resizeEvent(event);
    restore(was);
}

void PageView::scrollContentsBy(int, int)
{
    updateCurrent();
    viewport()->update();
}

void PageView::wheelEvent(QWheelEvent* event)
{
    if (event->modifiers() & Qt::ControlModifier) {
        const int steps = event->angleDelta().y();
        if (steps != 0) zoomStep(steps > 0);
        event->accept();
        return;
    }
    QAbstractScrollArea::wheelEvent(event);
}

void PageView::keyPressEvent(QKeyEvent* event)
{
    if (a_pen && event->matches(QKeySequence::Undo)) {
        undoDrawing();
        return;
    }
    // One thing at a time: the stroke being drawn, then the pen.
    if (event->key() == Qt::Key_Escape && event->modifiers() == Qt::NoModifier && (a_inking || a_pen)) {
        if (a_inking) {
            a_inking = false;
            a_stroke = markup::Stroke();
            a_inkPage = -1;
            viewport()->update();
        } else {
            setPenActive(false);
        }
        return;
    }
    switch (event->key()) {
    case Qt::Key_Home: goToPage(0); return;
    case Qt::Key_End: goToPage(pageCount() - 1); return;
    default: break;
    }
    QAbstractScrollArea::keyPressEvent(event);
}

void PageView::contextMenuEvent(QContextMenuEvent* event)
{
    emit menuRequested(event->globalPos(), pageAt(event->pos()));
}

void PageView::mousePressEvent(QMouseEvent* event)
{
    if (!a_pen || event->button() != Qt::LeftButton || a_document == nullptr || a_inking || a_erasing) {
        QAbstractScrollArea::mousePressEvent(event);
        return;
    }
    const int page = pageAt(event->position().toPoint());
    if (page < 0) return;
    setFocus();
    a_inkPage = page;
    const markup::Pen pen = markup::currentPen();
    if (pen.tool == markup::Tool::Eraser) {
        a_erasing = true;
        a_erased = false;
        a_beforeErase = a_drawing.strokes();
        eraseAt(event->position());
    } else {
        const qreal scale = QRectF(pageRect(page)).width() / std::max(1.0, sizeOf(page).width());
        a_stroke = markup::begin(pen, partOf(page), toPage(page, event->position()), scale);
        a_inking = true;
        viewport()->update();
    }
    event->accept();
}

void PageView::eraseAt(QPointF pos)
{
    const qreal scale = QRectF(pageRect(a_inkPage)).width() / std::max(1.0, sizeOf(a_inkPage).width());
    bool erased = false;
    while (a_drawing.eraseAt(partOf(a_inkPage), toPage(a_inkPage, pos), markup::EraserReach / scale)) erased = true;
    if (erased) {
        a_erased = true;
        viewport()->update();
        emit drawingChanged();
    }
}

void PageView::mouseMoveEvent(QMouseEvent* event)
{
    // The pen and the eraser follow every move; a stroke goes on past its
    // page's edge, drawn as far as the edge.
    if (a_inking) {
        const QRectF r(pageRect(a_inkPage));
        const qreal scale = r.width() / std::max(1.0, sizeOf(a_inkPage).width());
        if (QLineF(r.topLeft() + a_stroke.points.last() * scale, event->position()).length() >= markup::LeastStep) {
            a_stroke.points << toPage(a_inkPage, event->position());
            viewport()->update();
        }
        return;
    }
    if (a_erasing) {
        eraseAt(event->position());
        return;
    }
    QAbstractScrollArea::mouseMoveEvent(event);
}

void PageView::mouseReleaseEvent(QMouseEvent* event)
{
    if ((a_inking || a_erasing) && event->button() == Qt::LeftButton) {
        if (a_inking) a_drawing.add(a_stroke);
        else if (a_erased) a_drawing.changed(a_beforeErase);
        a_stroke = markup::Stroke();
        a_inking = a_erasing = a_erased = false;
        a_beforeErase.clear();
        a_inkPage = -1;
        viewport()->update();
        emit drawingChanged();
        return;
    }
    QAbstractScrollArea::mouseReleaseEvent(event);
}

void PageView::mouseDoubleClickEvent(QMouseEvent* event)
{
    // With the pen up a double click is two presses of it.
    if (a_pen) {
        mousePressEvent(event);
        return;
    }
    QAbstractScrollArea::mouseDoubleClickEvent(event);
}

bool PageView::event(QEvent* event)
{
    // Escape is the window's too (it ends a schematic's mode): with the pen
    // up, the view's.
    if (event->type() == QEvent::ShortcutOverride) {
        auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_Escape && key->modifiers() == Qt::NoModifier && (a_pen || a_inking)) {
            event->accept();
            return true;
        }
    }
    return QAbstractScrollArea::event(event);
}

bool PageView::viewportEvent(QEvent* event)
{
    // A pinch zooms.
    if (event->type() == QEvent::NativeGesture) {
        auto* g = static_cast<QNativeGestureEvent*>(event);
        if (g->gestureType() == Qt::ZoomNativeGesture) {
            setZoom(a_zoom * (1 + g->value()));
            return true;
        }
    }
    return QAbstractScrollArea::viewportEvent(event);
}

} // namespace qucs_s::docx

// ---------------------------------------------------------------------------
// DocxDoc

DocxDoc::DocxDoc(QucsApp* app, const QString& name) : QFrame(), QucsDoc(app, name)
{
    // No dataset, no data display, no script: it is not simulated.
    a_DataSet.clear();
    a_DataDisplay.clear();
    a_Script.clear();
    a_source = a_DocName;
    buildUi();
    a_thumbTimer = new QTimer(this);
    a_thumbTimer->setInterval(0);
    connect(a_thumbTimer, &QTimer::timeout, this, &DocxDoc::renderSomeThumbnails);

    a_watcher = new QFileSystemWatcher(this);
    a_reloadTimer = new QTimer(this);
    a_reloadTimer->setSingleShot(true);
    a_reloadTimer->setInterval(400);
    connect(a_reloadTimer, &QTimer::timeout, this, [this] {
        if (QFileInfo::exists(a_DocName)) reload();
    });
    connect(a_watcher, &QFileSystemWatcher::fileChanged, this, [this] {
        // Written anew (maybe replaced): watched again, read when it is done.
        if (QFileInfo::exists(a_DocName)) {
            if (!a_watcher->files().contains(a_DocName)) a_watcher->addPath(a_DocName);
            a_reloadTimer->start();
            return;
        }
        // Deleted - to be written again: its folder watched until it is
        // there again, shown as it was meanwhile.
        const QString folder = QFileInfo(a_DocName).absolutePath();
        if (!a_watcher->directories().contains(folder)) a_watcher->addPath(folder);
        if (a_App != nullptr)
            a_App->statusBar()->showMessage(tr("%1 was deleted: it is shown as it was, and read again when it is written again.")
                                                .arg(QFileInfo(a_DocName).fileName()),
                                            8000);
    });
    connect(a_watcher, &QFileSystemWatcher::directoryChanged, this, [this](const QString& folder) {
        if (!QFileInfo::exists(a_DocName)) return;
        a_watcher->removePath(folder);
        if (!a_watcher->files().contains(a_DocName)) a_watcher->addPath(a_DocName);
        a_reloadTimer->start();
    });
}

DocxDoc::~DocxDoc() = default;

void DocxDoc::buildUi()
{
    setFrameShape(QFrame::NoFrame);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // The toolbar.
    a_toolbar = new QWidget(this);
    a_toolbar->setObjectName(QStringLiteral("docxToolbar"));
    auto* bar = new QHBoxLayout(a_toolbar);
    bar->setContentsMargins(6, 3, 6, 3);
    bar->setSpacing(2);
    a_sidebarButton = toolButton(a_toolbar, glyph(Glyph::Sidebar), tr("The pages' thumbnails and the headings"));
    a_sidebarButton->setCheckable(true);
    a_prevButton = toolButton(a_toolbar, glyph(Glyph::Previous), tr("The page before"));
    a_nextButton = toolButton(a_toolbar, glyph(Glyph::Next), tr("The next page"));
    a_pageField = new QLineEdit(a_toolbar);
    a_pageField->setObjectName(QStringLiteral("docxPageField"));
    a_pageField->setFixedWidth(fontMetrics().horizontalAdvance(QStringLiteral("00000")) + 12);
    a_pageField->setAlignment(Qt::AlignCenter);
    a_pageField->setToolTip(tr("The page in sight: type a number and press Return to go to it"));
    a_pageField->setAccessibleName(tr("Page"));
    a_pageCount = new QLabel(a_toolbar);
    a_zoomOutButton = toolButton(a_toolbar, glyph(Glyph::Minus), tr("Zoom out"));
    a_zoomInButton = toolButton(a_toolbar, glyph(Glyph::Plus), tr("Zoom in"));
    a_zoomBox = new QComboBox(a_toolbar);
    a_zoomBox->setEditable(true);
    a_zoomBox->setInsertPolicy(QComboBox::NoInsert);
    a_zoomBox->addItem(tr("Fit Width"), -1.0);
    a_zoomBox->addItem(tr("Fit Page"), -2.0);
    for (int z : kScales) a_zoomBox->addItem(QStringLiteral("%1%").arg(z), z / 100.0);
    a_zoomBox->setMinimumContentsLength(9);
    a_zoomBox->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    a_zoomBox->setFocusPolicy(Qt::ClickFocus);
    a_zoomBox->setToolTip(tr("The zoom: pick a fit or a scale, or type one"));
    a_zoomBox->setAccessibleName(tr("Zoom"));
    a_penButton = new markup::PenButton(tr("Page"), a_toolbar);
    a_penButton->setProperty("docxTool", true);
    a_penButton->setFocusPolicy(Qt::NoFocus);
    // Fit Width and Fit Page beside the pen (Fit Width in the layout tab's
    // Fit icon, as the PDF and presentation viewers have it).
    a_fitWidthButton = toolButton(a_toolbar, LayoutDoc::toolIcon(LayoutDoc::ToolIcon::Fit), tr("Fit Width: the pages as wide as the view"));
    a_fitWidthButton->setObjectName(QStringLiteral("docxFitWidth"));
    a_fitWidthButton->setAccessibleName(tr("Fit Width"));
    a_fitPageButton = toolButton(a_toolbar, glyph(Glyph::FitPage), tr("Fit Page: the page in sight whole in the view"));
    a_fitPageButton->setObjectName(QStringLiteral("docxFitPage"));
    a_fitPageButton->setAccessibleName(tr("Fit Page"));
    a_notShownButton = toolButton(a_toolbar, glyph(Glyph::Info), tr("What of the document is not drawn as Word draws it"));
    a_notShownButton->setObjectName(QStringLiteral("docxNotShown"));
    a_notShownButton->setAccessibleName(tr("Not shown as in Word"));
    a_notShownButton->setPopupMode(QToolButton::InstantPopup);
    a_notShownButton->setMenu(new QMenu(a_notShownButton));
    a_findButton = toolButton(a_toolbar, glyph(Glyph::Find), tr("Find in the document's text (Ctrl+F)"));
    a_menuButton = toolButton(a_toolbar, glyph(Glyph::More), tr("More"));
    a_menuButton->setPopupMode(QToolButton::InstantPopup);
    a_moreMenu = new QMenu(a_menuButton);
    fillMenu(a_moreMenu);
    a_menuButton->setMenu(a_moreMenu);

    bar->addWidget(a_sidebarButton);
    bar->addSpacing(8);
    bar->addWidget(a_prevButton);
    bar->addWidget(a_nextButton);
    bar->addWidget(a_pageField);
    bar->addWidget(a_pageCount);
    bar->addSpacing(12);
    bar->addWidget(a_zoomOutButton);
    bar->addWidget(a_zoomBox);
    bar->addWidget(a_zoomInButton);
    bar->addStretch(1);
    bar->addWidget(a_notShownButton);
    bar->addWidget(a_penButton);
    bar->addWidget(a_fitWidthButton);
    bar->addWidget(a_fitPageButton);
    bar->addWidget(a_findButton);
    bar->addWidget(a_menuButton);
    layout->addWidget(a_toolbar);

    // The search bar, below it while searching.
    a_searchBar = new QWidget(this);
    a_searchBar->setObjectName(QStringLiteral("docxSearch"));
    auto* search = new QHBoxLayout(a_searchBar);
    search->setContentsMargins(6, 3, 6, 3);
    a_searchField = new QLineEdit(a_searchBar);
    a_searchField->setPlaceholderText(tr("Find in the document"));
    a_searchField->setAccessibleName(tr("Find"));
    a_searchField->setClearButtonEnabled(true);
    a_searchLabel = new QLabel(a_searchBar);
    auto* up = toolButton(a_searchBar, glyph(Glyph::Previous), tr("The page with it before (Shift+Return)"));
    auto* down = toolButton(a_searchBar, glyph(Glyph::Next), tr("The next page with it (Return)"));
    auto* closeSearch = toolButton(a_searchBar, glyph(Glyph::Close), tr("Close the find bar (Escape)"));
    search->addWidget(a_searchField, 1);
    search->addWidget(a_searchLabel);
    search->addWidget(up);
    search->addWidget(down);
    search->addWidget(closeSearch);
    a_searchBar->hide();
    layout->addWidget(a_searchBar);
    connect(a_searchField, &QLineEdit::textChanged, this, [this](const QString& text) { find(text); });
    connect(a_searchField, &QLineEdit::returnPressed, this, [this] { findNext(QApplication::keyboardModifiers() & Qt::ShiftModifier); });
    connect(up, &QToolButton::clicked, this, [this] { findNext(true); });
    connect(down, &QToolButton::clicked, this, [this] { findNext(false); });
    connect(closeSearch, &QToolButton::clicked, this, &DocxDoc::hideSearch);
    a_searchField->installEventFilter(this);

    // The body: thumbnails and headings | pages.
    a_stack = new QStackedWidget(this);
    auto* splitter = new QSplitter(Qt::Horizontal, a_stack);
    splitter->setChildrenCollapsible(false);
    a_side = new QTabWidget(splitter);
    a_side->setObjectName(QStringLiteral("docxSide"));
    a_side->setDocumentMode(true);
    a_thumbnails = new QListWidget(a_side);
    a_thumbnails->setObjectName(QStringLiteral("docxThumbnails"));
    a_thumbnails->setAccessibleName(tr("Pages"));
    a_thumbnails->setViewMode(QListView::IconMode);
    a_thumbnails->setFlow(QListView::TopToBottom);
    a_thumbnails->setWrapping(false);
    a_thumbnails->setMovement(QListView::Static);
    a_thumbnails->setResizeMode(QListView::Adjust);
    a_thumbnails->setIconSize(QSize(ThumbnailWidth, ThumbnailWidth * 11 / 8));
    a_thumbnails->setSpacing(6);
    a_thumbnails->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    a_headings = new QTreeWidget(a_side);
    a_headings->setObjectName(QStringLiteral("docxHeadings"));
    a_headings->setAccessibleName(tr("Headings"));
    a_headings->setHeaderHidden(true);
    a_headings->setColumnCount(2);
    a_headings->header()->setStretchLastSection(false);
    a_headings->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    a_headings->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    a_side->addTab(a_thumbnails, tr("Pages"));
    a_side->addTab(a_headings, tr("Headings"));
    a_side->setMinimumWidth(ThumbnailWidth + 40);
    a_view = new PageView(splitter);
    splitter->addWidget(a_side);
    splitter->addWidget(a_view);
    splitter->setStretchFactor(0, 0);
    splitter->setStretchFactor(1, 1);
    splitter->setSizes({ThumbnailWidth + 60, 100000});
    a_problemLabel = new QLabel(a_stack);
    a_problemLabel->setAlignment(Qt::AlignCenter);
    a_problemLabel->setWordWrap(true);
    a_problemLabel->setMargin(24);
    a_stack->addWidget(splitter);
    a_stack->addWidget(a_problemLabel);
    layout->addWidget(a_stack, 1);

    setSidebarShown(QucsSettingsFile().value(QLatin1String(kSidebarKey), true).toBool());

    connect(a_sidebarButton, &QToolButton::toggled, this, [this](bool on) {
        setSidebarShown(on);
        QucsSettingsFile().setValue(QLatin1String(kSidebarKey), on);
    });
    connect(a_prevButton, &QToolButton::clicked, this, &DocxDoc::previousPage);
    connect(a_nextButton, &QToolButton::clicked, this, &DocxDoc::nextPage);
    connect(a_pageField, &QLineEdit::returnPressed, this, [this] {
        bool ok = false;
        const int n = a_pageField->text().trimmed().toInt(&ok);
        if (ok) goToPage(n - 1);
        updatePageField();
        a_view->setFocus();
    });
    connect(a_zoomOutButton, &QToolButton::clicked, this, [this] { a_view->zoomStep(false); });
    connect(a_zoomInButton, &QToolButton::clicked, this, [this] { a_view->zoomStep(true); });
    connect(a_fitWidthButton, &QToolButton::clicked, this, [this] { a_view->setFit(PageView::Fit::Width); });
    connect(a_fitPageButton, &QToolButton::clicked, this, [this] { a_view->setFit(PageView::Fit::Page); });
    connect(a_zoomBox, &QComboBox::activated, this, [this](int i) {
        const double v = a_zoomBox->itemData(i).toDouble();
        if (v == -1.0) a_view->setFit(PageView::Fit::Width);
        else if (v == -2.0) a_view->setFit(PageView::Fit::Page);
        else if (v > 0) a_view->setZoom(v);
        updateZoomBox();
        a_view->setFocus();
    });
    connect(a_zoomBox->lineEdit(), &QLineEdit::returnPressed, this, [this] {
        QString t = a_zoomBox->currentText().trimmed();
        t.remove(QLatin1Char('%'));
        bool ok = false;
        const double v = t.toDouble(&ok);
        if (ok && v > 0) a_view->setZoom(v / 100);
        updateZoomBox();
        a_view->setFocus();
    });
    connect(a_findButton, &QToolButton::clicked, this, &DocxDoc::showSearch);
    connect(a_view, &PageView::currentPageChanged, this, [this](int index) {
        updatePageField();
        if (a_thumbnails->currentRow() != index) {
            const QSignalBlocker block(a_thumbnails);
            a_thumbnails->setCurrentRow(index);
        }
        updateHeading();
        emit currentPageChanged(index);
    });
    connect(a_view, &PageView::zoomChanged, this, &DocxDoc::updateZoomBox);
    connect(a_view, &PageView::menuRequested, this, &DocxDoc::showMenu);
    // The pen taken up and put down; its menu's undo and clearing.
    connect(a_penButton, &QToolButton::toggled, this, [this](bool on) {
        a_view->setPenActive(on);
        a_view->setFocus();
    });
    connect(a_view, &PageView::penActiveChanged, this, [this](bool on) {
        const QSignalBlocker block(a_penButton);
        a_penButton->setChecked(on);
    });
    a_penButton->setColorChooser([this](const QColor& now) {
        const InADialog inADialog(this);   // (not freed under its own dialog)
        return QColorDialog::getColor(now, this, tr("The Pen's Colour"));
    });
    connect(a_penButton, &markup::PenButton::undoRequested, this, [this] { a_view->undoDrawing(); });
    connect(a_penButton, &markup::PenButton::clearPartRequested, this, [this] { a_view->clearDrawing(a_view->currentPage()); });
    connect(a_penButton, &markup::PenButton::clearAllRequested, this, [this] { a_view->clearDrawing(-1); });
    connect(a_view, &PageView::drawingChanged, this, &DocxDoc::updatePen);
    connect(a_view, &PageView::currentPageChanged, this, &DocxDoc::updatePen);
    connect(a_thumbnails, &QListWidget::currentRowChanged, this, [this](int row) {
        if (row >= 0 && row != a_view->currentPage()) a_view->goToPage(row);
    });
    connect(a_headings, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem* item) {
        const int page = item->data(0, Qt::UserRole).toInt();
        if (page != a_view->currentPage()) a_view->goToPage(page);
    });
    restyle();
}

void DocxDoc::restyle()
{
    const QPalette pal = palette();
    const QColor line = pal.color(QPalette::Mid);
    const QString sheet = QStringLiteral(
                              "#docxToolbar { border-bottom: 1px solid %1; }"
                              "#docxSearch { border-bottom: 1px solid %1; }"
                              "QToolButton[docxTool=\"true\"] { padding: 3px; border: none; border-radius: 4px; }"
                              "QToolButton[docxTool=\"true\"]:hover { background: %2; }"
                              "QToolButton[docxTool=\"true\"]:checked { background: %3; }"
                              "QToolButton[docxTool=\"true\"]::menu-indicator { image: none; }")
                              .arg(line.name(), pal.color(QPalette::Midlight).name(), pal.color(QPalette::Mid).name())
        + qucs_s::apptheme::menuButtonRules(QStringLiteral("QToolButton[docxTool=\"true\"]"));
    if (sheet != styleSheet()) setStyleSheet(sheet);
    if (a_view != nullptr) a_view->viewport()->update();
}

void DocxDoc::changeEvent(QEvent* event)
{
    QFrame::changeEvent(event);
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::ApplicationPaletteChange)
        QTimer::singleShot(0, this, &DocxDoc::restyle);
}

bool DocxDoc::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == a_searchField && event->type() == QEvent::KeyPress && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        hideSearch();
        return true;
    }
    return QFrame::eventFilter(watched, event);
}

// ----------------------------------------------------------------------
// Reading

bool DocxDoc::load()
{
    watch();
    if (!QFileInfo::exists(a_DocName)) {
        misc::reportError(tr("There is no file %1.").arg(QDir::toNativeSeparators(a_DocName)));
        return false;
    }
    QFile f(a_DocName);
    if (!f.open(QIODevice::ReadOnly)) {
        misc::reportError(tr("%1 cannot be read: %2").arg(QDir::toNativeSeparators(a_DocName), f.errorString()));
        return false;
    }
    const QByteArray bytes = f.readAll();
    if (bytes.isEmpty()) {
        misc::reportError(tr("%1 is empty (a file kept online, not downloaded?).").arg(QDir::toNativeSeparators(a_DocName)));
        return false;
    }
    QString why;
    auto document = Document::read(bytes, &why);
    if (document == nullptr) {
        misc::reportError(tr("%1 cannot be read as a Word document: %2").arg(QDir::toNativeSeparators(a_DocName), why));
        return false;
    }
    showDocument(document, false);
    return true;
}

bool DocxDoc::reload()
{
    QFile f(a_DocName);
    QString why;
    std::shared_ptr<Document> document;
    if (!f.open(QIODevice::ReadOnly)) why = f.errorString();
    else {
        const QByteArray bytes = f.readAll();
        if (bytes.isEmpty()) why = tr("it is empty");
        else document = Document::read(bytes, &why);
    }
    if (document == nullptr) {
        showProblem(tr("%1 cannot be read as a Word document now: %2").arg(QFileInfo(a_DocName).fileName(), why));
        return false;
    }
    showDocument(document, true);
    emit reloaded();
    return true;
}

void DocxDoc::showDocument(std::shared_ptr<Document> document, bool keepView)
{
    // Read again: the view as it was - the fit or the zoom, the page and
    // where in it -, else from the first page, as wide as the view.
    const PageView::ViewState was = a_view->state();
    a_document = std::move(document);
    a_problem.clear();
    a_stack->setCurrentIndex(0);
    a_toolbar->setEnabled(true);
    a_view->setDocument(a_document);
    if (keepView) a_view->restore(was);
    a_pageCount->setText(tr("of %1").arg(a_document->pageCount()));
    // What is not drawn as Word draws it, in the info button's menu.
    QMenu* notShown = a_notShownButton->menu();
    notShown->clear();
    for (const QString& what : a_document->notShown()) notShown->addAction(what)->setEnabled(false);
    a_notShownButton->setVisible(!a_document->notShown().isEmpty());
    a_notShownButton->setToolTip(tr("Not drawn as Word draws it: %1").arg(a_document->notShown().join(QStringLiteral("; "))));
    fillSidebar();
    updatePageField();
    updateZoomBox();
    updatePen();
    if (findShown() && !a_searchField->text().isEmpty()) find(a_searchField->text(), false);
}

void DocxDoc::showProblem(const QString& text)
{
    a_problem = text;
    a_problemLabel->setText(text);
    a_stack->setCurrentIndex(1);
    a_toolbar->setEnabled(false);
}

void DocxDoc::watch()
{
    if (!a_DocName.isEmpty() && QFileInfo::exists(a_DocName) && !a_watcher->files().contains(a_DocName)) a_watcher->addPath(a_DocName);
}

void DocxDoc::fillSidebar()
{
    a_thumbTimer->stop();
    {
        const QSignalBlocker block(a_thumbnails);
        a_thumbnails->clear();
    }
    a_headings->clear();
    a_thumbsDone = 0;
    if (a_document == nullptr) return;
    // Each page a blank of its shape until drawn (renderSomeThumbnails).
    const QSizeF largest = a_document->largestPageSize();
    const QSize icon(ThumbnailWidth, int(std::clamp(ThumbnailWidth * largest.height() / std::max(1.0, largest.width()), 20.0, 3.0 * ThumbnailWidth)));
    a_thumbnails->setIconSize(icon);
    QPixmap blank(icon);
    blank.fill(Qt::transparent);
    {
        const QSignalBlocker block(a_thumbnails);
        for (int i = 0; i < a_document->pageCount(); ++i) {
            auto* item = new QListWidgetItem(QIcon(blank), QString::number(i + 1));
            item->setToolTip(tr("Page %1").arg(i + 1));
            item->setTextAlignment(Qt::AlignHCenter);
            a_thumbnails->addItem(item);
        }
        a_thumbnails->setCurrentRow(a_view->currentPage());
    }
    // The headings, as deep as they go.
    QList<QTreeWidgetItem*> parents;
    for (const qucs_s::docx::Heading& h : a_document->headings()) {
        while (!parents.isEmpty() && parents.last()->data(1, Qt::UserRole).toInt() >= h.level) parents.removeLast();
        auto* item = parents.isEmpty() ? new QTreeWidgetItem(a_headings) : new QTreeWidgetItem(parents.last());
        item->setText(0, h.text);
        item->setText(1, QString::number(h.page + 1));
        item->setToolTip(0, h.text);
        item->setData(0, Qt::UserRole, h.page);
        item->setData(1, Qt::UserRole, h.level);
        parents << item;
    }
    a_headings->expandAll();
    a_side->setTabEnabled(1, !a_document->headings().isEmpty());
    updateHeading();
    a_thumbTimer->start();
}

void DocxDoc::renderSomeThumbnails()
{
    // A few at a time: a long document opens at once.
    QElapsedTimer clock;
    clock.start();
    const qreal dpr = devicePixelRatioF();
    const QSize icon = a_thumbnails->iconSize();
    while (a_document != nullptr && a_thumbsDone < a_thumbnails->count() && clock.elapsed() < 25) {
        const int i = a_thumbsDone++;
        // The page inside its icon, its aspect kept.
        const QSizeF s = a_document->pageSize(i);
        const qreal scale = std::min(icon.width() / std::max(1.0, s.width()), icon.height() / std::max(1.0, s.height())) * dpr;
        QPixmap pm = QPixmap::fromImage(a_document->render(i, scale));
        pm.setDevicePixelRatio(dpr);
        a_thumbnails->item(i)->setIcon(QIcon(pm));
    }
    if (a_document == nullptr || a_thumbsDone >= a_thumbnails->count()) a_thumbTimer->stop();
}

void DocxDoc::updatePageField()
{
    const int n = pageCount();
    if (!a_pageField->hasFocus()) a_pageField->setText(n > 0 ? QString::number(a_view->currentPage() + 1) : QString());
    a_prevButton->setEnabled(n > 0 && a_view->currentPage() > 0);
    a_nextButton->setEnabled(n > 0 && a_view->currentPage() + 1 < n);
}

void DocxDoc::updateZoomBox()
{
    const QSignalBlocker block(a_zoomBox);
    if (a_view->fit() == PageView::Fit::Width) a_zoomBox->setCurrentIndex(0);
    else if (a_view->fit() == PageView::Fit::Page) a_zoomBox->setCurrentIndex(1);
    else {
        a_zoomBox->setCurrentIndex(-1);
        a_zoomBox->setEditText(QStringLiteral("%1%").arg(qRound(a_view->zoom() * 100)));
    }
    if (a_view->fit() != PageView::Fit::None) a_zoomBox->setEditText(a_zoomBox->currentText());
}

void DocxDoc::updateHeading()
{
    // The heading the page in sight is under, chosen in the list.
    QTreeWidgetItem* under = nullptr;
    for (QTreeWidgetItemIterator it(a_headings); *it != nullptr; ++it) {
        if ((*it)->data(0, Qt::UserRole).toInt() > a_view->currentPage()) break;
        under = *it;
    }
    const QSignalBlocker block(a_headings);
    a_headings->setCurrentItem(under);
}

void DocxDoc::showMenu(QPoint globalPos, int page)
{
    if (a_document == nullptr) return;
    if (page >= 0 && page != a_view->currentPage()) a_view->goToPage(page);
    auto* menu = new QMenu(this);
    fillMenu(menu);
    if (a_view->drawing().count(PageView::partOf(a_view->currentPage())) > 0) {
        menu->addSeparator();
        menu->addAction(tr("Clear the Drawings on This Page"), this, [this] { a_view->clearDrawing(a_view->currentPage()); });
    }
    qucs_s::popUp(menu, globalPos);
}

void DocxDoc::fillMenu(QMenu* menu)
{
    // The ⋯ menu and the right-click one alike: all the tab does that its
    // bar does not.
    QAction* copy = menu->addAction(tr("Copy the Page as a Picture"), this, &DocxDoc::copyPage);
    copy->setShortcut(QKeySequence::Copy);
    copy->setShortcutContext(Qt::WidgetShortcut);
    copy->setShortcutVisibleInContextMenu(true);
    menu->addAction(tr("Copy the Page's Text"), this, &DocxDoc::copyPageText);
    menu->addAction(tr("Export the Page as a Picture…"), this, &DocxDoc::exportPage);
    menu->addAction(tr("Copy Path"), this, &DocxDoc::copyPath);
    menu->addSeparator();
    menu->addAction(tr("Fit Width"), this, [this] { a_view->setFit(PageView::Fit::Width); });
    menu->addAction(tr("Fit Page"), this, [this] { a_view->setFit(PageView::Fit::Page); });
    menu->addSeparator();
    menu->addAction(tr("Open with the System's Viewer"), this, &DocxDoc::openExternally);
    menu->addAction(tr("Show in File Manager"), this, &DocxDoc::revealInFileManager);
    menu->addSeparator();
    menu->addAction(tr("Reload"), this, [this] { reload(); });
}

// ----------------------------------------------------------------------
// What it is, where it is

int DocxDoc::pageCount() const
{
    return a_document != nullptr ? a_document->pageCount() : 0;
}

int DocxDoc::currentPage() const
{
    return a_view->currentPage();
}

void DocxDoc::goToPage(int index)
{
    a_view->goToPage(index);
}

void DocxDoc::nextPage()
{
    a_view->goToPage(a_view->currentPage() + 1);
}

void DocxDoc::previousPage()
{
    a_view->goToPage(a_view->currentPage() - 1);
}

void DocxDoc::firstPage()
{
    a_view->goToPage(0);
}

void DocxDoc::lastPage()
{
    a_view->goToPage(pageCount() - 1);
}

QImage DocxDoc::pageImage(int index, qreal scale) const
{
    if (a_document == nullptr) return QImage();
    QImage image = a_document->render(index, scale);
    const QList<markup::Stroke> strokes = a_view->drawing().on(PageView::partOf(index));
    if (!image.isNull() && !strokes.isEmpty()) {
        QPainter p(&image);
        markup::paint(p, strokes, [scale](QPointF pt) { return pt * scale; }, scale);
    }
    return image;
}

QJsonArray DocxDoc::readDrawing(bool points) const
{
    QJsonArray out;
    if (a_document == nullptr) return out;
    const markup::Drawing& d = a_view->drawing();
    for (const QString& part : d.parts()) {
        bool numbered = false;
        const int n = part.toInt(&numbered);
        if (!numbered || n < 1 || n > a_document->pageCount()) continue;
        QList<markup::Target> targets;
        for (const qucs_s::docx::PagePart& p : a_document->parts(n - 1)) {
            static const char* const kinds[] = {"paragraph", "cell", "picture"};
            targets << markup::Target{QLatin1String(kinds[p.kind]), p.text, p.outline, p.words};
        }
        for (const QJsonValue& v : markup::readPage(d.on(part), targets, points)) {
            QJsonObject o = v.toObject();
            o.insert(QStringLiteral("page"), n);
            out.append(o);
        }
    }
    return out;
}

QString DocxDoc::drawingSentences(int most) const
{
    // (As markup::sentencesOf() says a presentation's, by page.)
    QStringList lines;
    QJsonArray open;
    QStringList addressed;
    for (const QJsonValue& v : readDrawing(true)) {
        const QJsonObject r = v.toObject();
        if (r.value(QStringLiteral("addressed")).toBool())
            addressed << QStringLiteral("page %1 %2").arg(r.value(QStringLiteral("page")).toInt()).arg(r.value(QStringLiteral("stroke")).toInt());
        else
            open.append(r);
    }
    const int from = std::max(0, int(open.size()) - most);
    if (from > 0) lines << QStringLiteral("(%1 earlier stroke(s) left out)").arg(from);
    for (int i = from; i < open.size(); ++i) {
        const QJsonObject r = open.at(i).toObject();
        lines << markup::sentenceOf(r, QStringLiteral("page %1").arg(r.value(QStringLiteral("page")).toInt()), QStringLiteral("points"));
    }
    if (!addressed.isEmpty())
        lines << QStringLiteral("(%1 stroke(s) marked addressed, left out: %2)").arg(addressed.size()).arg(addressed.join(QStringLiteral(", ")));
    return lines.join(QLatin1Char('\n'));
}

void DocxDoc::updatePen()
{
    const markup::Drawing& d = a_view->drawing();
    a_penButton->setDrawingState(d.canUndo(), d.count(PageView::partOf(a_view->currentPage())), int(d.strokes().size()));
}

bool DocxDoc::sidebarShown() const
{
    return !a_side->isHidden();
}

void DocxDoc::setSidebarShown(bool shown)
{
    a_side->setVisible(shown);
    const QSignalBlocker block(a_sidebarButton);
    a_sidebarButton->setChecked(shown);
}

// ----------------------------------------------------------------------
// Finding

QList<int> DocxDoc::find(const QString& text, bool go)
{
    a_hits.clear();
    a_hit = -1;
    if (a_document == nullptr || text.trimmed().isEmpty()) {
        a_searchLabel->clear();
        return a_hits;
    }
    for (const auto& [page, count] : a_document->find(text)) a_hits << page;
    if (a_hits.isEmpty()) {
        a_searchLabel->setText(tr("Not found"));
        return a_hits;
    }
    // The first from the page in sight on.
    const int from = a_view->currentPage();
    a_hit = 0;
    for (int i = 0; i < a_hits.size(); ++i)
        if (a_hits.at(i) >= from) {
            a_hit = i;
            break;
        }
    if (go) a_view->goToPage(a_hits.at(a_hit));
    updateFound();
    return a_hits;
}

void DocxDoc::updateFound()
{
    a_searchLabel->setText(a_hits.size() == 1 ? tr("On page %1 alone").arg(a_hits.first() + 1)
                                              : tr("Page %1: %2 of %3 pages with it").arg(a_hits.at(a_hit) + 1).arg(a_hit + 1).arg(a_hits.size()));
}

void DocxDoc::findNext(bool backwards)
{
    if (a_hits.isEmpty()) return;
    a_hit = (a_hit + (backwards ? -1 : 1) + int(a_hits.size())) % int(a_hits.size());
    a_view->goToPage(a_hits.at(a_hit));
    updateFound();
}

void DocxDoc::setFindText(const QString& text)
{
    a_searchBar->show();
    if (a_searchField->text() == text) find(text);
    else a_searchField->setText(text);   // (found as typed: textChanged)
}

bool DocxDoc::findShown() const
{
    return !a_searchBar->isHidden();
}

QString DocxDoc::findText() const
{
    return a_searchField->text();
}

void DocxDoc::showSearch()
{
    a_searchBar->show();
    a_searchField->setFocus();
    a_searchField->selectAll();
}

void DocxDoc::hideSearch()
{
    const bool had = a_searchField->hasFocus();
    a_searchBar->hide();
    if (had) a_view->setFocus();
}

// ----------------------------------------------------------------------
// The page, out

void DocxDoc::copyPage()
{
    if (a_document == nullptr) return;
    // At 150 dots an inch, with what the pen drew on it.
    const QImage image = pageImage(a_view->currentPage(), 150 / 72.0);
    if (!image.isNull()) QApplication::clipboard()->setImage(image);
}

void DocxDoc::copyPageText()
{
    if (a_document == nullptr) return;
    QApplication::clipboard()->setText(a_document->pageText(a_view->currentPage()));
}

void DocxDoc::exportPage()
{
    if (a_document == nullptr) return;
    const int i = a_view->currentPage();
    const QString suggested =
        QFileInfo(a_DocName).absoluteDir().filePath(QStringLiteral("%1-page%2.png").arg(QFileInfo(a_DocName).completeBaseName()).arg(i + 1));
    const InADialog inADialog(this);   // (not freed under its own dialog)
    const QString file = QFileDialog::getSaveFileName(this, tr("Export the Page"), suggested, tr("Pictures (*.png *.jpg *.jpeg *.bmp *.tiff *.webp)"));
    if (file.isEmpty()) return;
    const QImage image = pageImage(i, 150 / 72.0);
    QSaveFile out(file);
    QImageWriter writer(&out, QFileInfo(file).suffix().toLower().toLatin1());
    if (!out.open(QIODevice::WriteOnly) || !writer.write(image) || !out.commit())
        misc::reportError(tr("%1 could not be written: %2").arg(QDir::toNativeSeparators(file), writer.errorString()));
}

void DocxDoc::copyPath()
{
    QApplication::clipboard()->setText(QDir::toNativeSeparators(a_DocName));
}

void DocxDoc::openExternally()
{
    QDesktopServices::openUrl(QUrl::fromLocalFile(a_DocName));
}

void DocxDoc::revealInFileManager()
{
    qucs_s::links::reveal(a_DocName);
}

// ----------------------------------------------------------------------
// QucsDoc

void DocxDoc::becomeCurrent(bool)
{
    // Nothing to undo in a document that is only read.
    if (a_App != nullptr) {
        a_App->undo->setEnabled(false);
        a_App->redo->setEnabled(false);
    }
    a_view->setFocus();
}

double DocxDoc::zoomBy(double factor)
{
    // View > Zoom In and Out: to the next of the usual scales.
    if (factor > 1) a_view->zoomStep(true);
    else if (factor < 1) a_view->zoomStep(false);
    return a_view->zoom();
}

void DocxDoc::showAll()
{
    a_view->setFit(PageView::Fit::Page);
}

void DocxDoc::zoomToSelection()
{
    a_view->setFit(PageView::Fit::Width);
}

void DocxDoc::showNoZoom()
{
    a_view->setZoom(1.0);
}

void DocxDoc::setName(const QString& name)
{
    // Saved under another name (Save As): the file is copied by save().
    if (!a_DocName.isEmpty()) a_watcher->removePath(a_DocName);
    if (!a_watcher->directories().isEmpty()) a_watcher->removePaths(a_watcher->directories());
    a_DocName = QFileInfo(name).absoluteFilePath();
}

int DocxDoc::save()
{
    // Nothing is changed in it: saved under another name, a copy.
    if (a_source.isEmpty() || misc::isSameFile(a_source, a_DocName)) {
        watch();
        return 0;
    }
    QString error;
    if (!misc::copyFileOver(a_source, a_DocName, &error)) {
        misc::reportError(tr("%1 could not be copied to %2.").arg(QDir::toNativeSeparators(a_source), QDir::toNativeSeparators(a_DocName))
                          + QLatin1Char('\n') + error);
        return -1;
    }
    a_source = a_DocName;
    watch();
    return 0;
}

void DocxDoc::print(QPrinter* printer, QPainter* painter, bool printAll, bool)
{
    // Each page on a page of its own, as large as it goes (the page in
    // sight alone unless all are printed), with what the pen drew on it.
    if (a_document == nullptr || printer == nullptr || painter == nullptr) return;
    const int first = printAll ? 0 : a_view->currentPage();
    const int last = printAll ? a_document->pageCount() - 1 : a_view->currentPage();
    for (int i = first; i <= last; ++i) {
        if (i > first) printer->newPage();
        const QRect area = painter->viewport();
        a_document->render(i, painter, QRectF(area));
        const QRectF at = a_document->placed(i, QRectF(area));
        const qreal scale = at.width() / std::max(1.0, a_document->pageSize(i).width());
        markup::paint(*painter, a_view->drawing().on(PageView::partOf(i)), [&at, scale](QPointF pt) { return at.topLeft() + pt * scale; }, scale);
    }
}
