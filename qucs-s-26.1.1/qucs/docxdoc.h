/*
 * docxdoc.h - a Word document (.docx) in a tab: its pages one under the
 *             other, their thumbnails and its headings beside; found in,
 *             drawn on with the pen, printed
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_DOCXDOC_H
#define QUCS_DOCXDOC_H

#include "markup.h"
#include "qucsdoc.h"

#include <QAbstractScrollArea>
#include <QCache>
#include <QFrame>
#include <QImage>

#include <memory>

class QComboBox;
class QFileSystemWatcher;
class QLabel;
class QLineEdit;
class QListWidget;
class QMenu;
class QStackedWidget;
class QTabWidget;
class QTimer;
class QToolButton;
class QTreeWidget;

namespace qucs_s::docx {

class Document;

/// The pages, one under the other, each as large as its section's page at
/// the zoom: each drawn when it comes in sight, kept for the zoom it was
/// drawn at. With the pen taken up, a drag over a page draws on it with
/// the pen in hand (markup.h), or erases.
class PageView : public QAbstractScrollArea
{
    Q_OBJECT

public:
    /// How the zoom is chosen: as set, or so that the widest page fills
    /// the view's width, or the page in sight the whole of the view.
    enum class Fit { None, Width, Page };

    explicit PageView(QWidget* parent = nullptr);
    /// \a document shown from its first page, the pages as wide as the
    /// view (restore() puts a view back).
    void setDocument(std::shared_ptr<const Document> document);
    std::shared_ptr<const Document> document() const { return a_document; }

    /// Pixels a point of the page (1: 72 an inch, 100%).
    qreal zoom() const { return a_zoom; }
    void setZoom(qreal zoom);
    /// To the next of the usual scales, up or down.
    void zoomStep(bool in);
    Fit fit() const { return a_fit; }
    void setFit(Fit fit);
    /// The page in sight: the one at a third of the view's height.
    int currentPage() const { return a_current; }
    /// Scrolls to page \a index, its top at the view's.
    void goToPage(int index);
    /// Shows \a region (points of the page) of page \a index as large as
    /// the view takes it, in its middle.
    void showRegion(int index, const QRectF& region);
    /// Scrolls so that \a point (points of page \a index) is in the
    /// middle of the view, the zoom as it is; that page the current one.
    void centerOn(int index, QPointF point);
    /// Where page \a index is in the viewport.
    QRect pageRect(int index) const;
    /// The page at \a pos (viewport), -1 where there is none.
    int pageAt(QPoint pos) const;
    /// \a pos (viewport) in points of page \a index; and back.
    QPointF toPage(int index, QPointF pos) const;
    QPointF toViewport(int index, QPointF point) const;
    /// The page pieces drawn since the start (for the tests).
    int pagesDrawn() const { return a_drawn; }
    /// The drawings kept dropped (the file read again).
    void clearCache();

    /// The pen taken up: a drag over a page draws on it with the pen in
    /// hand, or erases with the eraser; Ctrl+Z undoes, Escape puts it down.
    bool penActive() const { return a_pen; }
    void setPenActive(bool active);
    /// What is drawn on the pages: strokes in points from a page's top
    /// left, each on its page (partOf()), kept when the file is read again.
    const qucs_s::markup::Drawing& drawing() const { return a_drawing; }
    /// What page \a index's strokes are kept on: its number, from 1.
    static QString partOf(int index) { return QString::number(index + 1); }
    /// A stroke added as though it was drawn (the tests).
    void addStroke(const qucs_s::markup::Stroke& stroke);
    /// The last change to the drawing undone; whether there was one.
    bool undoDrawing();
    /// The strokes on page \a index taken away, or (-1) every one; whether
    /// there were any.
    bool clearDrawing(int index);

    /// Where the view is: its fit or zoom, the page in sight, how far down
    /// it the view's top is (a fraction of it), how far across (of what
    /// can be scrolled).
    struct ViewState {
        Fit fit = Fit::Width;
        qreal zoom = 1;
        int page = 0;
        qreal down = 0;
        qreal across = 0;
    };
    ViewState state() const;
    void restore(const ViewState& state);

    static constexpr qreal MinZoom = 0.1;
    static constexpr qreal MaxZoom = 8.0;

signals:
    void currentPageChanged(int index);
    void zoomChanged(qreal zoom);
    void menuRequested(QPoint globalPos, int page);
    void penActiveChanged(bool active);
    /// A stroke drawn, erased, undone or cleared.
    void drawingChanged();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void scrollContentsBy(int dx, int dy) override;
    void wheelEvent(QWheelEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    bool viewportEvent(QEvent* event) override;
    bool event(QEvent* event) override;

private:
    void eraseAt(QPointF pos);
    void relayout();
    void updateCurrent();
    int pageCount() const;
    QSizeF sizeOf(int index) const;
    /// Page \a index's \a piece (pixels) drawn \a scale pixels a point,
    /// kept for the next paint.
    QImage drawn(int index, qreal scale, const QRect& piece);
    static QString keyOf(int index, qreal scale, const QRect& piece);
    /// What of a page in sight at \a r (viewport), \a full its pixels, is
    /// drawn: it whole, or the tiles in sight.
    QList<QRect> piecesOf(const QRect& r, const QSize& full) const;
    QRectF contentRect(int index) const;   // in the content's pixels
    /// The first page whose bottom is below \a y (content pixels).
    int firstBelow(qreal y) const;

    std::shared_ptr<const Document> a_document;
    QList<qreal> a_tops;   // each page's top, points down the pages' heights before it
    qreal a_zoom = 1.0;
    Fit a_fit = Fit::Width;
    int a_current = 0;
    QSize a_content;
    QCache<QString, QImage> a_cache;
    int a_drawn = 0;
    bool a_relaying = false;
    bool a_pen = false;
    qucs_s::markup::Drawing a_drawing;
    qucs_s::markup::Stroke a_stroke;               // the one being drawn
    int a_inkPage = -1;                            // the page a drag draws or erases on (-1: none)
    bool a_inking = false, a_erasing = false, a_erased = false;
    QList<qucs_s::markup::Stroke> a_beforeErase;  // the strokes as an eraser's drag found them
};

} // namespace qucs_s::docx

class DocxDoc : public QFrame, public QucsDoc
{
    Q_OBJECT

public:
    DocxDoc(QucsApp* app, const QString& name);
    ~DocxDoc() override;

    void setName(const QString& name) override;
    bool load() override;
    int save() override;
    void print(QPrinter* printer, QPainter* painter, bool printAll, bool fitToPage) override;
    void becomeCurrent(bool) override;
    double zoomBy(double factor) override;
    void showAll() override;
    void zoomToSelection() override;
    void showNoZoom() override;

    /// What is shown (null while nothing could be read).
    std::shared_ptr<const qucs_s::docx::Document> document() const { return a_document; }
    int pageCount() const;
    /// The page in sight (from 0).
    int currentPage() const;
    void goToPage(int index);
    qucs_s::docx::PageView* view() const { return a_view; }
    /// Why nothing is shown, when nothing is (empty: it is).
    QString problem() const { return a_problem; }
    /// Reads the file again, the page and the zoom kept.
    bool reload();
    /// Page \a index drawn \a scale pixels a point, with what the pen drew
    /// on it.
    QImage pageImage(int index, qreal scale) const;
    /// What is drawn on the pages, read as one would read it
    /// (markup::readPage()): each stroke, page by page in the order drawn,
    /// how it was drawn and what of the page it marks; with \a points, its
    /// points simplified, in points from the page's top left.
    QJsonArray readDrawing(bool points = false) const;
    /// readDrawing() a sentence a stroke, for Claude's prompt: the latest
    /// \a most, by page.
    QString drawingSentences(int most = 30) const;

    /// Searches the pages' text for \a text: the first page with it from
    /// the one in sight on shown (unless \a go is false). The pages with it.
    QList<int> find(const QString& text, bool go = true);
    void findNext(bool backwards = false);
    /// The find bar shown with \a text in it, found as if typed there.
    void setFindText(const QString& text);
    bool findShown() const;
    QString findText() const;
    /// The pages with the find's text (from 0), and which of them is shown.
    QList<int> hits() const { return a_hits; }
    int hitShown() const { return a_hit; }

    bool sidebarShown() const;
    void setSidebarShown(bool shown);

    // For the tests.
    QListWidget* thumbnails() const { return a_thumbnails; }
    QTreeWidget* headingsView() const { return a_headings; }
    QLineEdit* pageField() const { return a_pageField; }
    QLineEdit* searchField() const { return a_searchField; }
    QLabel* searchLabel() const { return a_searchLabel; }
    QComboBox* zoomBox() const { return a_zoomBox; }
    QToolButton* fitWidthButton() const { return a_fitWidthButton; }
    QToolButton* fitPageButton() const { return a_fitPageButton; }
    QToolButton* notShownButton() const { return a_notShownButton; }
    qucs_s::markup::PenButton* penButton() const { return a_penButton; }

public slots:
    void nextPage();
    void previousPage();
    void firstPage();
    void lastPage();
    void showSearch();
    void hideSearch();
    void copyPage();
    void copyPageText();
    void exportPage();
    void copyPath();
    void openExternally();
    void revealInFileManager();

signals:
    void reloaded();
    void currentPageChanged(int index);

protected:
    void changeEvent(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void buildUi();
    void restyle();
    void showDocument(std::shared_ptr<qucs_s::docx::Document> document, bool keepView);
    void showProblem(const QString& text);
    void watch();
    void fillSidebar();
    void renderSomeThumbnails();
    void updatePageField();
    void updateZoomBox();
    void updateHeading();
    /// The pen's menu as the drawing is.
    void updatePen();
    void showMenu(QPoint globalPos, int page);
    void fillMenu(QMenu* menu);
    void updateFound();

    std::shared_ptr<qucs_s::docx::Document> a_document;
    QString a_problem;
    QString a_source;   // the file read
    QFileSystemWatcher* a_watcher = nullptr;
    QTimer* a_reloadTimer = nullptr;
    QTimer* a_thumbTimer = nullptr;
    int a_thumbsDone = 0;
    QList<int> a_hits;   // the pages the search found
    int a_hit = -1;

    QStackedWidget* a_stack = nullptr;
    QWidget* a_toolbar = nullptr;
    QToolButton* a_sidebarButton = nullptr;
    QToolButton* a_prevButton = nullptr;
    QToolButton* a_nextButton = nullptr;
    QLineEdit* a_pageField = nullptr;
    QLabel* a_pageCount = nullptr;
    QToolButton* a_zoomOutButton = nullptr;
    QToolButton* a_zoomInButton = nullptr;
    QComboBox* a_zoomBox = nullptr;
    QToolButton* a_fitWidthButton = nullptr;
    QToolButton* a_fitPageButton = nullptr;
    qucs_s::markup::PenButton* a_penButton = nullptr;
    QToolButton* a_notShownButton = nullptr;
    QToolButton* a_findButton = nullptr;
    QToolButton* a_menuButton = nullptr;
    QMenu* a_moreMenu = nullptr;
    QWidget* a_searchBar = nullptr;
    QLineEdit* a_searchField = nullptr;
    QLabel* a_searchLabel = nullptr;
    QTabWidget* a_side = nullptr;
    QListWidget* a_thumbnails = nullptr;
    QTreeWidget* a_headings = nullptr;
    qucs_s::docx::PageView* a_view = nullptr;
    QLabel* a_problemLabel = nullptr;
};

#endif // QUCS_DOCXDOC_H
