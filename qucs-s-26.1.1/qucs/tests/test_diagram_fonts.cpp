/*
 * A diagram's fonts (diagramfonts.h, the diagram dialog's Fonts tab): the
 * font of each of its texts - title, each axis' label and numbers, the
 * legend, the markers, a table's texts - automatic or chosen. Chosen ones
 * are drawn, laid out by (a larger one makes room, not overlaps), saved
 * after the axes' own notations and read back; a diagram without any is
 * saved and drawn as before. The Fonts tab sets them one by one or a
 * family for all, shows the diagram in them, and keeps a default for new
 * diagrams; Claude's add_diagram and edit_diagram set them too.
 */
#include <QtTest>
#include <QApplication>
#include <QFontComboBox>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPaintEngine>
#include <QPainter>
#include <QPushButton>
#include <QSpinBox>
#include <QStandardPaths>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QToolButton>

#include <cmath>
#include <complex>
#include <random>

#include "config.h"
#include "ink.h"
#include "main.h"
#include "misc.h"
#include "module.h"
#include "qucs.h"
#include "qucscontrol.h"
#include "schematic.h"
#include "settings.h"
#include "diagrams/bathtubdiagram.h"
#include "diagrams/bodediagram.h"
#include "diagrams/boxplotdiagram.h"
#include "diagrams/constellationdiagram.h"
#include "diagrams/contourdiagram.h"
#include "diagrams/curvediagram.h"
#include "diagrams/diagramdialog.h"
#include "diagrams/diagramfonts.h"
#include "diagrams/eyediagram.h"
#include "diagrams/graph.h"
#include "diagrams/histogramdiagram.h"
#include "diagrams/levelhistogramdiagram.h"
#include "diagrams/marker.h"
#include "diagrams/nicholsdiagram.h"
#include "diagrams/polardiagram.h"
#include "diagrams/polezerodiagram.h"
#include "diagrams/psdiagram.h"
#include "diagrams/rect3ddiagram.h"
#include "diagrams/rectdiagram.h"
#include "diagrams/smithdiagram.h"
#include "diagrams/spectrumdiagram.h"
#include "diagrams/stackeddiagram.h"
#include "diagrams/tabdiagram.h"
#include "diagrams/timingdiagram.h"
#include "diagrams/tornadodiagram.h"
#include "extsimkernels/spicecompat.h"
#include "isolated_settings.h"

namespace fonts = qucs_s::diagramfonts;
using Role = fonts::Role;
using Part = qucs_s::diagramtheme::Part;

namespace {

// A rectangular diagram at (100, 400), 400 x 300: v on the left axis, w
// on the right one, the legend top right, the title "Fonts".
const char* kRectLine = "<Rect 100 400 400 300 3 #c0c0c0 1 00 1 0 0.2 1 1 0 0.2 1 1 0 2 10 315 0 225 1 0 0 2 -1 "
                        "\"\" \"\" \"\" \"Fonts\">";

QString writeDataset(const QString& dir)
{
    const QString file = dir + "/fonts.dat";
    QFile f(file);
    if (!f.open(QIODevice::WriteOnly)) return {};
    QTextStream s(&f);
    s << "<Qucs Dataset " PACKAGE_VERSION ">\n<indep x 11>\n";
    for (int i = 0; i <= 10; ++i) s << i / 10.0 << "\n";
    s << "</indep>\n<dep v x>\n";
    for (int i = 0; i <= 10; ++i) s << i / 10.0 << "\n";
    s << "</dep>\n<dep w x>\n";
    for (int i = 0; i <= 10; ++i) s << double(10 - i) * 1000 << "\n";
    // c: complex, round the left half-plane; z over x and y; sig: a tone
    // and its harmonics over 256 samples.
    s << "</dep>\n<dep c x>\n";
    for (int i = 0; i <= 10; ++i) {
        const double re = -1.5 + 0.2 * i, im = 1.2 * std::sin(0.5 * i) + 0.3;
        s << QString::asprintf("%+.6e%cj%.6e\n", re, im < 0 ? '-' : '+', std::abs(im));
    }
    s << "</dep>\n<indep y 5>\n";
    for (int j = 0; j < 5; ++j) s << j << "\n";
    s << "</indep>\n<dep z x y>\n";
    for (int j = 0; j < 5; ++j)
        for (int i = 0; i <= 10; ++i) s << std::sin(0.4 * i) * std::cos(0.7 * j) * 10 << "\n";
    s << "</dep>\n<dep z2 x y>\n";   // (a second map, on the y axis' numbers)
    for (int j = 0; j < 5; ++j)
        for (int i = 0; i <= 10; ++i) s << std::cos(0.3 * i) * std::sin(0.5 * j + 0.2) * 1000 << "\n";
    s << "</dep>\n<dep amplifier_gain x>\n";   // (a long name: a tornado's widest)
    for (int i = 0; i <= 10; ++i) s << 3.0 * (i + 1) << "\n";
    s << "</dep>\n<indep t 256>\n";
    for (int i = 0; i < 256; ++i) s << i * 1e-6 << "\n";
    s << "</indep>\n<dep sig t>\n";
    for (int i = 0; i < 256; ++i) s << std::sin(2 * M_PI * 8 * i / 256.0) + 0.1 * std::sin(2 * M_PI * 16 * i / 256.0) << "\n";
    s << "</dep>\n";
    // H over f: three poles (a Bode diagram's crossovers, both margins);
    // S[i,j] over frequency: a two-port only potentially stable (a Smith
    // chart's stability circles cross it); rx over time: a noisy NRZ bit
    // stream, a nanosecond a bit (an eye, a bathtub, a level histogram).
    const auto complexText = [](std::complex<double> z) {
        return QString::asprintf("%+.9e%cj%.9e\n", z.real(), z.imag() < 0 ? '-' : '+', std::abs(z.imag()));
    };
    s << "<indep f 121>\n";
    for (int i = 0; i <= 120; ++i) s << std::pow(10.0, i / 24.0) << "\n";
    s << "</indep>\n<dep H f>\n";
    for (int i = 0; i <= 120; ++i) {
        const double f = std::pow(10.0, i / 24.0);
        const std::complex<double> j(0, 1);
        s << complexText(1000.0 / ((1.0 + j * f / 10.0) * (1.0 + j * f / 100.0) * (1.0 + j * f / 1000.0)));
    }
    s << "</dep>\n<indep frequency 5>\n";
    for (int i = 0; i < 5; ++i) s << 1e9 * (i + 1) << "\n";
    s << "</indep>\n";
    const std::complex<double> sp[4] = {std::polar(0.6, -1.0), std::polar(0.2, 0.7), std::polar(5.0, 1.75), std::polar(0.5, -0.7)};
    const char* names[4] = {"S[1,1]", "S[1,2]", "S[2,1]", "S[2,2]"};
    for (int k = 0; k < 4; ++k) {
        s << "<dep " << names[k] << " frequency>\n";
        for (int i = 0; i < 5; ++i) s << complexText(sp[k] * std::polar(1.0, -0.05 * i));
        s << "</dep>\n";
    }
    const int perBit = 20, bitCount = 300;
    s << "<indep time " << perBit * bitCount << ">\n";
    for (int i = 0; i < perBit * bitCount; ++i) s << QString::number(i * 1e-9 / perBit, 'e', 12) << "\n";
    s << "</indep>\n<dep rx time>\n";
    {
        quint32 reg = 0x7f;   // (PRBS7)
        std::mt19937 gen(3);
        std::normal_distribution<double> noise(0.0, 0.02);
        double level = 0;
        for (int b = 0; b < bitCount; ++b) {
            const quint32 bit = ((reg >> 6) ^ (reg >> 5)) & 1u;
            reg = ((reg << 1) | bit) & 0x7fu;
            for (int i = 0; i < perBit; ++i) {
                level += (double(bit) - level) * 0.3;   // (a first-order edge)
                s << level + noise(gen) << "\n";
            }
        }
    }
    s << "</dep>\n";
    return file;
}

template <class D = RectDiagram>
D* makeDiagram(const QString& line, const QString& body, const QString& data = {})
{
    QString text = body;
    QTextStream stream(&text, QIODevice::ReadOnly);
    auto* d = new D();
    if (!d->load(line, &stream)) {
        delete d;
        return nullptr;
    }
    if (!data.isEmpty()) d->loadGraphData(data);
    return d;
}

RectDiagram* rect(const QString& data, const QString& line = kRectLine)
{
    return makeDiagram(line, "<\"v\" #0000ff 1 3 0 0 0>\n<\"w\" #ff0000 1 3 0 0 1>\n</Rect>\n", data);
}

QImage render(Diagram* d)
{
    QImage img(800, 700, QImage::Format_RGB32);
    img.fill(Qt::white);
    QPainter p(&img);
    p.setFont(QucsSettings.font);
    const qucs_s::ink::Paper paper(Qt::white);
    d->paint(&p);
    return img;
}

// Where \a t is drawn, in the diagram's coordinates, in its font.
QRectF placeOf(const Diagram* d, const Text* t)
{
    const QFontMetricsF m = d->metricsOf(Diagram::roleOf(*t), QFontMetricsF(QucsSettings.font));
    return QTransform().translate(t->x, -t->y).rotate(t->angle()).mapRect(QRectF(0, -m.ascent(), m.horizontalAdvance(t->s), m.height()));
}

QList<const Text*> textsOf(const Diagram* d, Role role)
{
    QList<const Text*> found;
    for (const Text* t : d->Texts)
        if (Diagram::roleOf(*t) == role) found << t;
    return found;
}

// The positions and fonts of its texts, as a line each.
QStringList layoutOf(const Diagram* d)
{
    QStringList lines;
    for (const Text* t : d->Texts)
        lines << QStringLiteral("%1 %2 %3 %4").arg(t->s).arg(t->x).arg(t->y).arg(int(Diagram::roleOf(*t)));
    return lines;
}

// \a d (of type D) on \a vars, at (100, 400), \a w x \a h, titled "Fonts"; a
// variable "name:a:p" on the axis a (a 3D diagram's z: 1), in the pane p.
template <class D>
D* typed(const QString& data, const QStringList& vars, int w = 400, int h = 300)
{
    auto* d = new D();
    d->cx = 100;
    d->cy = 400;
    d->x2 = w;
    d->y2 = h;
    d->title = QStringLiteral("Fonts");
    for (const QString& v : vars) {
        auto* g = new Graph(d, v.section(':', 0, 0));
        g->yAxisNo = v.section(':', 1, 1).toInt();
        g->pane = v.section(':', 2, 2).toInt();
        d->Graphs.append(g);
    }
    d->loadGraphData(data);
    return d;
}

// All it lays out: its texts, lines and arcs, its margins.
QStringList geometryOf(const Diagram* d)
{
    QStringList g = layoutOf(d);
    g << QStringLiteral("margins %1 %2 %3 %4").arg(d->x1).arg(d->y1).arg(d->x3).arg(d->titleHeight());
    for (const qucs::Line* l : d->Lines) g << QStringLiteral("line %1 %2 %3 %4").arg(l->x1).arg(l->y1).arg(l->x2).arg(l->y2);
    for (const qucs::Arc* a : d->Arcs)
        g << QStringLiteral("arc %1 %2 %3 %4 %5 %6").arg(a->x).arg(a->y).arg(a->w).arg(a->h).arg(a->angle).arg(a->arclen);
    return g;
}

// Each text chosen a font of its own: Times, sizes 20, 22, 24, ... - so
// that what a text is drawn in tells which it is.
fonts::Fonts eachItsOwn(const Diagram* d, QMap<int, Role>* sizes = nullptr, bool descending = false)
{
    fonts::Fonts f;
    const QList<Role> roles = d->fontRoles();
    int size = descending ? 20 + 2 * int(roles.size() - 1) : 20;
    for (Role r : roles) {
        f.choose(r, QFont("Times New Roman", size));
        if (sizes) sizes->insert(size, r);
        size += descending ? -2 : 2;
    }
    return f;
}

// The longest run of rows in \a area of \a img with black ink in them (not
// coloured: a trace, a sample, a marker's frame): a line of text's height.
int inkRun(const QImage& img, const QRect& area)
{
    int longest = 0, run = 0;
    for (int y = std::max(0, area.top()); y <= std::min(img.height() - 1, area.bottom()); ++y) {
        bool ink = false;
        for (int x = std::max(0, area.left()); x <= std::min(img.width() - 1, area.right()) && !ink; ++x) {
            const QColor c = img.pixelColor(x, y);
            ink = c.lightness() < 128 && c.hsvSaturation() < 80;
        }
        run = ink ? run + 1 : 0;
        longest = std::max(longest, run);
    }
    return longest;
}

// Every text drawn on it, in the font and colour it is drawn in, and the
// boxes filled; nothing else kept. As a screen, or as a printer of \a dpi.
class TextRecorder : public QPaintDevice
{
public:
    struct Drawn {
        QString text;
        QFont font;
        QRectF place;   ///< where, on the device: its advance by its line's height
        QColor pen;
    };
    QList<Drawn> drawn;
    QList<QRectF> filled;   ///< (on the device)

