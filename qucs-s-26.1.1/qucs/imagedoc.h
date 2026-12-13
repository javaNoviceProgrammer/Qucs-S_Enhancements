/*
 * imagedoc.h - a picture in a tab of Qucs-S: a PNG, a JPEG, an SVG - what
 *              Qt reads - zoomed and panned, turned, its pixels read, a
 *              part of it selected and copied, its frames played, drawn
 *              on with the pen
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_IMAGEDOC_H
#define QUCS_IMAGEDOC_H

#include "markup.h"
#include "qucsdoc.h"

#include <QAbstractScrollArea>
#include <QFrame>
#include <QHash>
#include <QSet>
#include <QImage>
#include <QList>
#include <QRect>
#include <QStringList>

#include <functional>
#include <memory>

class QComboBox;
class QFileSystemWatcher;
class QLabel;
class QMenu;
class QStackedWidget;
class QSvgRenderer;
class QTimer;
class QToolButton;

namespace qucs_s::image {

/// The suffixes of the files opened as pictures, in lower case: those this
/// Qt reads - PNG, BMP, the portable maps, and what its image plugins add
/// as it was built (JPEG, GIF, TIFF, WebP, icons...) - and SVG; not PDF,
/// which has a viewer of its own.
const QStringList& suffixes();
/// Whether \a name is a picture's, by its suffix.
bool isImageFile(const QString& name);
/// The suffixes a picture can be saved as (converted): those this Qt
/// writes.
const QStringList& writableSuffixes();
/// The size of an SVG drawn by \a svg: its own (width and height), else
/// its view box's, else a web browser's default.
QSize svgSize(const QSvgRenderer& svg);
/// The picture of \a path at most \a side pixels wide and high - read
/// small, an SVG drawn to fit - and in \a size its own size in pixels (as
/// it is shown: a photo turned upright); a null image when it cannot be
/// read.
QImage thumbnail(const QString& path, int side, QSize* size = nullptr);
/// Whether the file \a path says how large its pixels are: a PNG's pHYs
/// chunk, a JPEG's JFIF density in dots per inch or centimetre; for
/// another format, whether Qt read \a frame's resolution as other than its
/// own default. (Qt gives a picture that says nothing the screen's default,
/// 72 dots per inch on a Mac and 96 elsewhere, so the two cannot be told
/// apart from the picture alone.)
bool saysResolution(const QString& path, const QImage& frame);
/// The dots per inch \a frame is printed at, at its own size: its own when
/// \a said and between 50 and 2400, else 96.
qreal printResolution(const QImage& frame, bool said);

/*!
 * A picture as a viewer shows it: in the middle of the view, the whole of
 * it at first - a bitmap not enlarged for that; zoomed about the pointer
 * (Ctrl and the wheel, a pinch, a double click between 100% and the fit),
 * moved with a drag, the arrow keys and the scroll bars; turned by
 * quarter turns. Its transparent parts over a checkerboard, or white, or
 * black. A bitmap is drawn smoothly when it is made smaller and in sharp
 * pixels when it is made larger, their grid seen from 800%; an SVG is
 * drawn anew at every scale, sharp at any. A rectangle of it is selected
 * with a drag in the selection mode, or with Shift and a drag.
 *
 * Its coordinates are the picture's pixels as they are in the file, not
 * turned: the selection's, the pointer's, the pen's strokes'. With the
 * pen taken up, a drag over the picture draws on it with the pen in hand
 * (markup.h), or erases, before it selects or moves the view; the strokes
 * zoom, move and turn with the picture, drawn no further than its edge.
 */
class ImageView : public QAbstractScrollArea
{
    Q_OBJECT

public:
    /// How the zoom is chosen: as set; the whole picture in sight, a
    /// bitmap never enlarged - an SVG is (Auto) - or as large as it goes
    /// (Window); the width filled.
    enum class Fit { None, Auto, Window, Width };
    /// What is under the picture's transparent parts.
    enum class Background { Checkers, Light, Dark };

    explicit ImageView(QWidget* parent = nullptr);
    /// (Waits for a tile being drawn on another thread.)
    ~ImageView() override;

