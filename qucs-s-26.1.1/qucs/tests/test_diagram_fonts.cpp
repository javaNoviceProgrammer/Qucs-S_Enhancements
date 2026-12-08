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
#include <QPainter>
#include <QPushButton>
#include <QSpinBox>
#include <QStandardPaths>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QToolButton>

#include "config.h"
#include "ink.h"
#include "main.h"
#include "misc.h"
#include "module.h"
#include "qucs.h"
#include "qucscontrol.h"
#include "schematic.h"
#include "settings.h"
#include "diagrams/diagramdialog.h"
#include "diagrams/diagramfonts.h"
#include "diagrams/graph.h"
#include "diagrams/marker.h"
#include "diagrams/rectdiagram.h"
#include "diagrams/tabdiagram.h"
#include "extsimkernels/spicecompat.h"
#include "isolated_settings.h"

namespace fonts = qucs_s::diagramfonts;
using Role = fonts::Role;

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
    void theDocumentFontChosenIsAutomatic()
    {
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

        // The default for new diagrams.
        dialog->findChild<QPushButton*>("diagramFontsSaveDefault")->click();
        QCOMPARE(fonts::defaultForNewDiagrams(), d->fonts());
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