    explicit TextRecorder(int dpi = 0) : m_dpi(dpi), m_engine(this) {}
    QPaintEngine* paintEngine() const override { return const_cast<Engine*>(&m_engine); }
    int dpi() const
    {
        static const QImage screen(1, 1, QImage::Format_RGB32);   // (as an image on screen: its resolution)
        return m_dpi > 0 ? m_dpi : screen.logicalDpiY();
    }

protected:
    int metric(PaintDeviceMetric m) const override
    {
        const int width = 1600 * dpi() / 96, height = 1200 * dpi() / 96;
        switch (m) {
        case PdmWidth: return width;
        case PdmHeight: return height;
        case PdmWidthMM: return width * 254 / (10 * dpi());
        case PdmHeightMM: return height * 254 / (10 * dpi());
        case PdmDpiX:
        case PdmPhysicalDpiX:
        case PdmDpiY:
        case PdmPhysicalDpiY: return dpi();
        case PdmDepth: return 32;
        case PdmNumColors: return INT_MAX;
        case PdmDevicePixelRatio: return 1;
        case PdmDevicePixelRatioScaled: return int(devicePixelRatioFScale());
        default: return 0;
        }
    }

private:
    class Engine : public QPaintEngine
    {
    public:
        explicit Engine(TextRecorder* r) : QPaintEngine(QPaintEngine::AllFeatures), m_r(r) {}
        bool begin(QPaintDevice*) override { return true; }
        bool end() override { return true; }
        void updateState(const QPaintEngineState& state) override
        {
            if (state.state() & QPaintEngine::DirtyTransform) m_transform = state.transform();
            if (state.state() & QPaintEngine::DirtyPen) m_pen = state.pen().color();
            if (state.state() & QPaintEngine::DirtyBrush) m_filling = state.brush().style() != Qt::NoBrush;
        }
        void drawPixmap(const QRectF&, const QPixmap&, const QRectF&) override {}
        void drawImage(const QRectF&, const QImage&, const QRectF&, Qt::ImageConversionFlags) override {}
        void drawPath(const QPainterPath& path) override
        {
            if (m_filling) m_r->filled << m_transform.mapRect(path.boundingRect());
        }
        void drawPolygon(const QPointF* points, int count, PolygonDrawMode mode) override
        {
            if (m_filling && mode != PolylineMode) m_r->filled << m_transform.mapRect(QPolygonF(QList<QPointF>(points, points + count)).boundingRect());
        }
        void drawRects(const QRectF* rects, int count) override
        {
            if (m_filling)
                for (int i = 0; i < count; ++i) m_r->filled << m_transform.mapRect(rects[i]);
        }
        void drawTextItem(const QPointF& at, const QTextItem& t) override
        {
            // (Measured as the device draws it: a font in points at its
            // resolution.)
            const QFontMetricsF m(t.font(), m_r);
            const QRectF box(at.x(), at.y() - m.ascent(), m.horizontalAdvance(t.text()), m.height());
            m_r->drawn << Drawn{t.text(), t.font(), m_transform.mapRect(box), m_pen};
        }
        Type type() const override { return QPaintEngine::User; }

    private:
        TextRecorder* m_r;
        QTransform m_transform;
        QColor m_pen;
        bool m_filling = false;
    };
    int m_dpi;
    Engine m_engine;
};

// What \a d draws on a painter in the document font, on screen; or printed
// at 300 dpi as Schematic::print prints it, not fitted to the page - the
// document font in its pixels on screen, the painter scaled by as much as
// they are larger on paper (\a scaled).
TextRecorder* record(Diagram* d, bool printed = false, double* scaled = nullptr)
{
    auto* recorder = new TextRecorder(printed ? 300 : 0);
    QPainter p(recorder);
    if (printed) {
        const double scale =
            double(QFontInfo(QFont(QucsSettings.font, recorder)).pixelSize()) / double(QFontInfo(QucsSettings.font).pixelSize());
        if (scaled) *scaled = scale;
        p.scale(scale, scale);
        QFont f = QucsSettings.font;
        f.setPixelSize(QFontInfo(f).pixelSize());
        p.setFont(f);
    } else {
        p.setFont(QucsSettings.font);
    }
    d->paint(&p);
    p.end();
    return recorder;
}

// A diagram of each kind with traces that draw its own texts: a marker on
// a rectangular one's, a contour with a pass band and two maps, a Smith
// chart with stability circles, ...
Diagram* makeKind(const QString& kind, const QString& data)
{
    if (kind == "rect") {
        auto* d = rect(data);
        d->Graphs.at(0)->Markers.append(new Marker(d->Graphs.at(0), 0, 0, 0));
        return d;
    }
    if (kind == "box") return typed<BoxPlotDiagram>(data, {"v", "w"});
    if (kind == "histogram") return typed<HistogramDiagram>(data, {"v"});
    if (kind == "tornado") return typed<TornadoDiagram>(data, {"v", "amplifier_gain"});
    if (kind == "contour") {
        auto* d = typed<ContourDiagram>(data, {"z", "z2"});
        d->passMin = -2;
        d->passMax = 5;
        return d;
    }
    if (kind == "polar") {
        auto* d = typed<PolarDiagram>(data, {"c"}, 300, 300);
        d->nyquist = true;
        return d;
    }
    if (kind == "polezero") return typed<PoleZeroDiagram>(data, {"c"});
    if (kind == "nichols") return typed<NicholsDiagram>(data, {"c"});
    if (kind == "spectrum") return typed<SpectrumDiagram>(data, {"sig"});
    if (kind == "constellation") return typed<ConstellationDiagram>(data, {"c"});
    if (kind == "smith") {
        auto* d = typed<SmithDiagram>(data, {"S[1,1]"}, 300, 300);
        d->circles = {SmithDiagram::CircleSpec{SmithDiagram::InputStability, 0}, SmithDiagram::CircleSpec{SmithDiagram::OutputStability, 0}};
        return d;
    }
    if (kind == "table") return typed<TabDiagram>(data, {"v"});
    if (kind == "timing") return typed<TimingDiagram>(data, {"v"});
    if (kind == "stacked") {
        auto* d = typed<StackedDiagram>(data, {"v", "w:0:1", "amplifier_gain:1:1"});
        d->setPaneCount(2);
        d->loadGraphData(data);
        return d;
    }
    if (kind == "rect3d") return typed<Rect3DDiagram>(data, {"z:1"});
    if (kind == "smithpolar") {
        // (A Smith chart's upper half, on the right axis; a polar chart's
        // lower.)
        auto* d = typed<PSDiagram>(data, {"c:1", "c"}, 300, 300);
        d->Name = QStringLiteral("SP");
        d->updateGraphData();
        return d;
    }
    if (kind == "curve") return typed<CurveDiagram>(data, {"c"});
    if (kind == "bode") return typed<BodeDiagram>(data, {"H"});
    if (kind == "eye" || kind == "bathtub" || kind == "level") {
        Diagram* d = kind == "eye" ? static_cast<Diagram*>(typed<EyeDiagram>(data, {"rx"}))
                     : kind == "bathtub" ? static_cast<Diagram*>(typed<BathtubDiagram>(data, {"rx"}))
                                         : static_cast<Diagram*>(typed<LevelHistogramDiagram>(data, {"rx"}));
        if (auto* e = dynamic_cast<EyeDiagram*>(d)) e->ui = 1e-9;
        if (auto* b = dynamic_cast<BathtubDiagram*>(d)) b->ui = 1e-9;
        if (auto* l = dynamic_cast<LevelHistogramDiagram*>(d)) l->ui = 1e-9;
        return d;
    }
    return nullptr;
}

const QStringList kKinds{"rect",          "box",   "histogram", "tornado", "contour", "polar",   "polezero",
                         "nichols",       "spectrum", "constellation", "smith", "table", "timing", "stacked",
                         "rect3d",        "curve", "bode",      "eye",     "bathtub", "level"};

struct MainGuard {
    explicit MainGuard(QucsApp* app) { QucsMain = app; }
    ~MainGuard() { QucsMain = nullptr; }
};

} // namespace