    /// A bitmap - a frame of an animation: the view is kept when it has
    /// the size of the one before.
    void setImage(const QImage& image);
    /// An SVG (not owned), \a size its own size; drawn anew at each scale.
    /// \a file, its file: the tiles of a zoom too large to draw it whole are
    /// drawn on other threads, each with a renderer of its own read from it
    /// as \a svg was - an <image>'s relative path found beside it -, while
    /// what there is shows (an animated one's, or one without, on this
    /// one, a paint's budget at a time).
    /// \a fileHash, fileHash() of the file as \a svg was read from it -
    /// counted by the SVG guard: a thread draws from no other (a file
    /// written again since is the GUI's, by \a svg, until it is read again;
    /// not given, the file as it is now).
    void setSvg(QSvgRenderer* svg, QSize size, const QString& file = QString(), const QByteArray& fileHash = QByteArray());
    /// What tells a file's bytes from any others': their SHA-1 (a rewrite
    /// that keeps the size, within the file system's time resolution, is
    /// told too); empty for a file that cannot be read.
    static QByteArray fileHash(const QString& path);
    /// The threads its tiles are drawn on let go (its file could not be
    /// read again): drawn on the GUI's from now, by the renderer it has.
    void stopTileThreads();
    void clear();
    bool isEmpty() const { return a_size.isEmpty(); }
    bool isVector() const { return a_svg != nullptr; }
    /// The bitmap shown (none for an SVG).
    const QImage& image() const { return a_image; }
    /// Its size in pixels, as in the file.
    QSize imageSize() const { return a_size; }
    /// Its size as it is shown: turned.
    QSize shownSize() const;

    /// 1 is 100%: a pixel of the picture on a pixel of the screen (as the
    /// screen counts them: a point on a high-resolution one).
    qreal zoom() const { return a_zoom; }
    void setZoom(qreal zoom);
    /// \a factor times the zoom, the point under \a anchor (in the
    /// viewport; its middle when not given) kept where it is.
    void zoomBy(qreal factor, QPoint anchor = QPoint(-1, -1));
    /// To the next of the usual scales (100%, 200%, 50%...) up or down.
    void zoomStep(bool in);
    Fit fit() const { return a_fit; }
    void setFit(Fit fit);
    /// Shows \a rect (picture pixels) whole, as large as it goes.
    void showRect(const QRectF& rect);
    /// Scrolls \a point (picture pixels) to the middle of the view, as far
    /// as it goes, the zoom as it is.
    void centerOn(QPointF point);

    /// Quarter turns clockwise, 0 to 3: the picture as it is shown, not
    /// the file.
    int turns() const { return a_turns; }
    void setTurns(int turns);

    Background background() const { return a_background; }
    void setBackground(Background background);
    /// Whether the pixels' grid is drawn when they are large (800% on).
    bool pixelGrid() const { return a_grid; }
    void setPixelGrid(bool shown);

    /// Whether Page Up and Down, and Space, are an animation's (its frames,
    /// played) - else they scroll.
    void setFrameKeys(bool on) { a_frameKeys = on; }

    /// Whether a drag selects (else it moves the view).
    bool selecting() const { return a_selecting; }
    void setSelecting(bool on);
    /// The selection, in whole pixels of the picture; empty: none.
    QRect selection() const { return a_selection; }
    void setSelection(const QRect& rect);
    void clearSelection();

    /// The point of the picture (its pixels, not turned) at \a pos of the
    /// viewport, and back.
    QPointF toPicture(QPointF pos) const;
    QPointF toViewport(QPointF point) const;
    /// Where the picture is in the viewport.
    QRectF pictureRect() const;
    /// The pixel at \a pos of the viewport; (-1, -1) off the picture.
    QPoint pixelAt(QPointF pos) const;

