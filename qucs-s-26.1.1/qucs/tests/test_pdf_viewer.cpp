/*
 * The PDF viewer (pdfdoc.h): a PDF document opened in a tab of its own -
 * one tab for one file - its pages laid out to the width, drawn, gone
 * through by page, zoomed as the View menu and the toolbar do, fitted;
 * its text searched, the matches gone through, selected (a word, a page)
 * and copied; its links followed; read again when the file changes; its
 * pages at the side; saved under another name; a file that is not a PDF
 * refused; and every command of the Edit, Positioning, Insert, Simulation
 * and View menus, and the document's commands of the File menu, used with
 * it in front - none of them may take it for a schematic.
 */
#include <QScopeGuard>
#include <QtTest>
#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QListWidget>
#include <QMenuBar>
#include <QMessageBox>
#include <QPainter>
#include <QPdfDocument>
#include <QPdfSelection>
#include <QPdfLink>
#include <QPdfLinkModel>
#include <QPdfSearchModel>
#include <QPdfWriter>
#include <random>
#include <QPushButton>
#include <QTimer>
#include <QToolButton>
#include <QHBoxLayout>
#include <QPrinter>
#include <QScrollBar>
#include <QStatusBar>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTextDocument>
#include <QTreeView>

#include "gpurendering.h"
#ifdef QUCS_GPU_VIEW
#include "rhicanvas.h"
#endif
#include "config.h"
#include "extsimkernels/spicecompat.h"
#include "isolated_settings.h"
#include "settings.h"
#include "main.h"
#include "misc.h"
#include "module.h"
#include "pdfdoc.h"
#include "menu_owner_close.h"
#include "qucs.h"
#include "qucscontrol.h"
#include "schematic.h"

using qucs_s::pdf::PageView;

namespace {

// A PDF of \a pages pages: "Page n" at the top of each, "needle" twice on
// the third, a link on the first. Written by Qt, as a report would be.
bool writePdf(const QString& path, int pages)
{
    QPdfWriter writer(path);
    writer.setPageSize(QPageSize(QPageSize::A4));
    writer.setTitle(QStringLiteral("The probe"));
    QTextDocument doc;
    QFont font(QStringLiteral("Helvetica"));
    font.setPointSize(28);
    doc.setDefaultFont(font);
    QString html = QStringLiteral("<p>Page 1. Hello world, see <a href='https://example.org/datasheet'>the datasheet</a>.</p>");
    for (int i = 2; i <= pages; ++i) {
        html += QStringLiteral("<p style='page-break-before:always'>Page %1.</p>").arg(i);
        if (i == 3) html += QStringLiteral("<p>Here is the needle, and another needle.</p>");
    }
    doc.setHtml(html);
    doc.print(&writer);
    return QFileInfo(path).size() > 0;
}

// A PDF of three pages written by hand, with what Qt's writer leaves out:
// an outline ("1 Introduction" on page 1, "2.2.1 Modulation Efficiency"
// lower on page 3) and page labels (i, then S-1, S-2). "Figure 2.15:" on
// pages 2 and 3.
bool writeOutlinedPdf(const QString& path)
{
    const QStringList texts{QStringLiteral("Front matter"), QStringLiteral("Introduction. Figure 2.15: a sketch"),
                            QStringLiteral("Modulation. Figure 2.15: the bands")};
    QList<QByteArray> objects;
    objects << "<< /Type /Catalog /Pages 2 0 R /Outlines 10 0 R /PageLabels << /Nums [0 << /S /r >> 1 << /P (S-) /S /D >>] >> >>";
    objects << "<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R] /Count 3 >>";
    for (int i = 0; i < 3; ++i)
        objects << QStringLiteral("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 6 0 R >> >> /Contents %1 0 R >>")
                       .arg(7 + i)
                       .toLatin1();
    objects << "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>";
    for (int i = 0; i < 3; ++i) {
        const QByteArray stream = QStringLiteral("BT /F1 24 Tf 72 700 Td (%1) Tj ET BT /F1 24 Tf 72 380 Td (Section on page %2) Tj ET")
                                      .arg(texts.at(i))
                                      .arg(i + 1)
                                      .toLatin1();
        objects << "<< /Length " + QByteArray::number(stream.size()) + " >>\nstream\n" + stream + "\nendstream";
    }
    objects << "<< /Type /Outlines /First 11 0 R /Last 12 0 R /Count 2 >>";
    objects << "<< /Title (1 Introduction) /Parent 10 0 R /Next 12 0 R /Dest [3 0 R /XYZ 0 792 0] >>";
    objects << "<< /Title (2.2.1 Modulation Efficiency) /Parent 10 0 R /Prev 11 0 R /Dest [5 0 R /XYZ 0 420 0] >>";
    QByteArray out = "%PDF-1.4\n";
    QList<int> offsets;
    for (int i = 0; i < objects.size(); ++i) {
        offsets << int(out.size());
        out += QByteArray::number(i + 1) + " 0 obj\n" + objects.at(i) + "\nendobj\n";
    }
    const int xref = int(out.size());
    out += "xref\n0 " + QByteArray::number(objects.size() + 1) + "\n0000000000 65535 f \n";
    for (int o : offsets) out += QByteArray::number(o).rightJustified(10, '0') + " 00000 n \n";
    out += "trailer\n<< /Size " + QByteArray::number(objects.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xref) + "\n%%EOF\n";
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(out) == out.size();
}

// A page of \a n one-letter labels scattered over it, 4 to 8 points tall,
// each its own text object (a drawing's labels, a map's): each its own run.
bool writePagePdf(const QString& path, const QByteArray& stream);

bool writeScatteredPdf(const QString& path, int n)
{
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> x(20, 590), y(20, 770);
    QByteArray stream;
    for (int i = 0; i < n; ++i)
        stream += "BT /F1 " + QByteArray::number(4 + 2 * (i % 3)) + " Tf " + QByteArray::number(x(rng), 'f', 1) + " " + QByteArray::number(y(rng), 'f', 1)
                  + " Td (" + char('a' + i % 26) + ") Tj ET\n";
    return writePagePdf(path, stream);
}

// One page of Helvetica drawn by \a stream.
bool writePagePdf(const QString& path, const QByteArray& stream)
{
    const QList<QByteArray> objects{"<< /Type /Catalog /Pages 2 0 R >>", "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
                                    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>",
                                    "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
                                    "<< /Length " + QByteArray::number(stream.size()) + " >>\nstream\n" + stream + "\nendstream"};
    QByteArray out = "%PDF-1.4\n";
    QList<int> offsets;
    for (int i = 0; i < objects.size(); ++i) {
        offsets << int(out.size());
        out += QByteArray::number(i + 1) + " 0 obj\n" + objects.at(i) + "\nendobj\n";
    }
    const int xref = int(out.size());
    out += "xref\n0 " + QByteArray::number(objects.size() + 1) + "\n0000000000 65535 f \n";
    for (int o : offsets) out += QByteArray::number(o).rightJustified(10, '0') + " 00000 n \n";
    out += "trailer\n<< /Size " + QByteArray::number(objects.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xref) + "\n%%EOF\n";
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(out) == out.size();
}

// The dark pixels of a picture.
int darkPixels(const QImage& image)
{
    int dark = 0;
    for (int y = 0; y < image.height(); ++y)
        for (int x = 0; x < image.width(); ++x)
            if (image.pixelColor(x, y).lightness() < 128) ++dark;
    return dark;
}

// What a page view shows, painted and its tiles all drawn: two grabs
// alike. (A GPU viewport's grab is its last picture, painted when the
// window was; a plain one's is painted for the grab.)
QImage shown(PageView* view)
{
    QImage last;
    // (A zoom under way draws other zooms' tiles scaled, the same frame
    // till it ends.)
    for (int k = 0; k < 250 && view->zooming(); ++k) QTest::qWait(20);
    for (int k = 0; k < 100; ++k) {
        QTest::qWait(40);
        const QImage now = view->viewport()->grab().toImage().convertToFormat(QImage::Format_RGB32);
        if (!last.isNull() && now == last) return now;
        last = now;
    }
    return last;
}

// The time a viewport's paint takes, its painting sent on and timed.
class PaintTimer : public QObject
{
public:
    explicit PaintTimer(QWidget* viewport) : QObject(viewport) { viewport->installEventFilter(this); }
    qint64 worst = 0;   // µs
    int paints = 0;
    QList<qint64> times;   // µs, each paint's
    qint64 median() const
    {
        QList<qint64> sorted = times;
        std::sort(sorted.begin(), sorted.end());
        return sorted.isEmpty() ? 0 : sorted.at(sorted.size() / 2);
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (event->type() != QEvent::Paint || a_inside) return false;
        a_inside = true;
        QElapsedTimer t;
        t.start();
        QCoreApplication::sendEvent(watched, event);
        times << t.nsecsElapsed() / 1000;
        worst = std::max(worst, times.last());
        ++paints;
        a_inside = false;
        return true;
    }

private:
    bool a_inside = false;
};

// Whatever dialog comes up is closed: the commands are used, not answered.
class DialogCloser : public QObject
{
public:
    explicit DialogCloser(QObject* parent) : QObject(parent)
    {
        startTimer(40);
    }
    int closed = 0;

protected:
    void timerEvent(QTimerEvent*) override
    {
        if (QWidget* w = QApplication::activeModalWidget()) {
            if (auto* d = qobject_cast<QDialog*>(w)) d->reject();
            else w->close();
            ++closed;
        }
    }
};

// Links to the web end here, not in a browser.
class UrlCatcher : public QObject
{
    Q_OBJECT
public:
    QList<QUrl> urls;
public slots:
    void open(const QUrl& url) { urls << url; }
};

} // namespace

class TestPdfViewer : public QObject
{
    Q_OBJECT

    QTemporaryDir dir;
    QucsApp* app = nullptr;
    QString file;
    UrlCatcher catcher;

    PdfDoc* pdf() const { return qobject_cast<PdfDoc*>(app->DocumentTab->currentWidget()); }

private slots:
    void initTestCase()
    {
        QVERIFY(dir.isValid());
        useIsolatedSettings(dir.filePath("settings"));
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        QucsSettings.firstRun = false;
        QucsSettings.NgspiceExecutable = QStandardPaths::findExecutable("false");
        QucsSettings.S4Qworkdir = dir.filePath("s4q");
        QucsSettings.tempFilesDir.setPath(dir.filePath("s4q"));
        QDir().mkpath(dir.filePath("s4q"));
        QDir().mkpath(dir.filePath("ws"));
        QucsSettings.qucsWorkspaceDir.setPath(dir.filePath("ws"));
        QucsSettings.QucsWorkDir.setPath(dir.filePath("ws"));
        QucsVersion = VersionTriplet(PACKAGE_VERSION);
        Module::registerModules();
        QDesktopServices::setUrlHandler(QStringLiteral("https"), &catcher, "open");
        file = dir.filePath("ws/probe.pdf");
        QVERIFY(writePdf(file, 3));
        app = new QucsApp(false);
        QucsMain = app;
        app->resize(1200, 900);
        app->show();
        QVERIFY(QTest::qWaitForWindowExposed(app));
    }

    void cleanupTestCase()
    {
        QDesktopServices::unsetUrlHandler(QStringLiteral("https"));
        for (QucsDoc* doc : app->allDocuments()) {
            if (auto* sch = dynamic_cast<Schematic*>(doc)) sch->setChanged(false);
            doc->setDocChanged(false);
        }
        app->closeAllFiles();
        delete app;
        QucsMain = nullptr;
    }

    // A tab of its own - once - known as a document by the window and by
    // Claude's tools.
    void aPdfOpensInATab()
    {
        QVERIFY(app->gotoPage(file));
        PdfDoc* doc = pdf();
        QVERIFY(doc != nullptr);
        QVERIFY(QucsApp::isPdfDocument(doc));
        QVERIFY(!QucsApp::isTextDocument(doc));
        QVERIFY(QucsApp::schematicIn(doc) == nullptr);
        QCOMPARE(app->getDoc(), static_cast<QucsDoc*>(doc));
        QCOMPARE(QucsApp::documentWidget(app->getDoc()), static_cast<QWidget*>(doc));
        QCOMPARE(doc->pageCount(), 3);
        QCOMPARE(doc->title(), QStringLiteral("The probe"));
        QVERIFY(doc->problem().isEmpty());
        QCOMPARE(app->DocumentTab->tabText(app->DocumentTab->currentIndex()).remove('&'), QStringLiteral("probe.pdf"));
        QVERIFY(doc->getDataDisplay().isEmpty());   // not simulated
        const int tabs = app->DocumentTab->count();
        QVERIFY(app->gotoPage(file));
        QCOMPARE(app->DocumentTab->count(), tabs);
        QCOMPARE(app->findDoc(file), static_cast<QucsDoc*>(doc));
        QVERIFY(app->allDocuments().contains(doc));

        auto* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        QVERIFY(QucsControl::textOf(control->callNow("get_state", {})).remove(' ').contains("\"kind\":\"pdf\""));
        QVERIFY(control->callNow("get_schematic", {}).value("isError").toBool());   // not a schematic
    }

    // From the Content panel and the File Browser (and a drop): the same
    // tab, not the system's viewer.
    // The tab closed by its close button while the page's menu is up: the
    // menu goes with it and nothing is freed twice (a QMenu on the stack of the slot,
    // shown with exec(), freed as if allocated when the tab closed in
    // exec()'s loop - the abort of 27.0.7 in the layout viewer).
    void aTabClosedWithItsMenuUpTakesTheMenuWithIt()
    {
        QVERIFY(app->gotoPage(file));
        PdfDoc* doc = pdf();
        QVERIFY(doc != nullptr);
        ContextMenuTabWidget* pane = app->paneOf(doc);
        QVERIFY(pane != nullptr);
        const QString wrong = menu_owner_close::closeWithMenuUp(
            doc, [doc] { emit doc->view()->menuRequested(doc->view()->mapToGlobal(QPoint(20, 20))); },
            [pane, doc] { menu_owner_close::clickClose(pane, doc); });
        QVERIFY2(wrong.isEmpty(), qPrintable(wrong));
    }

    void itOpensFromThePanels()
    {
        const int tabs = app->DocumentTab->count();
        app->openFileFromProjectView(QFileInfo(file), QString());
        QCOMPARE(app->DocumentTab->count(), tabs);
        QVERIFY(QucsApp::isPdfDocument(app->DocumentTab->currentWidget()));
    }