class TestDiagramFonts : public QObject
{
    Q_OBJECT

    QTemporaryDir dir;
    QString data;

private slots:
    void initTestCase()
    {
        QVERIFY(dir.isValid());
        useIsolatedSettings(dir.filePath("settings"));
        QucsSettings.font = QFont("Helvetica", 12);   // (what the axes are laid out in)
        QucsVersion = VersionTriplet(PACKAGE_VERSION);
        Module::registerModules();
        data = writeDataset(dir.path());
        QVERIFY(!data.isEmpty());
    }

    void cleanup() { fonts::setDefaultForNewDiagrams(fonts::Fonts()); }

    // A font is written as a line keeps it - its family percent-encoded
    // (spaces, commas, quotes), its size, weight and i/u/s - and read
    // back; what does not read is left out.
    void aFontIsWrittenAndReadBack()
    {
        QFont f("Helvetica Neue, \"Light\"");
        f.setPointSizeF(13.5);
        f.setWeight(QFont::DemiBold);
        f.setItalic(true);
        f.setStrikeOut(true);
        const QString text = fonts::fontText(f);
        QVERIFY2(!text.contains(' ') && !text.contains('"') && text.count(',') == 3, qPrintable(text));
        QVERIFY2(text.endsWith(",13.5,600,is"), qPrintable(text));
        const auto back = fonts::fontFromText(text);
        QVERIFY(back.has_value());
        QCOMPARE(back->family(), f.family());
        QCOMPARE(back->pointSizeF(), 13.5);
        QCOMPARE(int(back->weight()), int(QFont::DemiBold));
        QVERIFY(back->italic() && back->strikeOut() && !back->underline());
        for (const char* odd : {"", "Arial", "Arial,12", "Arial,x,400", "Arial,12,400,b", ",12,400", "Arial,0,400", "Arial,12,0",
                                "Arial,inf,400", "Arial,12,400,i,u"})
            QVERIFY2(!fonts::fontFromText(odd).has_value(), odd);

        fonts::Fonts chosen;
        QFont courier("Courier", 20);
        courier.setBold(true);
        chosen.choose(Role::Title, courier);
        chosen.choose(Role::XNumbers, QFont("Arial", 9));
        QCOMPARE(chosen.toString(), QStringLiteral("title=Courier,20,700 x_numbers=Arial,9,400"));
        QCOMPARE(fonts::Fonts::fromString(chosen.toString()), chosen);
        QVERIFY(fonts::Fonts::fromString("").isAutomatic());
        const fonts::Fonts odd = fonts::Fonts::fromString("title=Arial,x,400 nothing=Arial,9,400 legend=Arial,9,400 =Arial,9,400 markers");
        QCOMPARE(odd.toString(), QStringLiteral("legend=Arial,9,400"));
        // Automatic: the document font; the title in it bold, a fifth larger.
        const QFont title = chosen.of(Role::Legend, QFont("Helvetica", 10));
        QCOMPARE(title.pointSize(), 10);
        const QFont automaticTitle = fonts::Fonts().of(Role::Title, QFont("Helvetica", 10));
        QVERIFY(automaticTitle.bold());
        QCOMPARE(automaticTitle.pointSizeF(), 12.0);
    }

    // Chosen fonts are saved in a field after the axes' own notations -
    // the title, the colours and that field written ("") when they are
    // empty - and read back; a diagram with none is saved as before.
    void fontsAreSavedAndReadBack()
    {
        QScopedPointer<RectDiagram> d(rect(data));
        QVERIFY(d);
        QVERIFY(d->fonts().isAutomatic());
        const QString before = d->save().section('\n', 0, 0);
        QVERIFY(before.endsWith("\"\" \"\" \"\" \"Fonts\">"));

        fonts::Fonts chosen;
        chosen.choose(Role::Title, QFont("Courier", 20));
        chosen.choose(Role::YLabel, QFont("Times New Roman", 14));
        chosen.choose(Role::Text, QFont("Arial", 9));   // (a table's: not a rectangular diagram's)
        d->setFonts(chosen);
        chosen.choose(Role::Text, std::nullopt);
        QCOMPARE(d->fonts(), chosen);
        const QString line = d->save().section('\n', 0, 0);
        QVERIFY2(line.endsWith("\"Fonts\" \"\" \"\" \"title=Courier,20,400 y_label=Times%20New%20Roman,14,400\">"), qPrintable(line));
        QCOMPARE(line.section('"', 7, 7), QStringLiteral("Fonts"));   // what an older version reads
        QScopedPointer<RectDiagram> again(makeDiagram(line, "</Rect>\n"));
        QVERIFY(again);
        QCOMPARE(again->fonts(), chosen);
        QCOMPARE(again->title, QStringLiteral("Fonts"));
        QVERIFY(again->theme().isAutomatic());

        // Back to automatic: the line of before.
        d->setFonts(fonts::Fonts());
        QCOMPARE(d->save().section('\n', 0, 0), before);
    }

    // Each automatic font chosen as it is - the document font, the title's
    // bold and larger - lays it out and draws it as automatic does: the
    // room each text takes is measured in its own font, which is the same.
    void theDocumentFontChosenIsAutomatic_data()
    {
        QTest::addColumn<int>("points");
        for (int points : {8, 10, 12, 14, 16, 20}) QTest::addRow("%d pt", points) << points;
    }
    void theDocumentFontChosenIsAutomatic()
    {
        // (At each size of the document font: the y axis' numbers centred
        // by one rule for both.)
        QFETCH(int, points);
        const QFont document = QucsSettings.font;
        const auto putBack = qScopeGuard([document] { QucsSettings.font = document; });
        QucsSettings.font.setPointSize(points);
        QScopedPointer<RectDiagram> d(rect(data));
        const QStringList automatic = layoutOf(d.data());
        const int x1 = d->x1, y1 = d->y1;
        const QImage drawn = render(d.data());
        fonts::Fonts same;
        for (Role r : d->fontRoles()) same.choose(r, fonts::automaticFont(r, QucsSettings.font));
        QVERIFY(!same.isAutomatic());
        d->setFonts(same);
        d->updateGraphData();
        QCOMPARE(layoutOf(d.data()), automatic);
        QCOMPARE(d->x1, x1);
        QCOMPARE(d->y1, y1);
        QVERIFY(render(d.data()) == drawn);
    }