    /// The pen taken up: a drag over the picture draws on it (the middle
    /// button still moves the view).
    bool penActive() const { return a_pen; }
    void setPenActive(bool active);
    /// What is drawn on the picture: strokes in its pixels as in the file,
    /// on the part that was shown (part()).
    const qucs_s::markup::Drawing& drawing() const { return a_drawing; }
    /// What the strokes drawn now are kept on, and which are drawn: the
    /// frame shown's number from 1 (ImageDoc::partOf()).
    QString part() const { return a_part; }
    void setPart(const QString& part);
    /// A stroke added as though it was drawn (the tests).
    void addStroke(const qucs_s::markup::Stroke& stroke);
    /// The last change to the drawing undone; whether there was one.
    bool undoDrawing();
    /// The strokes on \a part taken away, or (empty) every one; whether
    /// any were.
    bool clearDrawing(const QString& part = QString());
    /// The strokes on part() numbered \a ids marked addressed (drawn faded,
    /// left out of what a prompt tells), or not; how many changed.
    int setAddressed(const QList<int>& ids, bool addressed = true);

    /// How often an SVG was drawn, and at which scale (device pixels per
    /// pixel of it) the last time - for the tests.
    int svgRenders() const { return a_svgRenders; }
    qreal svgScale() const { return a_svgTiled ? a_tileScale : a_svgCacheScale; }
    /// An SVG too large at its zoom to be drawn whole is drawn in tiles of
    /// TileSide device pixels, kept at the scale they were drawn at: a
    /// scroll draws the tiles that come into sight, not the part in sight
    /// again (a plot of 400,000 points at 600% took 2 s at every few
    /// steps). A paint draws them for TileBudgetMs at most, those in the
    /// middle first, the rest in the paints after it, then a ring around
    /// what is in sight; until a tile is drawn, the whole SVG drawn small
    /// (svgPlaceholderScale()) shows under it.
    bool svgTiled() const { return a_svgTiled; }
    /// Tiles drawn, in all; those of the part in sight not drawn yet at the
    /// last paint; those kept.
    int svgTilesDrawn() const { return a_tilesDrawn; }
    int svgTilesPending() const { return a_tilesPending; }
    int svgTilesKept() const { return int(a_tiles.size()); }
    /// The column and row of each tile kept.
    QList<QPoint> svgTilesKeptAt() const;
    qreal svgPlaceholderScale() const { return a_svgBaseScale; }
    /// Whether its tiles are drawn on other threads; on how many; how many
    /// of their renderers are kept for the next tiles - none once all are
    /// drawn (a parse can hold 20 times the file).
    bool svgTilesOnThreads() const { return a_drawers != nullptr; }
    int svgTileThreads() const;
    int svgRenderersKept() const;
    /// Tiles asked of the threads and not yet drawn or passed over - those
    /// of a scale before too.
    int svgTilesInFlight() const;
    /// The threads an SVG of \a fileBytes is drawn on: half the cores, at
    /// most 8, fewer when their renderers would hold more than 512 MB (a
    /// parse taken as 20 times the SVG: an .svgz's inflated size).
    static int tileThreads(qint64 fileBytes);
    static constexpr int TileSide = 256;
    static constexpr int TileBudgetMs = 30;
    /// The budget, ms, a paint draws tiles here for (at least one): 0, one
    /// a paint - for the tests.
    void setTileBudget(int ms) { a_tileBudgetMs = ms; }
    /// The most tiles kept: 64 MB of them.
    static constexpr int MostTiles = 256;
    /// Whether a wheel's or a pinch's zoom is under way: an SVG is shown from
    /// the drawing it has, scaled, and drawn anew once it has stopped for
    /// SettleMs - a heavy one took the time of a whole drawing at every step.
    bool zoomSettling() const;
    static constexpr int SettleMs = 150;