    // Laid out to the width, drawn, gone through by page.
    void pagesAreShownAndGoneThrough()
    {
        PdfDoc* doc = pdf();
        PageView* view = doc->view();
        QCOMPARE(view->fit(), PageView::Fit::Width);
        QTRY_VERIFY(view->pageRect(0).width() > 100);
        QVERIFY(std::abs(view->pageRect(0).width() - (view->viewport()->width() - 32)) <= 2);
        QCOMPARE(view->currentPage(), 0);
        QCOMPARE(doc->pageField()->text(), QStringLiteral("1"));
        // Drawn: the paper white, the text dark.
        const QImage shot = shown(view);
        const QRect page = view->pageRect(0).intersected(view->viewport()->rect());
        int dark = 0, white = 0;
        for (int y = page.top(); y < page.bottom(); y += 3)
            for (int x = page.left(); x < page.right(); x += 3) {
                const QColor c = shot.pixelColor(QPoint(x, y) * shot.devicePixelRatio());
                if (c.lightness() < 100) ++dark;
                else if (c.lightness() > 245) ++white;
            }
        QVERIFY2(dark > 20 && white > dark * 5, qPrintable(QStringLiteral("%1 %2").arg(dark).arg(white)));
        QVERIFY(view->tilesRendered() > 0);

        doc->nextPage();
        QCOMPARE(view->currentPage(), 1);
        QCOMPARE(doc->pageField()->text(), QStringLiteral("2"));
        doc->lastPage();
        QCOMPARE(view->currentPage(), 2);
        doc->previousPage();
        QCOMPARE(view->currentPage(), 1);
        doc->firstPage();
        QCOMPARE(view->currentPage(), 0);
        doc->pageField()->setText(QStringLiteral("3"));
        QMetaObject::invokeMethod(doc->pageField(), "returnPressed");
        QCOMPARE(view->currentPage(), 2);
        doc->pageField()->setText(QStringLiteral("99"));   // no such page: stays
        QMetaObject::invokeMethod(doc->pageField(), "returnPressed");
        QCOMPARE(view->currentPage(), 2);
        // The keys: Home, End.
        view->setFocus();
        QTest::keyClick(view, Qt::Key_Home);
        QCOMPARE(view->currentPage(), 0);
        QTest::keyClick(view, Qt::Key_End);
        QCOMPARE(view->currentPage(), 2);
        doc->firstPage();
    }

    // Zoomed by the View menu and the toolbar; fitted; the point in sight kept.
    void itIsZoomed()
    {
        PdfDoc* doc = pdf();
        PageView* view = doc->view();
        app->magOne->trigger();   // View > View 1:1
        QCOMPARE(view->zoom(), 1.0);
        QCOMPARE(view->fit(), PageView::Fit::None);
        const QSizeF points = doc->document()->pagePointSize(0);
        QVERIFY(std::abs(view->pageRect(0).width() - points.width() * view->pixelsPerPoint()) <= 2);
        app->magPlus->trigger();   // View > Zoom In: in frames (zoomIsSmooth)
        QCOMPARE(view->targetZoom(), 1.25);
        QTRY_COMPARE(view->zoom(), 1.25);
        QVERIFY(!app->magPlus->isChecked());   // not a mode
        app->magMinus->trigger();
        QTRY_COMPARE(view->zoom(), 1.0);
        app->magAll->trigger();   // View All: the page whole
        QCOMPARE(view->fit(), PageView::Fit::Page);
        QVERIFY(view->pageRect(0).height() <= view->viewport()->height() - 30);
        app->magSel->trigger();   // Zoom to Selection: the width
        QCOMPARE(view->fit(), PageView::Fit::Width);
        view->setZoom(100);   // clamped
        QCOMPARE(view->zoom(), PageView::MaxZoom);
        // At 1600% only the tiles in sight are drawn.
        const int before = view->tilesRendered();
        view->viewport()->repaint();
        QVERIFY(view->tilesRendered() - before < 40);
        view->setZoom(0.001);
        QCOMPARE(view->zoom(), PageView::MinZoom);
        // The toolbar's Fit Width, right after the pen: from that zoom back
        // to the pages as wide as the view.
        auto* fitWidth = doc->findChild<QToolButton*>(QStringLiteral("pdfFitWidth"));
        QVERIFY(fitWidth != nullptr);
        auto* pen = doc->findChild<qucs_s::markup::PenButton*>();
        QVERIFY(pen != nullptr);
        auto* bar = qobject_cast<QHBoxLayout*>(pen->parentWidget()->layout());
        QVERIFY(bar != nullptr);
        QCOMPARE(bar->indexOf(fitWidth), bar->indexOf(pen) + 1);
        QTest::mouseClick(fitWidth, Qt::LeftButton);
        QCOMPARE(view->fit(), PageView::Fit::Width);
        const int gap = view->viewport()->width() - view->pageRect(0).width();
        QVERIFY2(gap >= 0 && gap < 80, qPrintable(QString::number(gap)));
    }

    // A zoom is smooth (the user's "focus on making zoom in and zoom out
    // very smooth in the pdf viewer"): its frames drawn from the tiles at
    // hand, another zoom's scaled, none rendered - a pinch's 60 frames on a
    // paper some 5 ms each where they were 25-37 -, the tiles at the zoom
    // reached once it ends; a step (the toolbar's, the View menu's, a mouse
    // wheel's notch) in frames over 150 ms, the point under it kept.
    void zoomIsSmooth()
    {
        PdfDoc* doc = pdf();
        PageView* view = doc->view();
        doc->firstPage();
        // (From the width: a page narrower than the view is in its middle,
        // whatever point a zoom is about.)
        view->setZoom(1.0);
        view->setFit(PageView::Fit::Width);
        QVERIFY(!view->zooming());
        shown(view);
        auto* timer = new PaintTimer(view->viewport());
        const auto pointAt = [view](QPoint at) {
            QPointF in;
            const int page = view->pageAt(at, &in);
            return std::make_pair(page, in);
        };
        // A pinch: no tile rendered, the old ones scaled; the point under
        // the fingers kept.
        // (On the page's first line, "Page 1. Hello world": its frames are
        // told from the zoom's own by the text.)
        const QRectF text = doc->document()->getAllText(0).boundingRectangle();
        QVERIFY(!text.isEmpty());
        const QPoint fingers = (QPointF(view->pageRect(0).topLeft()) + (text.topLeft() + QPointF(80, 14)) * view->pixelsPerPoint()).toPoint();
        QVERIFY(view->viewport()->rect().contains(fingers));
        QVERIFY(pointAt(fingers).first >= 0);
        const auto gesture = [view, fingers](Qt::NativeGestureType type, qreal value) {
            QNativeGestureEvent e(type, QPointingDevice::primaryPointingDevice(), 2, fingers, fingers, view->viewport()->mapToGlobal(QPointF(fingers)),
                                  value, QPointF());
            QCoreApplication::sendEvent(view->viewport(), &e);
        };
        int rendered = view->tilesRendered(), scaled = view->tilesScaled();
        const qreal fitted = view->zoom();
        timer->times.clear();
        for (int i = 0; i < 10; ++i) {
            gesture(Qt::ZoomNativeGesture, 0.03);
            view->viewport()->repaint();
        }
        // Scrolled meanwhile (two fingers): not undone, the point under
        // them taken again.
        view->verticalScrollBar()->setValue(view->verticalScrollBar()->value() + 40);
        const auto [page, in] = pointAt(fingers);
        for (int i = 0; i < 20; ++i) {
            gesture(Qt::ZoomNativeGesture, 0.03);
            view->viewport()->repaint();
        }
        QVERIFY(view->zooming());
        QVERIFY(std::abs(view->zoom() - fitted * std::pow(1.03, 30)) < 1e-9);
        QCOMPARE(view->tilesRendered(), rendered);
        QVERIFY2(view->tilesScaled() > scaled, qPrintable(QString::number(view->tilesScaled() - scaled)));
        const auto [pageAfter, inAfter] = pointAt(fingers);
        QCOMPARE(pageAfter, page);
        // (Each event placed from the point: one rounding to a pixel, not
        // one an event - 2 pixels in 20.)
        qInfo("the point under the fingers moved %.2f px", QLineF(inAfter, in).length() * view->pixelsPerPoint());
        QVERIFY2(QLineF(inAfter, in).length() * view->pixelsPerPoint() <= 0.75,
                 qPrintable(QStringLiteral("%1 %2 against %3 %4, %5 px a point, scroll %6 of %7")
                                .arg(inAfter.x()).arg(inAfter.y()).arg(in.x()).arg(in.y()).arg(view->pixelsPerPoint())
                                .arg(view->horizontalScrollBar()->value()).arg(view->horizontalScrollBar()->maximum())));
        qInfo("a pinch's frames: median %.1f ms, worst %.1f ms", timer->median() / 1000.0, timer->worst / 1000.0);
        // Its frame the page's ink once, from the tiles at hand: as white
        // between the glyphs as the zoom's own tiles make it (a tile is
        // the ink alone - the preview drawn under them gave a grey halo).
        const auto whiteShare = [view](const QImage& shot) {
            const QRect area = view->pageRect(view->currentPage()).intersected(view->viewport()->rect()).adjusted(8, 8, -8, -8);
            int white = 0, all = 0;
            for (int y = area.top(); y < area.bottom(); y += 2)
                for (int x = area.left(); x < area.right(); x += 2, ++all)
                    if (shot.pixelColor(QPoint(x, y) * shot.devicePixelRatio()).lightness() > 245) ++white;
            return all > 0 ? double(white) / all : 0.0;
        };
        const double during = whiteShare(view->viewport()->grab().toImage());
        // The fingers lifted: its tiles at once, each frame then the zoom's
        // own.
        gesture(Qt::EndNativeGesture, 0);
        QVERIFY(!view->zooming());
        const double after = whiteShare(shown(view));
        qInfo("white between the glyphs: %.4f during, %.4f after", during, after);
        // (The grey: some 1.3 times the tiles' own scaled, the halo 2.3.)
        QVERIFY2(1 - during < 1.8 * (1 - after), qPrintable(QStringLiteral("%1 %2").arg(during).arg(after)));
        QVERIFY(view->tilesRendered() > rendered);
        rendered = view->tilesRendered();
        scaled = view->tilesScaled();
        view->viewport()->repaint();
        QCOMPARE(view->tilesRendered(), rendered);
        QCOMPARE(view->tilesScaled(), scaled);

        // A step, the View menu's: in frames, none rendering a tile, from
        // the zoom shown to its own; the middle kept.
        const qreal z = view->zoom();
        const QPoint middle = view->viewport()->rect().center();
        const auto [pageM, inM] = pointAt(middle);
        QList<int> renderedAt;
        auto frames = connect(view, &PageView::zoomChanged, view, [&renderedAt, view] { renderedAt << view->tilesRendered(); });
        QVERIFY(std::abs(doc->zoomBy(2) - z * 1.25) < 1e-9);   // (the zoom it reaches)
        QCOMPARE(view->zoom(), z);
        QVERIFY(std::abs(view->targetZoom() - z * 1.25) < 1e-9);
        QVERIFY(view->zooming());
        QTRY_VERIFY(std::abs(view->zoom() - z * 1.25) < 1e-12);
        disconnect(frames);
        QVERIFY2(renderedAt.size() >= 3, qPrintable(QString::number(renderedAt.size())));
        for (int r : std::as_const(renderedAt)) QCOMPARE(r, rendered);
        const auto [pageM2, inM2] = pointAt(middle);
        QCOMPARE(pageM2, pageM);
        QVERIFY(QLineF(inM2, inM).length() * view->pixelsPerPoint() <= 1.0);
        // Then its tiles.
        QTRY_VERIFY(!view->zooming());
        shown(view);
        QVERIFY(view->tilesRendered() > rendered);
        // Steps before the end go on from it: two, 1.25 times 1.25.
        const qreal z2 = view->zoom();
        view->zoomSmoothly(1.25);
        view->zoomSmoothly(1.25);
        QVERIFY(std::abs(view->targetZoom() - z2 * 1.5625) < 1e-9);
        QTRY_VERIFY(std::abs(view->zoom() - z2 * 1.5625) < 1e-12);
        // A mouse wheel's notch with Ctrl: a step; a trackpad's scroll: at
        // once, settled after.
        const QPointF wheelAt(view->viewport()->rect().center());
        QWheelEvent notch(wheelAt, view->viewport()->mapToGlobal(wheelAt), QPoint(), QPoint(0, -120), Qt::NoButton, Qt::ControlModifier,
                          Qt::NoScrollPhase, false);
        const qreal z3 = view->targetZoom();
        QCoreApplication::sendEvent(view->viewport(), &notch);
        QVERIFY(std::abs(view->zoom() - z3) < 1e-12);   // (its frames to come)
        QVERIFY(std::abs(view->targetZoom() - z3 * std::pow(1.0015, -120)) < 1e-9);
        QTRY_VERIFY(std::abs(view->zoom() - z3 * std::pow(1.0015, -120)) < 1e-12);
        QTRY_VERIFY(!view->zooming());
        QWheelEvent scroll(wheelAt, view->viewport()->mapToGlobal(wheelAt), QPoint(0, 4), QPoint(0, 20), Qt::NoButton, Qt::ControlModifier,
                           Qt::ScrollUpdate, false);
        const qreal z4 = view->zoom();
        QCoreApplication::sendEvent(view->viewport(), &scroll);
        QVERIFY(std::abs(view->zoom() - z4 * std::pow(1.0015, 20)) < 1e-9);
        QVERIFY(view->zooming());
        QTRY_VERIFY(!view->zooming());
        // The tools' zoom (show_pdf's) at once, a step under way ended.
        view->zoomSmoothly(2);
        view->setZoom(1.5);
        QCOMPARE(view->zoom(), 1.5);
        QCOMPARE(view->targetZoom(), 1.5);
        QVERIFY(!view->zooming());
        QTest::qWait(300);
        QCOMPARE(view->zoom(), 1.5);
        delete timer;
        view->setFit(PageView::Fit::Width);
    }