    // Printed or exported - the document font set in its pixels on screen,
    // the painter scaled to the paper (Schematic::print) - each text is
    // drawn as large on the paper as the rest: the document font chosen as
    // automatic as automatic is, and the title (automatic or chosen) not
    // scaled twice.
    void printedAsOnScreen()
    {
        QScopedPointer<RectDiagram> automatic(rect(data));
        QScopedPointer<RectDiagram> chosen(rect(data));
        fonts::Fonts same;
        for (Role r : chosen->fontRoles()) same.choose(r, fonts::automaticFont(r, QucsSettings.font));
        chosen->setFonts(same);
        chosen->updateGraphData();
        const auto print = [](Diagram* d, double* scaled = nullptr) {
            QImage img(2600, 2200, QImage::Format_RGB32);
            img.setDotsPerMeterX(qRound(300 / 0.0254));
            img.setDotsPerMeterY(qRound(300 / 0.0254));
            img.fill(Qt::white);
            QPainter p(&img);
            // (As Schematic::print does, not fitted to the page.)
            const double scale =
                double(QFontInfo(QFont(QucsSettings.font, &img)).pixelSize()) / double(QFontInfo(QucsSettings.font).pixelSize());
            if (scaled) *scaled = scale;
            p.scale(scale, scale);
            QFont f = QucsSettings.font;
            f.setPixelSize(QFontInfo(f).pixelSize());
            p.setFont(f);
            const qucs_s::ink::Paper paper(Qt::white);
            d->paint(&p);
            return img;
        };
        double scale = 1;
        const QImage printed = print(automatic.data(), &scale);
        QVERIFY2(scale > 2, qPrintable(QString::number(scale)));   // (300 dpi: much finer than a screen)
        QVERIFY(print(chosen.data()) == printed);
        // The title as large as on screen, scaled once.
        const QRect onScreen(automatic->cx, automatic->cy - automatic->y2 - automatic->titleHeight(), automatic->x2,
                             automatic->titleHeight());
        const int screenHeight = inkRun(render(automatic.data()), onScreen);
        const QRect onPaper(int(onScreen.left() * scale), int(onScreen.top() * scale), int(onScreen.width() * scale),
                            int(onScreen.height() * scale));
        const int paperHeight = inkRun(printed, onPaper);
        QVERIFY(screenHeight > 5);
        QVERIFY2(std::abs(paperHeight / scale - screenHeight) <= 0.2 * screenHeight,
                 qPrintable(QStringLiteral("%1 on screen, %2 on paper at %3").arg(screenHeight).arg(paperHeight).arg(scale)));
        // A large font chosen as large on paper too.
        fonts::Fonts big;
        big.choose(Role::Title, QFont("Helvetica", 40));
        chosen->setFonts(big);
        chosen->updateGraphData();
        const QRect bigOnScreen(chosen->cx, chosen->cy - chosen->y2 - chosen->titleHeight(), chosen->x2, chosen->titleHeight());
        const int bigScreen = inkRun(render(chosen.data()), bigOnScreen);
        const int bigPaper = inkRun(print(chosen.data()), QRect(int(bigOnScreen.left() * scale), int(bigOnScreen.top() * scale),
                                                                 int(bigOnScreen.width() * scale), int(bigOnScreen.height() * scale)));
        QVERIFY(bigScreen > 2 * screenHeight);
        QVERIFY2(std::abs(bigPaper / scale - bigScreen) <= 0.2 * bigScreen,
                 qPrintable(QStringLiteral("%1 on screen, %2 on paper").arg(bigScreen).arg(bigPaper)));
    }

    // The title, the legend, the markers, a table's and a timing diagram's
    // texts drawn in their fonts: glyphs as tall as the font's.
    void textsAreDrawnInTheirFonts()
    {
        const QFont big("Helvetica", 48);
        const int tall = qRound(0.8 * QFontMetricsF(big).xHeight());
        QScopedPointer<RectDiagram> d(rect(data));
        Marker* m = new Marker(d->Graphs.at(0), 0, 0, 0);
        d->Graphs.at(0)->Markers.append(m);
        fonts::Fonts f;
        for (Role r : {Role::Title, Role::Legend, Role::Markers}) f.choose(r, big);
        d->setFonts(f);
        d->updateGraphData();
        const QImage img = render(d.data());
        if (const QString grabs = qEnvironmentVariable("FONTS_GRABS"); !grabs.isEmpty()) img.save(grabs + "/drawn in them.png");
        const int title = inkRun(img, QRect(d->cx, d->cy - d->y2 - d->titleHeight(), d->x2, d->titleHeight()));
        QVERIFY2(title >= tall, qPrintable(QStringLiteral("title %1, not %2").arg(title).arg(tall)));
        // (The legend's texts: right of its samples.)
        const QRect legend = d->legendRect(QFontMetricsF(QucsSettings.font)).translated(d->cx, d->cy).toRect();
        const int legendRun = inkRun(img, legend.adjusted(legend.width() / 2, 3, -3, -3));
        QVERIFY2(legendRun >= tall, qPrintable(QStringLiteral("legend %1, not %2").arg(legendRun).arg(tall)));
        const int marker = inkRun(img, QRect(d->cx + m->x1, d->cy + m->y1, m->x2, m->y2).adjusted(2, 2, -2, -2));
        QVERIFY2(marker >= tall, qPrintable(QStringLiteral("marker %1, not %2").arg(marker).arg(tall)));

        fonts::Fonts text;
        text.choose(Role::Text, big);
        QScopedPointer<TabDiagram> tab(typed<TabDiagram>(data, {"v"}));
        tab->setFonts(text);
        tab->updateGraphData();
        const int table = inkRun(render(tab.data()), QRect(tab->cx, tab->cy - tab->y2, tab->x2, tab->y2).adjusted(2, 2, -2, -2));
        QVERIFY2(table >= tall, qPrintable(QStringLiteral("table %1, not %2").arg(table).arg(tall)));
        QScopedPointer<TimingDiagram> timing(typed<TimingDiagram>(data, {"v"}));
        timing->setFonts(text);
        timing->updateGraphData();
        const QImage timed = render(timing.data());
        if (const QString grabs = qEnvironmentVariable("FONTS_GRABS"); !grabs.isEmpty()) timed.save(grabs + "/timing.png");
        const int times = inkRun(timed, QRect(timing->cx, timing->cy - timing->y2, timing->x2, timing->y2).adjusted(2, 2, -2, -2));
        QVERIFY2(times >= tall, qPrintable(QStringLiteral("timing diagram %1, not %2").arg(times).arg(tall)));
    }

    // Every kind's own texts - a contour's colour scale, its lines'
    // numbers and its pass band's share, a tornado's names and values, a
    // box plot's names, the readouts, the readings beside the traces, the
    // grids' numbers, a polar chart's -1, the markers - in the fonts chosen,
    // none left in the document font; each in the font of the text it is
    // (sizes rising and falling: none measured in another's); within what
    // the kind says it draws; a readout within its box.
    void eachKindDrawsItsTextsInTheirFonts_data()
    {
        QTest::addColumn<QString>("kind");
        QTest::addColumn<bool>("descending");
        // (Some of its own texts, drawn, and the text each is - a grid's
        // numbers: smaller than the y axis' by \a "smaller".)
        QTest::addColumn<QStringList>("own");
        QTest::addColumn<double>("smaller");
        const QList<std::tuple<QString, QStringList, double>> kinds{
            {"rect", {"v=legend", "Fonts=title"}, 1.0},
            {"box", {"v (11)=x_numbers"}, 1.0},
            {"histogram", {"v:  N 11   mean 0.5   =legend"}, 1.0},
            {"tornado", {"amplifier_gain=y_numbers", "not shown: 1 of 0=legend", "3=x_numbers"}, 1.0},
            {"contour", {"z=y2_label", "-9.42=y2_numbers", "passes at 51 % of the points=legend"}, 1.0},
            {"polar", {"-1=markers"}, 1.0},
            {"polezero", {QString::fromUtf8("ζ 0.1=y_numbers")}, 0.8},
            {"nichols", {"6 dB=y_numbers"}, 0.75},
            {"spectrum", {"f0=markers", "dBc=y_label", "SNR 55.9 dB  SINAD 20.1 dB=legend"}, 1.0},
            {"constellation", {"c: an I with no Q: the traces go in pairs, I then Q=legend"}, 1.0},
            {"smith", {"input stability=markers", "output stability=markers"}, 1.0},
            {"table", {}, 1.0},
            {"timing", {}, 1.0},
            {"bode", {QString::fromUtf8("PM -33.7°=markers"), "GM -18.3 dB=markers"}, 1.0},
            {"eye", {"UI 1 ns=legend"}, 1.0},
            {"bathtub", {"0.945 UI (944.5 ps)=markers", "rx: UI 1 ns, transitions 49 %=legend"}, 1.0},
            {"level", {"rx: 300 symbols=legend"}, 1.0},
        };
        for (const auto& [kind, own, smaller] : kinds)
            for (const bool descending : {false, true})
                QTest::addRow("%s, %s", qPrintable(kind), descending ? "falling" : "rising") << kind << descending << own << smaller;
    }
    void eachKindDrawsItsTextsInTheirFonts()
    {
        QFETCH(QString, kind);
        QFETCH(bool, descending);
        QFETCH(QStringList, own);
        QFETCH(double, smaller);
        std::unique_ptr<Diagram> d(makeKind(kind, data));
        QVERIFY(d);
        QMap<int, Role> sizes;
        d->setFonts(eachItsOwn(d.get(), &sizes, descending));
        d->updateGraphData();
        std::unique_ptr<TextRecorder> recorded(record(d.get()));
        const QList<TextRecorder::Drawn>& drawn = recorded->drawn;
        QVERIFY(!drawn.isEmpty());
        const QRectF painted = d->paintedRect(QFontMetricsF(QucsSettings.font)).adjusted(-2, -2, 2, 2);
        const auto roleOfSize = [&](const QFont& f) { return sizes.value(qRound(f.pointSizeF()), Role::None); };
        QStringList texts;
        for (const auto& t : drawn) {
            texts << t.text;
            // (All chosen are Times of 20 points and more; a grid's numbers
            // three quarters of one.)
            QVERIFY2(t.font.pointSizeF() >= 15 && t.font.family() == QFont("Times New Roman").family(),
                     qPrintable(QStringLiteral("\"%1\" in %2").arg(t.text, fonts::fontLabel(t.font))));
            QVERIFY2(painted.contains(t.place), qPrintable(QStringLiteral("\"%1\" at %2,%3 %4x%5 not within %6,%7 %8x%9")
                                                                .arg(t.text)
                                                                .arg(t.place.x()).arg(t.place.y()).arg(t.place.width()).arg(t.place.height())
                                                                .arg(painted.x()).arg(painted.y()).arg(painted.width()).arg(painted.height())));
            // A readout's line (the legend's font) within its box, its box
            // as large as its font; not a tornado's note, which has none.
            if (roleOfSize(t.font) == Role::Legend && !t.text.startsWith("not shown")) {
                bool boxed = false;
                for (const QRectF& box : recorded->filled) boxed = boxed || box.adjusted(-1, -1, 1, 1).contains(t.place);
                QVERIFY2(boxed, qPrintable(QStringLiteral("\"%1\" outside its box").arg(t.text)));
            }
        }
        for (const QString& o : own) {
            const QString text = o.section('=', 0, -2);
            const Role role = *fonts::roleNamed(o.section('=', -1));
            const qsizetype at = texts.lastIndexOf(text);   // (a legend's after the axes' labels)
            QVERIFY2(at >= 0, qPrintable(text + " not in: " + texts.join(" | ")));
            const double size = drawn.at(at).font.pointSizeF() / (role == Role::YNumbers ? smaller : 1.0);
            QVERIFY2(sizes.value(qRound(size), Role::None) == role,
                     qPrintable(QStringLiteral("\"%1\" in %2, not the %3 font").arg(text, fonts::fontLabel(drawn.at(at).font), fonts::keyOf(role))));
        }
        if (kind == "contour") {
            // Its lines' numbers in their axes' numbers' fonts - the map's
            // (dark) the z axis', the other's the y axis' - none over the
            // share that passes.
            const QRectF frame(d->cx, d->cy - d->y2, d->x2, d->y2);
            QRectF share;
            for (const auto& t : drawn)
                if (t.text.startsWith("passes at")) share = t.place;
            QVERIFY(!share.isNull());
            int map = 0, other = 0;
            for (const auto& t : drawn) {
                const Role role = roleOfSize(t.font);
                if (!frame.contains(t.place) || (role != Role::RightNumbers && role != Role::YNumbers)) continue;
                const bool dark = t.pen == QColor(20, 20, 20);
                (dark ? map : other)++;
                QVERIFY2(role == (dark ? Role::RightNumbers : Role::YNumbers), qPrintable(t.text));
                QVERIFY2(!t.place.adjusted(1, 1, -1, -1).intersects(share), qPrintable(t.text + " over the share"));
            }
            // (The other map's numbers find room where its font is the
            // smaller.)
            QVERIFY2(map > 0 && (other > 0 || descending), qPrintable(QStringLiteral("%1 / %2").arg(map).arg(other)));
        }
    }