    static constexpr qreal MinZoom = 0.01;
    static constexpr qreal MaxZoom = 64.0;
    /// The largest the picture is shown, pixels a side: what the scroll
    /// bars count (an SVG may say it is 40 million pixels wide).
    static constexpr qint64 MostShown = qint64(1) << 30;
    /// The largest zoom for this picture: MaxZoom, or less for one so large
    /// that it would be shown larger than MostShown.
    qreal maxZoom() const;
    /// From this zoom on the pixels' grid is drawn.
    static constexpr qreal GridZoom = 8.0;

public slots:
    /// Draws it again: an SVG changed (an animated one).
    void refresh();

signals:
    void zoomChanged(qreal zoom);
    /// The pointer over \a pixel of the picture; (-1, -1): off it.
    void hovered(QPoint pixel);
    void selectionChanged(const QRect& selection);
    /// The view's context menu, at \a globalPos, over \a pixel.
    void menuRequested(QPoint globalPos, QPoint pixel);
    /// Page Down and Page Up: the next frame, the one before.
    void stepRequested(int by);
    /// Space: an animation played or stopped.
    void playRequested();
    void penActiveChanged(bool active);
    /// A stroke drawn, erased, undone or cleared, or marked addressed.
    void drawingChanged();

protected:
    bool event(QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void scrollContentsBy(int dx, int dy) override;
    void wheelEvent(QWheelEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;
    bool viewportEvent(QEvent* event) override;

private:
    void relayout();
    void updateScrollBars();
    /// The picture's top left in the content (before it is scrolled).
    QPointF origin() const;
    QPoint offset() const;
    /// Picture pixels to the pixels it is shown in (turned), and on to
    /// the viewport.
    QTransform turning() const;
    QTransform toViewportTransform() const;
    /// The shown (turned) point at \a pos of the viewport, and the zoom
    /// set so that it stays there.
    QPointF shownAt(QPointF pos) const;
    void zoomTo(qreal zoom, QPointF anchor);
    void keepAt(QPointF shown, QPointF pos);
    void drawBitmap(QPainter& p, const QRectF& visible, qreal dpr);
    void drawSvg(QPainter& p, const QRectF& visible, qreal dpr);
    void drawSvgTiles(QPainter& p, const QRectF& visible, qreal k);
    /// Tile \a i, \a j of the SVG drawn at \a k device pixels to one of its.
    QImage svgTile(qint64 i, qint64 j, qreal k) const;
    QSize tileSize(qint64 i, qint64 j, qreal k) const;
    /// Every drawing of the SVG let go: it changed, or another is shown.
    void dropSvgDrawings();
    void drawGrid(QPainter& p, const QRectF& visible);
    /// The bitmap halved \a level times (smooth), made when first asked for.
    const QImage& halved(int level);
    QPixmap checkers() const;
    QRect selectionFrom(QPointF a, QPointF b) const;
    void eraseAt(QPointF pos);
    /// A stroke being drawn let go, what an eraser took kept.
    void endInking();

    QImage a_image;              // as read
    QImage a_paint;              // in a format drawn fast
    QList<QImage> a_halves;      // a_paint halved, quartered...
    QSvgRenderer* a_svg = nullptr;
    QSize a_size;
    QImage a_svgCache;           // the whole SVG drawn, at a_svgCacheScale
    QImage a_svgBase;            // the whole SVG drawn small, under tiles not drawn yet
    qreal a_svgBaseScale = 0;
    QHash<quint64, QImage> a_tiles;   // by column and row
    qreal a_tileScale = 0;
    bool a_svgTiled = false;     // drawn in tiles at the last paint
    int a_tilesDrawn = 0;
    int a_tilesPending = 0;
    int a_tileBudgetMs = TileBudgetMs;
    QTimer* a_tileTimer = nullptr;   // more tiles to draw: the next paint
    class TileDrawers;
    std::unique_ptr<TileDrawers> a_drawers;   // the threads tiles are drawn on
    QSet<quint64> a_requested;   // tiles asked of them, not come yet
    quint64 a_generation = 0;    // moves on when what is asked changes
    /// A tile drawn on another thread, for what was asked at \a generation.
    /// \a skipped: not drawn, out of what is wanted by the time its turn came.
    void tileArrived(quint64 generation, quint64 key, const QImage& tile, bool skipped);
    /// What was asked of the threads forgotten: another scale, another SVG.
    void forgetAsked();
    qreal a_svgCacheScale = 0;
    int a_svgRenders = 0;
    QTimer* a_settle = nullptr;  // a wheel's or a pinch's zoom under way

    qreal a_zoom = 1.0;
    Fit a_fit = Fit::Auto;
    int a_turns = 0;
    Background a_background = Background::Checkers;
    bool a_grid = true;
    bool a_selecting = false;
    bool a_frameKeys = false;
    QRect a_selection;
    QSize a_contentSize;

    enum class Drag { None, Pan, Select };
    Drag a_drag = Drag::None;
    QPoint a_pressPos;
    QPoint a_panStart;
    QPoint a_panScroll;
    QPointF a_selectFrom;
    bool a_moved = false;

    bool a_pen = false;
    QString a_part = QStringLiteral("1");
    qucs_s::markup::Drawing a_drawing;
    qucs_s::markup::Stroke a_stroke;               // the one being drawn
    bool a_inking = false;
    bool a_erasing = false;
    bool a_erased = false;
    QList<qucs_s::markup::Stroke> a_beforeErase;  // the strokes as an eraser's drag found them
};

} // namespace qucs_s::image

/*!
 * A picture in a tab: a toolbar (zoom, the turns, the selection mode, an
 * animation's or a file of several pictures' frames, the background, a
 * menu, the pen), the picture, and under it what it is - its format,
 * size, colours - with the pixel under the pointer and the selection. It
 * is read, not edited: Save As writes a copy, converted when its suffix is
 * another format's. When its file changes - a plot written again - it is
 * read again, the view kept, and what the pen drew with it. Opened for the
 * suffixes of suffixes().
 *
 * What the pen draws is the tab's, not the file's: it is copied and printed
 * with the picture, never written into a file (Save As, converted or not).
 */
class ImageDoc : public QFrame, public QucsDoc
{
    Q_OBJECT

public:
    ImageDoc(QucsApp* app, const QString& name);
    ~ImageDoc() override;