    // A drag over a page of labels asks little:
    // each of Qt's calls for a character reads the page's text again,
    // 3 ms on 3,000 runs, 12 on 12,000, and a drag's step took three to five
    // of them. Now a point in a character met before, or nearest a run of
    // one character met before, asks none; a step over the same characters
    // keeps its selection; a point beyond pdfium's reach of every run is
    // not tried.
    void aDragOverLabelsAsksLittle()
    {
        const QString labels = dir.filePath("ws/labels.pdf");
        QVERIFY(writeScatteredPdf(labels, 3000));
        QVERIFY(app->gotoPage(labels));
        PdfDoc* doc = pdf();
        // (Closed however the function ends: left open, the functions after
        // it read the labels, not the test's file.)
        const auto closed = qScopeGuard([this] {
            for (int i = app->DocumentTab->count(); i-- > 0;)
                if (QucsApp::isPdfDocument(app->DocumentTab->widget(i))
                    && QFileInfo(static_cast<PdfDoc*>(app->DocumentTab->widget(i))->getDocName()).fileName() != QFileInfo(file).fileName())
                    app->slotFileClose(i);
        });
        PageView* view = doc->view();
        QTRY_COMPARE(doc->pageCount(), 1);
        const QList<QPolygonF> runs = doc->document()->getAllText(0).bounds();
        QVERIFY(runs.size() > 2500);
        const QPointF from = runs.at(runs.size() / 2).boundingRect().center();
        const int before = view->textCalls();
        QElapsedTimer t;
        t.start();
        for (int k = 1; k <= 150; ++k) view->selectText(0, from, from + QPointF(k, k * 0.3));
        const int calls = view->textCalls() - before;
        qInfo("a drag of 150 steps over 3,000 labels: %d calls of Qt's, %lld ms", calls, t.elapsed());
        // (Three to five a step before - 450 and more -; here 91, on CI's
        // Linux, Qt 6.10, 178.)
        QVERIFY2(calls < 300, qPrintable(QString::number(calls)));
        // The same selection as asked afresh, nothing kept.
        const QString dragged = view->selectedText();
        QVERIFY(!dragged.isEmpty());
        view->setDocument(doc->document());
        QVERIFY(view->selectText(0, from, from + QPointF(150, 45)));
        QCOMPARE(view->selectedText(), dragged);
        // A point off the text (the page's corner, beyond pdfium's reach
        // of every label): not tried itself; the nearest runs along them,
        // six hit tests at most (there were up to 51, 110 ms on 12,000).
        const int quiet = view->textCalls();
        QVERIFY(!view->selectText(0, QPointF(2, 2), QPointF(3, 3)));
        QVERIFY2(view->textCalls() - quiet <= 8, qPrintable(QString::number(view->textCalls() - quiet)));
        app->slotFileClose(app->DocumentTab->indexOf(doc));
        QVERIFY(app->findDoc(labels) == nullptr);
        // A line of letters 200 points apart (one run, its gaps wider than
        // a search along it reaches): pressed below a gap, six hit tests a
        // point at most - two of Qt's calls each - where there were 17.
        const QString spaced = dir.filePath("ws/spaced.pdf");
        QVERIFY(writePagePdf(spaced, "BT /F1 12 Tf 200 Tc 72 400 Td (abc) Tj ET\n"));
        QVERIFY(app->gotoPage(spaced));
        doc = pdf();
        view = doc->view();
        QTRY_COMPARE(doc->pageCount(), 1);
        const QRectF line = doc->document()->getAllText(0).boundingRectangle();
        QVERIFY(line.width() > 200);
        const int along = view->textCalls();
        view->selectText(0, QPointF(175, line.bottom() + 40), QPointF(176, line.bottom() + 40));
        QVERIFY2(view->textCalls() - along <= 26, qPrintable(QString::number(view->textCalls() - along)));
        app->slotFileClose(app->DocumentTab->indexOf(doc));
    }