    // Printed at 300 dpi, each kind's every text as large on paper as on
    // screen: the painter's scale once, not a font in points scaled again.
    void everyKindPrintsAsOnScreen_data()
    {
        QTest::addColumn<QString>("kind");
        for (const QString& k : kKinds) QTest::newRow(qPrintable(k)) << k;
    }
    void everyKindPrintsAsOnScreen()
    {
        QFETCH(QString, kind);
        std::unique_ptr<Diagram> d(makeKind(kind, data));
        QVERIFY(d);
        d->setFonts(eachItsOwn(d.get()));
        d->updateGraphData();
        std::unique_ptr<TextRecorder> screen(record(d.get()));
        double scale = 1;
        std::unique_ptr<TextRecorder> paper(record(d.get(), true, &scale));
        QVERIFY2(scale > 2, qPrintable(QString::number(scale)));
        QCOMPARE(paper->drawn.size(), screen->drawn.size());
        for (qsizetype i = 0; i < screen->drawn.size(); ++i) {
            const auto& s = screen->drawn.at(i);
            const auto& p = paper->drawn.at(i);
            QCOMPARE(p.text, s.text);
            QVERIFY2(std::abs(p.place.height() - s.place.height() * scale) <= 0.04 * s.place.height() * scale + 2,
                     qPrintable(QStringLiteral("\"%1\": %2 on screen, %3 on paper at %4").arg(s.text).arg(s.place.height()).arg(p.place.height()).arg(scale)));
        }
    }

    // The other kinds laid out by their fonts: the document font chosen as
    // it is lays them out as automatic does; larger ones lay them out
    // otherwise, all they draw within what they say they draw, the axes'
    // labels beyond their numbers.
    void otherKindsAreLaidOutByTheirFonts_data()
    {
        QTest::addColumn<QString>("kind");
        for (const char* k : {"stacked", "smith", "polar", "smithpolar", "rect3d", "curve"}) QTest::newRow(k) << QString(k);
    }
    void otherKindsAreLaidOutByTheirFonts()
    {
        QFETCH(QString, kind);
        const auto make = [&]() -> Diagram* {
            if (kind == "stacked") {
                auto* d = typed<StackedDiagram>(data, {"v", "w:0:1"});
                d->setPaneCount(2);
                d->loadGraphData(data);
                return d;
            }
            if (kind == "smith") return typed<SmithDiagram>(data, {"c"}, 300, 300);
            if (kind == "smithpolar") return makeKind(kind, data);
            if (kind == "polar") return typed<PolarDiagram>(data, {"c"}, 300, 300);
            if (kind == "rect3d") return typed<Rect3DDiagram>(data, {"z:1"});
            return typed<CurveDiagram>(data, {"c"});
        };
        std::unique_ptr<Diagram> d(make());
        QVERIFY(d && !d->Texts.isEmpty());
        const QFontMetricsF document(QucsSettings.font);
        const QStringList automatic = geometryOf(d.get());
        const QRectF painted = d->paintedRect(document);
        const QImage drawn = render(d.get());
        fonts::Fonts same;
        for (Role r : d->fontRoles()) same.choose(r, fonts::automaticFont(r, QucsSettings.font));
        d->setFonts(same);
        d->updateGraphData();
        QCOMPARE(geometryOf(d.get()), automatic);
        QCOMPARE(d->paintedRect(document), painted);
        QVERIFY(render(d.get()) == drawn);

        fonts::Fonts big;
        for (Role r : d->fontRoles()) big.choose(r, QFont("Times New Roman", 26));
        d->setFonts(big);
        d->updateGraphData();
        QVERIFY(geometryOf(d.get()) != automatic);
        const QRectF bigPainted = d->paintedRect(document).adjusted(-1, -1, 1, 1);
        for (const Text* t : d->Texts)
            QVERIFY2(bigPainted.contains(placeOf(d.get(), t).translated(d->cx, d->cy)), qPrintable(t->s));
        const auto band = [&d](Role role) {
            QRectF all;
            for (const Text* t : textsOf(d.get(), role)) all |= placeOf(d.get(), t);
            return all.adjusted(1, 1, -1, -1);
        };
        if (kind == "stacked" || kind == "curve") {
            QVERIFY(!textsOf(d.get(), Role::XLabel).isEmpty() && !textsOf(d.get(), Role::YLabel).isEmpty());
            QVERIFY(band(Role::XLabel).top() >= band(Role::XNumbers).bottom());
            QVERIFY(band(Role::YLabel).right() <= band(Role::YNumbers).left());
            // The x axis' numbers below the frame, each centred on a line
            // across it (a tick, the grid's, the frame's side).
            QVERIFY(band(Role::XNumbers).top() >= 0);
            for (const Text* t : textsOf(d.get(), Role::XNumbers)) {
                const double centre = placeOf(d.get(), t).center().x();
                double nearest = 1e9;
                for (const qucs::Line* l : d->Lines)
                    if (l->x1 == l->x2) nearest = std::min(nearest, std::abs(l->x1 - centre));
                // (Centred by their ink: within a few pixels of by their advance.)
                QVERIFY2(nearest <= 6, qPrintable(QStringLiteral("%1: %2 off").arg(t->s).arg(nearest)));
            }
        }
        if (kind == "stacked") {
            // Each pane's label at its middle.
            auto* stacked = static_cast<StackedDiagram*>(d.get());
            for (const Text* t : textsOf(d.get(), Role::YLabel)) {
                const double centre = placeOf(d.get(), t).center().y();
                double nearest = 1e9;
                for (int i = 0; i < stacked->paneCount(); ++i)
                    nearest = std::min(nearest, std::abs(centre + stacked->paneBottom(i) + stacked->paneHeight() / 2.0));
                QVERIFY2(nearest <= 2, qPrintable(QStringLiteral("%1: %2 off its pane's middle").arg(t->s).arg(nearest)));
            }
        }
        if (kind == "rect3d") {
            // Each axis' label further out for larger numbers.
            std::unique_ptr<Diagram> larger(make());
            fonts::Fonts f = big;
            for (Role r : {Role::XNumbers, Role::YNumbers, Role::RightNumbers}) f.choose(r, QFont("Times New Roman", 44));
            larger->setFonts(f);
            larger->updateGraphData();
            for (Role label : {Role::XLabel, Role::YLabel, Role::RightLabel}) {
                QVERIFY(!textsOf(d.get(), label).isEmpty());
                const QPointF a = placeOf(d.get(), textsOf(d.get(), label).first()).center();
                const QPointF b = placeOf(larger.get(), textsOf(larger.get(), label).first()).center();
                QVERIFY2(QLineF(a, b).length() > 8, qPrintable(textsOf(d.get(), label).first()->s));
            }
            // Each axis' label clear of the numbers.
            for (Role label : {Role::XLabel, Role::YLabel, Role::RightLabel})
                for (const Text* l : textsOf(d.get(), label))
                    for (Role numbers : {Role::XNumbers, Role::YNumbers, Role::RightNumbers})
                        for (const Text* n : textsOf(d.get(), numbers))
                            QVERIFY2(!placeOf(d.get(), l).adjusted(1, 1, -1, -1).intersects(placeOf(d.get(), n).adjusted(1, 1, -1, -1)),
                                     qPrintable(l->s + " / " + n->s));
        }
        if (kind == "smith" || kind == "polar" || kind == "smithpolar") {
            // Its numbers below its frame's top (the outer circle's number
            // lowered by its own size).
            for (Role r : {Role::XNumbers, Role::YNumbers, Role::RightNumbers})
                for (const Text* t : textsOf(d.get(), r))
                    QVERIFY2(placeOf(d.get(), t).top() >= -d->y2 - 5, qPrintable(QStringLiteral("%1 at %2").arg(t->s).arg(placeOf(d.get(), t).top())));
        }
        if (kind == "polar") {
            // The outer circle open wider for its larger numbers.
            const auto opening = [](const Diagram* p) {
                for (const qucs::Arc* a : p->Arcs)
                    if (Part(a->part) == Part::Frame) return 16 * 360 - a->arclen;
                return 0;
            };
            std::unique_ptr<Diagram> plain(make());
            QVERIFY2(opening(d.get()) > opening(plain.get()), qPrintable(QStringLiteral("%1 / %2").arg(opening(d.get())).arg(opening(plain.get()))));
        }
        if (const QString grabs = qEnvironmentVariable("FONTS_GRABS"); !grabs.isEmpty()) render(d.get()).save(grabs + "/" + kind + ".png");
    }