    // QucsDoc
    void setName(const QString& name) override;
    bool load() override;
    /// Nothing to write, but a copy under a new name (Save As): the file
    /// itself, or converted to the format of the new name's suffix.
    int save() override;
    void print(QPrinter* printer, QPainter* painter, bool printAll, bool fitToPage) override;
    void becomeCurrent(bool) override;
    double zoomBy(double factor) override;
    void showAll() override;
    void zoomToSelection() override;
    void showNoZoom() override;

    qucs_s::image::ImageView* view() const { return a_view; }
    /// For tests: \a hook runs with an SVG's path once QtSvg has parsed it
    /// (a file written again then); none for an empty one.
    static void setAfterSvgParse(std::function<void(const QString&)> hook);
    /// The format it was read as ("png", "jpeg", "svg"...).
    QString format() const { return a_format; }
    /// Its size in pixels as in the file (an SVG's own size).
    QSize imageSize() const { return a_view->imageSize(); }
    bool isVector() const { return a_svg != nullptr; }
    /// Its frames: an animation's, the pictures of a file of several (a
    /// TIFF's pages, an icon's sizes); 1 for most.
    int frameCount() const;
    int currentFrame() const { return a_frame; }
    bool isAnimated() const { return a_animated && a_frames.size() > 1; }
    bool isPlaying() const;
    /// How long \a frame is shown, ms.
    int frameDelay(int frame) const;
    /// Why it is not shown (its file cannot be read now), or empty.
    QString problem() const { return a_problem; }
    /// What the bar under it says: what it is; the pixel under the
    /// pointer; the selection.
    QString facts() const;
    QString pointerText() const;
    QString selectionText() const;
    /// The picture as it is shown - turned, the frame in sight, an SVG
    /// drawn at \a svgScale times its size -, of the selection alone when
    /// \a selectionOnly and there is one.
    QImage picture(bool selectionOnly = true, qreal svgScale = 2.0) const;
    /// The picture as it is in the file: the frame in sight, not turned,
    /// an SVG at its own size.
    QImage filePicture() const;

    /// Reads the file again, the view kept.
    bool reload();