    // A zoom with the pointer beside a page (the grey margins at Fit Page)
    // keeps the point under it, as on the page
    // (the page in sight's top left corner was thrown under the pointer,
    // a jump of up to a page). And a file read again during a step's frames
    // keeps the step's end (N2: it stayed where the frames were).
    void aZoomBesideAPageKeepsThePointer()
    {
        PdfDoc* doc = pdf();
        PageView* view = doc->view();
        view->setFit(PageView::Fit::Page);
        view->goToPage(1, QPointF(0, doc->document()->pagePointSize(1).height() / 2 - 100));
        shown(view);
        const QRect page = view->pageRect(1);
        QVERIFY2(page.left() > 20, "no margin beside the page");
        const QPoint at(page.left() / 2, view->viewport()->height() / 2);
        QVERIFY(at.y() > page.top() && at.y() < page.bottom());
        const qreal f = std::pow(1.0015, 120);
        QWheelEvent notch(QPointF(at), view->viewport()->mapToGlobal(QPointF(at)), QPoint(), QPoint(0, 120), Qt::NoButton, Qt::ControlModifier,
                          Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(view->viewport(), &notch);
        QTRY_VERIFY(!view->zooming());
        const QRect after = view->pageRect(1);
        const double wanted = at.y() + (page.top() - at.y()) * f;
        QVERIFY2(std::abs(after.top() - wanted) <= 2, qPrintable(QStringLiteral("the page's top %1, %2 wanted (it was %3, the pointer at %4)")
                                                                     .arg(after.top()).arg(wanted).arg(page.top()).arg(at.y())));
        // Read again in a step's frames: its end. (No warning of Qt's: the
        // search model given a null document at each reload said
        // "QObject::connect(QPdfDocument, QPdfSearchModel): invalid nullptr
        // parameter".)
        QTest::failOnWarning(QRegularExpression(QStringLiteral("invalid nullptr parameter")));
        const qreal z = view->zoom();
        view->zoomSmoothly(1.5);
        QTest::qWait(30);
        QVERIFY(view->zooming());
        QVERIFY(doc->reload());
        QVERIFY(std::abs(view->zoom() - z * 1.5) < 1e-9);
        QTest::qWait(300);
        QVERIFY(std::abs(view->zoom() - z * 1.5) < 1e-9);
        view->setFit(PageView::Fit::Width);
        doc->firstPage();
    }

    // Found, gone through, wrapped round; the menu's Find brings the bar.
    void itIsSearched()
    {
        PdfDoc* doc = pdf();
        doc->find(QStringLiteral("needle"));
        QTRY_COMPARE(doc->searchResultCount(), 2);
        doc->findNext();
        QCOMPARE(doc->currentSearchResult(), 0);
        QTRY_COMPARE(doc->view()->currentPage(), 2);
        doc->findNext();
        QCOMPARE(doc->currentSearchResult(), 1);
        doc->findNext();
        QCOMPARE(doc->currentSearchResult(), 0);
        doc->findNext(true);
        QCOMPARE(doc->currentSearchResult(), 1);
        doc->find(QStringLiteral("nowhere to be found"));
        QTest::qWait(300);
        QCOMPARE(doc->searchResultCount(), 0);
        doc->hideSearch();
        QVERIFY(!doc->searchField()->isVisible());
        app->editFind->trigger();   // Edit > Find
        QVERIFY(doc->searchField()->isVisible());
        doc->hideSearch();
        doc->firstPage();
    }

    // A page's text, a word, a stretch: selected, copied.
    void textIsSelectedAndCopied()
    {
        PdfDoc* doc = pdf();
        PageView* view = doc->view();
        QApplication::clipboard()->clear();
        app->selectAll->trigger();   // Edit > Select All: the page's text
        QVERIFY(view->hasSelection());
        QVERIFY2(view->selectedText().contains("Hello world"), qPrintable(view->selectedText()));
        app->editCopy->trigger();   // Edit > Copy
        QVERIFY(QApplication::clipboard()->text().contains("Hello world"));

        // A word: where the search finds it, double clicked.
        doc->find(QStringLiteral("Hello"));
        QTRY_COMPARE(doc->searchResultCount(), 1);
        doc->findNext();
        QTRY_VERIFY(doc->currentSearchResult() == 0);
        auto* model = doc->findChild<QPdfSearchModel*>();
        QVERIFY(model != nullptr);
        const QList<QRectF> rects = model->resultAtIndex(0).rectangles();
        QVERIFY(!rects.isEmpty());
        QRectF word = rects.first();
        for (const QRectF& r : rects) word = word.united(r);
        doc->hideSearch();
        const QPointF centre = word.center();
        const QPoint at = (view->pageRect(0).topLeft() + centre * view->pixelsPerPoint()).toPoint();
        QTest::mouseDClick(view->viewport(), Qt::LeftButton, Qt::NoModifier, at);
        QCOMPARE(view->selectedText().trimmed(), QStringLiteral("Hello"));
        // A stretch, dragged across: from the word's start past its end.
        view->clearSelection();
        QVERIFY(view->selectText(0, QPointF(word.left() + 0.5, centre.y()), QPointF(word.right() + 40, centre.y())));
        QVERIFY2(view->selectedText().startsWith("Hello"), qPrintable(view->selectedText()));
        // Begun beside the text (the page's corner): from the nearest character.
        QVERIFY(view->selectText(0, QPointF(1, 1), QPointF(word.right() + 2, centre.y())));
        QVERIFY2(view->selectedText().contains("Hello"), qPrintable(view->selectedText()));
        view->clearSelection();
        QVERIFY(!view->hasSelection());
    }

    // The pen, right of Digitize: a drag draws on the page in sight instead
    // of selecting; it is seen, undone, put down with Escape, and Claude's
    // prompt is told what it is round.
    void thePenDrawsOnThePages()
    {
        namespace markup = qucs_s::markup;
        PdfDoc* doc = pdf();
        PageView* view = doc->view();
        QWidget* port = view->viewport();
        QVERIFY(doc->penButton() != nullptr && doc->penButton()->isVisible());
        QCOMPARE(doc->penButton()->parentWidget(), doc->digitizeButton()->parentWidget());
        QVERIFY(doc->penButton()->x() > doc->digitizeButton()->geometry().right());
        auto* bar = qobject_cast<QBoxLayout*>(doc->digitizeButton()->parentWidget()->layout());
        QVERIFY(bar != nullptr);
        QCOMPARE(bar->indexOf(doc->penButton()), bar->indexOf(doc->digitizeButton()) + 1);
        const auto send = [port](QEvent::Type type, QPointF at, Qt::MouseButton button, Qt::MouseButtons held) {
            QMouseEvent e(type, at, port->mapToGlobal(at), button, held, Qt::NoModifier);
            QCoreApplication::sendEvent(port, &e);
        };
        const auto drag = [&send](QPointF from, QPointF to) {
            send(QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
            for (int i = 1; i <= 8; ++i) send(QEvent::MouseMove, from + (to - from) * (i / 8.0), Qt::NoButton, Qt::LeftButton);
            send(QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
        };
        const auto near = [](const QColor& a, const QColor& b, int tolerance) {
            return std::abs(a.red() - b.red()) <= tolerance && std::abs(a.green() - b.green()) <= tolerance && std::abs(a.blue() - b.blue()) <= tolerance;
        };
        const markup::Pen before = markup::currentPen();
        const auto restore = qScopeGuard([&] {
            view->setPenActive(false);
            view->clearDrawing(-1);
            markup::setCurrentPen(before);
        });
        const QColor green(0, 160, 0);
        markup::Pen pen;
        pen.color = green;
        pen.width = 6;
        markup::setCurrentPen(pen);
        view->clearSelection();
        view->setZoom(1.0);
        view->goToPage(0);
        QApplication::processEvents();
        doc->penButton()->click();
        QVERIFY(view->penActive() && doc->penButton()->isChecked());
        const qreal ppp = view->pixelsPerPoint();
        const QPointF corner = view->pageRect(0).topLeft();
        drag(corner + QPointF(100, 300) * ppp, corner + QPointF(300, 350) * ppp);
        QCOMPARE(view->drawing().strokes().size(), 1);
        QVERIFY(!view->hasSelection());   // drawn, not selected
        const markup::Stroke s = view->drawing().strokes().first();
        QCOMPARE(s.on, QStringLiteral("1"));
        QVERIFY(QLineF(s.points.first(), QPointF(100, 300)).length() < 0.01 && QLineF(s.points.last(), QPointF(300, 350)).length() < 0.01);
        QVERIFY(std::abs(s.width - 6 / ppp) < 1e-9);
        // On screen, where it was drawn, and not beside it.
        QApplication::processEvents();
        QImage screen = port->grab().toImage();
        const qreal dpr = screen.devicePixelRatio();
        QVERIFY(near(screen.pixelColor(((corner + QPointF(200, 325) * ppp) * dpr).toPoint()), green, 40));
        QVERIFY(!near(screen.pixelColor(((corner + QPointF(200, 345) * ppp) * dpr).toPoint()), green, 60));
        // The menu's state: one to undo, one here, one in all.
        QVERIFY(doc->penButton()->penMenu() != nullptr);
        // Claude is told, once a revision, and what a ring is round.
        const auto [revision, told] = app->drawingsOf(doc->getDocName());
        QVERIFY(revision > 0);
        QVERIFY2(told.contains(QStringLiteral("page 1")), qPrintable(told));
        QVERIFY(app->drawingsOf(doc->getDocName(), revision).second.isEmpty());
        doc->find(QStringLiteral("Hello"));
        QTRY_COMPARE(doc->searchResultCount(), 1);
        auto* model = doc->findChild<QPdfSearchModel*>();
        QRectF word;
        for (const QRectF& r : model->resultAtIndex(0).rectangles()) word = word.isNull() ? r : word.united(r);
        doc->hideSearch();
        markup::Stroke ring;
        ring.on = PageView::partOf(0);
        ring.color = green;
        ring.width = 2;
        for (int k = 0; k <= 36; ++k) {
            const double a = k * M_PI / 18;
            ring.points << word.center() + QPointF(std::cos(a) * (word.width() / 2 + 6), std::sin(a) * (word.height() / 2 + 6));
        }
        view->addStroke(ring);
        const QString read = QString::fromUtf8(QJsonDocument(doc->readDrawing(false)).toJson(QJsonDocument::Compact));
        QVERIFY2(read.contains(QStringLiteral("Hello")) && read.contains(QStringLiteral("\"page\":1")), qPrintable(read));
        // (Its line as far as the link, not cut at a word where the strokes'
        // reach ends.)
        const QString note = app->drawingsOf(doc->getDocName(), revision).second;
        QVERIFY2(note.contains(QStringLiteral("around \"Hello\" in the text \"Page 1. Hello world, see the\"")), qPrintable(note));
        // Ctrl+Z takes the ring back, Escape puts the pen down; then a drag
        // selects again.
        QTest::keyClick(port, Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(view->drawing().strokes().size(), 1);
        QTest::keyClick(port, Qt::Key_Escape);
        QVERIFY(!view->penActive() && !doc->penButton()->isChecked());
        QTest::keyClick(port, Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(view->drawing().strokes().size(), 1);   // the pen down: not its
        // The eraser takes the line away where it is crossed.
        markup::Pen eraser = pen;
        eraser.tool = markup::Tool::Eraser;
        markup::setCurrentPen(eraser);
        doc->penButton()->click();
        QVERIFY(view->penActive());
        drag(corner + QPointF(200, 300) * ppp, corner + QPointF(200, 350) * ppp);
        QVERIFY(view->drawing().isEmpty());
        QTest::keyClick(port, Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(view->drawing().strokes().size(), 1);
        // Kept when the file is read again.
        QVERIFY(doc->reload());
        QCOMPARE(view->drawing().strokes().size(), 1);
    }

    // screenshot's area screen right after a zoom
    // came back blurred - one paint draws no tile while a zoom settles, and
    // only what fits in its time after. Now the tiles in sight are drawn
    // first.
    void aScreenshotWaitsForTheTiles()
    {
        PdfDoc* doc = pdf();
        PageView* view = doc->view();
        auto* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        view->setZoom(1.0);
        view->goToPage(0);
        QApplication::processEvents();
        view->zoomSmoothly(1.37);   // a zoom no tile has been drawn at
        QVERIFY(view->zooming() || view->tilesMissingInSight() > 0);
        const QJsonObject r = control->callNow("screenshot", {{"area", "screen"}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QucsControl::textOf(r)));
        QVERIFY(!view->zooming());
        QCOMPARE(view->tilesMissingInSight(), 0);
        QVERIFY2(!QucsControl::textOf(r).contains("still being drawn"), qPrintable(QucsControl::textOf(r)));
        view->setZoom(1.0);
    }

    // A page far larger than is drawn at once - 842 by 400,000 points -:
    // drawn at a smaller scale, MostRenderedPixels at most, its ink there;
    // a region of it at the scale asked, as it is on the page; its preview
    // and its print within bounds too; read_pdf's picture of it given. A
    // thin page held to the bound as well. Drawn as asked, a damaged page
    // 1e9 points high took 33 GB, and the program died.
    void aHugePageIsDrawnWithinItsBound()
    {
        // Its tabs closed however it ends, the probe in front: one left
        // open failed the tests after it too.
        const auto closeOurs = qScopeGuard([this] {
            for (int i = app->DocumentTab->count() - 1; i >= 0; --i)
                if (QucsApp::isPdfDocument(app->DocumentTab->widget(i))) {
                    const QString name = QFileInfo(static_cast<PdfDoc*>(app->DocumentTab->widget(i))->getDocName()).fileName();
                    if (name == "tall.pdf" || name == "thin.pdf" || name == "endless.pdf" || name == "high.pdf" || name == "speck.pdf"
                        || name == "small.pdf" || name == "flat.pdf" || name == "point.pdf")
                        app->slotFileClose(i);
                }
            app->gotoPage(file);
        });
        // A page for each box, each drawn by the same content.
        const auto writePages = [this](const QString& name, const QList<QByteArray>& boxes, const QByteArray& content, const QByteArray& extra = {}) {
            QByteArray kids;
            for (qsizetype i = 0; i < boxes.size(); ++i) kids += QByteArray::number(i + 4) + " 0 R ";
            QList<QByteArray> objects{"<< /Type /Catalog /Pages 2 0 R >>",
                                      "<< /Type /Pages /Kids [" + kids + "] /Count " + QByteArray::number(boxes.size()) + " >>",
                                      "<< /Length " + QByteArray::number(content.size()) + " >>\nstream\n" + content + "\nendstream"};
            for (const QByteArray& box : boxes) objects << "<< /Type /Page /Parent 2 0 R /MediaBox [" + box + "] /Contents 3 0 R " + extra + ">>";
            QByteArray bytes = "%PDF-1.4\n";
            QList<qsizetype> offsets;
            for (int i = 0; i < objects.size(); ++i) {
                offsets << bytes.size();
                bytes += QByteArray::number(i + 1) + " 0 obj\n" + objects.at(i) + "\nendobj\n";
            }
            const qsizetype xref = bytes.size();
            bytes += "xref\n0 " + QByteArray::number(objects.size() + 1) + "\n0000000000 65535 f \n";
            for (qsizetype o : offsets) bytes += QByteArray::number(o).rightJustified(10, '0') + " 00000 n \n";
            bytes += "trailer\n<< /Size " + QByteArray::number(objects.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xref) + "\n%%EOF\n";
            const QString path = dir.filePath(name);
            QFile f(path);
            return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size() ? path : QString();
        };
        const auto writePdf = [&writePages](const QString& name, const QByteArray& box, const QByteArray& content, const QByteArray& extra = {}) {
            return writePages(name, {box}, content, extra);
        };
        const auto within = [](const QImage& image) { return double(image.width()) * image.height() <= qucs_s::pdf::MostRenderedPixels; };
        const auto said = [](QSize size) { return QStringLiteral("%1 x %2").arg(size.width()).arg(size.height()).toLatin1(); };
        // Red, a blue square of 100 points at its foot's left.
        const QString tall = writePdf("tall.pdf", "0 0 842 400000", "1 0 0 rg 0 0 842 400000 re f 0 0 1 rg 0 0 100 100 re f");
        QVERIFY(!tall.isEmpty());
        QPdfDocument pages;
        QCOMPARE(pages.load(tall), QPdfDocument::Error::None);
        QCOMPARE(pages.pagePointSize(0), QSizeF(842, 400000));
        for (const qreal scale : {0.5, 2.0}) {
            const QImage image = qucs_s::pdf::renderPage(&pages, 0, QRectF(), scale);
            QVERIFY(!image.isNull());
            QVERIFY2(within(image), said(image.size()).constData());
            // Its shape the page's.
            QVERIFY2(image.width() > 10 && std::abs(double(image.height()) / image.width() / (400000.0 / 842) - 1) < 0.01, said(image.size()).constData());
            QCOMPARE(image.pixelColor(image.width() / 2, image.height() / 2), QColor(Qt::red));
        }
        // A region of it: drawn alone, at the scale asked (it was cut from
        // the whole page at the smaller scale), what is there where it is.
        const QImage part = qucs_s::pdf::renderPage(&pages, 0, QRectF(0, 399800, 200, 200), 8.0);
        QCOMPARE(part.size(), QSize(1600, 1600));
        QCOMPARE(part.pixelColor(400, 1200), QColor(Qt::blue));
        QCOMPARE(part.pixelColor(1200, 400), QColor(Qt::red));
        QCOMPARE(part.pixelColor(1200, 1200), QColor(Qt::red));
        QCOMPARE(part.pixelColor(400, 400), QColor(Qt::red));
        // A region larger than the bound: drawn smaller, within it.
        const QImage band = qucs_s::pdf::renderPage(&pages, 0, QRectF(0, 0, 842, 100000), 2.0);
        QVERIFY(!band.isNull());
        QVERIFY2(within(band), said(band.size()).constData());
        // A thin page, 1 by 200 million points: a side floored at a pixel,
        // the other held to the bound alone (it kept its share, 1.7 times
        // the bound).
        const QString thin = writePdf("thin.pdf", "0 0 1 200000000", "1 0 0 rg 0 0 1 200000000 re f");
        QPdfDocument narrow;
        QCOMPARE(narrow.load(thin), QPdfDocument::Error::None);
        const QImage line = qucs_s::pdf::renderPage(&narrow, 0, QRectF(), 2.0);
        QVERIFY(!line.isNull());
        QVERIFY2(within(line), said(line.size()).constData());
        QCOMPARE(qucs_s::pdf::renderedPixels(QSizeF(2, 4e8)), QSize(1, int(qucs_s::pdf::MostRenderedPixels)));
        QCOMPARE(qucs_s::pdf::renderedPixels(QSizeF(4e8, 0.5)), QSize(int(qucs_s::pdf::MostRenderedPixels), 1));
        QCOMPARE(qucs_s::pdf::renderedPixels(QSizeF(842, 1190)), QSize(842, 1190));
        QVERIFY(qucs_s::pdf::renderedPixels(QSizeF(std::nan(""), 10)).isEmpty());
        // Just within the bound, rounded to the nearest: not past it (2 by
        // 44,739,243 was a third past).
        for (const QSizeF near : {QSizeF(1.5, 44739242.67), QSizeF(2.5, 26843545.6)}) {
            const QSize got = qucs_s::pdf::renderedPixels(near);
            QVERIFY2(double(got.width()) * got.height() <= qucs_s::pdf::MostRenderedPixels, said(got).constData());
        }
        // A region of it at 16 a point: the page it is cut from 3.2e9 pixels
        // high, past an int - held to 2^24 pixels, the region drawn smaller.
        const QImage cut = qucs_s::pdf::renderPage(&narrow, 0, QRectF(0, 1e8, 1, 100), 16.0);
        QVERIFY(!cut.isNull());
        QVERIFY2(cut.height() <= 1600 && cut.width() >= 1, said(cut.size()).constData());
        QCOMPARE(cut.pixelColor(0, cut.height() / 2), QColor(Qt::red));
        // Opened in a tab: its thumbnail's height, and the pages' layout
        // fitted to the width (4.3e9 pixels high), kept within bounds before
        // they became ints (past any int, under UBSan).
        QVERIFY(app->gotoPage(thin));
        PdfDoc* thinDoc = pdf();
        QVERIFY(thinDoc != nullptr && thinDoc->pageCount() == 1);
        thinDoc->view()->viewport()->repaint();
        thinDoc->setSidebarShown(true);
        QCOMPARE(thinDoc->thumbnails()->count(), 1);
        thinDoc->setSidebarShown(false);
        app->slotFileClose(app->DocumentTab->indexOf(thinDoc));
        // A page QtPdf reads as infinite (a media box 1e40 high, past a
        // float): no size at all - not drawn, not laid out at a zoom of 0
        // and a height of NaN cast to an int (under UBSan), its zoom still
        // changed without a division by 0.
        const QString endless = writePdf("endless.pdf", "0 0 10 1" + QByteArray(40, '0') + ".0", "1 0 0 rg 0 0 10 100 re f 0 g BT /F1 4 Tf 1 50 Td (Hi) Tj ET",
                                         "/Resources << /Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >> >>");
        QPdfDocument boundless;
        QCOMPARE(boundless.load(endless), QPdfDocument::Error::None);
        QVERIFY2(!std::isfinite(boundless.pagePointSize(0).height()), qPrintable(QString::number(boundless.pagePointSize(0).height())));
        QVERIFY(qucs_s::pdf::renderPage(&boundless, 0, QRectF(), 1.0).isNull());
        QVERIFY(qucs_s::pdf::renderPage(&boundless, 0, QRectF(0, 0, 10, 10), 1.0).isNull());
        QVERIFY(app->gotoPage(endless));
        PdfDoc* endlessDoc = pdf();
        QVERIFY(endlessDoc != nullptr);
        QVERIFY(endlessDoc->view()->zoom() > 0 && std::isfinite(endlessDoc->view()->zoom()));
        endlessDoc->view()->viewport()->repaint();
        endlessDoc->view()->setZoom(2.0);
        QVERIFY(endlessDoc->view()->zoom() > 0 && std::isfinite(endlessDoc->view()->zoom()));
        // Laid out as nothing, not as -1 by -1 points (the next page began
        // above it).
        QCOMPARE(qucs_s::pdf::pageSize(&boundless, 0), QSizeF(0, 0));
        QVERIFY2(endlessDoc->view()->pageRect(0).width() >= 0 && endlessDoc->view()->pageRect(0).height() >= 0,
                 said(endlessDoc->view()->pageRect(0).size()).constData());
        // Its text selected: the page's size said, rounded, as none (it was
        // an infinite size rounded to an int).
        app->selectAll->trigger();
        {
            auto* ctl = app->findChild<QucsControl*>();
            QVERIFY(ctl != nullptr);
            QVERIFY(endlessDoc->view()->hasSelection());
            const QJsonObject state = ctl->callNow(QStringLiteral("get_state"), {});
            QVERIFY2(!state.value("isError").toBool(), qPrintable(QucsControl::textOf(state)));
            QVERIFY2(QucsControl::textOf(state).contains("\"page size\":[0,0]"), qPrintable(QucsControl::textOf(state).left(2000)));
        }
        endlessDoc->setSidebarShown(true);
        endlessDoc->setSidebarShown(false);
        app->slotFileClose(app->DocumentTab->indexOf(endlessDoc));
        // A page 3e9 points high, its text selected: its size said as it
        // is, not rounded to an int (past one, under UBSan; INT_MAX here).
        {
            const QString high = writePdf("high.pdf", "0 0 10 3000000000", "0 g BT /F1 4 Tf 1 50 Td (Hi) Tj ET",
                                          "/Resources << /Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >> >>");
            QVERIFY(app->gotoPage(high));
            PdfDoc* highDoc = pdf();
            QVERIFY(highDoc != nullptr);
            app->selectAll->trigger();
            QVERIFY(highDoc->view()->hasSelection());
            auto* ctl = app->findChild<QucsControl*>();
            const QJsonObject state = ctl->callNow(QStringLiteral("get_state"), {});
            QVERIFY2(QucsControl::textOf(state).contains("\"page size\":[10,3000000000]"), qPrintable(QucsControl::textOf(state).left(2000)));
            app->slotFileClose(app->DocumentTab->indexOf(highDoc));
        }
        // In its tab: its preview eight widths high at most; printed, its
        // picture within the bound (at 300 dpi it would be 5.8 billion
        // pixels).
        QVERIFY(app->gotoPage(tall));
        PdfDoc* doc = pdf();
        QVERIFY(doc != nullptr);
        QCOMPARE(doc->view()->preview(0).size(), QSize(240, 8 * 240));
        {
            const QString out = dir.filePath("tall_printed.pdf");
            QElapsedTimer clock;
            clock.start();
            {
                QPrinter printer(QPrinter::HighResolution);
                printer.setOutputFormat(QPrinter::PdfFormat);
                printer.setOutputFileName(out);
                QPainter painter(&printer);
                doc->print(&printer, &painter, true, true);
            }
            QVERIFY2(clock.elapsed() < 60000, qPrintable(QString::number(clock.elapsed())));
            QPdfDocument printed;
            QCOMPARE(printed.load(out), QPdfDocument::Error::None);
            QCOMPARE(printed.pageCount(), 1);
            QVERIFY2(QFileInfo(out).size() < 64 * 1024 * 1024, qPrintable(QString::number(QFileInfo(out).size())));
        }
        auto* control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        const QJsonObject r = control->callNow(QStringLiteral("read_pdf"), {{"path", tall}, {"image", true}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QucsControl::textOf(r)));
        bool picture = false;
        for (const QJsonValue& c : r.value("content").toArray()) picture = picture || c.toObject().value("type").toString() == "image";
        QVERIFY(picture);
        // The screenshot tool's region of it: drawn at 8 a point (1600
        // pixels), sent as large as it sends, the dpi said that of the
        // pixels sent (it said 576 of a region drawn at 2.9 a point).
        const QJsonObject shot = control->callNow(QStringLiteral("screenshot"), {{"page", 1}, {"region", QJsonArray{0, 0, 200, 200}}});
        const QString text = QucsControl::textOf(shot);
        QVERIFY2(!shot.value("isError").toBool(), qPrintable(text));
        const QRegularExpressionMatch m = QRegularExpression(QStringLiteral("drawn at (\\d+) dpi, sent (\\d+) x (\\d+) pixels")).match(text);
        QVERIFY2(m.hasMatch(), qPrintable(text));
        QVERIFY2(m.captured(2).toInt() >= 1500 && m.captured(3).toInt() == m.captured(2).toInt(), qPrintable(text));
        QCOMPARE(m.captured(1).toInt(), qRound(72.0 * m.captured(2).toInt() / 200));
        // A region under a pixel at 8 a point: refused, not drawn as one
        // pixel "at" a dpi past an int (1e-12 points: 1.2e11).
        for (const QJsonArray& tiny : {QJsonArray{0, 0, 1e-12, 1e-12}, QJsonArray{100, 100, 100.000000001, 100.000000001}, QJsonArray{0, 0, 0.1, 200},
                                       QJsonArray{0, 0, 200, 1e-9}}) {
            const QJsonObject r2 = control->callNow(QStringLiteral("screenshot"), {{"page", 1}, {"region", tiny}});
            QVERIFY2(r2.value("isError").toBool(), qPrintable(QucsControl::textOf(r2)));
            QVERIFY2(QucsControl::textOf(r2).contains("under a pixel"), qPrintable(QucsControl::textOf(r2)));
        }
        // read_pdf's picture and digitize_plot refuse it alike (they drew a
        // pixel of it), thin one way or the other.
        for (const QJsonArray& tiny : {QJsonArray{100, 100, 100.000000001, 100.000000001}, QJsonArray{0, 0, 1e-9, 200}, QJsonArray{0, 0, 200, 1e-9}}) {
            const QJsonObject read = control->callNow(QStringLiteral("read_pdf"), {{"path", tall}, {"image", true}, {"region", tiny}});
            QVERIFY2(read.value("isError").toBool() && QucsControl::textOf(read).contains("under a pixel"), qPrintable(QucsControl::textOf(read)));
            const QJsonObject plot = control->callNow(QStringLiteral("digitize_plot"), {{"path", tall}, {"page", 1}, {"region", tiny}});
            QVERIFY2(plot.value("isError").toBool() && QucsControl::textOf(plot).contains("under a pixel"), qPrintable(QucsControl::textOf(plot)));
        }
        // A whole page under a pixel, 0.01 points square: the screenshot
        // refuses it (drawn as a pixel "at" 7200 dpi; 1e-30 points across, a
        // dpi of 32 digits), and read_pdf draws none of it.
        {
            const QString speck = writePdf("speck.pdf", "0 0 0.01 0.01", "1 0 0 rg 0 0 0.01 0.01 re f");
            QVERIFY(app->gotoPage(speck));
            const QJsonObject s1 = control->callNow(QStringLiteral("screenshot"), {{"page", 1}});
            QVERIFY2(s1.value("isError").toBool() && QucsControl::textOf(s1).contains("under a pixel"), qPrintable(QucsControl::textOf(s1)));
            const QJsonObject read = control->callNow(QStringLiteral("read_pdf"), {{"path", speck}, {"image", true}});
            QVERIFY2(QucsControl::textOf(read).contains("No page could be drawn; page 1 not: under a pixel"), qPrintable(QucsControl::textOf(read)));
            app->slotFileClose(app->DocumentTab->indexOf(pdf()));
        }
        // A page is drawn at 2 a point at most: one a point square as 2
        // pixels square (144 dpi); one under half a point either way, under
        // a pixel, refused.
        {
            const QString point = writePdf("point.pdf", "0 0 1 1", "1 0 0 rg 0 0 1 1 re f");
            QVERIFY(app->gotoPage(point));
            const QJsonObject shot = control->callNow(QStringLiteral("screenshot"), {{"page", 1}});
            QVERIFY2(!shot.value("isError").toBool() && QucsControl::textOf(shot).contains("drawn at 144 dpi, sent 2 x 2 pixels"), qPrintable(QucsControl::textOf(shot)));
            app->slotFileClose(app->DocumentTab->indexOf(pdf()));
            for (const auto& [name, box] : {std::pair{"small.pdf", "0 0 0.3 0.3"}, std::pair{"flat.pdf", "0 0 200 0.3"}}) {
                const QString small = writePdf(QString::fromLatin1(name), box, "1 0 0 rg 0 0 200 200 re f");
                QVERIFY(app->gotoPage(small));
                const QJsonObject s2 = control->callNow(QStringLiteral("screenshot"), {{"page", 1}});
                QVERIFY2(s2.value("isError").toBool() && QucsControl::textOf(s2).contains("under a pixel"), qPrintable(QucsControl::textOf(s2)));
                app->slotFileClose(app->DocumentTab->indexOf(pdf()));
            }
        }
        // read_pdf's pictures name each page not drawn: one under a pixel,
        // one that could not be drawn (QtPdf reads it as infinite), and those
        // past the four it draws.
        {
            const QString mixed = writePages("mixed.pdf", {"0 0 100 100", "0 0 0.01 0.01", "0 0 100 100"}, "1 0 0 rg 0 0 100 100 re f");
            const QJsonObject r1 = control->callNow(QStringLiteral("read_pdf"), {{"path", mixed}, {"image", true}});
            QCOMPARE(QucsControl::textOf(r1).section(QLatin1Char('\n'), -1),
                     QStringLiteral("Pages 1, 3 drawn; page 2 not: under a pixel at the most a page is drawn at (2 a point)."));
            const QString odd = writePages("odd.pdf", {"0 0 100 100", "0 0 10 1" + QByteArray(40, '0') + ".0", "0 0 0.01 0.01", "0 0 0.3 0.3"},
                                           "1 0 0 rg 0 0 100 100 re f");
            const QJsonObject r0 = control->callNow(QStringLiteral("read_pdf"), {{"path", odd}, {"pages", "1-4"}, {"image", true}});
            QCOMPARE(QucsControl::textOf(r0).section(QLatin1Char('\n'), -1),
                     QStringLiteral("Page 1 drawn; pages 3, 4 not: under a pixel at the most a page is drawn at (2 a point); page 2 could not be drawn."));
            const QString six = writePages("six.pdf", QList<QByteArray>(6, "0 0 100 100"), "1 0 0 rg 0 0 100 100 re f");
            const QJsonObject r2 = control->callNow(QStringLiteral("read_pdf"), {{"path", six}, {"pages", "1-6"}, {"image", true}});
            QCOMPARE(QucsControl::textOf(r2).section(QLatin1Char('\n'), -1), QStringLiteral("Pages 1, 2, 3, 4 drawn; four are drawn at most: ask for the others."));
            const QJsonObject r3 = control->callNow(QStringLiteral("read_pdf"), {{"path", six}, {"pages", "2-3"}, {"image", true}});
            QCOMPARE(QucsControl::textOf(r3).section(QLatin1Char('\n'), -1), QStringLiteral("Pages 2, 3 drawn."));
        }
        // (Closed: the probe in front, as the tests after have it.)
        app->slotFileClose(app->DocumentTab->indexOf(doc));
        QVERIFY(app->findDoc(tall) == nullptr);
        QVERIFY(app->gotoPage(file));
    }

    // The foot of each page cut off in the tab.
    // Not seen again; kept so: pages whose ink runs to the bottom edge - a
    // letter page, slides, a media box below nought, a crop box inside its
    // media box - show their last 24 points whole.
    void aPagesFootIsShownWhole()
    {
        struct Page {
            QList<int> media, crop;
        };
        const QList<Page> pages{{{0, 0, 612, 792}, {}}, {{0, 0, 720, 540}, {}}, {{0, -100, 720, 440}, {}}, {{0, 0, 720, 640}, {0, 50, 720, 590}}};
        QList<QByteArray> objects{QByteArray(), QByteArray()};
        QList<int> kids;
        for (const Page& p : pages) {
            const QList<int>& box = p.crop.isEmpty() ? p.media : p.crop;
            const int w = box[2] - box[0];
            const QByteArray content = QStringLiteral("1 0 0 rg %1 %2 %3 12 re f 0 0 1 rg %1 %4 %3 12 re f").arg(box[0]).arg(box[1]).arg(w).arg(box[1] + 12).toLatin1();
            objects << "<< /Length " + QByteArray::number(content.size()) + " >>\nstream\n" + content + "\nendstream";
            const auto list = [](const QList<int>& v) {
                QByteArray out = "[";
                for (int x : v) out += QByteArray::number(x) + ' ';
                return out.trimmed() + ']';
            };
            objects << "<< /Type /Page /Parent 2 0 R /MediaBox " + list(p.media) + (p.crop.isEmpty() ? QByteArray() : " /CropBox " + list(p.crop)) +
                           " /Contents " + QByteArray::number(objects.size()) + " 0 R >>";
            kids << int(objects.size());
        }
        objects[0] = "<< /Type /Catalog /Pages 2 0 R >>";
        QByteArray k;
        for (int id : kids) k += QByteArray::number(id) + " 0 R ";
        objects[1] = "<< /Type /Pages /Kids [" + k.trimmed() + "] /Count " + QByteArray::number(kids.size()) + " >>";
        QByteArray bytes = "%PDF-1.4\n";
        QList<qsizetype> offsets;
        for (int i = 0; i < objects.size(); ++i) {
            offsets << bytes.size();
            bytes += QByteArray::number(i + 1) + " 0 obj\n" + objects.at(i) + "\nendobj\n";
        }
        const qsizetype xref = bytes.size();
        bytes += "xref\n0 " + QByteArray::number(objects.size() + 1) + "\n0000000000 65535 f \n";
        for (qsizetype o : offsets) bytes += QByteArray::number(o).rightJustified(10, '0') + " 00000 n \n";
        bytes += "trailer\n<< /Size " + QByteArray::number(objects.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xref) + "\n%%EOF\n";
        const QString feet = dir.filePath("feet.pdf");
        {
            QFile f(feet);
            QVERIFY(f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size());
        }
        QVERIFY(app->gotoPage(feet));
        PdfDoc* doc = pdf();
        // (Closed after: the probe in front, as the tests after have it.)
        const auto back = qScopeGuard([this, doc] {
            app->slotFileClose(app->DocumentTab->indexOf(doc));
            app->gotoPage(file);
        });
        QVERIFY(doc != nullptr && doc->problem().isEmpty());
        QCOMPARE(doc->pageCount(), int(pages.size()));
        PageView* view = doc->view();
        view->setZoom(1.0);
        for (int i = 0; i < pages.size(); ++i) {
            const QSizeF size = doc->document()->pagePointSize(i);
            view->goToPage(i, QPointF(0, size.height() - 60));
            QApplication::processEvents();
            QCOMPARE(view->renderInSight(5000), 0);
            const QImage shot = view->viewport()->grab().toImage();
            const qreal dpr = shot.devicePixelRatio();
            const QRect r = view->pageRect(i);
            const qreal ppp = view->pixelsPerPoint();
            const auto at = [&](qreal fromBottom) {
                return shot.pixelColor((QPointF(r.center().x(), r.top() + (size.height() - fromBottom) * ppp) * dpr).toPoint());
            };
            const QColor red = at(6), blue = at(18), white = at(36);
            QVERIFY2(red.red() > 200 && red.green() < 60 && red.blue() < 60, qPrintable(QStringLiteral("page %1: %2").arg(i + 1).arg(red.name())));
            QVERIFY2(blue.blue() > 200 && blue.red() < 60, qPrintable(QStringLiteral("page %1: %2").arg(i + 1).arg(blue.name())));
            QVERIFY2(white.lightness() > 240, qPrintable(QStringLiteral("page %1: %2").arg(i + 1).arg(white.name())));
            // The last point too: QtPdf drew a tile's clip a pixel short each
            // way, its ink up to 2 pixels above the whole page's, until the clip
            // was asked a pixel larger (the SOI MMI benchmark's E1).
            const QColor last = at(1);
            QVERIFY2(last.red() > 200 && last.green() < 60, qPrintable(QStringLiteral("page %1, 1 point from its foot: %2").arg(i + 1).arg(last.name())));
        }
    }

    // A link to the web: opened (here, caught); the hand over it.
    void linksAreFollowed()
    {
        PdfDoc* doc = pdf();
        PageView* view = doc->view();
        doc->firstPage();
        QPdfLinkModel links;
        links.setDocument(doc->document());
        links.setPage(0);
        QVERIFY(links.rowCount(QModelIndex()) >= 1);   // a rectangle for each line it takes
        const QRectF rect = links.data(links.index(0), int(QPdfLinkModel::Role::Rectangle)).toRectF();
        const QPoint at = (view->pageRect(0).topLeft() + rect.center() * view->pixelsPerPoint()).toPoint();
        QMouseEvent hover(QEvent::MouseMove, QPointF(at), view->viewport()->mapToGlobal(QPointF(at)), Qt::NoButton,
                          Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(view->viewport(), &hover);
        QCOMPARE(view->viewport()->cursor().shape(), Qt::PointingHandCursor);
        QTest::mouseClick(view->viewport(), Qt::LeftButton, Qt::NoModifier, at);
        QTRY_COMPARE(catcher.urls.size(), 1);
        QCOMPARE(catcher.urls.first(), QUrl("https://example.org/datasheet"));
    }

    // A link of a PDF to a program is not handed to the system (it ran):
    // asked about, shown in the file manager at
    // most.
    void aLinkToAProgramIsNotRun()
    {
        const QString evil = dir.filePath("ws/evil.command");
        {
            QFile f(evil);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("#!/bin/sh\necho ran > ran.txt\n");
        }
        QFile::setPermissions(evil, QFile::permissions(evil) | QFileDevice::ExeOwner);
        const QString bait = dir.filePath("ws/bait.pdf");
        {
            QPdfWriter writer(bait);
            QTextDocument doc;
            QFont font(QStringLiteral("Helvetica"));
            font.setPointSize(28);
            doc.setDefaultFont(font);
            doc.setHtml(QStringLiteral("<p><a href='%1'>Open the schematic</a></p>").arg(QUrl::fromLocalFile(evil).toString()));
            doc.print(&writer);
        }
        QDesktopServices::setUrlHandler(QStringLiteral("file"), &catcher, "open");
        catcher.urls.clear();
        QVERIFY(app->gotoPage(bait));
        PdfDoc* doc = pdf();
        QVERIFY(doc != nullptr && doc->getDocName().endsWith("bait.pdf"));
        PageView* view = doc->view();
        QPdfLinkModel links;
        links.setDocument(doc->document());
        links.setPage(0);
        QVERIFY(links.rowCount(QModelIndex()) >= 1);
        QCOMPARE(links.data(links.index(0), int(QPdfLinkModel::Role::Url)).toUrl(), QUrl::fromLocalFile(evil));
        const QRectF rect = links.data(links.index(0), int(QPdfLinkModel::Role::Rectangle)).toRectF();
        const QPoint at = (view->pageRect(0).topLeft() + rect.center() * view->pixelsPerPoint()).toPoint();
        QString said;
        QTimer timer;
        connect(&timer, &QTimer::timeout, this, [&] {
            auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (box == nullptr || !box->isVisible()) return;
            said = box->objectName() + ": " + box->text();
            box->button(QMessageBox::Cancel) != nullptr ? box->button(QMessageBox::Cancel)->click() : box->reject();
        });
        timer.start(20);
        QTest::mouseClick(view->viewport(), Qt::LeftButton, Qt::NoModifier, at);
        QTRY_VERIFY(!said.isEmpty());
        timer.stop();
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
        QVERIFY2(said.startsWith("linkQuestion") && said.contains("evil.command"), qPrintable(said));
        QVERIFY(catcher.urls.isEmpty());
        QVERIFY(!QFileInfo::exists(dir.filePath("ws/ran.txt")));
        QVERIFY(QMetaObject::invokeMethod(app, "slotFileClose", Q_ARG(int, app->DocumentTab->currentIndex())));
        QVERIFY(app->gotoPage(file));
    }

    // Written again (a report made anew): read again, the page kept.
    void itIsReadAgainWhenTheFileChanges()
    {
        PdfDoc* doc = pdf();
        doc->nextPage();
        QCOMPARE(doc->view()->currentPage(), 1);
        QSignalSpy reloaded(doc, &PdfDoc::reloaded);
        QTest::qWait(1100);   // a newer time on the file
        QVERIFY(writePdf(file, 5));
        QTRY_VERIFY_WITH_TIMEOUT(reloaded.count() >= 1, 10000);
        QCOMPARE(doc->pageCount(), 5);
        QCOMPARE(doc->view()->currentPage(), 1);
    }

    // Deleted, then written again a moment later ("rm report.pdf && make
    // report"): still followed - read again then, and at every later
    // version (nothing watched the path any more).
    // Meanwhile it is shown as it was, and the status bar says why.
    void itFollowsItsFileThroughADelete()
    {
        PdfDoc* doc = pdf();
        QSignalSpy reloaded(doc, &PdfDoc::reloaded);
        QVERIFY(QFile::remove(file));
        QTRY_VERIFY_WITH_TIMEOUT(app->statusBar()->currentMessage().contains("was deleted"), 5000);
        QCOMPARE(doc->pageCount(), 5);   // as it was
        QTest::qWait(1500);
        QVERIFY(writePdf(file, 3));
        QTRY_VERIFY_WITH_TIMEOUT(reloaded.count() >= 1 && doc->pageCount() == 3, 10000);
        QTest::qWait(1100);
        const int before = reloaded.count();
        QVERIFY(writePdf(file, 4));
        QTRY_VERIFY_WITH_TIMEOUT(reloaded.count() > before && doc->pageCount() == 4, 10000);
        QTest::qWait(1100);   // (as the next tests have it: 5 pages)
        QVERIFY(writePdf(file, 5));
        QTRY_VERIFY_WITH_TIMEOUT(doc->pageCount() == 5, 10000);
    }

    // The pages at the side, drawn small; one clicked is gone to. No
    // outline in this document: its tab hidden.
    void itsPagesAreAtTheSide()
    {
        PdfDoc* doc = pdf();
        doc->setSidebarShown(true);
        QVERIFY(doc->sidebar()->isVisible());
        QCOMPARE(doc->thumbnails()->count(), 5);
        QTRY_VERIFY([&] {
            // The first page's text, some grey among the white.
            const QImage img = doc->thumbnails()->item(0)->icon().pixmap(QSize(104, 150)).toImage();
            int grey = 0;
            for (int y = 0; y < img.height(); ++y)
                for (int x = 0; x < img.width(); ++x)
                    if (img.pixelColor(x, y).lightness() < 200) ++grey;
            return grey > 10;
        }());
        doc->thumbnails()->setCurrentRow(3);
        QCOMPARE(doc->view()->currentPage(), 3);
        doc->setSidebarShown(false);
        QVERIFY(!doc->sidebar()->isVisible());
    }

    // Saved as: a copy, the tab named after it.
    void itIsSavedUnderAnotherName()
    {
        PdfDoc* doc = pdf();
        const QString copy = dir.filePath("ws/copy.pdf");
        QVERIFY(app->saveDocumentAs(doc, copy));
        QVERIFY(QFileInfo::exists(copy));
        QFile a(file), b(copy);
        QVERIFY(a.open(QIODevice::ReadOnly) && b.open(QIODevice::ReadOnly));
        QCOMPARE(a.readAll(), b.readAll());
        QCOMPARE(doc->getDocName(), QFileInfo(copy).absoluteFilePath());
        QVERIFY(app->saveFile(doc));   // nothing to write: fine
        file = copy;
    }

    // Saved as itself under another spelling - a path through a link to
    // its folder, another case where the file system has none: nothing to
    // write, the file whole. It was deleted, and the copy then failed.
    void itIsSavedAsItselfUnderAnotherSpelling()
    {
        PdfDoc* doc = pdf();
        QFile original(file);
        QVERIFY(original.open(QIODevice::ReadOnly));
        const QByteArray before = original.readAll();
        original.close();
        const auto whole = [&](const QString& path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly) && f.readAll() == before;
        };
#ifndef Q_OS_WIN
        const QString link = dir.filePath("wslink");
        QVERIFY(QFile::link(QFileInfo(file).absolutePath(), link));
        QVERIFY(app->saveDocumentAs(doc, link + "/" + QFileInfo(file).fileName()));
        QVERIFY(whole(file));
#endif
        const QString upper = QFileInfo(file).absolutePath() + "/" + QFileInfo(file).fileName().toUpper();
        if (QFileInfo::exists(upper)) {   // (a file system without case: macOS, Windows)
            QVERIFY(app->saveDocumentAs(doc, upper));
            QVERIFY(whole(upper));
        }
        QVERIFY(app->saveDocumentAs(doc, file));
        QVERIFY(whole(file));
        QCOMPARE(doc->getDocName(), QFileInfo(file).absoluteFilePath());
    }

    // Not a PDF: refused, said why, no tab left.
    void aFileThatIsNotAPdfIsRefused()
    {
        const QString bad = dir.filePath("ws/bad.pdf");
        QFile f(bad);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("this is not a PDF at all\n");
        f.close();
        const int tabs = app->DocumentTab->count();
        misc::ErrorCapture capture;
        QVERIFY(!app->gotoPage(bad));
        QCOMPARE(app->DocumentTab->count(), tabs);
        QVERIFY(!capture.errors().isEmpty());
    }

    // Every command that works on the document in front, with a PDF
    // there: none may take it for a schematic or a text document.
    void everyCommandLeavesItWhole()
    {
        QVERIFY(app->gotoPage(file));
        auto* closer = new DialogCloser(this);
        const QStringList menus = {"Edit", "Positioning", "Insert", "Simulation", "View", "Python"};
        const QStringList skip = {"Terminal", "Python", "Octave", "Claude", "Full Screen", "Exit", "Quit"};
        QList<QAction*> actions;
        std::function<void(QMenu*)> walk = [&](QMenu* menu) {
            for (QAction* a : menu->actions()) {
                if (a->menu() != nullptr) walk(a->menu());
                else if (!a->isSeparator()) actions << a;
            }
        };
        for (QAction* top : app->menuBar()->actions())
            if (top->menu() != nullptr && menus.contains(QString(top->text()).remove('&')))
                walk(top->menu());
        // (Not File > Print: the system's print panel is no dialog of
        // Qt's to close; printing is tested on its own.)
        actions << app->fileSave << app->fileSaveAs << app->fileSaveAll << app->fileSettings
                << app->exportAsImage << app->editCopyImage << app->symEdit;
        QVERIFY(actions.size() > 60);
        int used = 0;
        for (QAction* a : std::as_const(actions)) {
            const QString text = QString(a->text()).remove('&');
            if (std::any_of(skip.cbegin(), skip.cend(), [&](const QString& s) { return text.contains(s, Qt::CaseInsensitive); }))
                continue;
            QVERIFY(app->gotoPage(file));
            QVERIFY(QucsApp::isPdfDocument(app->DocumentTab->currentWidget()));
            if (!a->isEnabled()) continue;
            a->trigger();
            if (a->isCheckable() && a->isChecked() && a != app->select) a->trigger();   // back off a mode
            ++used;
            QTest::qWait(1);
        }
        QVERIFY(used > 40);
        // Still there and whole.
        QVERIFY(app->gotoPage(file));
        PdfDoc* doc = pdf();
        QVERIFY(doc != nullptr);
        QVERIFY(doc->pageCount() == 5);
        doc->view()->viewport()->repaint();
        delete closer;
    }

    // Printed: every page on a sheet (here to a PDF file).
    void itIsPrinted()
    {
        QVERIFY(app->gotoPage(file));
        PdfDoc* doc = pdf();
        const QString out = dir.filePath("printed.pdf");
        {
            QPrinter printer(QPrinter::HighResolution);
            printer.setOutputFormat(QPrinter::PdfFormat);
            printer.setOutputFileName(out);
            QPainter painter(&printer);
            doc->print(&printer, &painter, true, true);
        }
        QPdfDocument printed;
        QCOMPARE(printed.load(out), QPdfDocument::Error::None);
        QCOMPARE(printed.pageCount(), doc->pageCount());
        // Each sheet the page's picture: some text on white.
        const QImage sheet = printed.render(0, QSize(300, 424));
        int dark = 0;
        for (int y = 0; y < sheet.height(); ++y)
            for (int x = 0; x < sheet.width(); ++x)
                if (sheet.pixelColor(x, y).alpha() > 0 && sheet.pixelColor(x, y).lightness() < 128) ++dark;
        QVERIFY2(dark > 20, qPrintable(QString::number(dark)));
    }

    // Claude's tools show a page: by number, by a hit of a search (every
    // hit's page said), zoomed, a region of it as large as the tab takes it.
    void claudesToolsShowAPage()
    {
        auto* control = app->findChild<QucsControl*>();
        auto call = [&](const char* tool, const QJsonObject& args) { return control->callNow(QString::fromLatin1(tool), args); };
        auto json = [](const QJsonObject& r) { return QJsonDocument::fromJson(QucsControl::textOf(r).toUtf8()).object(); };
        QJsonObject r = call("show_pdf", {{"path", file}, {"page", 2}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QucsControl::textOf(r)));
        PdfDoc* doc = pdf();
        QVERIFY(doc != nullptr);
        QCOMPARE(json(r).value("page").toInt(), 2);
        QCOMPARE(json(r).value("pages").toInt(), doc->pageCount());   // (5: written again by a test before)
        QCOMPARE(doc->view()->currentPage(), 1);
        // A search: every hit's page, the first shown and marked.
        doc->firstPage();
        r = call("show_pdf", {{"find", "needle"}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QucsControl::textOf(r)));
        const QJsonObject found = json(r).value("found").toObject();
        QCOMPARE(found.value("hits").toInt(), 2);
        QCOMPARE(found.value("pages").toArray(), QJsonArray({3}));
        QCOMPARE(json(r).value("page").toInt(), 3);
        QCOMPARE(doc->view()->currentPage(), 2);
        QVERIFY(doc->currentSearchResult() >= 0);
        QCOMPARE(doc->searchField()->text(), QStringLiteral("needle"));
        QVERIFY(doc->searchField()->isVisible());
        r = call("show_pdf", {{"find", "nowhere to be found"}});
        QCOMPARE(json(r).value("found").toObject().value("hits").toInt(), 0);
        QVERIFY(json(r).value("note").toString().contains("not in its text"));
        doc->hideSearch();
        // Zoomed: a percentage, a fit.
        r = call("show_pdf", {{"page", 1}, {"zoom", 150}});
        QCOMPARE(json(r).value("zoom").toString(), QStringLiteral("150 %"));
        QVERIFY(std::abs(doc->view()->zoom() - 1.5) < 1e-9);
        QCOMPARE(doc->view()->currentPage(), 0);
        r = call("show_pdf", {{"zoom", "fit width"}});
        QCOMPARE(doc->view()->fit(), PageView::Fit::Width);
        // Found and zoomed at once: the hit still in sight (where a search
        // of its own finds it).
        doc->firstPage();
        r = call("show_pdf", {{"find", "needle"}, {"zoom", 800}});
        QCOMPARE(doc->view()->currentPage(), 2);
        {
            QPdfSearchModel own;
            own.setDocument(doc->document());
            own.setSearchString(QStringLiteral("needle"));
            const QList<QPdfLink> links = own.resultsOnPage(2);
            QVERIFY(!links.isEmpty() && !links.first().rectangles().isEmpty());
            const QRectF hit = links.first().rectangles().first();
            const qreal ppp = doc->view()->pixelsPerPoint();
            const QRectF shown(doc->view()->pageRect(2).topLeft() + hit.topLeft() * ppp, hit.size() * ppp);
            QVERIFY2(QRectF(doc->view()->viewport()->rect()).contains(shown), qPrintable(QStringLiteral("%1, %2").arg(shown.x()).arg(shown.y())));
        }
        doc->hideSearch();
        r = call("show_pdf", {{"zoom", "fit width"}});
        // A region - the third page's top left quarter, as fractions -:
        // zoomed to fit it, all of it in sight, as large as the tab takes it.
        const QRect vp = doc->view()->viewport()->rect();
        auto inSight = [&](int page, const QRectF& region) {
            const qreal ppp = doc->view()->pixelsPerPoint();
            const QRect p = doc->view()->pageRect(page);
            const QRectF shown(p.topLeft() + region.topLeft() * ppp, region.size() * ppp);
            const bool fills = std::abs(shown.width() - (vp.width() - 32)) < 2 || std::abs(shown.height() - (vp.height() - 32)) < 2;
            return QRectF(vp).adjusted(-1, -1, 1, 1).contains(shown) && fills;
        };
        r = call("show_pdf", {{"page", 3}, {"region", QJsonArray{0, 0, 0.5, 0.5}}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QucsControl::textOf(r)));
        const QSizeF size = doc->document()->pagePointSize(2);
        QCOMPARE(doc->view()->currentPage(), 2);
        QVERIFY(inSight(2, QRectF(0, 0, size.width() / 2, size.height() / 2)));
        const qreal fits = std::min((vp.width() - 32) / (size.width() / 2), (vp.height() - 32) / (size.height() / 2)) / (doc->view()->logicalDpiX() / 72.0);
        QVERIFY2(std::abs(doc->view()->zoom() - fits) < 1e-6, qPrintable(QString::number(doc->view()->zoom())));
        // In points too - a small one, its middle the view's; out of the
        // document, refused.
        r = call("show_pdf", {{"page", 1}, {"region", QJsonArray{72, 72, 172, 122}}});
        QVERIFY(inSight(0, QRectF(72, 72, 100, 50)));
        QPointF at;
        QCOMPARE(doc->view()->pageAt(vp.center(), &at), 0);
        QVERIFY2(std::abs(at.x() - 122) < 2 && std::abs(at.y() - 97) < 2, qPrintable(QStringLiteral("%1, %2").arg(at.x()).arg(at.y())));
        QVERIFY(call("show_pdf", {{"page", doc->pageCount() + 1}}).value("isError").toBool());
        QVERIFY(call("show_pdf", {{"zoom", "bigger"}}).value("isError").toBool());
        doc->view()->setFit(PageView::Fit::Width);
    }

    // An outline's destination, a page's label; opened at a page or a hit.
    void claudesToolsFindDestinations()
    {
        auto* control = app->findChild<QucsControl*>();
        auto call = [&](const char* tool, const QJsonObject& args) { return control->callNow(QString::fromLatin1(tool), args); };
        auto json = [](const QJsonObject& r) { return QJsonDocument::fromJson(QucsControl::textOf(r).toUtf8()).object(); };
        const QString outlined = dir.filePath("ws/outlined.pdf");
        QVERIFY(writeOutlinedPdf(outlined));
        QJsonObject r = call("open_document", {{"path", outlined}, {"page", "2.2.1 Modulation"}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QucsControl::textOf(r)));
        QVERIFY2(QucsControl::textOf(r).contains("At page 3 of 3") && QucsControl::textOf(r).contains("2.2.1 Modulation Efficiency"),
                 qPrintable(QucsControl::textOf(r)));
        PdfDoc* doc = pdf();
        QVERIFY(doc != nullptr && doc->getDocName() == outlined);
        QCOMPARE(doc->view()->currentPage(), 2);
        r = call("show_pdf", {{"page", "introduction"}});
        QCOMPARE(json(r).value("page").toInt(), 1);
        QCOMPARE(json(r).value("destination").toString(), QStringLiteral("1 Introduction"));
        r = call("show_pdf", {{"page", "Modulation"}});
        QCOMPARE(json(r).value("page").toInt(), 3);
        // Its labels: i, S-1, S-2 - a label finds its page; a number is the
        // file's.
        r = call("show_pdf", {{"page", "S-2"}});
        QCOMPARE(json(r).value("page").toInt(), 3);
        QCOMPARE(json(r).value("label").toString(), QStringLiteral("S-2"));
        QVERIFY(!json(r).contains("destination"));
        r = call("show_pdf", {{"page", "2"}});
        QCOMPARE(json(r).value("page").toInt(), 2);
        QCOMPARE(json(r).value("label").toString(), QStringLiteral("S-1"));
        r = call("show_pdf", {{"page", "Conclusions"}});
        QVERIFY(r.value("isError").toBool());
        QVERIFY2(QucsControl::textOf(r).contains("1 Introduction; 2.2.1 Modulation Efficiency"), qPrintable(QucsControl::textOf(r)));
        // A figure named: its pages, the first shown - the PDF brought to
        // the front from behind another.
        QVERIFY(app->gotoPage(file));
        QVERIFY(pdf() != doc);
        r = call("show_pdf", {{"path", outlined}, {"find", "Figure 2.15:"}});
        QCOMPARE(pdf(), doc);
        QCOMPARE(json(r).value("found").toObject().value("pages").toArray(), QJsonArray({2, 3}));
        QCOMPARE(doc->view()->currentPage(), 1);
        doc->hideSearch();
        // Opened again at a hit: brought to the front there.
        QVERIFY(app->gotoPage(file));
        r = call("open_document", {{"path", outlined}, {"find", "the bands"}});
        QVERIFY2(QucsControl::textOf(r).contains("1 hits, on pages 3"), qPrintable(QucsControl::textOf(r)));
        QCOMPARE(pdf(), doc);
        QCOMPARE(doc->view()->currentPage(), 2);
        doc->hideSearch();
        QVERIFY(call("open_document", {{"path", outlined}, {"page", 7}}).value("isError").toBool());
        QVERIFY(app->gotoPage(outlined));
        app->slotFileClose(app->DocumentTab->currentIndex());
        QVERIFY(app->findDoc(outlined) == nullptr);
    }

    // A page drawn - all of it, or a region -, the tab not moved; read_pdf's
    // pages as pictures too.
    void claudesToolsDrawAPage()
    {
        auto* control = app->findChild<QucsControl*>();
        auto call = [&](const char* tool, const QJsonObject& args) { return control->callNow(QString::fromLatin1(tool), args); };
        auto image = [](const QJsonObject& r) {
            for (const QJsonValue& v : r.value("content").toArray())
                if (v.toObject().value("type").toString() == QLatin1String("image"))
                    return QImage::fromData(QByteArray::fromBase64(v.toObject().value("data").toString().toLatin1()));
            return QImage();
        };
        QVERIFY(app->gotoPage(file));
        PdfDoc* doc = pdf();
        doc->firstPage();
        const int scrolled = doc->view()->verticalScrollBar()->value();
        // The third page's top fifth: "Page 3." in it, drawn sharp.
        QJsonObject r = call("screenshot", {{"page", 3}, {"region", QJsonArray{0, 0, 1, 0.2}}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QucsControl::textOf(r)));
        QImage part = image(r);
        const QSizeF size = doc->document()->pagePointSize(2);
        QVERIFY(!part.isNull());
        QVERIFY2(std::abs(double(part.width()) / part.height() - size.width() / (0.2 * size.height())) < 0.02, qPrintable(QStringLiteral("%1 x %2").arg(part.width()).arg(part.height())));
        QVERIFY(part.width() >= 1000);
        QVERIFY2(darkPixels(part) > 100, qPrintable(QString::number(darkPixels(part))));
        QVERIFY(QucsControl::textOf(r).contains("its tab left as it is"));
        QCOMPARE(doc->view()->currentPage(), 0);
        QCOMPARE(doc->view()->verticalScrollBar()->value(), scrolled);
        // Its middle, blank (its number is at its foot).
        r = call("screenshot", {{"page", 3}, {"region", QJsonArray{0, 0.45, 1, 0.55}}});
        QCOMPARE(darkPixels(image(r)), 0);
        // A whole page.
        r = call("screenshot", {{"page", 2}});
        const QImage whole = image(r);
        QVERIFY(std::abs(double(whole.width()) / whole.height() - size.width() / size.height()) < 0.01);
        QVERIFY(call("screenshot", {{"page", doc->pageCount() + 1}}).value("isError").toBool());
        // read_pdf: the text and the pictures.
        r = call("read_pdf", {{"path", file}, {"pages", "2-3"}, {"image", true}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QucsControl::textOf(r)));
        int images = 0;
        for (const QJsonValue& v : r.value("content").toArray()) images += v.toObject().value("type").toString() == QLatin1String("image");
        QCOMPARE(images, 2);
        QVERIFY(QucsControl::textOf(r).contains("needle"));
        r = call("read_pdf", {{"path", file}, {"pages", 3}, {"image", true}, {"region", QJsonArray{0, 0, 1, 0.2}}});
        QVERIFY(darkPixels(image(r)) > 100);
    }

    // The tab's own bar through get_ui and set_ui: a page typed into its
    // page field is shown.
    void claudesToolsUseItsBar()
    {
        auto* control = app->findChild<QucsControl*>();
        auto call = [&](const char* tool, const QJsonObject& args) { return control->callNow(QString::fromLatin1(tool), args); };
        QVERIFY(app->gotoPage(file));
        PdfDoc* doc = pdf();
        doc->firstPage();
        QJsonObject r = call("get_ui", {{"area", "document"}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QucsControl::textOf(r)));
        const QJsonObject ui = QJsonDocument::fromJson(QucsControl::textOf(r).toUtf8()).object();
        QString pageId;
        for (const QJsonValue& v : ui.value("controls").toArray())
            if (v.toObject().value("value").toString() == QLatin1String("1") && v.toObject().value("kind").toString() == QLatin1String("field"))
                pageId = v.toObject().value("id").toString();
        QVERIFY2(!pageId.isEmpty(), qPrintable(QucsControl::textOf(r)));
        r = call("set_ui", {{"area", "document"}, {"set", QJsonArray{QJsonObject{{"control", pageId}, {"value", "3"}}}}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QucsControl::textOf(r)));
        QTRY_COMPARE(doc->view()->currentPage(), 2);
        QVERIFY(call("get_ui", {}).value("isError").toBool() == false);
        QVERIFY(QucsControl::textOf(call("get_ui", {})).contains("\"document\""));
        doc->firstPage();
    }

    // The GPU's frame of 2D drawing (rhicanvas.h's Canvas2D, the pages'
    // surface there): its clip cuts each fill and image - an image's source
    // with it, in proportion -, a polygon to the clip's rectangles; colours
    // premultiplied; no clip, all of it. (No display needed: run on CI.)
    void theGpuCanvasClips()
    {
#ifndef QUCS_GPU_VIEW
        QSKIP("a build without Qt's RHI");
#else
        using qucs_s::gpu::Canvas2D;
        Canvas2D c(QSize(100, 100), 2.0);
        c.fillRect(QRectF(10, 10, 30, 20), QColor(255, 0, 0, 128));
        QCOMPARE(int(c.ops().size()), 1);
        const std::vector<float>& f = c.ops()[0].fill;
        QCOMPARE(int(f.size()), 2 * 3 * 6);   // (two triangles: x y r g b a)
        QCOMPARE(f[5], 128.0f / 255);
        QCOMPARE(f[2], 128.0f / 255);   // (red, premultiplied)
        QCOMPARE(f[3], 0.0f);
        // Two strips: the image's parts in them, its source in proportion.
        Canvas2D d(QSize(100, 100), 2.0);
        d.setClip(QRegion(QRect(0, 0, 20, 100)) + QRegion(QRect(50, 0, 10, 100)));
        QImage image(200, 200, QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::blue);
        d.drawImage(QRectF(0, 0, 100, 100), image);
        QCOMPARE(int(d.ops().size()), 2);
        QCOMPARE(d.ops()[0].target, QRectF(0, 0, 20, 100));
        QCOMPARE(d.ops()[0].source, QRectF(0, 0, 40, 200));
        QCOMPARE(d.ops()[1].target, QRectF(50, 0, 10, 100));
        QCOMPARE(d.ops()[1].source, QRectF(100, 0, 20, 200));
        // A fill and a polygon cut to them: no vertex outside.
        d.fillRect(QRectF(0, 40, 100, 10), Qt::black);
        d.fillPolygon(QPolygonF({QPointF(0, 0), QPointF(100, 50), QPointF(0, 100)}), Qt::black);
        int vertices = 0;
        for (std::size_t k = 2; k < d.ops().size(); ++k) {
            const std::vector<float>& v = d.ops()[k].fill;
            for (std::size_t i = 0; i < v.size(); i += 6) {
                const QPointF p(v[i], v[i + 1]);
                QVERIFY2((p.x() >= -1e-4 && p.x() <= 20 + 1e-4) || (p.x() >= 50 - 1e-4 && p.x() <= 60 + 1e-4), qPrintable(QString::number(p.x())));
                ++vertices;
            }
        }
        QVERIFY(vertices >= 4 * 6);
        // No clip again: the image whole, at its pixel ratio's size.
        d.setClip(QRegion());
        image.setDevicePixelRatio(2);
        d.drawImage(QPointF(5, 5), image);
        QCOMPARE(d.ops().back().target, QRectF(5, 5, 100, 100));
        QCOMPARE(d.ops().back().source, QRectF(0, 0, 200, 200));
        // At a ratio of 1.5, a fill's edges and an image drawn at a point on
        // whole device pixels, a half rounded up, as QPainter has them in
        // sight: at a half the GPU's triangles left a page's last column
        // unfilled, and an image there was sampled between pixels.
        Canvas2D e(QSize(100, 100), 1.5);
        e.fillRect(QRectF(1, 1, 3, 3), Qt::black);    // (device 1.5 to 6)
        e.fillRect(QRectF(-1, 0, 2, 1), Qt::black);   // (-1.5 to 1.5)
        QCOMPARE(int(e.ops().size()), 1);
        float left[2] = {1e9f, 1e9f}, right[2] = {-1e9f, -1e9f};
        for (std::size_t i = 0; i < e.ops()[0].fill.size(); i += 6) {
            const double x = e.ops()[0].fill[i] * 1.5, y = e.ops()[0].fill[i + 1] * 1.5;
            QVERIFY2(std::abs(x - std::round(x)) < 1e-4 && std::abs(y - std::round(y)) < 1e-4, qPrintable(QStringLiteral("%1 %2").arg(x).arg(y)));
            const int k = i < 36 ? 0 : 1;
            left[k] = std::min(left[k], float(x));
            right[k] = std::max(right[k], float(x));
        }
        QCOMPARE(qRound(left[0]), 2);
        QCOMPARE(qRound(right[0]), 6);
        QCOMPARE(qRound(left[1]), -1);
        QCOMPARE(qRound(right[1]), 2);
        QImage tile(30, 30, QImage::Format_ARGB32_Premultiplied);
        tile.setDevicePixelRatio(1.5);
        e.drawImage(QPointF(-7, 7), tile);   // (device -10.5, 10.5)
        QCOMPARE(e.ops().back().target.topLeft() * 1.5, QPointF(-10, 11));
#endif
    }

    // Drawn by the GPU as by the CPU (gpurendering.h: an RHI viewport,
    // the page's tiles textures), the setting switching the view open; a
    // scroll's paint timed each way.
    // A later page at odd zooms - its top at a fraction of a device pixel -
    // drawn by the GPU as the CPU draws it: no pixel apart. (Its tiles were
    // drawn at the fraction through the linear sampler - the CPU snaps an
    // image drawn at a point to a pixel -: a device pixel lower, softened,
    // up to 12,719 pixels apart at 2.11.)
    void aLaterPageIsTheCpusAtAnyZoom()
    {
        if (!qucs_s::gpu::hindrance().isEmpty()) QSKIP(qPrintable(qucs_s::gpu::hindrance()));
        QVERIFY(app->gotoPage(file));
        PdfDoc* doc = pdf();
        PageView* view = doc->view();
        QVERIFY(doc->pageCount() >= 3);
        const struct Back {
            ~Back() { QucsSettingsFile().remove(qucs_s::gpu::settingKey(qucs_s::gpu::Viewer::Pdf)); }
        } back;
        const qreal zoomed = view->zoom();
        // (Each width's parity: odd, at a ratio of 1.5 the viewport a
        // fractional number of device pixels wide - the GPU's mapping to
        // its framebuffer's pixels, a page's edge at half a pixel.)
        const QSize size = app->size();
        for (const int extra : {0, 1})
        for (const qreal zoom : {1.37, 1.53, 2.11}) {
            if (app->width() != size.width() + extra) {
                app->resize(size + QSize(extra, 0));
                QTest::qWait(100);
            }
            qucs_s::gpu::setWanted(qucs_s::gpu::Viewer::Pdf, false);
            view->setZoom(zoom);
            view->goToPage(2);
            const QImage cpu = shown(view);
            qucs_s::gpu::setWanted(qucs_s::gpu::Viewer::Pdf, true);
            QVERIFY(view->gpu());
            const QImage gpu = shown(view);
            QCOMPARE(gpu.size(), cpu.size());
            int apart = 0;
            for (int y = 0; y < cpu.height(); ++y)
                for (int x = 0; x < cpu.width(); ++x) {
                    const QRgb a = cpu.pixel(x, y), b = gpu.pixel(x, y);
                    apart += std::abs(qRed(a) - qRed(b)) + std::abs(qGreen(a) - qGreen(b)) + std::abs(qBlue(a) - qBlue(b)) > 24;
                }
            const double top = view->pageRect(2).top() * view->viewport()->devicePixelRatioF();
            if (!qEnvironmentVariable("QUCS_TEST_SHOTS").isEmpty()) {
                const QString at = qEnvironmentVariable("QUCS_TEST_SHOTS") + QStringLiteral("/page3_%1_%2_").arg(zoom).arg(view->viewport()->width());
                cpu.save(at + QStringLiteral("cpu.png"));
                gpu.save(at + QStringLiteral("gpu.png"));
            }
            QVERIFY2(apart == 0, qPrintable(QStringLiteral("zoom %1, %2 wide, the page's top at device %3: %4 pixels apart")
                                                .arg(zoom)
                                                .arg(view->viewport()->width())
                                                .arg(top)
                                                .arg(apart)));
        }
        app->resize(size);
        qucs_s::gpu::setWanted(qucs_s::gpu::Viewer::Pdf, false);
        view->setZoom(zoomed);
        doc->firstPage();
        (void)shown(view);
    }

    // A GPU viewport that gives up - no QRhi in its tries, its pipelines
    // not made - leaves the CPU drawing the pages, not a blank viewer; the
    // GPU not tried again there, asked for or not.
    void aGpuViewportThatGivesUpLeavesTheCpu()
    {
        if (!qucs_s::gpu::hindrance().isEmpty()) QSKIP(qPrintable(qucs_s::gpu::hindrance()));
#ifdef QUCS_GPU_VIEW
        QVERIFY(app->gotoPage(file));
        PdfDoc* doc = pdf();
        PageView* view = doc->view();
        qucs_s::gpu::setWanted(qucs_s::gpu::Viewer::Pdf, true);
        const struct Back {
            ~Back() { QucsSettingsFile().remove(qucs_s::gpu::settingKey(qucs_s::gpu::Viewer::Pdf)); }
        } back;
        QVERIFY(view->gpu());
        doc->firstPage();
        auto* viewport = dynamic_cast<qucs_s::gpu::Viewport2D*>(view->viewport());
        QVERIFY(viewport != nullptr);
        viewport->giveUp();
        QTRY_VERIFY(!view->gpu());
        QVERIFY(qucs_s::gpu::gpuViewportBroken(view));
        // The page drawn: ink on the paper.
        const QImage cpu = shown(view);
        int inked = 0;
        for (int y = 0; y < cpu.height(); y += 3)
            for (int x = 0; x < cpu.width(); x += 3) inked += qGray(cpu.pixel(x, y)) < 128;
        QVERIFY2(inked > 50, qPrintable(QString::number(inked)));
        qucs_s::gpu::setWanted(qucs_s::gpu::Viewer::Pdf, false);
        qucs_s::gpu::setWanted(qucs_s::gpu::Viewer::Pdf, true);
        QVERIFY(!view->gpu());
        QVERIFY(qucs_s::gpu::wanted(qucs_s::gpu::Viewer::Pdf));   // (the setting kept: another viewer's own)
        app->slotFileClose(app->DocumentTab->indexOf(doc));
#else
        QSKIP("a build without Qt's RHI");
#endif
    }

    void theGpuDrawsAsTheCpu()
    {
        if (!qucs_s::gpu::hindrance().isEmpty()) QSKIP(qPrintable(qucs_s::gpu::hindrance()));
        // (The GPU's viewport its own: never painted by QPainter - the
        // view's painting, as it is switched in and shown.)
        QTest::failOnWarning(QRegularExpression(QStringLiteral("paintEngine|Paint device returned engine")));
        QVERIFY(app->gotoPage(file));
        PdfDoc* doc = pdf();
        PageView* view = doc->view();
        QVERIFY(!view->gpu());   // (the CPU's unless chosen: Settings… > Viewers)
        qucs_s::gpu::setWanted(qucs_s::gpu::Viewer::Pdf, true);
        const struct Back {
            ~Back() { QucsSettingsFile().remove(qucs_s::gpu::settingKey(qucs_s::gpu::Viewer::Pdf)); }
        } back;
        QVERIFY(view->gpu());
        QVERIFY(qucs_s::gpu::hasGpuViewport(view));
        doc->firstPage();
        qucs_s::gpu::setWanted(qucs_s::gpu::Viewer::Pdf, false);
        QVERIFY(!view->gpu());
        QCOMPARE(QucsSettingsFile().value("Viewers/pdfGpu").toBool(), false);
        const QImage cpu = shown(view);
        qucs_s::gpu::setWanted(qucs_s::gpu::Viewer::Pdf, true);
        QVERIFY(view->gpu());
        const QImage gpu = shown(view);
        QCOMPARE(gpu.size(), cpu.size());
#ifdef QUCS_GPU_VIEW
        // Its tiles textures, kept: frames of the same view send none again.
        {
            auto* viewport = dynamic_cast<qucs_s::gpu::Viewport2D*>(view->viewport());
            QVERIFY(viewport != nullptr);
            const int uploads = viewport->uploads();
            QVERIFY(uploads > 0 && viewport->textures() > 0);
            (void)qucs_s::gpu::shownFrame(view);
            (void)qucs_s::gpu::shownFrame(view);
            QCOMPARE(viewport->uploads(), uploads);
        }
#endif
        int differ = 0, dark = 0;
        for (int y = 0; y < cpu.height(); ++y)
            for (int x = 0; x < cpu.width(); ++x) {
                const QColor a = cpu.pixelColor(x, y), b = gpu.pixelColor(x, y);
                dark += a.lightness() < 100;
                differ += std::abs(a.red() - b.red()) + std::abs(a.green() - b.green()) + std::abs(a.blue() - b.blue()) > 24;
            }
        const QString shots = qEnvironmentVariable("QUCS_TEST_SHOTS");
        if (!shots.isEmpty()) {
            cpu.save(shots + "/pdf_cpu.png");
            gpu.save(shots + "/pdf_gpu.png");
        }
        qInfo("%d of %d pixels differ; %d dark (the text)", differ, cpu.width() * cpu.height(), dark);
        QVERIFY(dark > 500);
        QVERIFY2(differ < cpu.width() * cpu.height() / 200, qPrintable(QString::number(differ)));
        // Mid-pinch - its frame from the tiles at hand, scaled, each part
        // from one source (paintScaled: a clip of rectangles, on the GPU its
        // quads cut to them) - as the CPU draws it.
        {
            const QPoint fingers = view->viewport()->rect().center();
            const auto gesture = [view, fingers](Qt::NativeGestureType type, qreal value) {
                QNativeGestureEvent e(type, QPointingDevice::primaryPointingDevice(), 2, fingers, fingers,
                                      view->viewport()->mapToGlobal(QPointF(fingers)), value, QPointF());
                QCoreApplication::sendEvent(view->viewport(), &e);
            };
            gesture(Qt::BeginNativeGesture, 0);
            for (int i = 0; i < 6; ++i) gesture(Qt::ZoomNativeGesture, 0.05);
            // (Its scroll bars laid out - a moment, the zoom going on.)
            QCoreApplication::processEvents();
            QVERIFY(view->zooming());
            const int rendered = view->tilesRendered(), scaled = view->tilesScaled();
            const QImage onGpu = qucs_s::gpu::shownFrame(view);
            QVERIFY(view->tilesScaled() > scaled);
            QCOMPARE(view->tilesRendered(), rendered);
            view->setGpu(false);
            QVERIFY(view->zooming());
            const QImage onCpu = view->viewport()->grab().toImage().convertToFormat(QImage::Format_RGB32);
            view->setGpu(true);
            gesture(Qt::EndNativeGesture, 0);
            QCOMPARE(onGpu.size(), onCpu.size());
            int apart = 0, inked = 0;
            for (int y = 0; y < onCpu.height(); ++y)
                for (int x = 0; x < onCpu.width(); ++x) {
                    const QColor a = onCpu.pixelColor(x, y), b = onGpu.pixelColor(x, y);
                    inked += a.lightness() < 100;
                    apart += std::abs(a.red() - b.red()) + std::abs(a.green() - b.green()) + std::abs(a.blue() - b.blue()) > 24;
                }
            if (!shots.isEmpty()) {
                onCpu.save(shots + "/pdf_pinch_cpu.png");
                onGpu.save(shots + "/pdf_pinch_gpu.png");
            }
            qInfo("mid-pinch: %d of %d pixels apart; %d dark", apart, onCpu.width() * onCpu.height(), inked);
            QVERIFY(inked > 500);
            QVERIFY2(apart < onCpu.width() * onCpu.height() / 100, qPrintable(QString::number(apart)));
        }
        // A scroll's paint, each way.
        qint64 worst[2] = {0, 0}, median[2] = {0, 0};
        for (bool onGpu : {false, true}) {
            view->setGpu(onGpu);
            (void)shown(view);
            auto* timer = new PaintTimer(view->viewport());
            for (int k = 0; k < 20; ++k) {
                view->verticalScrollBar()->setValue(view->verticalScrollBar()->value() + 37);
                QTest::qWait(20);
            }
            QTRY_VERIFY(timer->paints > 5);
            worst[onGpu] = timer->worst;
            median[onGpu] = timer->median();
            delete timer;
            doc->firstPage();
        }
        qInfo("a scroll's paint: the CPU %lld µs (%lld at most), the GPU %lld µs (%lld)", median[0], worst[0], median[1], worst[1]);
        QVERIFY(view->gpu());
    }

    // A page full of text: its first selection at once. (Each of its
    // characters' boxes was asked of pdfium one by one, some 2 ms each - a
    // paper's page of 6000 characters 11 s at its first selection, the
    // program not answering; now pdfium's own hit test, a few calls.) What
    // is selected: from the character under the press to the one under the
    // mouse, past its middle.
    void aFullPageIsSelectedAtOnce()
    {
        const QString dense = dir.filePath("ws/dense.pdf");
        {
            QPdfWriter writer(dense);
            writer.setPageSize(QPageSize(QPageSize::A4));
            QTextDocument text;
            QFont font(QStringLiteral("Helvetica"));
            font.setPointSize(7);
            text.setDefaultFont(font);
            QString html;
            for (int i = 0; i < 70; ++i)
                html += QStringLiteral("<p>Line %1: the quick brown fox jumps over the lazy dog, again and again, until the page is full.</p>")
                            .arg(i, 2, 10, QLatin1Char('0'));
            text.setHtml(html);
            text.print(&writer);
        }
        QVERIFY(app->gotoPage(dense));
        PdfDoc* doc = pdf();
        QVERIFY(doc != nullptr);
        PageView* view = doc->view();
        QPdfDocument pdf;
        QCOMPARE(pdf.load(dense), QPdfDocument::Error::None);
        const QPdfSelection all = pdf.getAllText(0);
        QVERIFY2(all.endIndex() > 3000, qPrintable(QString::number(all.endIndex())));
        const QRectF page = all.boundingRectangle();
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && __has_feature(address_sanitizer)) || !defined(NDEBUG)
        const qint64 slower = 10;   // (a build with sanitizers, or for debugging)
#else
        const qint64 slower = 1;
#endif
        QElapsedTimer t;
        t.start();
        QVERIFY(view->selectText(0, page.topLeft() + QPointF(2, 2), page.bottomRight() - QPointF(2, 2)));
        const qint64 first = t.elapsed();
        t.restart();
        QVERIFY(view->selectText(0, page.topLeft() + QPointF(2, 2), page.center()));
        const qint64 next = t.elapsed();
        qInfo("a page of %d characters: its first selection %lld ms, the next %lld ms", all.endIndex(), first, next);
        QVERIFY2(first < 1000 * slower, qPrintable(QString::number(first)));
        QVERIFY2(next < 200 * slower, qPrintable(QString::number(next)));
        // From the middle of "quick" to past the middle of "fox"'s x.
        const QString line = QStringLiteral("Line 10: the quick brown fox");
        const int at = int(all.text().indexOf(line));
        QVERIFY(at >= 0);
        const QRectF q = pdf.getSelectionAtIndex(0, at + int(line.indexOf("quick")) + 2, 1).boundingRectangle();
        const QRectF x = pdf.getSelectionAtIndex(0, at + int(line.indexOf("fox")) + 2, 1).boundingRectangle();
        QVERIFY(!q.isEmpty() && !x.isEmpty());
        QVERIFY(view->selectText(0, QPointF(q.left() + 0.2, q.center().y()), QPointF(x.right() - 0.2, x.center().y())));
        QCOMPARE(view->selectedText(), QStringLiteral("ick brown fox"));
        // Past the middle of the 'i', short of the middle of the 'x': each
        // left out.
        QVERIFY(view->selectText(0, QPointF(q.center().x() + 0.3 * q.width(), q.center().y()),
                                 QPointF(x.center().x() - 0.3 * x.width(), x.center().y())));
        QCOMPARE(view->selectedText(), QStringLiteral("ck brown fo"));
        // Begun in the margin, left of the line: from its first character.
        QVERIFY(view->selectText(0, QPointF(page.left() - 20, q.center().y()), QPointF(x.right() - 0.2, x.center().y())));
        QCOMPARE(view->selectedText(), line);
        view->clearSelection();
        // (Closed: the probe in front, as the tests after have it.)
        app->slotFileClose(app->DocumentTab->indexOf(doc));
        QVERIFY(app->findDoc(dense) == nullptr);
        QVERIFY(app->gotoPage(file));
    }

    // Closed like any document.
    void itIsClosed()
    {
        QVERIFY(app->gotoPage(file));
        app->slotFileClose(app->DocumentTab->currentIndex());
        QVERIFY(app->findDoc(file) == nullptr);   // (the last tab closed: an untitled one in its place)
        for (int i = 0; i < app->DocumentTab->count(); ++i) QVERIFY(!QucsApp::isPdfDocument(app->DocumentTab->widget(i)));
    }
};

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    TestPdfViewer test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_pdf_viewer.moc"