    // Stacked panes in fonts of very different sizes: each pane's labels -
    // large, their glyphs' feet deep - clear of small numbers and at its
    // middle; the x axis' small label below its large numbers.
    void stackedPanesStayClearInUnlikeFonts()
    {
        std::unique_ptr<Diagram> d(makeKind("stacked", data));
        auto* stacked = static_cast<StackedDiagram*>(d.get());
        QFont large("Times New Roman", 56);
        large.setItalic(true);
        fonts::Fonts f;
        f.choose(Role::XNumbers, QFont("Times New Roman", 34));
        f.choose(Role::XLabel, QFont("Times New Roman", 8));
        f.choose(Role::YNumbers, QFont("Times New Roman", 8));
        f.choose(Role::YLabel, large);
        f.choose(Role::RightNumbers, QFont("Times New Roman", 8));
        f.choose(Role::RightLabel, large);
        d->setFonts(f);
        d->updateGraphData();
        const auto band = [&d](Role role) {
            QRectF all;
            for (const Text* t : textsOf(d.get(), role)) all |= placeOf(d.get(), t);
            return all.adjusted(1, 1, -1, -1);
        };
        QVERIFY(!textsOf(d.get(), Role::RightLabel).isEmpty());
        QVERIFY(band(Role::XLabel).top() >= band(Role::XNumbers).bottom());
        QVERIFY(band(Role::YLabel).right() <= band(Role::YNumbers).left());
        QVERIFY(band(Role::RightLabel).left() >= band(Role::RightNumbers).right());
        for (Role r : {Role::YLabel, Role::RightLabel})
            for (const Text* t : textsOf(d.get(), r)) {
                const double centre = placeOf(d.get(), t).center().y();
                double nearest = 1e9;
                for (int i = 0; i < stacked->paneCount(); ++i)
                    nearest = std::min(nearest, std::abs(centre + stacked->paneBottom(i) + stacked->paneHeight() / 2.0));
                // (Centred by its ink: within a few pixels of by its advance.)
                QVERIFY2(nearest <= 6, qPrintable(QStringLiteral("%1: %2 off its pane's middle").arg(t->s).arg(nearest)));
            }
    }

    // A readout far larger than the rest still within what a diagram says
    // it draws: a contour's share wider than its frame, a tornado's note
    // above it, a legend in a corner larger than its frame, a bathtub's
    // summary on its side (wider than the timing one), the Bode margins'
    // readings in a small frame (above it).
    void largeReadoutsAreWithinWhatItDraws_data()
    {
        QTest::addColumn<QString>("kind");
        QTest::addColumn<int>("role");
        QTest::addColumn<int>("size");
        QTest::addColumn<QSize>("frame");
        const QSize own;
        QTest::newRow("contour") << "contour" << int(Role::Legend) << 44 << own;
        QTest::newRow("tornado") << "tornado" << int(Role::Legend) << 60 << own;
        QTest::newRow("rect") << "rect" << int(Role::Legend) << 60 << QSize(120, 100);
        QTest::newRow("bathtub on its side") << "voltage" << int(Role::Legend) << 44 << own;
        QTest::newRow("bathtub on its side, small") << "voltage" << int(Role::Legend) << 44 << QSize(150, 120);
        QTest::newRow("bode") << "bode" << int(Role::Markers) << 60 << own;
        QTest::newRow("bode, small") << "bode" << int(Role::Markers) << 60 << QSize(150, 120);
    }
    void largeReadoutsAreWithinWhatItDraws()
    {
        QFETCH(QString, kind);
        QFETCH(int, role);
        QFETCH(int, size);
        QFETCH(QSize, frame);
        std::unique_ptr<Diagram> d(makeKind(kind == "voltage" ? QStringLiteral("bathtub") : kind, data));
        if (kind == "voltage") static_cast<BathtubDiagram*>(d.get())->direction = BathtubDiagram::Voltage;
        if (frame.isValid()) {
            d->x2 = frame.width();
            d->y2 = frame.height();
        }
        fonts::Fonts f;
        f.choose(Role(role), QFont("Times New Roman", size));
        if (d->fontRoles().contains(Role::YNumbers)) f.choose(Role::YNumbers, QFont("Times New Roman", 9));
        d->setFonts(f);
        d->updateGraphData();
        const QRectF painted = d->paintedRect(QFontMetricsF(QucsSettings.font)).adjusted(-2, -2, 2, 2);
        std::unique_ptr<TextRecorder> recorded(record(d.get()));
        int large = 0;
        for (const auto& t : recorded->drawn) {
            if (qRound(t.font.pointSizeF()) < size) continue;
            ++large;
            QVERIFY2(painted.contains(t.place), qPrintable(QStringLiteral("\"%1\" not within").arg(t.text)));
        }
        QVERIFY(large > 0);
        for (const QRectF& box : recorded->filled)
            if (box.width() > 20) QVERIFY2(painted.contains(box), qPrintable(QStringLiteral("a box %1 wide").arg(box.width())));
    }

    // A table laid out by its texts' font: its rows as high as it.
    void aTableIsLaidOutByItsFont()
    {
        QScopedPointer<TabDiagram> tab(typed<TabDiagram>(data, {"v"}));
        const auto rowHeight = [&tab] {
            QList<double> ys;
            for (const Text* t : tab->Texts)
                if (!ys.contains(t->y)) ys << t->y;
            std::sort(ys.begin(), ys.end());
            double least = 1e9;
            for (qsizetype i = 1; i < ys.size(); ++i) least = std::min(least, ys[i] - ys[i - 1]);
            return least;
        };
        const double automatic = rowHeight();
        QVERIFY(automatic > 5 && automatic < 1e9);
        fonts::Fonts f;
        f.choose(Role::Text, QFont("Courier", 30));
        tab->setFonts(f);
        tab->updateGraphData();
        QVERIFY2(rowHeight() >= automatic + 15, qPrintable(QStringLiteral("%1 -> %2").arg(automatic).arg(rowHeight())));
    }

    // A legend outside the diagram right of its right axis' numbers and
    // label in their fonts.
    void anOutsideLegendIsRightOfTheRightAxis()
    {
        QScopedPointer<RectDiagram> d(rect(data));
        d->legendPos = Diagram::LegendOutside;
        fonts::Fonts f;
        f.choose(Role::RightNumbers, QFont("Times New Roman", 30));
        f.choose(Role::RightLabel, QFont("Times New Roman", 40));
        d->setFonts(f);
        d->updateGraphData();
        double right = 0;
        for (Role r : {Role::RightNumbers, Role::RightLabel})
            for (const Text* t : textsOf(d.data(), r)) right = std::max(right, placeOf(d.data(), t).right());
        const QRectF legend = d->legendRect(QFontMetricsF(QucsSettings.font));
        QVERIFY2(legend.left() >= right, qPrintable(QStringLiteral("%1 < %2").arg(legend.left()).arg(right)));
    }