    /// What frame \a frame's strokes are kept on: its number from 1 - an
    /// animation's, all of them on 1, drawn over every frame.
    QString partOf(int frame) const;
    /// Whether its strokes are said by frame: a file of several pictures
    /// not played (a TIFF's pages, an icon's sizes).
    bool drawnByFrame() const { return frameCount() > 1 && !isAnimated(); }
    /// What the pen drew read for Claude (markup::readPage(), with nothing
    /// known of what is under it): each stroke in the order drawn, its
    /// number, how it was drawn, its tool, colour and box in the picture's
    /// pixels as in the file - an arrow's tip and tail too -, its frame
    /// when drawnByFrame(), and (\a points) its points.
    QJsonArray readDrawing(bool points = false) const;
    /// The readings a sentence each, for a prompt: the latest \a most, the
    /// earlier counted, those marked addressed left out and named.
    QString drawingSentences(int most = 30) const;
    qucs_s::markup::PenButton* penButton() const { return a_penButton; }

    // For the tests.
    QComboBox* zoomBox() const { return a_zoomBox; }
    QWidget* frameBar() const { return a_frameBar; }
    QMenu* moreMenu() const { return a_moreMenu; }

public slots:
    void setFrame(int frame);
    void stepFrame(int by);
    void setPlaying(bool playing);
    void togglePlaying();
    void rotateLeft();
    void rotateRight();
    /// The selection, or the whole picture, into the clipboard.
    void copyImage();
    void copyPath();
    void selectAll();
    void openExternally();
    void revealInFileManager();
    /// An SVG's text in the text editor, in place of the picture.
    void editAsText();

signals:
    void reloaded();
    void frameChanged(int frame);

protected:
    void changeEvent(QEvent* event) override;

private:
    struct Picture;
    static bool read(const QString& path, Picture* into, QString* why);
    void show(Picture& picture, bool keepView);
    void buildUi();
    void restyle();
    void updateZoomBox();
    void updateFrameBar();
    void updatePointer(QPoint pixel);
    void updateSelection();
    void showProblem(const QString& text);
    void scheduleFrame();
    void watch();
    void setBackground(qucs_s::image::ImageView::Background background);
    void setPixelGrid(bool shown);
    /// The pen's menu as the drawing is.
    void updatePen();
    /// \a image (the picture as in the file, or \a part of it, \a scale
    /// pixels to one of its) with what the pen drew on the frame shown.
    void drawStrokes(QImage& image, const QRectF& part, qreal scale) const;

    QString a_source;   // the file it was read from
    QString a_format;
    QString a_facts;
    QString a_problem;
    QString a_pointer;
    QList<QImage> a_frames;
    QList<int> a_delays;
    bool a_animated = false;
    bool a_playing = false;
    int a_frame = 0;
    int a_skipped = 0;
    bool a_resolutionSaid = false;
    QPoint a_hover{-1, -1};
    std::unique_ptr<QSvgRenderer> a_svg;

    QFileSystemWatcher* a_watcher = nullptr;
    QTimer* a_reloadTimer = nullptr;
    QTimer* a_playTimer = nullptr;

    QStackedWidget* a_stack = nullptr;
    QWidget* a_toolbar = nullptr;
    QToolButton* a_zoomOutButton = nullptr;
    QToolButton* a_zoomInButton = nullptr;
    QComboBox* a_zoomBox = nullptr;
    QToolButton* a_selectButton = nullptr;
    QWidget* a_frameBar = nullptr;
    QToolButton* a_prevButton = nullptr;
    QToolButton* a_playButton = nullptr;
    QToolButton* a_nextButton = nullptr;
    QLabel* a_frameLabel = nullptr;
    qucs_s::markup::PenButton* a_penButton = nullptr;
    QToolButton* a_fitWidthButton = nullptr;   // beside the pen
    QToolButton* a_backgroundButton = nullptr;
    QToolButton* a_menuButton = nullptr;
    QMenu* a_moreMenu = nullptr;
    QAction* a_editAsText = nullptr;
    QAction* a_gridAction = nullptr;
    QList<QAction*> a_backgroundActions;
    qucs_s::image::ImageView* a_view = nullptr;
    QWidget* a_infoBar = nullptr;
    QLabel* a_factsLabel = nullptr;
    QLabel* a_selectionLabel = nullptr;
    QLabel* a_pointerLabel = nullptr;
    QLabel* a_problemLabel = nullptr;
};

#endif // QUCS_IMAGEDOC_H