    // A larger font for each text makes room for it: the x axis' numbers
    // lower and the label below them, the y axes' numbers wider and the
    // labels beside them further out, the title, the legend and the
    // markers larger - and nothing drawn over anything else.
    void eachTextIsDrawnInItsFontAndMakesRoom()
    {
        QScopedPointer<RectDiagram> d(rect(data));
        QVERIFY(d->Graphs.at(0)->cPointsY != nullptr);
        Marker* m = new Marker(d->Graphs.at(0), 0, 0, 0);
        d->Graphs.at(0)->Markers.append(m);
        d->updateGraphData();
        const int x1 = d->x1, y1 = d->y1, x3 = d->x3, title = d->titleHeight(), markerHeight = m->y2;
        const QRectF legend = d->legendRect(QFontMetricsF(QucsSettings.font));
        const QRectF xLabel = placeOf(d.data(), textsOf(d.data(), Role::XLabel).first());
        const QRectF yLabel = placeOf(d.data(), textsOf(d.data(), Role::YLabel).first());
        const QRectF rightLabel = placeOf(d.data(), textsOf(d.data(), Role::RightLabel).first());
        QVERIFY(!textsOf(d.data(), Role::XNumbers).isEmpty() && !textsOf(d.data(), Role::YNumbers).isEmpty()
                && !textsOf(d.data(), Role::RightNumbers).isEmpty());

        fonts::Fonts big;
        for (Role r : d->fontRoles()) {
            QFont f("Times New Roman", 26);
            f.setItalic(r == Role::YLabel);
            big.choose(r, f);
        }
        d->setFonts(big);
        d->updateGraphData();
        QVERIFY2(d->y1 > y1 + 8, qPrintable(QString::number(d->y1)));
        QVERIFY(d->x1 > x1 + 8);
        QVERIFY(d->x3 > x3 + 8);
        QVERIFY(d->titleHeight() > title + 8);
        QVERIFY(m->y2 > markerHeight + 8);
        const QRectF bigLegend = d->legendRect(QFontMetricsF(QucsSettings.font));
        QVERIFY(bigLegend.height() > legend.height() + 8 && bigLegend.width() > legend.width());
        QVERIFY(placeOf(d.data(), textsOf(d.data(), Role::XLabel).first()).top() > xLabel.top() + 8);
        QVERIFY(placeOf(d.data(), textsOf(d.data(), Role::YLabel).first()).left() < yLabel.left() - 8);
        QVERIFY(placeOf(d.data(), textsOf(d.data(), Role::RightLabel).first()).right() > rightLabel.right() + 8);
        // Nothing over anything else: labels clear of the numbers and of
        // each other, the numbers clear of the frame's other axis'.
        const QList<Text*> texts = d->Texts;
        for (qsizetype i = 0; i < texts.size(); ++i)
            for (qsizetype j = i + 1; j < texts.size(); ++j) {
                const bool numbers = [](Role a, Role b) {
                    const QList<Role> n{Role::XNumbers, Role::YNumbers, Role::RightNumbers};
                    return n.contains(a) && n.contains(b) && a != b;
                }(Diagram::roleOf(*texts[i]), Diagram::roleOf(*texts[j]));
                if (numbers) continue;   // (an x number and a y number meet at the frame's corner, as ever)
                const QRectF a = placeOf(d.data(), texts[i]).adjusted(1, 1, -1, -1);
                const QRectF b = placeOf(d.data(), texts[j]).adjusted(1, 1, -1, -1);
                QVERIFY2(!a.intersects(b), qPrintable(texts[i]->s + " / " + texts[j]->s));
            }
        // All within what it says it draws, each text measured in its font.
        const QRectF painted = d->paintedRect(QFontMetricsF(QucsSettings.font)).adjusted(-1, -1, 1, 1);
        for (const Text* t : texts) QVERIFY2(painted.contains(placeOf(d.data(), t).translated(d->cx, d->cy)), qPrintable(t->s));
        // The texts are drawn in it: the x axis' numbers taller.
        const QImage img = render(d.data());
        int top = img.height(), bottom = 0;
        for (int y = d->cy + 6; y < d->cy + 6 + d->y1; ++y)
            for (int x = d->cx + 30; x < d->cx + d->x2 - 30; ++x)
                if (img.pixelColor(x, y).lightness() < 128) {
                    top = std::min(top, y);
                    bottom = std::max(bottom, y);
                }
        QVERIFY2(bottom - top >= 17, qPrintable(QStringLiteral("%1 to %2").arg(top).arg(bottom)));
        if (const QString grabs = qEnvironmentVariable("FONTS_GRABS"); !grabs.isEmpty()) img.save(grabs + "/big fonts.png");
    }

    // Fonts of very different sizes side by side: the x axis' label, small,
    // below its large numbers (not a small font's line under them); a
    // large label beside the y axes' small numbers (its glyphs' feet
    // clear of them); large numbers on the y axes centred on their ticks.
    void unlikeFontsStayClearAndCentred()
    {
        QScopedPointer<RectDiagram> d(rect(data));
        fonts::Fonts f;
        f.choose(Role::XNumbers, QFont("Times New Roman", 34));
        f.choose(Role::XLabel, QFont("Times New Roman", 8));
        f.choose(Role::YNumbers, QFont("Times New Roman", 8));
        f.choose(Role::YLabel, QFont("Times New Roman", 56));
        f.choose(Role::RightNumbers, QFont("Times New Roman", 30));
        f.choose(Role::RightLabel, QFont("Times New Roman", 8));
        d->setFonts(f);
        d->updateGraphData();
        // Each label wholly beyond its axis' numbers: below the x axis',
        // left of the left axis', right of the right axis'.
        const auto band = [&d](Role role) {
            QRectF all;
            for (const Text* t : textsOf(d.data(), role)) all |= placeOf(d.data(), t);
            return all.adjusted(1, 1, -1, -1);
        };
        QVERIFY(band(Role::XLabel).top() >= band(Role::XNumbers).bottom());
        QVERIFY(band(Role::YLabel).right() <= band(Role::YNumbers).left());
        QVERIFY(band(Role::RightLabel).left() >= band(Role::RightNumbers).right());
        // Each y axis' number at its tick (the ticks: 10 pixels across the
        // frame's edge).
        QList<double> leftTicks, rightTicks;
        for (const qucs::Line* l : d->Lines)
            if (l->y1 == l->y2 && l->x2 - l->x1 == 10) {
                if (l->x1 == -5) leftTicks << -l->y1;
                else if (l->x1 == d->x2 - 5) rightTicks << -l->y1;
            }
        for (const auto& [role, ticks] : {std::pair{Role::YNumbers, leftTicks}, std::pair{Role::RightNumbers, rightTicks}}) {
            QVERIFY(!ticks.isEmpty());
            for (const Text* t : textsOf(d.data(), role)) {
                const double centre = placeOf(d.data(), t).center().y();
                double nearest = 1e9;
                for (double y : ticks) nearest = std::min(nearest, std::abs(y - centre));
                QVERIFY2(nearest <= 4, qPrintable(QStringLiteral("%1: %2 off its tick").arg(t->s).arg(nearest)));
            }
        }
        // The other way round on the right: a large label, its glyphs' feet
        // deep, clear of small numbers.
        f.choose(Role::RightNumbers, QFont("Times New Roman", 8));
        QFont large("Times New Roman", 56);
        large.setItalic(true);
        f.choose(Role::RightLabel, large);
        d->setFonts(f);
        d->updateGraphData();
        QVERIFY(band(Role::RightLabel).left() >= band(Role::RightNumbers).right());
    }

    // A table has its texts' font, laid out by: its rows as high as it.
    void aTableHasItsTexts()
    {
        TabDiagram tab;
        QCOMPARE(tab.fontRoles(), QList<Role>{Role::Text});
        fonts::Fonts f;
        f.choose(Role::Title, QFont("Courier", 30));
        f.choose(Role::Text, QFont("Courier", 30));
        tab.setFonts(f);
        QVERIFY(!tab.fonts().chosen(Role::Title).has_value());
        QCOMPARE(tab.fontOf(Role::Text).pointSize(), 30);
    }

    // The Fonts tab, after the Theme tab: a row for each text it has,
    // automatic at first; a size, bold, italic, a font from the font
    // dialog's choices, a reset, a family for all; the preview drawn in
    // them; applied, the diagram's; a default for new diagrams.
    void theFontsTabSetsThem()
    {
        QScopedPointer<RectDiagram> d(rect(data));
        auto* dialog = new DiagramDialog(d.data(), nullptr);   // WA_DeleteOnClose
        auto* tabs = dialog->findChild<QTabWidget*>();
        QVERIFY(tabs != nullptr);
        QStringList titles;
        for (int i = 0; i < tabs->count(); ++i) titles << tabs->tabText(i);
        QCOMPARE(titles, (QStringList{"Data", "Properties", "Limits", "Theme", "Fonts", "Import", "Export"}));
        const QList<Role> roles = d->fontRoles();
        QCOMPARE(roles.size(), 9);
        for (Role r : roles) {
            const QString key = fonts::keyOf(r);
            auto* button = dialog->findChild<QPushButton*>("font_" + key);
            QVERIFY2(button != nullptr, qPrintable(key));
            QVERIFY2(button->text().startsWith("Automatic ("), qPrintable(button->text()));
            QVERIFY(!dialog->findChild<QToolButton*>("font_" + key + "_auto")->isEnabled());
            QCOMPARE(dialog->findChild<QSpinBox*>("font_" + key + "_size")->value(), r == Role::Title ? 14 : 12);
        }
        QVERIFY(dialog->findChild<QToolButton*>("font_title_bold")->isChecked());
        QVERIFY(dialog->findChild<QPushButton*>("font_text") == nullptr);

        // A size, bold and italic: chosen, the rest of it as it was.
        dialog->findChild<QSpinBox*>("font_x_numbers_size")->setValue(18);
        dialog->findChild<QToolButton*>("font_y_label_bold")->click();
        dialog->findChild<QToolButton*>("font_y_label_italic")->click();
        QVERIFY(dialog->findChild<QToolButton*>("font_x_numbers_auto")->isEnabled());
        QVERIFY2(dialog->findChild<QPushButton*>("font_x_numbers")->text().startsWith("Helvetica 18 pt"),
                 qPrintable(dialog->findChild<QPushButton*>("font_x_numbers")->text()));
        QCOMPARE(dialog->findChild<QPushButton*>("font_y_label")->text(), QStringLiteral("Helvetica 12 pt, Bold Italic"));
        QVERIFY(d->fonts().isAutomatic());   // (not yet applied)
        // The preview laid out in them, the diagram put back.
        auto* preview = dialog->findChild<QWidget*>("diagramFontsPreview");
        QVERIFY(preview != nullptr);
        preview->resize(400, 300);
        const int y1 = d->y1;
        QVERIFY(!preview->grab().toImage().isNull());
        QCOMPARE(d->y1, y1);
        QVERIFY(d->fonts().isAutomatic());
        {
            // Drawn as the diagram laid out in them is: another, with them.
            QScopedPointer<RectDiagram> other(rect(data));
            fonts::Fonts shown;
            QFont numbers = d->fontOf(Role::XNumbers);
            numbers.setPointSize(18);
            shown.choose(Role::XNumbers, numbers);
            QFont label = d->fontOf(Role::YLabel);
            label.setBold(true);
            label.setItalic(true);
            shown.choose(Role::YLabel, label);
            other->setFonts(shown);
            other->updateGraphData();
            auto* otherDialog = new DiagramDialog(other.data(), nullptr);
            auto* otherPreview = otherDialog->findChild<QWidget*>("diagramFontsPreview");
            otherPreview->resize(400, 300);
            QCOMPARE(preview->grab().toImage(), otherPreview->grab().toImage());
            otherDialog->close();
        }
        if (const QString grabs = qEnvironmentVariable("FONTS_GRABS"); !grabs.isEmpty()) {
            tabs->setCurrentIndex(4);
            dialog->resize(dialog->sizeHint());
            dialog->grab().save(grabs + "/fonts tab.png");
        }

        // A family for all, each keeping its size and style.
        auto* family = dialog->findChild<QFontComboBox*>("diagramFontsFamily");
        QVERIFY(family != nullptr);
        family->setCurrentFont(QFont("Courier"));
        const QString courier = family->currentFont().family();
        emit family->activated(family->currentIndex());
        QVERIFY(dialog->findChild<QToolButton*>("font_legend_auto")->isEnabled());

        // A reset: automatic again.
        dialog->findChild<QToolButton*>("font_legend_auto")->click();
        QVERIFY(dialog->findChild<QPushButton*>("font_legend")->text().startsWith("Automatic ("));

        QVERIFY(QMetaObject::invokeMethod(dialog, "slotApply"));
        QCOMPARE(d->fonts().chosen(Role::XNumbers)->family(), courier);
        QCOMPARE(d->fonts().chosen(Role::XNumbers)->pointSize(), 18);
        QVERIFY(d->fonts().chosen(Role::YLabel)->bold() && d->fonts().chosen(Role::YLabel)->italic());
        QCOMPARE(d->fonts().chosen(Role::Title)->pointSize(), 14);
        QVERIFY(d->fonts().chosen(Role::Title)->bold());
        QVERIFY(!d->fonts().chosen(Role::Legend).has_value());
        QVERIFY(d->y1 > y1);   // (laid out in them)

        // Another size of the same font: applied too.
        dialog->findChild<QSpinBox*>("font_x_numbers_size")->setValue(20);
        QVERIFY(QMetaObject::invokeMethod(dialog, "slotApply"));
        QCOMPARE(d->fonts().chosen(Role::XNumbers)->pointSize(), 20);

        // The default for new diagrams: the tab's, applied or not.
        dialog->findChild<QSpinBox*>("font_legend_size")->setValue(9);
        dialog->findChild<QPushButton*>("diagramFontsSaveDefault")->click();
        QVERIFY(!d->fonts().chosen(Role::Legend).has_value());
        QCOMPARE(fonts::defaultForNewDiagrams().chosen(Role::Legend)->pointSize(), 9);
        QCOMPARE(fonts::defaultForNewDiagrams().chosen(Role::XNumbers)->pointSize(), 20);
        dialog->findChild<QToolButton*>("diagramFontsResetAll")->click();
        QVERIFY(dialog->findChild<QPushButton*>("font_x_numbers")->text().startsWith("Automatic ("));
        dialog->close();

        // A table's: its text.
        TabDiagram tab;
        auto* tabDialog = new DiagramDialog(&tab, nullptr);
        QStringList rows;
        for (QPushButton* b : tabDialog->findChildren<QPushButton*>())
            if (b->objectName().startsWith("font_")) rows << b->objectName();
        QCOMPARE(rows, QStringList{"font_text"});
        tabDialog->close();
    }

    // Claude's tools: add_diagram starts from the default for new
    // diagrams and takes fonts - each text's, what is not given kept - as
    // edit_diagram does; the diagram's description lists those chosen;
    // what does not read is said so.
    void claudeSetsTheFonts()
    {
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        QucsSettings.firstRun = false;
        QucsSettings.NgspiceExecutable = QStandardPaths::findExecutable("false");
        QucsSettings.S4Qworkdir = dir.filePath("s4q");
        QDir().mkpath(dir.filePath("workspace"));
        QucsSettings.qucsWorkspaceDir.setPath(dir.filePath("workspace"));
        QucsSettings.QucsWorkDir.setPath(dir.filePath("workspace"));
        QucsApp app(false);
        MainGuard guard(&app);
        auto* control = app.findChild<QucsControl*>();
        QVERIFY(control != nullptr);
        const auto json = [](const QJsonObject& r) {
            for (const QJsonValue& v : r.value("content").toArray())
                if (v.toObject().value("type").toString() == "text")
                    return QJsonDocument::fromJson(v.toObject().value("text").toString().toUtf8()).object();
            return QJsonObject();
        };
        QVERIFY(!control->callNow("new_document", {{"kind", "schematic"}}).value("isError").toBool());

        QJsonObject r = control->callNow("add_diagram", {{"fonts", QJsonObject{{"title", QJsonObject{{"family", "Courier"}, {"size", 20}}},
                                                                               {"x_numbers", QJsonObject{{"size", 9}, {"italic", true}}}}}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QucsControl::textOf(r)));
        QJsonObject chosen = json(r).value("fonts").toObject();
        QCOMPARE(chosen.value("title").toObject(), (QJsonObject{{"family", "Courier"}, {"size", 20}, {"bold", true}}));
        QCOMPARE(chosen.value("x_numbers").toObject().value("size").toDouble(), 9.0);
        QCOMPARE(chosen.value("x_numbers").toObject().value("family").toString(), QucsSettings.font.family());
        QVERIFY(chosen.value("x_numbers").toObject().value("italic").toBool());

        r = control->callNow("edit_diagram", {{"fonts", QJsonObject{{"title", QJsonObject{{"bold", false}}}, {"x_numbers", "auto"}}}});
        QVERIFY2(!r.value("isError").toBool(), qPrintable(QucsControl::textOf(r)));
        chosen = json(r).value("fonts").toObject();
        QCOMPARE(chosen.value("title").toObject(), (QJsonObject{{"family", "Courier"}, {"size", 20}}));
        QVERIFY(!chosen.contains("x_numbers"));

        // What does not read.
        const struct {
            QJsonValue fonts;
            const char* said;
        } wrong[] = {{"big", "object"},
                     {QJsonObject{{"axes", "auto"}}, "x_numbers"},
                     {QJsonObject{{"title", "huge"}}, "auto"},
                     {QJsonObject{{"title", QJsonObject{{"size", 0}}}}, "points"},
                     {QJsonObject{{"title", QJsonObject{{"size", "12"}}}}, "a number"},
                     {QJsonObject{{"title", QJsonObject{{"family", ""}}}}, "family"},
                     {QJsonObject{{"title", QJsonObject{{"bold", 1}}}}, "true or false"},
                     {QJsonObject{{"title", QJsonObject{{"colour", "red"}}}}, "strikeout"}};
        for (const auto& w : wrong) {
            r = control->callNow("edit_diagram", {{"fonts", w.fonts}});
            QVERIFY(r.value("isError").toBool());
            QVERIFY2(QucsControl::textOf(r).contains(w.said), qPrintable(QucsControl::textOf(r)));
        }

        // A new one in the default.
        fonts::Fonts mine;
        mine.choose(Role::Legend, QFont("Courier", 8));
        fonts::setDefaultForNewDiagrams(mine);
        r = control->callNow("add_diagram", {{"x", 600}, {"y", 400}});
        QCOMPARE(json(r).value("fonts").toObject(), (QJsonObject{{"legend", QJsonObject{{"family", "Courier"}, {"size", 8}}}}));

        for (QucsDoc* doc : app.allDocuments()) doc->setDocChanged(false);
        if (Schematic* s = app.currentSchematic()) s->setChanged(false);
    }
};

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    TestDiagramFonts test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_diagram_fonts.moc"
