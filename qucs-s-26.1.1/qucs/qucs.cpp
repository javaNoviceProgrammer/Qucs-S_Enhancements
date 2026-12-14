/***************************************************************************
                                 qucs.cpp
                                ----------
    begin                : Thu Aug 28 2003
    copyright            : (C) 2003, 2004, 2005, 2006 by Michael Margraf
    email                : michael.margraf@alumni.tu-berlin.de
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/

#ifdef HAVE_CONFIG_H
# include <config.h>
#endif

#include <QModelIndex>
#include <QAction>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QDockWidget>
#include <QLineEdit>
#include <QPushButton>
#include <QListWidget>
#include <QComboBox>
#include <QMenu>
#include <QMessageBox>
#include <QSaveFile>
#include <QFileDialog>
#include <QStatusBar>
#include <QShortcut>
#include <QKeyEvent>
#include <QApplication>
#include <QPainter>
#include <QClipboard>
#include <QInputDialog>
#include <QDesktopServices>
#include <QDialog>
#include <QFileSystemModel>
#include <QSortFilterProxyModel>
#include <QUrl>
#include <QSettings>
#include <QTextCursor>
#include <QScrollBar>
#include <QFileSystemWatcher>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QLocale>
#include <QVariant>
#include <QDebug>

#include "main.h"
#include "qucs.h"
#include "projectstatedelegate.h"
#include "datasetfile.h"
#include "systemopen.h"
#include "workspace.h"
#include "ink.h"
#include "qucsdoc.h"
#include "textdoc.h"
#ifdef QUCS_HAVE_QTPDF
#include "pdfdoc.h"
#include "zipdoc.h"
#include "layoutdoc.h"
#include "multiphysicsdoc.h"
#include "rf25doc.h"
#include "multiphysics3ddoc.h"
#include "multiphysics3dpanel.h"
#include "multiphysicspanel.h"
#include "rf25panel.h"
#include "imagedoc.h"
#include "pptx.h"
#include "pptxdoc.h"
#include "docx.h"
#include "docxdoc.h"
#include "datadisplay.h"
#include "gitrepo.h"
#include "gitui.h"
#endif
#include "autosave.h"
#include "crashhandler.h"
#include <QTimer>
#include <QGuiApplication>
#include <QStyleHints>
#include <QStandardPaths>
#include <QActionGroup>
#include "apptheme.h"
#include "statusbar.h"
#include <algorithm>
#include <QStyledItemDelegate>
#include <QStyle>
#include <QTabBar>
#include "schematic.h"
#include "mouseactions.h"
#include "messagedock.h"
#include "settings.h"
#include "wire.h"
#include "module.h"
#include "projectView.h"
#include "components/component.h"
#include "components/vacomponent.h"
#include "components/vhdlfile.h"
#include "components/verilogfile.h"
#include "components/subcircuit.h"
#include "components/libcomp.h"
#include "dialogs/pinorderdialog.h"
#include "dialogs/savedialog.h"
#include "dialogs/newprojdialog.h"
#include "dialogs/settingsdialog.h"
#include "dialogs/digisettingsdialog.h"
#include "dialogs/vasettingsdialog.h"
#include "dialogs/qucssettingsdialog.h"
#include "dialogs/searchdialog.h"
#include "dialogs/sweepdialog.h"
#include "dialogs/labeldialog.h"
#include "dialogs/matchdialog.h"
#include "dialogs/simmessage.h"
#include "dialogs/exportdialog.h"
#include "dialogs/displaydialog.h"
#include "extsimkernels/simulationrun.h"
#include "simulationconsole.h"
#include "simulationruns.h"
#include "processconsole.h"
#include "claudecodepanel.h"
#include "claudecodetabs.h"
#include "claudegitbar.h"
#include "qucsshortcutmanager.h"
#include "settingsio.h"
#include "filebrowser.h"
#include "qucscontrol.h"
#include "dialogs/tuner.h"
#include "markdowndoc.h"
#include "xmldoc.h"
#include "xmlmodel.h"
#include "pythondoc.h"
#include "pythonrun.h"
#include "sheetdoc.h"
#include "octave_window.h"
#include "printerwriter.h"
#include "imagewriter.h"
#include "graphicsexport.h"
#include "qucslib_common.h"
#include "misc.h"
#include "gpurendering.h"
#include "extsimkernels/verilogawriter.h"
#include "extsimkernels/CdlNetlistWriter.h"
#include "extsimkernels/simsettingsdialog.h"
#include "symbolwidget.h"
#include "diagram.h"
#include "extsimkernels/CdlSettingsDialog.h"
#include "qucs_assert.h"
#include "prbssource.h"

namespace {


// The editing keys in text one reads (misc::isReadOnlyText): the Claude
// Code dock's conversation, a log, a preview, a label. Qt claims them
// before the window's shortcuts for editable text alone, so there Cmd+C
// was Edit > Copy - the document's selection copied, not the text chosen
// (right-click > Copy alone worked) -, and Cut, Paste, Delete and Backspace
// cut, pasted or deleted in the document, out of sight. Claimed for the
// text: Copy and Select All are its own (Qt's text control does them in
// read-only text too), the others nothing.
class ReadOnlyTextKeys : public QObject
{
public:
  explicit ReadOnlyTextKeys(QObject *parent) : QObject(parent) { qApp->installEventFilter(this); }
  ~ReadOnlyTextKeys() override { qApp->removeEventFilter(this); }

  bool eventFilter(QObject *watched, QEvent *event) override
  {
    if (event->type() != QEvent::ShortcutOverride || !watched->isWidgetType()) return false;
    if (!misc::isReadOnlyText(static_cast<QWidget *>(watched))) return false;
    auto *key = static_cast<QKeyEvent *>(event);
    const bool plain = (key->modifiers() & ~Qt::KeypadModifier) == Qt::NoModifier;
    if (key->matches(QKeySequence::Copy) || key->matches(QKeySequence::SelectAll) || key->matches(QKeySequence::Cut)
        || key->matches(QKeySequence::Paste) || key->matches(QKeySequence::Delete)
        || (plain && (key->key() == Qt::Key_Backspace || key->key() == Qt::Key_Delete)))
      key->accept();
    return false;
  }
};

} // namespace

QucsApp::QucsApp(bool netlist2Console) :
  a_netlist2Console(netlist2Console)
{
  windowTitle = misc::getWindowTitle();
  setWindowTitle(windowTitle);

  QucsSettings.hasDarkTheme = misc::isDarkTheme();
  // An eye diagram folds a trace at the Tbit of the PRBS source it comes
  // from (looked for among the open documents).
  qucs_s::prbs::installForEyeDiagrams();
  new ReadOnlyTextKeys(this);
  // The window made for the viewers on the GPU (Settings… > Viewers) before
  // it is shown: else made again as the first of them opens, a flash.
  qucs_s::gpu::readyWindow(this);

  // Instantiate settings singleton and restore window geometry (unless
  // Application Settings > Workspace says the window starts afresh).
  const auto geometry = QucsSettings.RestoreWindowGeometry ? _settings::Get().item<QByteArray>("MainWindowGeometry") : QByteArray();

  if (!geometry.isEmpty()) {
    qDebug() << "Saved geometry is: " << geometry;
    restoreGeometry(geometry);
  }
  // Set a default size and position if geometry does not yet exist.
  else {
    QSize size = QGuiApplication::primaryScreen()->size();
    int w = size.width();
    int h = size.height();
    setGeometry (w * 0.25, h * 0.25, w * 0.5, h * 0.5);
  }

  QucsFileFilter =
    tr("Schematic") + " (*.sch);;" +
    tr("Symbol only") + " (*.sym);;" +
    tr("Data Display") + " (*.dpl);;" +
    tr("Qucs Documents") + " (*.sch *.dpl);;" +
    tr("VHDL Sources") + " (*.vhdl *.vhd);;" +
    tr("Verilog Sources") + " (*.v);;" +
    tr("Verilog-A Sources") + " (*.va);;" +
    tr("Octave Scripts") + " (*.m *.oct);;" +
    tr("Spice Files") + QStringLiteral(" (") + QucsSettings.spiceExtensions.join(" ") + QStringLiteral(");;") +
#ifdef QUCS_HAVE_QTPDF
    tr("PDF Documents") + " (*.pdf);;" +
#endif
    tr("Layouts") + " (*.gds *.gds2 *.gdsii *.gds.gz *.oas *.oasis);;" +
    tr("Images") + " (*." + qucs_s::image::suffixes().join(" *.") + ");;" +
    tr("Presentations") + " (*.pptx *.pptm *.ppsx *.ppsm *.potx *.potm);;" +
    tr("Word Documents") + " (*.docx *.docm *.dotx *.dotm);;" +
    tr("Any File")+" (*)";

  //updateSchNameHash();
  //updateSpiceNameHash();

  MouseMoveAction = nullptr;
  MousePressAction = nullptr;
  MouseReleaseAction = nullptr;
  MouseDoubleClickAction = nullptr;

  initView();
  initActions();
  initMenuBar();
  initGitMenu();
  initMultiphysics();
  initRf25();
  initMultiphysics3D();
  fillSimulatorsComboBox();
  initToolBar();
  initStatusBar();
  viewBrowseDock->setChecked(true);
  slotViewOctaveDock(false);
  slotUpdateRecentFiles();
  slotUpdateRecentProjects();
  initCursorMenu();
  setDefaultShortcut();
  //Module::registerModules ();

  // instance of small text search dialog
  SearchDia = new SearchDialog(this);
  TuningMode = false;

  // creates a document called "untitled"
  Schematic *d = new Schematic(this, "");
  int i = addDocumentTab(d);
  DocumentTab->setCurrentIndex(i);

  select->setChecked(true);  // switch on the 'select' action
  switchSchematicDoc(true);  // "untitled" document is schematic
  QDir homeDir       = QDir::homePath();
  lastExportFilename = homeDir.absoluteFilePath("export.png");

  // The documents named on the command line are opened by main(), with
  // openFromSystem(), once the window is up.

  QDir QucsBinDir(QucsSettings.BinDir);
  if (QucsSettings.firstRun) { // try to find Ngspice
      QString ngspice_exe_name = "ngspice";
#ifdef Q_OS_WIN
      ngspice_exe_name+="_con";
#endif
      /* search own path */
#ifdef Q_OS_MACOS
      QString ngspice_exe1 = QStandardPaths::findExecutable(ngspice_exe_name,{"/opt/homebrew/bin"});
#else
      QString ngspice_exe1 = QStandardPaths::findExecutable(ngspice_exe_name,{QucsBinDir.absolutePath()});
#endif

      /* search system path */
      QString ngspice_exe2 = QStandardPaths::findExecutable(ngspice_exe_name);

      /* search own path */
      QString qucsator_exe1 = QStandardPaths::findExecutable("qucsator_rf",{QucsBinDir.absolutePath()});
      /* search system path */
      QString qucsator_exe2 = QStandardPaths::findExecutable("qucsator_rf");

      QString ngspice_exe;
      bool ngspice_found = false;
      if(!ngspice_exe1.isEmpty()){
          ngspice_found = true;
          ngspice_exe = ngspice_exe1;
      }else if(!ngspice_exe2.isEmpty()){
          ngspice_found = true;
          ngspice_exe = ngspice_exe2;
      }

      QString qucsator_exe;
      bool qucsator_found = false;
      if(!qucsator_exe1.isEmpty()){
          qucsator_found = true;
          qucsator_exe = qucsator_exe1;
      }else if(!qucsator_exe2.isEmpty()){
          qucsator_found = true;
          qucsator_exe = qucsator_exe2;
      }

      QString info_string;
      if (ngspice_found) {
          QucsSettings.DefaultSimulator  = spicecompat::simNgspice;
          QucsSettings.NgspiceExecutable = ngspice_exe;
          info_string += tr("Ngspice found at: ") + ngspice_exe + "\n";
      }

      if(qucsator_found){
          QucsSettings.Qucsator = qucsator_exe;
          info_string += tr("QucsatorRF found at: ") + qucsator_exe + "\n";
      }

      info_string += tr("\nYou can specify another location later"
                        " using Simulation->Simulators Setings\n");
      if (!ngspice_found && qucsator_found) {
          QucsSettings.DefaultSimulator = spicecompat::simQucsator;
          info_string += tr("\nNOTE: Only QucsatorRF found. This simulator is not"
                            " recommended for general purpose schematics. "
                            " Please install Ngspice.");
      }
      if (ngspice_found || qucsator_found) {
          QMessageBox::information(nullptr,tr("Set simulator"), info_string);
          fillSimulatorsComboBox();
      } else {
#ifdef Q_OS_WIN
          QucsSettings.NgspiceExecutable = "ngspice_con.exe";
          QucsSettings.Qucsator = "qucsator_rf.exe";
#else
          QucsSettings.NgspiceExecutable = "ngspice";
          QucsSettings.Qucsator = "qucsator_rf";
#endif
          QMessageBox::information(this,tr("Qucs"),tr("No simulators found automatically. Please specify simulators"
                                                      " in the next dialog window."));
          slotSimSettings();
      }
      QucsSettings.firstRun = false;
  } else {
      if (!QucsSettings.Qucsator.contains("qucsator_rf")) {
          QucsSettings.Qucsator = QStandardPaths::findExecutable("qucsator_rf",{QucsBinDir.absolutePath()});

          if(!QucsSettings.Qucsator.isEmpty()){
            QMessageBox::information(this, "Qucs",
                    tr("QucsatorRF found at: ") + QucsSettings.Qucsator + "\n");
          }
      }
  }

//  fillLibrariesTreeView();

  // Periodic autosave of modified documents (0 disables).
  const int autosaveSeconds = _settings::Get().item<int>("AutosaveInterval");
  if (autosaveSeconds > 0) {
    autosaveTimer = new QTimer(this);
    autosaveTimer->setInterval(autosaveSeconds * 1000);
    connect(autosaveTimer, SIGNAL(timeout()), this, SLOT(slotAutosave()));
    autosaveTimer->start();
  }
}

int QucsApp::autosaveAll(bool emergency)
{
  int written = 0;
  // The index names an untitled document's autosave copy: its position
  // over all panes, as removeUntitled() is given too.
  const QList<QucsDoc *> docs = allDocuments();
  for (int i = 0; i < docs.size(); ++i) {
    QucsDoc *doc = docs.at(i);
    if (doc == nullptr || !doc->getDocChanged())
      continue;
    if (!qucs_s::autosave::write(doc, i).isEmpty())
      ++written;
  }
  if (!emergency && written > 0) {
    statusBar()->showMessage(tr("Autosaved %n document(s).", "", written), 3000);
    if (a_status != nullptr)
      a_status->scheduleRefresh();
  }
  return written;
}

void QucsApp::slotAutosave()
{
  autosaveAll(false);
  saveWorkspace();   // (a crash then loses little of it)
}

bool QucsApp::recoverPreviousSession(bool crashedLastTime)
{
  const QList<qucs_s::autosave::Entry> entries = qucs_s::autosave::pending();
  if (entries.isEmpty() && !crashedLastTime)
    return false;

  QString text;
  if (crashedLastTime) {
    text += tr("Qucs-S did not exit cleanly the last time it ran.");
    const QString report = qucs_s::crash::latestReport();
    if (!report.isEmpty())
      text += "\n" + tr("A crash report was written to:\n%1").arg(report);
    text += "\n\n";
  }
  if (entries.isEmpty()) {
    QMessageBox::information(this, tr("Previous session"), text.trimmed());
    return false;
  }

  text += tr("Unsaved changes were found for the following documents:") + "\n";
  for (const auto &e : entries)
    text += "  \u2022 " + (e.untitled ? tr("untitled") : QDir::toNativeSeparators(e.original))
          + "   (" + e.when.toString(Qt::ISODate).replace('T', ' ') + ")\n";
  text += "\n" + tr("Do you want to restore them? \"No\" discards the autosaved copies.");

  const auto answer = QMessageBox::question(this, tr("Recover documents"), text,
                                            QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);
  if (answer == QMessageBox::Yes)
    restoreAutosaved(entries);
  qucs_s::autosave::clear();
  return answer == QMessageBox::Yes;
}

void QucsApp::restoreAutosaved(const QList<qucs_s::autosave::Entry> &entries)
{
  for (const auto &e : entries) {
    // Open the copy like any file (without the dataset-name check: the copy
    // has a hash name), then give it back its real identity and mark it
    // modified. The user decides whether to save it.
    if (!gotoPage(e.path, false, false))
      continue;
    QucsDoc *doc = getDoc();
    if (doc == nullptr)
      continue;
    const int index = DocumentTab->currentIndex();
    if (e.untitled) {
      doc->setName(QString());
    } else {
      doc->setName(e.original);
      if (auto *sch = qobject_cast<Schematic *>(DocumentTab->widget(index)))
        sch->setFileInfo(e.original);
    }
    titleDocumentTab(DocumentTab->widget(index));
    doc->setDocChanged(true);
    setDocumentTabChanged(index, true);
  }
}

QucsApp::~QucsApp()
{
  // The focus moves about as the widgets go; not our concern any more
  // (and the slot must not run on a half-destroyed window).
  disconnect(qApp, &QApplication::focusChanged, this, nullptr);
  endRuns();   // (likewise the jobs' signals, as the widgets that tell of jobs go: qucs_runs.cpp)
  Module::unregisterModules ();
}


// #######################################################################
// ##########                                                   ##########
// ##########     Creates the working area (QTabWidget etc.)    ##########
// ##########                                                   ##########
// #######################################################################
namespace {

#ifdef __APPLE__
// The main window's own style sheet on macOS: its tool buttons without the
// padding the platform's style gives them. That sheet outweighs the
// application's, so the room for the arrow of a button with a menu beside
// it is kept here too. Under a platform theme it also gives such a button a
// frame of its own (transparent, shaded as the pointer is on it or it is
// pressed): without one, Qt lets the platform's style draw the button and
// lays the icon across the arrow's part as well.
QString windowStyleSheet()
{
  QString sheet = QStringLiteral("QToolButton { padding: 0px; }");
  if (!qucs_s::apptheme::designedInUse())
    sheet += QStringLiteral("QToolButton[popupMode=\"1\"] { border: 1px solid transparent; border-radius: 5px; }"
                            "QToolButton[popupMode=\"1\"]:hover { background: palette(midlight); }"
                            "QToolButton[popupMode=\"1\"]:pressed { background: palette(mid); }");
  return sheet + qucs_s::apptheme::menuButtonRules(QStringLiteral("QToolButton"));
}
#endif

// The component list's icons are drawn for white paper: on a dark list
// they are inked (ink::inked()), dark blue turned light blue.
class InkedIconDelegate : public QStyledItemDelegate
{
public:
  using QStyledItemDelegate::QStyledItemDelegate;

protected:
  void initStyleOption(QStyleOptionViewItem *option, const QModelIndex &index) const override
  {
    QStyledItemDelegate::initStyleOption(option, index);
    const QColor paper = option->palette.color(QPalette::Base);
    if (option->icon.isNull() || !qucs_s::ink::isDark(paper)) return;
    const QWidget *view = option->widget;
    const qreal ratio = view != nullptr ? view->devicePixelRatio() : 1.0;
    option->icon = qucs_s::ink::inked(option->icon, option->decorationSize, ratio, paper);
  }
};

// The component list in the theme's colours: the list on the base colour,
// hovered and selected items tinted with the highlight.
void styleComponentList(QListWidget *list)
{
  const QPalette p = QApplication::palette();
  const QColor base = p.color(QPalette::Base), text = p.color(QPalette::Text);
  const QColor accent = p.color(QPalette::Highlight);
  auto css = [](const QColor &c) { return c.name(QColor::HexRgb); };
  const QString sheet = QStringLiteral(R"(
      QListWidget { background: %1; color: %2; outline: none; padding: 0px; margin: 0px; border: none; }
      QListWidget::item { margin: 0px 3px; border: none; border-radius: 4px; outline: none; background-color: transparent; }
      QListWidget::item:hover { background-color: %3; }
      QListWidget::item:selected { background-color: %4; color: %2; border: none; margin: 0px; }
      QListWidget::item:selected:!focus { background-color: %5; color: %2; }
      QListWidget::item:selected:hover { border: 1px solid %6; }
      QListWidget::item:focus { outline: none; }
  )")
      .arg(css(base), css(text), css(qucs_s::apptheme::mix(base, accent, 0.14)),
           css(qucs_s::apptheme::mix(base, accent, 0.28)), css(qucs_s::apptheme::mix(base, text, 0.12)),
           css(qucs_s::apptheme::mix(base, accent, 0.7)));
  QPalette listPalette = list->palette();
  listPalette.setColor(QPalette::Base, base);
  list->setPalette(listPalette);
  list->setStyleSheet(sheet);
}

} // namespace

void QucsApp::applyTheme(int theme)
{
  theme = qucs_s::apptheme::bounded(theme);
  QucsSettings.Theme = theme;
  qucs_s::apptheme::apply(theme);
  _settings::Get().setItem<int>("Theme", theme);
  applyLook();
}

void QucsApp::applyLook()
{
  QucsSettings.hasDarkTheme = misc::isDarkTheme();
#ifdef __APPLE__
  if (const QString sheet = windowStyleSheet(); sheet != styleSheet()) setStyleSheet(sheet);
#endif
  if (CompComps != nullptr) {
    styleComponentList(CompComps);
    CompComps->viewport()->update();
  }
  applyPaper();
  for (QucsDoc *doc : allDocuments())
    if (auto *text = qobject_cast<TextDoc *>(documentWidget(doc))) text->applyDocumentColors();
  for (ContextMenuTabWidget *pane : panes()) placeTabButtons(pane);
  if (themeActions != nullptr)
    for (QAction *a : themeActions->actions())
      a->setChecked(a->data().toInt() == QucsSettings.Theme);
  if (a_status != nullptr)
    a_status->themeChanged();
}

/**
 * @brief QucsApp::initView Setup the layour of all widgets
 */
std::pair<quint64, QString> QucsApp::drawingsOf(const QString &file, quint64 known) const
{
  for (QucsDoc *doc : allDocuments()) {
    if (doc->getDocName() != file) continue;
    // (Read with their points: a stroke of a few has them in its
    //  sentence. And whether the pen is still taken up: a drag in the tab
    //  draws then, rather than pans.)
    const auto penSaid = [](QString told, const qucs_s::markup::PenButton *pen, const char *tool) {
      if (!told.isEmpty() && pen != nullptr && pen->isChecked())
        told += QStringLiteral("\n(The pen is still taken up in its tab: a drag there draws rather than pans; %1's pen: false puts it down.)")
                    .arg(QLatin1String(tool));
      return told;
    };
    if (auto *layout = qobject_cast<LayoutDoc *>(documentWidget(doc))) {
      const quint64 revision = layout->view()->drawing().revision();
      return {revision, revision == known ? QString()
                                          : penSaid(qucs_s::markup::sentencesOf(layout->view()->readDrawing(true), false), layout->penButton(), "show_layout")};
    }
    // An RF 2.5D model's layout, drawn on as a layout's tab is.
    if (auto *model = dynamic_cast<RF25Doc *>(doc)) {
      const quint64 revision = model->view()->drawing().revision();
      return {revision, revision == known ? QString()
                                          : penSaid(qucs_s::markup::sentencesOf(model->view()->readDrawing(true), false), model->penButton(), "show_layout")};
    }
    if (auto *page = dynamic_cast<Schematic *>(doc)) {
      const quint64 revision = page->penDrawing().revision();
      return {revision, revision == known ? QString()
                                          : penSaid(qucs_s::datadisplay::sentencesOf(qucs_s::datadisplay::readDrawing(page, true)),
                                                    page->pageBar() != nullptr ? page->pageBar()->penButton() : nullptr, "show_schematic")};
    }
    // A 2D multiphysics model's Graphics view, read against its geometry
    // and the color map shown.
    if (auto *fem = dynamic_cast<MultiphysicsDoc *>(doc)) {
      const quint64 revision = fem->view()->drawing().revision();
      return {revision, revision == known ? QString() : penSaid(fem->drawingSentences(), fem->penButton(), "fem_plot")};
    }
    // A 3D multiphysics model's view: its strokes read where they lay on
    // its faces.
    if (auto *fem3 = dynamic_cast<Multiphysics3DDoc *>(doc)) {
      const quint64 revision = fem3->view()->drawing().revision();
      return {revision, revision == known ? QString() : penSaid(fem3->drawingSentences(), fem3->penButton(), "fem_plot")};
    }
    if (auto *deck = dynamic_cast<PptxDoc *>(doc)) {
      const quint64 revision = deck->view()->drawing().revision();
      return {revision, revision == known ? QString() : penSaid(qucs_s::markup::sentencesOf(deck->readDrawing(true), true), deck->penButton(), "show_pptx")};
    }
    // A Word document's pages, read against their words.
    if (auto *word = dynamic_cast<DocxDoc *>(doc)) {
      const quint64 revision = word->view()->drawing().revision();
      return {revision, revision == known ? QString() : penSaid(word->drawingSentences(), word->penButton(), "show_docx")};
    }
    // A picture's strokes: their gestures, boxes and points in its pixels -
    // nothing is known of what is under them.
    if (auto *picture = qobject_cast<ImageDoc *>(documentWidget(doc))) {
      const quint64 revision = picture->view()->drawing().revision();
      return {revision, revision == known ? QString() : penSaid(picture->drawingSentences(), picture->penButton(), "show_picture")};
    }
#ifdef QUCS_HAVE_QTPDF
    // A PDF's pages, read against their words. (No tool takes its pen up or
    // down, or reads it apart: the prompt's note is what Claude has.)
    if (auto *pdf = dynamic_cast<PdfDoc *>(doc)) {
      const quint64 revision = pdf->view()->drawing().revision();
      return {revision, revision == known ? QString() : pdf->drawingSentences()};
    }
#endif
  }
  return {0, QString()};
}

void QucsApp::initView()
{
  // set application icon
  // APPLE sets the QApplication icon with Info.plist
#ifndef __APPLE__
  setWindowIcon (QPixmap(QStringLiteral(":/bitmaps/hicolor/scalable/apps/qucs.svg")));
#else
  // setUnifiedTitleAndToolBarOnMac(true);
  setStyleSheet(windowStyleSheet());
#endif

  // The documents' panes (qucs_panes.cpp): one to begin with, DocumentTab.
  initPaneArea();

  dock = new QDockWidget(tr("Main Dock"),this);
  // (Each dock by a name: the window's state - its docks, where, how big
  // - is kept by it, workspacesession.h.)
  dock->setObjectName(QStringLiteral("MainDock"));
  TabView = new QTabWidget(dock);
  TabView->setTabPosition(QTabWidget::West);
#if __APPLE__
  TabView->setDocumentMode(true);
#endif

  connect(dock, SIGNAL(visibilityChanged(bool)), SLOT(slotToggleDock(bool)));

  view = new MouseActions(this);

  editText = new QLineEdit(this);  // for editing component properties
  editText->setFrame(false);
  editText->setHidden(true);

  // The inline editor's colours: those of the paper it is shown on.
  {
    const QColor paper = misc::paperColor();
    QPalette p = palette();
    p.setColor(backgroundRole(), paper);
    p.setColor(foregroundRole(), qucs_s::ink::isDark(paper) ? QColor(235, 235, 235) : QColor(Qt::black));
    editText->setPalette(p);
  }
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
  // The system turning dark or light: a paper that follows the theme
  // follows it (once the application's palette has changed).
  connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged, this, [this] {
    QTimer::singleShot(0, this, [this] { applyLook(); });
  });
#endif

  connect(editText, SIGNAL(returnPressed()), SLOT(slotApplyCompText()));
  connect(editText, SIGNAL(textChanged(const QString&)),
          SLOT(slotResizePropEdit(const QString&)));
  connect(editText, SIGNAL(editingFinished()), SLOT(slotHideEdit()));

  // ----------------------------------------------------------
  // "Workspaces" Tab of the left QTabWidget: the workspaces opened before,
  // the one open now marked as the Projects panel marks the open project.
  initWorkspacesPanel();

  // ----------------------------------------------------------
  // "Project Tab" of the left QTabWidget
  QWidget *ProjGroup = new QWidget();
  QVBoxLayout *ProjGroupLayout = new QVBoxLayout();
  QWidget *ProjButts = new QWidget();
  QPushButton *ProjNew = new QPushButton(tr("New"));
  connect(ProjNew, SIGNAL(clicked()), SLOT(slotButtonProjNew()));
  QPushButton *ProjOpen = new QPushButton(tr("Open"));
  connect(ProjOpen, SIGNAL(clicked()), SLOT(slotButtonProjOpen()));
  QPushButton *ProjDel = new QPushButton(tr("Delete"));
  connect(ProjDel, SIGNAL(clicked()), SLOT(slotButtonProjDel()));

  QHBoxLayout *ProjButtsLayout = new QHBoxLayout();
  ProjButtsLayout->addWidget(ProjNew);
  ProjButtsLayout->addWidget(ProjOpen);
  ProjButtsLayout->addWidget(ProjDel);
  ProjButts->setLayout(ProjButtsLayout);

#if __APPLE__
  ProjGroupLayout->setContentsMargins(0, 0, 0, 0);
  ProjGroupLayout->setSpacing(0);
  ProjButtsLayout->setContentsMargins(5, 0, 5, 0);
  ProjButtsLayout->setSpacing(5);
#endif

  ProjGroupLayout->addWidget(ProjButts);

  // A filter by name, as the File Browser's and the Content panel's.
  QLineEdit *projectsFilter = qucs_s::files::nameFilterEdit(ProjGroup);
  projectsFilter->setObjectName(QStringLiteral("projectsFilter"));
  QHBoxLayout *projectsFilterRow = new QHBoxLayout;
  projectsFilterRow->setContentsMargins(4, 4, 4, 3);
  projectsFilterRow->addWidget(projectsFilter);
  ProjGroupLayout->addLayout(projectsFilterRow);

  Projects = new QListView();
  Projects->setItemDelegate(new ProjectStateDelegate(Projects));   // the open project's dot

  ProjGroupLayout->addWidget(Projects);
  ProjGroup->setLayout(ProjGroupLayout);
  connect(projectsFilter, &QLineEdit::textChanged, this, [this](const QString &text) {
    const QString chosen = Projects->currentIndex().isValid()
                               ? a_homeDirModel->filePath(a_proxyModel->mapToSource(Projects->currentIndex()))
                               : QString();
    a_proxyModel->setNameFilter(text.trimmed());
    // A project the filter leaves out is no longer chosen: the view would
    // choose the row beside it, and Open and Delete act on the one chosen.
    if (!chosen.isEmpty() && !a_proxyModel->mapFromSource(a_homeDirModel->index(chosen)).isValid()
        && Projects->selectionModel() != nullptr)
      Projects->selectionModel()->clear();   // (the current row too)
  });

  TabView->addTab(ProjGroup, tr("Projects"));
  a_sidePages.insert(int(SidePage::Projects), ProjGroup);
  TabView->setTabToolTip(TabView->indexOf(ProjGroup), tr("content of project directory"));

  connect(Projects, SIGNAL(doubleClicked(const QModelIndex &)),
          this, SLOT(slotListProjOpen(const QModelIndex &)));
  Projects->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(Projects, &QListView::customContextMenuRequested, this, &QucsApp::slotProjectsContextMenu);

  // ----------------------------------------------------------
  // "Content" Tab of the left QTabWidget: the project's files, under a
  // filter by name as the File Browser's.
  QWidget *ContentGroup = new QWidget();
  QVBoxLayout *ContentGroupLayout = new QVBoxLayout(ContentGroup);
  ContentGroupLayout->setContentsMargins(0, 4, 0, 0);
  ContentGroupLayout->setSpacing(3);
  QLineEdit *contentFilter = qucs_s::files::nameFilterEdit(ContentGroup);
  contentFilter->setObjectName(QStringLiteral("contentFilter"));
  QHBoxLayout *contentFilterRow = new QHBoxLayout;
  contentFilterRow->setContentsMargins(4, 0, 4, 0);
  contentFilterRow->addWidget(contentFilter);
  ContentGroupLayout->addLayout(contentFilterRow);

  Content = new ProjectView(this);
  Content->setContextMenuPolicy(Qt::CustomContextMenu);
  ContentGroupLayout->addWidget(Content);
  connect(contentFilter, &QLineEdit::textChanged, Content, &ProjectView::setFilterText);

  TabView->addTab(ContentGroup, tr("Content"));
  a_sidePages.insert(int(SidePage::Content), ContentGroup);
  TabView->setTabToolTip(TabView->indexOf(ContentGroup), tr("content of current project"));

  connect(Content, SIGNAL(clicked(const QModelIndex &)),
          SLOT(slotSelectSubcircuit(const QModelIndex &)));

  connect(Content, SIGNAL(doubleClicked(const QModelIndex &)),
          SLOT(slotOpenContent(const QModelIndex &)));

  // ----------------------------------------------------------
  // "Component" Tab of the left QTabWidget
  QWidget *CompGroup  = new QWidget();
  QVBoxLayout *CompGroupLayout = new QVBoxLayout();
  QHBoxLayout *CompSearchLayout = new QHBoxLayout();

  simulatorsCombobox = new QComboBox(this);
  simulatorsCombobox->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
  connect(simulatorsCombobox, SIGNAL(activated(int)), SLOT(slotChangeSimulator(int)));

  CompChoose = new QComboBox(this);
  CompComps = new QListWidget(this);
  CompComps->setViewMode(QListView::IconMode);
  CompComps->setGridSize(QSize(110,90));
  CompComps->setResizeMode(QListView::Adjust);
  CompComps->setIconSize(QSize(64,64));
  CompComps->setAcceptDrops(false);

  // Its colours are the theme's (applyLook()); on a dark list the icons,
  // drawn for white, are inked.
  CompComps->setItemDelegate(new InkedIconDelegate(CompComps));
  styleComponentList(CompComps);

  // Setup component search box and button.
  CompSearch = new QLineEdit(this);
  CompSearch->setPlaceholderText(tr("Search Components"));
  CompSearchClear = new QPushButton(tr("Clear"));
  CompSearchLayout->addWidget(CompSearch);
  CompSearchLayout->addWidget(CompSearchClear);

  // Setup the component chooser widgets.
  CompGroupLayout->setSpacing(5);
  CompGroupLayout->addLayout(CompSearchLayout);
  CompGroupLayout->addWidget(CompChoose);
  CompGroupLayout->addWidget(CompComps);
  CompGroup->setLayout(CompGroupLayout);

#if __APPLE__
  CompGroupLayout->setContentsMargins(0, 0, 0, 0);
  CompGroupLayout->setSpacing(0);
  CompSearchLayout->setContentsMargins(5, 0, 5, 0);
  CompSearchLayout->setSpacing(5);
#endif

  TabView->addTab(CompGroup,tr("Components"));
  a_sidePages.insert(int(SidePage::Components), CompGroup);
  TabView->setTabToolTip(TabView->indexOf(CompGroup), tr("components and diagrams"));

  connect(CompChoose, SIGNAL(activated(int)), SLOT(slotSetCompView(int)));
  connect(CompComps, SIGNAL(itemActivated(QListWidgetItem*)), SLOT(slotSelectComponent(QListWidgetItem*)));
  connect(CompComps, SIGNAL(itemPressed(QListWidgetItem*)), SLOT(slotSelectComponent(QListWidgetItem*)));
  connect(CompSearch, SIGNAL(textEdited(const QString &)), SLOT(slotSearchComponent(const QString &)));
  connect(CompSearchClear, SIGNAL(clicked()), SLOT(slotSearchClear()));

  // ----------------------------------------------------------
  // "Libraries" Tab of the left QTabWidget
  QWidget *LibGroup = new QWidget ();
  QVBoxLayout *LibGroupLayout = new QVBoxLayout ();

  LibCompSearch = new QLineEdit(this);
  LibCompSearch->setPlaceholderText(tr("Search Lib Components"));
  QPushButton *LibCompSearchClear = new QPushButton(tr("Clear"));
  connect(LibCompSearch, SIGNAL(textEdited(const QString &)), SLOT(slotSearchLibComponent(const QString &)));
  connect(LibCompSearchClear, SIGNAL(clicked()), SLOT(slotSearchLibClear()));

  QHBoxLayout *LibCompSearchLayout = new QHBoxLayout;
  LibCompSearchLayout->addWidget(LibCompSearch);
  LibCompSearchLayout->addWidget(LibCompSearchClear);
  LibGroupLayout->addLayout(LibCompSearchLayout);

#if __APPLE__
  LibGroupLayout->setContentsMargins(0, 0, 0, 0);
  LibGroupLayout->setSpacing(0);
  LibCompSearchLayout->setContentsMargins(5, 0, 5, 0);
  LibCompSearchLayout->setSpacing(5);
#endif

  libTreeWidget = new QTreeWidget (this);
  libTreeWidget->setColumnCount (1);
  QStringList headers;
  headers.clear ();
  headers << tr ("Libraries");
  libTreeWidget->setHeaderLabels (headers);

  LibGroupLayout->addWidget (libTreeWidget,6);

  btnShowModel = new QPushButton(tr("Show model"));
  connect(btnShowModel,SIGNAL(clicked(bool)),this,SLOT(slotShowModel()));
  LibGroupLayout->addWidget(btnShowModel);

  CompDescr = new QTextEdit;
  CompDescr->setReadOnly(true);
  LibGroupLayout->addWidget(CompDescr,2);

  Symbol = new SymbolWidget;
  Symbol->disableDragNDrop();
  LibGroupLayout->addWidget(Symbol);

  LibGroup->setLayout (LibGroupLayout);

  //fillLibrariesTreeView ();
  fillComboBox(true);
  slotSetCompView(0);

  TabView->addTab (LibGroup, tr("Libraries"));
  a_sidePages.insert(int(SidePage::Libraries), LibGroup);
  TabView->setTabToolTip (TabView->indexOf (LibGroup), tr ("system and user component libraries"));

  connect(libTreeWidget, SIGNAL(itemPressed (QTreeWidgetItem*, int)),
           SLOT(slotSelectLibComponent (QTreeWidgetItem*)));
  // (A library of the library search paths: its parts read when opened.)
  connect(libTreeWidget, &QTreeWidget::itemExpanded, this, [this](QTreeWidgetItem *item) { readLibraryParts(item); });

  // ----------------------------------------------------------
  // "File Browser" Tab of the left QTabWidget: the file system from the
  // workspace, in the view the user chooses; a file opens as it does from
  // the Content tab.
  fileBrowser = new FileBrowser;
  fileBrowser->setHomePath(QucsSettings.qucsWorkspaceDir.absolutePath());
  fileBrowser->setRecentFiles(QucsSettings.RecentDocs);
  fileBrowser->setDocumentProvider([this] {
    QucsDoc *doc = DocumentTab != nullptr && DocumentTab->count() > 0 ? getDoc() : nullptr;
    return doc != nullptr ? doc->getDocName() : QString();
  });
  TabView->addTab(fileBrowser, tr("File Browser"));
  a_sidePages.insert(int(SidePage::FileBrowser), fileBrowser);
  TabView->setTabToolTip(TabView->indexOf(fileBrowser), tr("files and folders, in the view you choose"));
  connect(fileBrowser, &FileBrowser::openRequested, this, [this](const QString &path) {
    editText->setHidden(true); // disable text edit of component property
    openFileFromProjectView(QFileInfo(path), QString());
  });
  connect(fileBrowser, &FileBrowser::newArchiveRequested, this, [this](const QString &folder) { newArchive(folder); });
  connect(fileBrowser, &FileBrowser::openAsProjectRequested, this, [this](const QString &folder) { openFolderAsProject(folder); });
  connect(fileBrowser, &FileBrowser::moved, this, &QucsApp::documentsMoved);
  fileBrowser->setOpenDocumentsProvider([this] {
    QList<FileBrowser::OpenDocument> open;
    for (QucsDoc *doc : allDocuments())
      if (!doc->getDocName().isEmpty()) open.append({doc->getDocName(), doc->getDocChanged()});
    return open;
  });
  connect(fileBrowser, &FileBrowser::trashed, this,
          [this](const QString &, const QStringList &documents) { documentsTrashed(documents); });

  // ----------------------------------------------------------
  // put the tab widget in the dock
  dock->setWidget(TabView);
  dock->setAllowedAreas(Qt::LeftDockWidgetArea);
  this->addDockWidget(Qt::LeftDockWidgetArea, dock);
  showSidePage(SidePage::Components);
  // The workspace this run started in belongs in the panel's history as
  // much as one switched to.
  refreshWorkspaces();

#if __APPLE__
  QWidgetList widgets = TabView->findChildren<QWidget*>();
  foreach(QWidget* widget, widgets) {
    widget->setAttribute(Qt::WA_MacShowFocusRect, false);
  }
#endif

  // ----------------------------------------------------------
  // Octave docking window
  octDock = new QDockWidget(tr("Octave Dock"));
  octDock->setObjectName(QStringLiteral("OctaveDock"));

  connect(octDock, SIGNAL(visibilityChanged(bool)), SLOT(slotToggleOctave(bool)));
  octave = new OctaveWindow(octDock);
  this->addDockWidget(Qt::BottomDockWidgetArea, octDock);
  this->setCorner(Qt::BottomLeftCorner  , Qt::LeftDockWidgetArea);

  // ............................................

  messageDock = new MessageDock(this);
  connect(messageDock, &MessageDock::locateRequested, this, &QucsApp::slotLocateProblem);
  connect(messageDock, &MessageDock::componentRequested, this, &QucsApp::slotShowOperatingPointComponent);
  simConsole = new SimulationConsole(this);
  connect(simConsole, &SimulationConsole::saveNetlistRequested, this, &QucsApp::slotSaveNetlist);

  // The Terminal and Python Shell docks: tabs next to the simulation
  // console, hidden until asked for; their programs start when the dock
  // is first shown.
  terminal = new ProcessConsole;
  terminal->setChangeDirectoryCommand(QStringLiteral("cd %1"), ProcessConsole::ShellQuoting);
  terminalDock = new QDockWidget(tr("Terminal"), this);
  terminalDock->setObjectName(QStringLiteral("TerminalDock"));
  terminalDock->setWidget(terminal);
  terminalDock->setAllowedAreas(Qt::BottomDockWidgetArea | Qt::TopDockWidgetArea);
  addDockWidget(Qt::BottomDockWidgetArea, terminalDock);
  tabifyDockWidget(simConsole->dock(), terminalDock);
  terminalDock->hide();

  pythonShell = new ProcessConsole;
  pythonShell->setChangeDirectoryCommand(QStringLiteral("import os; os.chdir(%1)"), ProcessConsole::PythonQuoting);
  pythonDock = new QDockWidget(tr("Python Shell"), this);
  pythonDock->setObjectName(QStringLiteral("PythonShellDock"));
  pythonDock->setWidget(pythonShell);
  pythonDock->setAllowedAreas(Qt::BottomDockWidgetArea | Qt::TopDockWidgetArea);
  addDockWidget(Qt::BottomDockWidgetArea, pythonDock);
  tabifyDockWidget(terminalDock, pythonDock);
  pythonDock->hide();
  updateConsolePrograms();
  initPythonConsole();   // a script's run (Run, F2), beside the shell

  // The Claude Code dock: on the right, hidden until asked for (the View
  // menu, the status bar); a conversation in each of its tabs. Claude
  // works in the workspace folder.
  claudeTabs = new ClaudeCodeTabs;
  claudeTabs->setDefaultDirectory(QucsSettings.qucsWorkspaceDir.absolutePath());
  claudeTabs->setDocumentProvider([this] {
    QucsDoc *doc = DocumentTab != nullptr && DocumentTab->count() > 0 ? getDoc() : nullptr;
    return doc != nullptr ? doc->getDocName() : QString();
  });
  // What the pen drew on a layout or a presentation, read for a prompt.
  claudeTabs->setDrawingsProvider([this](const QString &file, quint64 known) { return drawingsOf(file, known); });
  claudeDock = new QDockWidget(tr("Claude Code"), this);
  claudeDock->setObjectName(QStringLiteral("ClaudeCodeDock"));
  claudeDock->setWidget(claudeTabs);
  addDockWidget(Qt::RightDockWidgetArea, claudeDock);
  // It goes down to the status bar: the docks at the bottom (messages,
  // simulation, terminal) end where it begins, as they do at the left.
  setCorner(Qt::BottomRightCorner, Qt::RightDockWidgetArea);
  claudeDock->hide();
  // Claude drives this window with its tools (qucscontrol.h).
  // The schematics a conversation can be pinned to: the open ones with a file.
  claudeTabs->setSchematicsProvider([this] {
    QStringList files;
    for (QucsDoc *doc : allDocuments())
      if (schematicIn(documentWidget(doc)) != nullptr && !doc->getDocName().isEmpty()) files << doc->getDocName();
    return files;
  });
  // And any other document open with a file (text, a script, a data file):
  // ⋯ > Pin to a File, and the pin by the composer when it is in front.
  claudeTabs->setFilesProvider([this] {
    QStringList files;
    for (QucsDoc *doc : allDocuments())
      if (schematicIn(documentWidget(doc)) == nullptr && !doc->getDocName().isEmpty()) files << doc->getDocName();
    return files;
  });
  a_control = new QucsControl(this);
  connect(a_control, &QucsControl::simulationEnded, this, &QucsApp::lookAgainAfterJobs);
  claudeTabs->setToolHost(a_control);
  // The conversations open when Qucs-S last closed, each going on where it
  // was (unless ⋯ > Reopen Conversations at Start is off).
  // (Under qucs-s --mcp-server none: no window shows them - drawing them
  // held its client's first answers 0.6 s.)
  if (const QStringList args = QCoreApplication::arguments();
      args.contains(QStringLiteral("--mcp-server")) || args.contains(QStringLiteral("-mcp-server")))
    claudeTabs->setKeepsConversations(false);
  claudeTabs->restoreConversations();
  connect(claudeTabs, &ClaudeCodeTabs::filesChanged, this, &QucsApp::reloadChangedFiles);
  // The open documents' files, changed by another program: loaded again.
  a_docWatcher = new QFileSystemWatcher(this);
  a_changedTimer = new QTimer(this);
  a_changedTimer->setObjectName(QStringLiteral("changedOnDisk"));   // (the tests count its looks)
  a_changedTimer->setSingleShot(true);
  a_changedTimer->setInterval(400);   // (a file is often written in pieces)
  connect(a_changedTimer, &QTimer::timeout, this, &QucsApp::documentsChangedOnDisk);
  connect(a_docWatcher, &QFileSystemWatcher::fileChanged, this, [this](const QString &file) {
    a_changedOnDisk.insert(file);
    misc::restartUpTo(a_changedTimer, a_changedFirst, 1500);
  });
  auto *watchSync = new QTimer(this);   // documents opened, closed, saved under another name
  connect(watchSync, &QTimer::timeout, this, &QucsApp::watchDocuments);
  watchSync->start(1500);
  connect(claudeTabs, &ClaudeCodeTabs::openFileRequested, this, [this](const QString &file) { gotoPage(file); });

    // initial projects directory model
    a_homeDirModel = new QucsFileSystemModel(this);
    a_proxyModel = new QucsSortFilterProxyModel();
    //a_proxyModel->setDynamicSortFilter(true);
    // show all directories (project and non-project) - and a link that
    // leads nowhere (System), listed so that it can be unlinked (the proxy
    // leaves out the system's other files)
    a_homeDirModel->setFilter(QDir::NoDot | QDir::AllDirs | QDir::System);

    // ............................................
    QString path = QucsSettings.qucsWorkspaceDir.absolutePath();
    QDir ProjDir(path);
    // initial projects directory is the Qucs home directory
    QucsSettings.projsDir.setPath(path);

    // create home dir if not exist
    if(!ProjDir.exists()) {
        if(!ProjDir.mkdir(path)) {
            QMessageBox::warning(this, tr("Warning"),
                                 tr("Cannot create work directory !"));
            return;
        }
    }

  // ............................................
  readProjects(); // reads all projects and inserts them into the ListBox
}

namespace {

// A library of the library search paths whose parts are not read yet: its
// path without .lib.
const int kUnreadLibrary = Qt::UserRole + 1;

// A library's name as its first line says it (<Qucs Library 0.0.19
// "Name">), else its file's - a SPICE library's, as the parser names it.
QString libraryTitle(const QString& file)
{
    QFile f(file);
    if (f.open(QIODevice::ReadOnly)) {
        static const QRegularExpression header(QStringLiteral("<Qucs Library \\S+ \"([^\"]*)\">"));
        const QRegularExpressionMatch m = header.match(QString::fromUtf8(f.read(1024)));
        if (m.hasMatch() && !m.captured(1).trimmed().isEmpty()) return m.captured(1).trimmed();
    }
    return QFileInfo(file).baseName();
}

// The parts of a library under its item: each its name, the schematic
// that places it, its definition and its library.
void addLibraryParts(QTreeWidgetItem* library, const ComponentLibrary& parsed, const QString& libPath)
{
    for (const ComponentLibraryItem& part : parsed.components) {
        const QString placed = QStringLiteral("<Qucs Schematic " PACKAGE_VERSION ">\n<Components>\n  ") + part.modelString
                               + QStringLiteral("\n</Components>\n");
        new QTreeWidgetItem(library, QStringList{part.name, placed, part.definition, libPath});
    }
}

// A library that cannot be read: greyed, and why.
void markUnreadable(QTreeWidgetItem* library, const QString& file, const QString& why)
{
    library->setChildIndicatorPolicy(QTreeWidgetItem::DontShowIndicator);
    library->setForeground(0, QApplication::palette().color(QPalette::Disabled, QPalette::Text));
    library->setToolTip(0, QStringLiteral("%1\n%2").arg(QDir::toNativeSeparators(file), why));
}

} // namespace

// The .lib files of the folders the panel shows besides the installed
// ones - user_lib, the project's, the library search paths - each its
// name, size and time: what a refresh compares.
QString QucsApp::librarySignature() const
{
    QStringList folders{QucsSettings.qucsWorkspaceDir.filePath(QStringLiteral("user_lib"))};
    if (!ProjName.isEmpty()) folders << QucsSettings.QucsWorkDir.absolutePath();
    folders << QucsSettings.LibraryPaths;
    QStringList lines;
    for (const QString &folder : std::as_const(folders)) {
        lines << folder;
        for (const QFileInfo &f : QDir(folder).entryInfoList(QStringList("*.lib"), QDir::Files, QDir::Name))
            lines << QStringLiteral("%1|%2|%3").arg(f.fileName()).arg(f.size()).arg(f.lastModified().toMSecsSinceEpoch());
    }
    return lines.join(QLatin1Char('\n'));
}

// Put all available libraries into ComboBox.
void QucsApp::fillLibrariesTreeView ()
{
    QList<QTreeWidgetItem *> topitems;

    // What the user had open, and searched for: kept.
    QSet<QString> opened;
    for (int i = 0; i < libTreeWidget->topLevelItemCount(); ++i)
        if (libTreeWidget->topLevelItem(i)->isExpanded()) opened << libTreeWidget->topLevelItem(i)->text(1);

    libTreeWidget->clear();

    // make the system libraries section header
    QTreeWidgetItem* newitem = new QTreeWidgetItem((QTreeWidget*)0, QStringList("System Libraries"));
    newitem->setChildIndicatorPolicy (QTreeWidgetItem::DontShowIndicator);
    QFont sectionFont = newitem->font(0);
    sectionFont.setItalic (true);
    sectionFont.setBold (true);
    newitem->setFont (0, sectionFont);
//    newitem->setBackground
    topitems.append (newitem);

    populateLibTreeFromDir(QucsSettings.LibDir, topitems, true);

    // make the user libraries section header
    newitem = new QTreeWidgetItem((QTreeWidget*)0, QStringList("User Libraries"));
    newitem->setChildIndicatorPolicy (QTreeWidgetItem::DontShowIndicator);
    newitem->setFont (0, sectionFont);
    topitems.append (newitem);

    QString UserLibDirPath = QucsSettings.qucsWorkspaceDir.canonicalPath () + "/user_lib/";
    populateLibTreeFromDir(UserLibDirPath, topitems);

    // The library search paths (Settings > Locations): a section each,
    // named after its folder, its libraries' parts read when one is opened
    // or searched - a large folder does not slow the start. A folder shown
    // already (or listed twice) is not shown again.
    QStringList listed{QFileInfo(QucsSettings.LibDir).canonicalFilePath(), QFileInfo(UserLibDirPath).canonicalFilePath()};
    if (!ProjName.isEmpty()) listed << QucsSettings.QucsWorkDir.canonicalPath();
    QStringList names;
    for (const QString& path : std::as_const(QucsSettings.LibraryPaths)) {
        const QFileInfo folder(QDir::cleanPath(path));
        const QString canonical = folder.canonicalFilePath();
        if (!canonical.isEmpty() && listed.contains(canonical)) continue;
        if (!canonical.isEmpty()) listed << canonical;
        QString name = folder.fileName().isEmpty() ? QDir::toNativeSeparators(folder.filePath()) : folder.fileName();
        if (names.contains(name)) name += QStringLiteral(" (%1)").arg(QFileInfo(folder.absolutePath()).fileName());
        names << name;
        newitem = new QTreeWidgetItem((QTreeWidget*)0, QStringList(name));
        newitem->setChildIndicatorPolicy(QTreeWidgetItem::DontShowIndicator);
        newitem->setFont(0, sectionFont);
        newitem->setToolTip(0, QDir::toNativeSeparators(folder.absoluteFilePath()));
        topitems.append(newitem);
        if (!folder.isDir()) {
            newitem->setText(0, tr("%1 (not found)").arg(name));
            newitem->setForeground(0, QApplication::palette().color(QPalette::Disabled, QPalette::Text));
            continue;
        }
        const QDir dir(folder.absoluteFilePath());
        for (const QString& file : dir.entryList(QStringList("*.lib"), QDir::Files, QDir::Name)) {
            const QString filePath = dir.absoluteFilePath(file);
            QTreeWidgetItem* library = new QTreeWidgetItem((QTreeWidget*)0, QStringList{libraryTitle(filePath), filePath});
            library->setData(0, kUnreadLibrary, filePath.left(filePath.size() - 4));
            library->setChildIndicatorPolicy(QTreeWidgetItem::ShowIndicator);
            library->setToolTip(0, QDir::toNativeSeparators(filePath));
            topitems.append(library);
        }
    }

    // make the user libraries section header
    newitem = new QTreeWidgetItem((QTreeWidget*)0, QStringList("Project Libraries"));
    newitem->setChildIndicatorPolicy (QTreeWidgetItem::DontShowIndicator);
    newitem->setFont (0, sectionFont);
    topitems.append (newitem);
    if (!ProjName.isEmpty()) {
        populateLibTreeFromDir(QucsSettings.QucsWorkDir.absolutePath(), topitems, true);
    }

    libTreeWidget->insertTopLevelItems(0, topitems);
    for (QTreeWidgetItem *item : std::as_const(topitems))
        if (!item->text(1).isEmpty() && opened.contains(item->text(1))) item->setExpanded(true);
    if (LibCompSearch != nullptr && !LibCompSearch->text().isEmpty()) slotSearchLibComponent(LibCompSearch->text());

    // Watched from now: user_lib (the workspace, while there is none yet),
    // the project's folder, the library search paths.
    if (a_libraryWatcher == nullptr) {
        a_libraryWatcher = new QFileSystemWatcher(this);
        a_libraryRefresh = new QTimer(this);
        a_libraryRefresh->setSingleShot(true);
        a_libraryRefresh->setInterval(300);
        connect(a_libraryWatcher, &QFileSystemWatcher::directoryChanged, this, [this] { a_libraryRefresh->start(); });
        connect(a_libraryRefresh, &QTimer::timeout, this, [this] {
            if (librarySignature() != a_librarySignature) fillLibrariesTreeView();
        });
    }
    QStringList watch;
    const QString userLib = QucsSettings.qucsWorkspaceDir.filePath(QStringLiteral("user_lib"));
    watch << (QFileInfo(userLib).isDir() ? userLib : QucsSettings.qucsWorkspaceDir.absolutePath());
    if (!ProjName.isEmpty()) watch << QucsSettings.QucsWorkDir.absolutePath();
    watch << QucsSettings.LibraryPaths;
    watch.removeIf([](const QString &folder) { return !QFileInfo(folder).isDir(); });
    watch.removeDuplicates();
    if (!a_libraryWatcher->directories().isEmpty()) a_libraryWatcher->removePaths(a_libraryWatcher->directories());
    if (!watch.isEmpty()) a_libraryWatcher->addPaths(watch);
    a_librarySignature = librarySignature();
}


bool QucsApp::populateLibTreeFromDir(const QString &LibDirPath, QList<QTreeWidgetItem *> &topitems, bool relpath)
{
    QDir LibDir(LibDirPath);
    QStringList LibFiles = LibDir.entryList(QStringList("*.lib"), QDir::Files, QDir::Name);
    QStringList blacklist = getBlacklistedLibraries(QucsSettings.LibDir);
    for (const QString& ss: blacklist) { // exclude blacklisted files
        LibFiles.removeAll(ss);
    }
    // create top level library items, base on the library names
    for(auto it = LibFiles.begin(); it != LibFiles.end(); it++)
    {
        QString libPath(LibDir.absoluteFilePath(*it));
        libPath.chop(4); // remove extension

        ComponentLibrary parsedlibrary;

        // Its parts name it by its name when that finds it (a schematic moved
        // to another computer finds it in its search paths), else by its path.
        const bool byName = relpath || LibComp::referenceTo(libPath + QStringLiteral(".lib")) != libPath;
        int result = parseComponentLibrary (libPath , parsedlibrary, QUCS_COMP_LIB_FULL, byName);
        QStringList nameAndFileName;
        nameAndFileName.append (parsedlibrary.name.isEmpty() ? QFileInfo(*it).baseName() : parsedlibrary.name);
        nameAndFileName.append (LibDirPath + *it);

        QTreeWidgetItem* newlibitem = new QTreeWidgetItem((QTreeWidget*)nullptr, nameAndFileName);
        topitems.append (newlibitem);

        // One that cannot be read is marked, and the others listed (a box
        // for it stopped the listing at it).
        if (result == QUCS_COMP_LIB_IO_ERROR) {
            markUnreadable(newlibitem, getLibAbsPath(libPath), tr("It cannot be opened."));
            continue;
        }
        if (result == QUCS_COMP_LIB_CORRUPT) {
            markUnreadable(newlibitem, getLibAbsPath(libPath), tr("It is not a library Qucs-S reads."));
            continue;
        }
        // Made by a newer Qucs-S: listed, but its parts are not placed - why.
        if (const QString why = LibComp::newerVersionReason(libPath + QStringLiteral(".lib")); !why.isEmpty()) {
            markUnreadable(newlibitem, getLibAbsPath(libPath), why.left(1).toUpper() + why.mid(1) + QLatin1Char('.'));
            continue;
        }
        addLibraryParts(newlibitem, parsedlibrary, libPath);
    }
    return true;
}

bool QucsApp::readLibraryParts(QTreeWidgetItem *library)
{
    if (library == nullptr) return false;
    const QString libPath = library->data(0, kUnreadLibrary).toString();
    if (libPath.isEmpty()) return true;   // read already, or read with its section
    library->setData(0, kUnreadLibrary, QVariant());
    ComponentLibrary parsed;
    const QString file = libPath + QStringLiteral(".lib");
    // (By its name when that finds it: populateLibTreeFromDir().)
    const int result = parseComponentLibrary(libPath, parsed, QUCS_COMP_LIB_FULL, LibComp::referenceTo(file) != libPath);
    if (result != QUCS_COMP_LIB_OK) {
        markUnreadable(library, file, result == QUCS_COMP_LIB_IO_ERROR ? tr("It cannot be opened.") : tr("It is not a library Qucs-S reads."));
        return false;
    }
    if (const QString why = LibComp::newerVersionReason(file); !why.isEmpty()) {
        markUnreadable(library, file, why.left(1).toUpper() + why.mid(1) + QLatin1Char('.'));
        return false;
    }
    if (!parsed.name.isEmpty()) library->setText(0, parsed.name);
    addLibraryParts(library, parsed, libPath);
    if (parsed.components.isEmpty()) {
        library->setChildIndicatorPolicy(QTreeWidgetItem::DontShowIndicator);
        library->setToolTip(0, tr("%1\nIt has no parts.").arg(QDir::toNativeSeparators(file)));
    }
    return true;
}

// ---------------------------------------------------------------
// Returns a pointer to the QucsDoc object whose number is "No".
// If No < 0 then a pointer to the current document is returned.
Schematic *QucsApp::currentSchematic() const
{
  return qobject_cast<Schematic *>(DocumentTab->currentWidget());
}

QucsDoc* QucsApp::getDoc(int No)
{
  QWidget *w;
  if(No < 0)
    w = DocumentTab->currentWidget();
  else
    w = DocumentTab->widget(No);

  return docIn(w);
}

// ---------------------------------------------------------------
// Returns a pointer to the QucsDoc object whose file name is "Name".
QucsDoc * QucsApp::findDoc (QString File, int * Pos)
{
  File = QDir::toNativeSeparators (File);
  // Its name as given first; then the file itself, spelt otherwise - through
  // a symbolic link, in another case on a case-insensitive disk: one file
  // was opened as two documents, and the last saved wrote over the other.
  for (int pass = 0; pass < 2; ++pass)
    for (ContextMenuTabWidget *pane : panes())
      for (int i = 0; i < pane->count(); ++i) {
        QucsDoc *d = docIn(pane->widget(i));
        if (d == nullptr || (pass == 1 && (d->getDocName().isEmpty() || File.isEmpty()))) continue;
        if (pass == 0 ? QDir::toNativeSeparators (d->getDocName()) == File
                      : misc::isSameFile(d->getDocName(), File)) {
          if (Pos) *Pos = i;
          return d;
        }
      }
  return 0;
}

TextDoc *QucsApp::findTextDoc(const QString &fileName)
{
  return qobject_cast<TextDoc *>(documentWidget(findDoc(fileName)));
}

// ---------------------------------------------------------------
// Put the component groups into the ComboBox. It is possible to
// only put the paintings in it, because of "symbol painting mode".

// if setAll, add all categories to combobox
// if not, set just paintings (symbol painting mode)
// return stored index
int QucsApp::fillComboBox(bool setAll) {
    fillLibrariesTreeView(); // заполняем библиотеки
    //CompChoose->setMaxVisibleItems (13); // Increase this if you add items below.
    auto currentText = CompChoose->currentText();

    CompChoose->clear();
    CompSearch->clear(); // clear the search box, in case search was active...

    Module::unregisterModules();
    Module::registerModules();
    Module::registerDynamicComponents();
    int idx = 0;
    if (!setAll) {
        CompChoose->insertItem(CompChoose->count(), QObject::tr("paintings"));
    } else {
        QStringList cats = Category::getCategories();
        for (const QString &it: cats) {
            CompChoose->insertItem(CompChoose->count(), it);
        }
        idx = CompChoose->findText(currentText);
        //CompChoose->setCurrentIndex(idx == -1 ? 0 : idx);
    }
    return idx == -1 ? 0 : idx;
}

bool QucsApp::fillSimulatorsComboBox(bool tellWhenNone) {

    simulatorsCombobox->clear();
    //simulatorsCombobox->addItem(spicecompat::getDefaultSimulatorName(spicecompat::simNotSpecified), 0);

    if (misc::simulatorExists(QucsSettings.NgspiceExecutable)) {
        QucsSettings.NgspiceExecutable = misc::unwrapExePath(QucsSettings.NgspiceExecutable);
        simulatorsCombobox->addItem(spicecompat::getDefaultSimulatorName(spicecompat::simNgspice), 1);
    }
    if (misc::simulatorExists(QucsSettings.XyceExecutable)) {
        QucsSettings.XyceExecutable = misc::unwrapExePath(QucsSettings.XyceExecutable);
        simulatorsCombobox->addItem(spicecompat::getDefaultSimulatorName(spicecompat::simXyce), 2);
    }
    if (misc::simulatorExists(QucsSettings.SpiceOpusExecutable)) {
        QucsSettings.SpiceOpusExecutable = misc::unwrapExePath(QucsSettings.SpiceOpusExecutable);
        simulatorsCombobox->addItem(spicecompat::getDefaultSimulatorName(spicecompat::simSpiceOpus), 4);
    }
    if (misc::simulatorExists(QucsSettings.Qucsator)) {
        QucsSettings.Qucsator = misc::unwrapExePath(QucsSettings.Qucsator);
        simulatorsCombobox->addItem(spicecompat::getDefaultSimulatorName(spicecompat::simQucsator), 8);
    }

    bool anySimulatorsFound = simulatorsCombobox->count() > 0;

    if (anySimulatorsFound) {
        QString current = spicecompat::getDefaultSimulatorName(QucsSettings.DefaultSimulator);
        int idx = simulatorsCombobox->findText(current);
        idx = idx < 0 ? 0 : idx;
        simulatorsCombobox->setCurrentIndex(idx);
        QucsSettings.DefaultSimulator = simulatorsCombobox->itemData(idx).toInt();
        a_noSimulatorTold = false;
    } else {
        QucsSettings.DefaultSimulator = spicecompat::simNotSpecified;
        // Said once, until one is found again: every Apply of the settings
        // and every import said it again (an import of the settings on a
        // machine without a simulator waited on this box).
        if (tellWhenNone && !a_noSimulatorTold) {
            a_noSimulatorTold = true;
            QMessageBox::critical(this,tr("Error"),
                                  tr("No simulation backend found! Simulation not possible.\n"
                                     "This may happen by the following reasons:\n\n"
                                     "1. You are using portable version and have moved installation directory.\n"
                                     "2. The simulators were removed from system or the paths configured wrong.\n\n"
                                     "Please configure simulator paths in Simulation->Simulator settings menu.\n"));
        }
    }

    simulate->setEnabled(anySimulatorsFound);
    simulatorsCombobox->setEnabled(anySimulatorsFound);
    if (a_status != nullptr)
      a_status->scheduleRefresh();
    return anySimulatorsFound;
}


void QucsApp::slotChangeSimulator(int index) {
    int simu = spicecompat::simNotSpecified;
    int idx = simulatorsCombobox->itemData(index).toInt();
    switch (idx) {
        case 1:
            simu = spicecompat::simNgspice;
            break;
        case 2:
            simu = spicecompat::simXyce;
            break;
        case 4:
            simu = spicecompat::simSpiceOpus;
            break;
        case 8:
            simu = spicecompat::simQucsator;
            break;
        default:
            break;
    }

    if (QucsSettings.DefaultSimulator == simu) {
      return;
    }

    QucsSettings.DefaultSimulator = simu;
    saveApplSettings();

    int idx1 = fillComboBox(true);
    slotSetCompView(idx1);

    // Call update() to update subcircuit symbols in current Schematic document.
    // TextDoc has no viewport, it needs no update.
    if (Schematic *front = schematicIn(DocumentTab->currentWidget())) {
        front->viewport()->update();
    }
    a_status->scheduleRefresh();
}

// ----------------------------------------------------------
// Whenever the Component Library ComboBox is changed, this slot fills the
// Component IconView with the appropriate components.
void QucsApp::slotSetCompView (int index)
{
  //qDebug() << "QucsApp::slotSetCompView(" << index << ")";

  editText->setHidden (true); // disable text edit of component property

  QList<Module *> Comps;
  if (CompChoose->count () <= 0) return;

  // was in "search mode" ?
  if (CompChoose->itemText(0) == tr("Search results")) {
    if (index == 0) // user selected "Search results" item
      return;
    CompChoose->removeItem(0);
    CompSearch->clear(); // clear the search box
    --index; // adjust requested index since item 0 was removed
  }

  while (CompComps->count() > 0) {
    QListWidgetItem * item = CompComps->takeItem(0);
    if (item != nullptr) {
      delete item;
    }
  }
  CompComps->clear ();   // clear the IconView

  // make sure the right index is selected
  //  (might have been called by a cleared search and not by user action)
  CompChoose->setCurrentIndex(index);
  int compIdx;
  QString item = CompChoose->itemText (index);
  int catIdx = Category::getModulesNr(item);

  Comps = Category::getModules(item);
  QString Name;
  pInfoFunc Infos = nullptr;

  // if something was registered dynamically, get and draw icons into dock
  if (item == QObject::tr("verilog-a user devices")) {

    compIdx = 0;
    QMapIterator<QString, QString> i(Module::vaComponents);
    while (i.hasNext()) {
      i.next();

      // default icon initially matches the module name
      //Name = i.key();

      // Just need path to bitmap, do not create an object
      QString vaBitmap;
      Component * c = (Component *)
              vacomponent::info (Name, vaBitmap, false, i.value());
      if (c) delete c;

      // check if icon exists, fall back to default
      QString iconPath = QucsSettings.QucsWorkDir.filePath(vaBitmap+".png");

      QFile iconFile(iconPath);
      QPixmap vaIcon;

      if(iconFile.exists())
      {
        // load bitmap defined on the JSON symbol file
        vaIcon = QPixmap(iconPath);
      }
      else
      {
        QMessageBox::information(this, tr("Info"),
                     tr("Default icon not found:\n %1.png").arg(vaBitmap));
        // default icon
        vaIcon = QPixmap(":/bitmaps/editdelete.png");
      }
      QListWidgetItem *icon = new QListWidgetItem(vaIcon, Name);
      icon->setToolTip(Name);
      icon->setData(Qt::UserRole + 1, catIdx);
      icon->setData(Qt::UserRole + 2, compIdx);
      CompComps->addItem(icon);
      compIdx++;
    }
  } else {
    // static components
    char * File;
    // Populate list of component bitmaps
    compIdx = 0;
    QList<Module *>::const_iterator it;
    for (it = Comps.constBegin(); it != Comps.constEnd(); it++) {
      Infos = (*it)->info;
      if (Infos) {
        /// \todo warning: expression result unused, can we rewrite this?
        //(void) *((*it)->info) (Name, File, false);
        // The info function returns an Element: a Component, or a
        // Painting for the symbol-editing categories; Element's
        // destructor is virtual, so delete it as what it is.
        Element* c = Infos(Name, File, true);
        if (c) delete c;
        QString icon_path = misc::getIconPath(QString (File));
        QListWidgetItem *icon = new QListWidgetItem(Name);
        if (QFileInfo::exists(icon_path)) {
            icon->setIcon(QPixmap(icon_path));
        } else if ((*it)->icon != nullptr) {
            // A painting is registered without one; only components get
            // an icon painted for them.
            icon->setIcon(*(*it)->icon);
        }
        icon->setToolTip(Name);
        icon->setData(Qt::UserRole + 1, catIdx);
        icon->setData(Qt::UserRole + 2, compIdx);
        CompComps->addItem(icon);
      }
      compIdx++;
    }
  }
}

// ------------------------------------------------------------------
// When CompSearch is being edited, create a temp page show the
// search result
void QucsApp::slotSearchComponent(const QString &searchText)
{
  // qDebug() << "User search: " << searchText;
  CompComps->clear ();   // clear the IconView

  // not already in "search mode"
  if (CompChoose->itemText(0) != tr("Search results")) {
    ccCurIdx = CompChoose->currentIndex(); // remember current panel
    // insert "Search results" at the beginning, so that it is visible
    CompChoose->insertItem(-1, tr("Search results"));
    CompChoose->setCurrentIndex(0);
  }

  if (searchText.isEmpty()) {
    slotSetCompView(CompChoose->currentIndex());
  } else {
    CompChoose->setCurrentIndex(0); // make sure the "Search results" category is selected
    editText->setHidden (true); // disable text edit of component property

    //traverse all component and match searchText with name
    QString Name;
    char * File;
    QList<Module *> Comps;

    QStringList cats = Category::getCategories ();
    int catIdx = 0;
    for (const QString& it : cats) {
      // this will go also over the "verilog-a user devices" category, if present
      //   but since modules there have no 'info' function it won't handle them
      Comps = Category::getModules(it);
      QList<Module *>::const_iterator modit;
      int compIdx = 0;
      for (modit = Comps.constBegin(); modit != Comps.constEnd(); modit++) {
        if ((*modit)->info) {
          /// \todo warning: expression result unused, can we rewrite this?
          (void) *((*modit)->info) (Name, File, false);

          if((Name.indexOf(searchText, 0, Qt::CaseInsensitive)) != -1) {
            //match
            QString icon_path = misc::getIconPath(QString (File));
            QListWidgetItem *icon = new QListWidgetItem(Name);
            if (QFileInfo::exists(icon_path)) {
                icon->setIcon(QPixmap(icon_path));
            } else if ((*modit)->icon != nullptr) {
                icon->setIcon(*(*modit)->icon);
            }
            icon->setToolTip(it + ": " + Name);
            // add component category and module indexes to the icon
            icon->setData(Qt::UserRole + 1, catIdx);
            icon->setData(Qt::UserRole + 2, compIdx);
            CompComps->addItem(icon);
          }
        }
        compIdx++;
      }
      catIdx++;
    }
    // the "verilog-a user devices" is the last category, if present
    QMapIterator<QString, QString> i(Module::vaComponents);
    int compIdx = 0;
    while (i.hasNext()) {
      i.next();
      // Just need path to bitmap, do not create an object
      QString vaName, vaBitmap;
      vacomponent::info (vaName, vaBitmap, false, i.value());

      if((vaName.indexOf(searchText, 0, Qt::CaseInsensitive)) != -1) {
        //match

        // check if icon exists, fall back to default
        QString iconPath = QucsSettings.QucsWorkDir.filePath(vaBitmap+".png");

        QFile iconFile(iconPath);
        QPixmap vaIcon;

        if(iconFile.exists())
        {
          // load bitmap defined on the JSON symbol file
          vaIcon = QPixmap(iconPath);
        }
        else
        {
          // default icon
          vaIcon = QPixmap(":/bitmaps/editdelete.png");
        }

        // Add icon an name tag to dock
        QListWidgetItem *icon = new QListWidgetItem(vaIcon, vaName);
        icon->setToolTip(tr("verilog-a user devices") + ": " + vaName);
        // Verilog-A is the last category
        icon->setData(Qt::UserRole + 1, catIdx-1);
        icon->setData(Qt::UserRole + 2, compIdx);
        CompComps->addItem(icon);
      }
      compIdx++;
    }
  }
}

// ------------------------------------------------------------------
void QucsApp::slotSearchClear()
{
  // was in "search mode" ?
  if (CompChoose->itemText(0) == tr("Search results")) {
    CompChoose->removeItem(0); // remove the added "Search results" item
    CompSearch->clear();
    // go back to the panel selected before search started
    slotSetCompView(ccCurIdx);
    // the added "Search results" panel text will be removed by slotSetCompView()
  }
}

// ------------------------------------------------------------------
// Is called when the mouse is clicked within the Component QIconView.
void QucsApp::slotSelectComponent(QListWidgetItem *item)
{
  slotHideEdit(); // disable text edit of component property

  // delete previously selected elements
  if(view->selElem != nullptr)  delete view->selElem;
  view->selElem  = nullptr;   // no component/diagram/painting selected

  if(item == nullptr) {   // mouse button pressed not over an item ?
    CompComps->clearSelection();  // deselect component in ViewList
    return;
  }

  //if(view->drawn)
  //  ((Q3ScrollView*)DocumentTab->currentWidget())->viewport()->update();
  //view->drawn = false;

  // toggle last toolbar button off
  if(activeAction) {
    activeAction->blockSignals(true); // do not call toggle slot
    activeAction->setChecked(false);       // set last toolbar button off
    activeAction->blockSignals(false);
  }
  activeAction = nullptr;

  MouseMoveAction = &MouseActions::MMoveElement;
  MousePressAction = &MouseActions::MPressElement;
  a_status->scheduleRefresh();   // the hint: click to place it
  MouseReleaseAction = nullptr;
  MouseDoubleClickAction = nullptr;

  pInfoFunc Infos = nullptr;
  pInfoVAFunc InfosVA = nullptr;

  int i = CompComps->row(item);
  QList<Module *> Comps;

  // if symbol mode, only paintings are enabled.
  Comps = Category::getModules(CompChoose->currentText());

  QString name = CompComps->item(i)->text();
  QString CompName;
  QString CompFile_qstr;
  char *CompFile_cptr;

  qDebug() << "pressed CompComps id" << i << name;
  int catIdx =  CompComps->item(i)->data(Qt::UserRole + 1).toInt();
  int compIdx =  CompComps->item(i)->data(Qt::UserRole + 2).toInt();
  qDebug() << "slotSelectComponent()" << catIdx << compIdx;

  Category* cat = Category::Categories.at(catIdx);
  Module *mod = cat->Content.at(compIdx);
  qDebug() << "mod->info" << mod->info;
  qDebug() << "mod->infoVA" << mod->infoVA;
  Infos = mod->info;
  if (Infos) {
    // static component
    view->selElem = (*mod->info) (CompName, CompFile_cptr, true);
  } else {
    // Verilog-A component
    InfosVA = mod->infoVA;
    // get JSON file out of item name on widgetitem
    QString filename = Module::vaComponents[name];
    if (InfosVA) {
      view->selElem = (*InfosVA) (CompName, CompFile_qstr, true, filename);
    }
  }

  // in "search mode" ?
  if (CompChoose->itemText(0) == tr("Search results")) {
    if (Infos || InfosVA) {
      // change currently selected category, so the user will
      //   see where the component comes from
      CompChoose->setCurrentIndex(catIdx+1); // +1 due to the added "Search Results" item
      ccCurIdx = catIdx; // remember the category to select when exiting search
      //!! comment out the above two lines if you would like that the search
      //!!   returns back to the last selected category instead
    }
  }
}

// ####################################################################
// #####  Functions for the menu that appears when right-clicking #####
// #####  on a file in the "Content" ListView.                    #####
// ####################################################################

void QucsApp::initCursorMenu()
{
  ContentMenu = new QMenu(this);
#define APPEND_MENU(action, slot, text) \
  { \
  action = new QAction(tr(text), ContentMenu); \
  connect(action, SIGNAL(triggered()), SLOT(slot())); \
  ContentMenu->addAction(action); \
  }

  APPEND_MENU(ActionCMenuOpen, slotCMenuOpen, "Open")
  // A Verilog-A file: OpenVAF on it (on the .va files selected with it).
  APPEND_MENU(ActionCMenuCompileVerilogA, slotCMenuCompileVerilogA, "Compile")
  ActionCMenuCompileVerilogA->setStatusTip(tr("Compile the Verilog-A file with OpenVAF"));
  // A binary dataset (a large run's): written out as text.
  APPEND_MENU(ActionCMenuSaveAsText, slotCMenuSaveAsText, "Save as Text…")
  ActionCMenuSaveAsText->setStatusTip(tr("Writes the binary dataset out as text, a Qucs dataset other programs read"));
  APPEND_MENU(ActionCMenuCopy, slotCMenuCopy, "Duplicate")
  APPEND_MENU(ActionCMenuRename, slotCMenuRename, "Rename")
  APPEND_MENU(ActionCMenuDelete, slotCMenuDelete, "Delete")
  APPEND_MENU(ActionCMenuInsert, slotCMenuInsert, "Insert")

#undef APPEND_MENU

  // How files in subdirectories are shown: from the empty area of the
  // panel (below the rows).
  ContentViewMenu = new QMenu(tr("Toggle hierarchy search view"), this);
  ContentViewMenu->setStatusTip(tr("How files in subdirectories of the project are listed"));
  auto *viewModes = new QActionGroup(this);
  viewModes->setExclusive(true);
  ActionCMenuViewFlat = new QAction(tr("Flat"), viewModes);
  ActionCMenuViewFlat->setCheckable(true);
  ActionCMenuViewFlat->setStatusTip(tr("Files in subfolders listed with the folder in their name (\"models/bjt.va\")"));
  ActionCMenuViewTree = new QAction(tr("Sub-trees per folder"), viewModes);
  ActionCMenuViewTree->setCheckable(true);
  ActionCMenuViewTree->setStatusTip(tr("A row for each subfolder, its files under it (the default)"));
  ContentViewMenu->addAction(ActionCMenuViewFlat);
  ContentViewMenu->addAction(ActionCMenuViewTree);
  connect(viewModes, SIGNAL(triggered(QAction*)), SLOT(slotCMenuContentView(QAction*)));

  // Lists the project's files again - from the empty area of the panel.
  // (The panel does it by itself every few seconds when a file came or
  // went, unless that is turned off under Application Settings.)
  ActionCMenuRefresh = new QAction(tr("Refresh"), this);
  // (Named: the File Browser has a Refresh of its own, so "the action whose
  // text is Refresh" is no longer this one - CI of 1be35c3.)
  ActionCMenuRefresh->setObjectName("contentRefresh");
  ActionCMenuRefresh->setStatusTip(tr("Lists the files of the project again"));
  connect(ActionCMenuRefresh, SIGNAL(triggered()), SLOT(slotUpdateTreeview()));

  // The "Verilog-A" category row gets its own menu.
  ContentVerilogAMenu = new QMenu(this);
  ActionCMenuBuildAllVerilogA = new QAction(tr("Build All"), ContentVerilogAMenu);
  ActionCMenuBuildAllVerilogA->setStatusTip(tr("Compile every Verilog-A file of the project with OpenVAF"));
  connect(ActionCMenuBuildAllVerilogA, SIGNAL(triggered()), SLOT(slotCMenuBuildAllVerilogA()));
  ContentVerilogAMenu->addAction(ActionCMenuBuildAllVerilogA);

  // The project's folder as it is on the disk: the File Browser's tab of
  // it (one made the first time).
  ActionCMenuOpenInFileBrowser = new QAction(tr("Open in File Browser"), this);
  ActionCMenuOpenInFileBrowser->setObjectName("contentOpenInFileBrowser");
  ActionCMenuOpenInFileBrowser->setStatusTip(tr("Shows the project's folder in the File Browser, in a tab of its own - "
                                                "the tab showing it already, if there is one"));
  connect(ActionCMenuOpenInFileBrowser, &QAction::triggered, this, &QucsApp::showProjectInFileBrowser);

  // The empty area of the panel: the project's folder, the panel's own
  // settings.
  ContentPanelMenu = new QMenu(this);
  ContentPanelMenu->addAction(ActionCMenuOpenInFileBrowser);
  ContentPanelMenu->addSeparator();
  ContentPanelMenu->addAction(ActionCMenuRefresh);
  ContentPanelMenu->addSeparator();
  ContentPanelMenu->addMenu(ContentViewMenu);

  connect(Content, SIGNAL(customContextMenuRequested(const QPoint&)), SLOT(slotShowContentMenu(const QPoint&)));
}

// Flat or tree listing of the project's subdirectories, chosen from the
// Content panel's menu; kept in the settings.
void QucsApp::slotCMenuContentView(QAction *mode)
{
  Content->setTreeView(mode == ActionCMenuViewTree);
}

void QucsApp::showProjectInFileBrowser()
{
  if (fileBrowser == nullptr || ProjName.isEmpty()) return;
  fileBrowser->showInTab(QucsSettings.QucsWorkDir.absolutePath());
  if (dock != nullptr && !dock->isVisible()) dock->show();
  if (TabView != nullptr) TabView->setCurrentWidget(fileBrowser);
}

// ----------------------------------------------------------
// Shows the menu.
void QucsApp::slotShowContentMenu(const QPoint& pos)
{
  QModelIndex idx = Content->indexAt(pos);
  (ProjectView::treeView() ? ActionCMenuViewTree : ActionCMenuViewFlat)->setChecked(true);
  const QPoint where = Content->viewport()->mapToGlobal(pos);   // pos is viewport-relative

  if (!idx.isValid()) {          // the empty area: the panel's menu
    ActionCMenuOpenInFileBrowser->setEnabled(!ProjName.isEmpty() && fileBrowser != nullptr);
    ContentPanelMenu->popup(where);
    return;
  }
  if (!Content->isFile(idx)) {   // a category or folder row
    if (!idx.parent().isValid() && Content->categoryOf(idx) == ProjectView::VerilogA) {
      ActionCMenuBuildAllVerilogA->setEnabled(a_vaBuilder == nullptr);
      ContentVerilogAMenu->popup(where);
    }
    return;
  }
  {
    QItemSelectionModel *selectionModel = Content->selectionModel();
    bool multipleSelected = selectionModel->selectedRows().count() > 1;

    ActionCMenuInsert->setVisible(
        idx.sibling(idx.row(), 1).data().toString().contains(tr("-port"))
        );

    // Compile on a .va file: that one, or every .va file selected with it.
    const QDir project(QucsSettings.QucsWorkDir);
    const auto isVerilogA = [](const QString &file) {
      return QFileInfo(file).suffix().compare(QLatin1String("va"), Qt::CaseInsensitive) == 0;
    };
    a_contentMenuVaFiles.clear();
    const QString clicked = Content->filePath(idx);
    if (isVerilogA(clicked)) {
      const QModelIndexList rows = selectionModel->selectedRows();
      const bool inSelection = std::any_of(rows.cbegin(), rows.cend(), [&](const QModelIndex &r) {
        return r.row() == idx.row() && r.parent() == idx.parent();
      });
      if (inSelection) {
        for (const QModelIndex &r : rows)
          if (isVerilogA(Content->filePath(r))) a_contentMenuVaFiles.append(project.filePath(Content->filePath(r)));
      } else {
        a_contentMenuVaFiles.append(project.filePath(clicked));
      }
    }
    ActionCMenuCompileVerilogA->setVisible(!a_contentMenuVaFiles.isEmpty());
    ActionCMenuCompileVerilogA->setEnabled(a_vaBuilder == nullptr);
    ActionCMenuCompileVerilogA->setText(a_contentMenuVaFiles.size() > 1
                                          ? tr("Compile %1 Files").arg(a_contentMenuVaFiles.size())
                                          : tr("Compile"));

    const QString clickedPath = project.filePath(clicked);
    a_contentMenuDataset = !multipleSelected && qucs_s::datasetfile::isBinary(clickedPath) ? clickedPath : QString();
    ActionCMenuSaveAsText->setVisible(!a_contentMenuDataset.isEmpty());

    // Disable Duplicate and Rename when multiple files are selected
    ActionCMenuCopy->setEnabled(!multipleSelected);
    ActionCMenuRename->setEnabled(!multipleSelected);

    ContentMenu->popup(where);
  }
}

// ----------------------------------------------------------
QString QucsApp::fileType (const QString& Ext)
{
  QString Type = tr("unknown");
  if (Ext == "v")
    Type = tr("Verilog source");
  else if (Ext == "va")
    Type = tr("Verilog-A source");
  else if (Ext == "vhd" || Ext == "vhdl")
    Type = tr("VHDL source");
  else if (Ext == "dat")
    Type = tr("data file");
  else if (Ext == "dpl")
    Type = tr("data display");
  else if (Ext == "sch")
    Type = tr("schematic");
  else if (Ext == "sym")
    Type = tr("symbol");
  else if (Ext == "vhdl.cfg" || Ext == "vhd.cfg")
    Type = tr("VHDL configuration");
  else if (Ext == "cfg")
    Type = tr("configuration");
  else if (Ext == "py" || Ext == "pyw")
    Type = tr("Python script");
  else if (ProjectView::imageSuffixes().contains(Ext))
    Type = tr("image");
  return Type;
}

void QucsApp::slotCMenuSaveAsText()
{
  if (!a_contentMenuDataset.isEmpty()) saveDatasetAsText(a_contentMenuDataset);
}

bool QucsApp::saveDatasetAsText(const QString &path, const QString &target)
{
  QString to = target;
  if (to.isEmpty())
    to = misc::saveFileName(this, tr("Save Dataset as Text"), path + QStringLiteral(".txt"),
                                      tr("Qucs dataset as text (*.txt *.dat);;All files (*)"));
  if (to.isEmpty()) return false;
  const auto fail = [this, &to](const QString &why) {
    QMessageBox::critical(this, tr("Save Dataset as Text"),
                          tr("%1 could not be written: %2").arg(QDir::toNativeSeparators(to), why));
    return false;
  };
  if (QFileInfo(to).absoluteFilePath() == QFileInfo(path).absoluteFilePath())
    return fail(tr("it is the binary dataset itself."));
  QSaveFile out(to);
  if (!out.open(QIODevice::WriteOnly)) return fail(out.errorString());
  QString why;
  if (!qucs_s::datasetfile::writeText(path, &out, &why)) {
    out.cancelWriting();
    return fail(why);
  }
  if (!out.commit()) return fail(out.errorString());
  statusBar()->showMessage(tr("%1 written as text: %2").arg(QFileInfo(path).fileName(), QDir::toNativeSeparators(to)), 5000);
  slotUpdateTreeview();
  return true;
}

void QucsApp::slotCMenuOpen()
{
  slotOpenContent(Content->currentIndex());
}

void QucsApp::slotCMenuCopy()
{
  QModelIndex idx = Content->currentIndex();

  //test the item is a file
  QString filename = Content->filePath(idx);   // relative to the project
  if (filename.isEmpty()) { return; }

  QDir dir(QucsSettings.QucsWorkDir);
  QString file(dir.filePath(filename));
  QFileInfo fileinfo(file);
  // The copy goes next to the original, which may be in a subdirectory.
  const QString subdir = QFileInfo(filename).path() == "." ? QString() : QFileInfo(filename).path() + "/";

  //check changed file save
  int z = 0; //search if the doc is loaded
  QucsDoc *d = findDoc(file, &z);
  if (d != nullptr && d->getDocChanged()) {
    activatePaneOf(documentWidget(d));
    DocumentTab->setCurrentIndex(z);
    int ret = QMessageBox::question(this, tr("Copying Qucs document"),
        tr("The document contains unsaved changes!\n") +
        tr("Do you want to save the changes before copying?"),
        QMessageBox::Ignore|QMessageBox::Save);
    if (ret == QMessageBox::Save) {
      d->save();
    }
  }

  QString suffix = fileinfo.suffix();
  QString base = fileinfo.completeBaseName();
  if(base.isEmpty()) {
    base = fileinfo.fileName();
  }

  bool exists = true;   //generate unique name
  int i = 0;
  QString defaultName;
  while (exists) {
    ++i;
    defaultName = base + "_copy" + QString::number(i) + "." + suffix;
    exists = QFile::exists(dir.filePath(subdir + defaultName));
  }

  bool ok;
  QString s = QInputDialog::getText(this, tr("Copy file"), tr("Enter new name:"), QLineEdit::Normal, defaultName, &ok);

  if(ok && !s.isEmpty()) {
    if (!s.endsWith(suffix)) {
      s += QStringLiteral(".") + suffix;
    }

    if (QFile::exists(dir.filePath(subdir + s))) {  //check New Name exists
      QMessageBox::critical(this, tr("error"), tr("Cannot copy file to identical name: %1").arg(filename));
      return;
    }

    if (!QFile::copy(dir.filePath(filename), dir.filePath(subdir + s))) {
      QMessageBox::critical(this, tr("Error"), tr("Cannot copy schematic: %1").arg(filename));
      return;
    }
    //TODO: maybe require disable edit here

    // refresh the schematic file path
    //this->updateSchNameHash();
    //this->updateSpiceNameHash();

    slotUpdateTreeview();
  }
}

void QucsApp::slotCMenuRename()
{
  QModelIndex idx = Content->currentIndex();

  //test the item is a file
  QString filename = Content->filePath(idx);   // relative to the project
  if (filename.isEmpty()) { return; }

  QString file(QucsSettings.QucsWorkDir.filePath(filename));
  QFileInfo fileinfo(file);
  // Renaming keeps the file where it is, which may be a subdirectory.
  const QString subdir = QFileInfo(filename).path() == "." ? QString() : QFileInfo(filename).path() + "/";

  if (findDoc(file)) {
    QMessageBox::critical(this, tr("Error"),
        tr("Cannot rename an open file!"));
    return;
  }

  QString suffix = fileinfo.suffix();
  QString base = fileinfo.completeBaseName();
  if(base.isEmpty()) {
    base = fileinfo.fileName();
  }

  bool ok;
  QString s = QInputDialog::getText(this, tr("Rename file"), tr("Enter new filename:"), QLineEdit::Normal, base, &ok);

  if(ok && !s.isEmpty()) {
    if (!s.endsWith(suffix)) {
      s += QStringLiteral(".") + suffix;
    }
    QDir dir(QucsSettings.QucsWorkDir.path());
    if(!dir.rename(filename, subdir + s)) {
      QMessageBox::critical(this, tr("Error"), tr("Cannot rename file: %1").arg(filename));
      return;
    }

    slotUpdateTreeview();
  }
}

void QucsApp::slotCMenuDelete()
{
  QItemSelectionModel *selectionModel = Content->selectionModel();
  QModelIndexList selected = selectionModel->selectedIndexes();

         // We only want column 0 items (file names)
  QSet<QString> filesToDelete; // Use QSet to avoid duplicates
  for (const QModelIndex &index : selected) {
    const QString filename = Content->filePath(index);
    if (index.column() == 0 && !filename.isEmpty()) {
      filesToDelete.insert(filename);
    }
  }

  if (filesToDelete.isEmpty()) {
    QMessageBox::information(this, tr("Info"), tr("No files selected for deletion!"));
    return;
  }

  QString message;
  if (filesToDelete.size() > 1) {
    message = tr("This will delete %1 files permanently! Continue?").arg(filesToDelete.size());
  } else {
    message = tr("This will delete the file permanently! Continue?");
  }

  int response = QMessageBox::warning(this, tr("Warning"),
                                      message,
                                      QMessageBox::No | QMessageBox::Yes);

  if (response != QMessageBox::Yes) {
    return;
  }

  QDir dir(QucsSettings.QucsWorkDir.path());
  bool allDeleted = true;
  QStringList failedFiles;

  for (const QString &filename : filesToDelete) {
    QString filePath = dir.filePath(filename);

    if (findDoc(filePath)) {
      failedFiles << filename + " (" + tr("file is open") + ")";
      allDeleted = false;
      continue;
    }

    if (!QFile::remove(filePath)) {
      failedFiles << filename;
      allDeleted = false;
    }
  }

  if (!allDeleted) {
    QString errorMsg = tr("Could not delete the following files:\n") +
                       failedFiles.join("\n");
    QMessageBox::critical(this, tr("Error"), errorMsg);
  }

  slotUpdateTreeview();
}

void QucsApp::slotCMenuInsert()
{
  slotSelectSubcircuit(Content->currentIndex());
}

// ################################################################
// #####    Functions that handle the project operations.     #####
// ################################################################

// Checks for qucs directory and reads all existing Qucs projects.
void QucsApp::readProjects()
{
    QString path = QucsSettings.projsDir.absolutePath();
    QString homepath = QucsSettings.qucsWorkspaceDir.absolutePath();

    if (path == homepath) {
        // in Qucs Home, disallow further up in the dirs tree
        a_homeDirModel->setFilter(QDir::NoDotAndDotDot | QDir::AllDirs | QDir::System);
    } else {
        a_homeDirModel->setFilter(QDir::NoDot | QDir::AllDirs | QDir::System);
    }

    // set the root path
    QModelIndex rootModelIndex = a_homeDirModel->setRootPath(path);
    // assign the model to the proxy and the proxy to the view
    a_proxyModel->setSourceModel(a_homeDirModel);
    a_proxyModel->setSortCaseSensitivity(Qt::CaseInsensitive);
    // sort by first column (file name, only column show in the QListView)
    a_proxyModel->sort(0);
    Projects->setModel(a_proxyModel);
    // fix the listview on the root path of the model
    Projects->setRootIndex(a_proxyModel->mapFromSource(rootModelIndex));
}

void QucsApp::applyProjectSettings()
{
    a_proxyModel->invalidate();   // projects first, with the project icon
    Projects->viewport()->update();
    fileBrowser->refreshKinds();
}

// ----------------------------------------------------------
// Is called, when "Create New Project" button is pressed.
void QucsApp::slotButtonProjNew()
{
  slotHideEdit(); // disable text edit of component property

  NewProjDialog *d = new NewProjDialog(this);
  if(d->exec() != QDialog::Accepted) return;

  QDir projDir(QucsSettings.projsDir.path());
  QString name = d->ProjName->text();
  bool open = d->OpenProj->isChecked();

  name = qucs_s::workspace::folderFor(name);   // NAME_prj, or as typed

  if(!projDir.mkdir(name)) {
    QMessageBox::information(this, tr("Info"),
        tr("Cannot create project directory !"));
  } else {
    // ...with its folder for temporary files
    QDir(projDir.filePath(name)).mkdir(QLatin1String(misc::ScratchFolder));
  }
  if(open) {
    openProject(QucsSettings.projsDir.filePath(name));
  }
}

// The open project's Scratch folder takes the temporary files (netlists,
// simulator output, logs) instead of the cache directory; the simulation
// kernels ask misc::scratchDir(), the rest goes through tempFilesDir.
void QucsApp::useProjectScratch(bool on)
{
  if (on) {
    // (Any folder opened as a project: its Scratch is in the cache
    // directory, not written into the folder - misc::projectScratch().)
    const QString scratch = misc::projectScratch(QucsSettings.QucsWorkDir.absolutePath());
    QDir().mkpath(scratch);
    QucsSettings.tempFilesDir.setPath(scratch);
  } else {
    QucsSettings.tempFilesDir.setPath(misc::cacheDir());
  }
}

// ----------------------------------------------------------
// Opens an existing project.
void QucsApp::openProject(const QString& PathGiven)
{
  // The folder dialog on macOS gives "…/name_prj/": one spelling for the
  // project, in the recent list too.
  const QString Path = QDir::cleanPath(PathGiven);
  // this will also remove the path from recent projects if the directory doesn't exist.
  updateRecentProjectsList(Path);

  slotHideEdit(); // disable text edit of component property

  QDir ProjDir(QDir::cleanPath(Path)); // the full path
  QString openProjName = ProjDir.dirName(); // only the project directory name

  if(!ProjDir.exists() || !ProjDir.isReadable()) { // check project directory
    QMessageBox::critical(this, tr("Error"),
                          tr("Cannot access project directory: %1").arg(Path));
    return;
  }

  // The workspace itself holds the projects, and the home folder
  // everything: neither is one (Open Project starts in the workspace, and
  // Open there without a folder chosen picks it).
  const QString real = ProjDir.canonicalPath();
  if (real == QDir(QucsSettings.qucsWorkspaceDir).canonicalPath() || real == QDir::home().canonicalPath()) {
    QMessageBox::critical(this, tr("Error"),
                          tr("%1 cannot be a project: it is the %2 folder. Choose a folder in it.")
                              .arg(QDir::toNativeSeparators(Path),
                                   real == QDir::home().canonicalPath() ? tr("home") : tr("workspace")));
    return;
  }

  if (!qucs_s::workspace::isProjectName(openProjName)) {
    QMessageBox::critical(this, tr("Error"),
                          QucsSettings.AnyFolderIsProject
                              ? tr("%1 cannot be a project: it is hidden, or it is the workspace's folder of user libraries.").arg(openProjName)
                              : tr("Project directory name does not end in '_prj' (%1). "
                                   "Any folder is a project when the settings say so (Locations).").arg(openProjName));
    return;
  }

  // The project open now, opened again: every tab was closed and a fresh
  // one opened in their place, which threw away the work in front and read
  // the project anew for nothing. There is nothing to do but show what it
  // holds (a double-click in the panel and "Open with Qucs-S" of a folder
  // both come through here).
  if (!ProjName.isEmpty() && QDir(QucsSettings.QucsWorkDir).canonicalPath() == real) {
    showSidePage(SidePage::Content);
    statusBar()->showMessage(tr("%1 is the project open already.").arg(openProjName), 5000);
    return;
  }

  if(!closeAllFiles()) return;   // close files and ask for saving them
  Schematic *d = new Schematic(this, "");
  int i = addDocumentTab(d);
  DocumentTab->setCurrentIndex(i);

  a_status->clearRun();

  QucsSettings.QucsWorkDir.setPath(ProjDir.path());
  octave->adjustDirectory();
  useProjectScratch(true);

  Content->setProjPath(QucsSettings.QucsWorkDir.absolutePath());
  fileBrowser->setProjectPath(QucsSettings.QucsWorkDir.absolutePath());
  if (claudeTabs != nullptr) claudeTabs->setProjectDirectory(QucsSettings.QucsWorkDir.absolutePath());

  showSidePage(SidePage::Content);

  ProjName = qucs_s::workspace::projectName(openProjName);   // "amp_prj" is amp
  a_homeDirModel->setOpenProject(QucsSettings.QucsWorkDir.absolutePath());
  Projects->viewport()->update();
  QDir parentDir = QucsSettings.QucsWorkDir;
  parentDir.cdUp();
    // show name in title of main window
  setWindowTitle( tr("Project: ") + ProjName + " (" +  parentDir.absolutePath() + ") - " + windowTitle);
  fillLibrariesTreeView();
  syncProjectLibraries();   // (links that lead nowhere here made again)
}

qucs_s::projectlibraries::Report QucsApp::syncProjectLibraries(Schematic *also)
{
  a_librarySync = {};
  if (ProjName.isEmpty()) return a_librarySync;
  const QString project = QucsSettings.QucsWorkDir.absolutePath();
  const QString real = QDir(project).canonicalPath();
  // The schematics open in the project - untitled ones too -, their
  // unsaved changes counted: a part placed and not yet saved keeps its
  // library's link, one taken away and not saved too.
  QList<Schematic *> open;
  const auto inProject = [&](Schematic *sch) {
    const QString name = sch->getDocName();
    const QString where = QFileInfo(name).canonicalFilePath();
    return name.isEmpty() || (!real.isEmpty() && where.startsWith(real + QLatin1Char('/')));
  };
  for (QucsDoc *doc : allDocuments())
    if (auto *sch = dynamic_cast<Schematic *>(doc); sch != nullptr && inProject(sch)) open << sch;
  if (also != nullptr && !open.contains(also) && inProject(also)) open << also;
  a_librarySync = qucs_s::projectlibraries::sync(project, open);
  if (a_librarySync.changed()) {
    Content->refresh();
    QStringList said;
    if (!a_librarySync.made.isEmpty())
      said << tr("linked from its library: %1", "", int(a_librarySync.made.size())).arg(a_librarySync.made.join(QStringLiteral(", ")));
    if (!a_librarySync.removed.isEmpty())
      said << tr("no schematic uses it now, taken away: %1", "", int(a_librarySync.removed.size()))
                  .arg(a_librarySync.removed.join(QStringLiteral(", ")));
    statusBar()->showMessage(tr("Library Verilog-A %1").arg(said.join(QStringLiteral("; "))), 10000);
  }
  return a_librarySync;
}

// ----------------------------------------------------------
// Is called when the open project menu is called.
void QucsApp::slotMenuProjOpen()
{
  QString d = QFileDialog::getExistingDirectory(
      this, tr("Choose Project Directory for Opening"),
      QucsSettings.qucsWorkspaceDir.path(),
      QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
  if(d.isEmpty()) return;

  openProject(d);
}

// ----------------------------------------------------------
// Is called, when "Open Project" button is pressed.
void QucsApp::slotButtonProjOpen()
{
  slotHideEdit();

  QModelIndex idx = Projects->currentIndex();
  if (!idx.isValid()) {
    QMessageBox::information(this, tr("Info"),
      tr("No project is selected !"));
  } else {
    slotListProjOpen(idx);
  }
}

// ----------------------------------------------------------
// Is called when project is double-clicked to open it.
void QucsApp::slotListProjOpen(const QModelIndex &idx)
{
    QString dName = idx.data().toString();
    // A link that leads nowhere now: nothing to open (as a folder, it
    // showed nothing at all).
    if (qucs_s::workspace::isDanglingLink(QucsSettings.projsDir.filePath(dName))) {
        statusBar()->showMessage(tr("%1 is linked from %2, which is not there now: Unlink Project (right-click) removes the link.")
                                     .arg(dName, QDir::toNativeSeparators(qucs_s::workspace::linkTarget(QucsSettings.projsDir.filePath(dName)))),
                                 8000);
        return;
    }
    if (qucs_s::workspace::isProjectFolder(QucsSettings.projsDir.filePath(dName))) { // it's a Qucs project
        openProject(QucsSettings.projsDir.filePath(dName));
    } else { // it's a normal directory
        // change projects directory to the selected one
        QucsSettings.projsDir.setPath(QucsSettings.projsDir.filePath(dName));
        readProjects();
        //repaint();
    }
}

// ----------------------------------------------------------
// Is called when the close project menu is called.
void QucsApp::slotMenuProjClose()
{
  slotHideEdit(); // disable text edit of component property

  if(!closeAllFiles()) return;   // close files and ask for saving them
  Schematic *d = new Schematic(this, "");
  int i = addDocumentTab(d);
  DocumentTab->setCurrentIndex(i);

  a_status->clearRun();
  setWindowTitle(windowTitle);
  QucsSettings.QucsWorkDir.setPath(QucsSettings.qucsWorkspaceDir.absolutePath());
  octave->adjustDirectory();
  useProjectScratch(false);

  Content->setProjPath("");
  fileBrowser->setProjectPath(QString());
  if (claudeTabs != nullptr) claudeTabs->setProjectDirectory(QString());

  showSidePage(SidePage::Projects);
  ProjName = "";
  a_homeDirModel->setOpenProject(QString());
  Projects->viewport()->update();
  fillLibrariesTreeView();
}

// remove a directory recursively
bool QucsApp::recurRemove(const QString &Path)
{
  // Never through a link: QDir("…/link_prj/").removeRecursively() empties
  // the folder the link leads to (a linked project goes by removeLink()).
  const QString path = QDir::cleanPath(Path);
  if (path.isEmpty() || qucs_s::workspace::isLink(path)) return false;
  QDir projDir = QDir(path);
  return projDir.removeRecursively();
}

// ----------------------------------------------------------
bool QucsApp::deleteProject(const QString& PathGiven)
{
  slotHideEdit();

  if(PathGiven.isEmpty()) return false;
  // Project > Delete Project takes the folder from the dialog, which on
  // macOS ends in "/": read through that slash a linked project is the
  // folder it leads to, and removing it would empty the original.
  const QString Path = QDir::cleanPath(PathGiven);

  QString delProjName = QDir(Path).dirName(); // only project directory name

  if (!qucs_s::workspace::isProjectName(delProjName)) { // should not happen
    QMessageBox::critical(this, tr("Error"),
                          QucsSettings.AnyFolderIsProject
                              ? tr("%1 is not a project's folder.").arg(delProjName)
                              : tr("Project directory name does not end in '_prj' (%1)").arg(delProjName));
    return false;
  }

  delProjName = qucs_s::workspace::projectName(delProjName);   // "amp_prj" is amp

  if(delProjName == ProjName) {
    QMessageBox::information(this, tr("Info"),
        tr("Cannot delete an open project !"));
    return false;
  }

  // A linked project (Link Project): the link goes, never the project it
  // leads to - removing the folder recursively would empty the original.
  if (qucs_s::workspace::isLink(Path)) return unlinkProject(Path);

  // The documents open from it: closed with it - unless one has unsaved
  // changes, which would be lost.
  const auto inFolder = [&Path](const QString &file) {
    const QString f = QDir::cleanPath(file);
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    return f.startsWith(Path + QLatin1Char('/'), Qt::CaseInsensitive);
#else
    return f.startsWith(Path + QLatin1Char('/'));
#endif
  };
  QStringList open, unsaved;
  for (QucsDoc *doc : allDocuments())
    if (!doc->getDocName().isEmpty() && inFolder(doc->getDocName()))
      (doc->getDocChanged() ? unsaved : open) << doc->getDocName();
  const auto names = [](const QStringList &paths) {
    QStringList list;
    for (const QString &p : paths) list << QFileInfo(p).fileName();
    return list.join(QStringLiteral(", "));
  };
  if (!unsaved.isEmpty()) {
    QMessageBox::information(this, tr("Delete Project"),
        tr("%1 is open here with unsaved changes: save or close it before the project is deleted.").arg(names(unsaved)));
    return false;
  }

  // What is in it, for the question - counted up to a limit: a folder that
  // is a project by the setting alone may be a whole tree.
  qint64 files = 0, bytes = 0;
  bool more = false;
  {
    QElapsedTimer clock;
    clock.start();
    QDirIterator it(Path, QDir::Files | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
      it.next();
      ++files;
      bytes += it.fileInfo().size();
      if (files >= 20000 || clock.elapsed() > 1500) {
        more = it.hasNext();
        break;
      }
    }
  }
  const QLocale locale;
  const QString size = locale.formattedDataSize(bytes);
  const QString contents = files == 0 ? tr("no files")
                           : more     ? tr("more than %1 files, %2 and more").arg(locale.toString(files), size)
                           : files == 1 ? tr("1 file, %1").arg(size)
                                        : tr("%1 files, %2").arg(locale.toString(files), size);
  const QString folderName = QDir(Path).dirName();
  const QString native = QDir::toNativeSeparators(Path);

  QMessageBox box(QMessageBox::Warning, tr("Delete Project"), tr("Move the project “%1” to the trash?").arg(delProjName),
                  QMessageBox::NoButton, this);
  box.setObjectName(QStringLiteral("deleteProject"));
  QString details = tr("The folder %1 goes to the trash with everything in it: %2.").arg(native, contents);
  // A folder that is a project only because "Any folder is a project" is
  // on: not one Qucs-S made, and all of it goes, not Qucs-S's files alone.
  if (qucs_s::workspace::projectName(folderName) == folderName)
    details += QStringLiteral("\n\n")
               + tr("“%1” is not a folder Qucs-S made for a project (its name does not end in _prj): it shows as one because "
                    "“Any folder is a project” is on (Settings > Locations). Everything in it goes, not only Qucs-S's files.")
                     .arg(folderName);
  if (!open.isEmpty()) details += QStringLiteral("\n\n") + tr("Documents open from it close: %1.").arg(names(open));
  box.setInformativeText(details);
  QPushButton *trash = box.addButton(tr("Move to Trash"), QMessageBox::DestructiveRole);
  trash->setObjectName(QStringLiteral("deleteProjectTrash"));
  QPushButton *cancel = box.addButton(QMessageBox::Cancel);
  box.setDefaultButton(cancel);
  box.setEscapeButton(cancel);
  box.exec();
  if (box.clickedButton() != trash) return false;

  if (!misc::moveToTrash(Path)) {
    // No trash for it (a network drive, a desktop without one): only a
    // deletion for good, asked for on its own.
    if (QMessageBox::warning(this, tr("Delete Project"),
            tr("%1 cannot be moved to the trash.\n\nDelete it and everything in it (%2) permanently? This cannot be undone.")
                .arg(native, contents),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
      return false;
    if (!recurRemove(Path)) {
      QMessageBox::information(this, tr("Info"),
          tr("Cannot remove project directory!"));
      return false;
    }
  }
  documentsTrashed(open);
  a_proxyModel->refilter();   // (its row gone at once)
  return true;
}

// ----------------------------------------------------------
namespace {

// A path with the folder it is in as the system spells it (its links and
// case resolved), its last name as given: a link is itself, wherever it is
// reached from (/tmp/ws/x_prj and /private/tmp/ws/x_prj are one).
QString placeOf(const QString &path)
{
  const QFileInfo info(QDir::cleanPath(QFileInfo(path).absoluteFilePath()));
  const QString folder = QDir(info.absolutePath()).canonicalPath();
  return QDir::cleanPath((folder.isEmpty() ? info.absolutePath() : folder) + QLatin1Char('/') + info.fileName());
}

// Whether \a file is reached through \a place (a placeOf()): it is in it,
// or in a folder of it.
bool reachedThrough(const QString &file, const QString &place, Qt::CaseSensitivity cs)
{
  for (QString up = QFileInfo(QDir::cleanPath(QFileInfo(file).absoluteFilePath())).absolutePath();;) {
    if (placeOf(up).compare(place, cs) == 0) return true;
    const QString parent = QFileInfo(up).absolutePath();
    if (parent == up) return false;
    up = parent;
  }
}

} // namespace

bool QucsApp::unlinkProject(const QString &PathGiven)
{
  slotHideEdit();
  // (Read through a slash at its end, a link is the folder it leads to.)
  const QString Path = QDir::cleanPath(PathGiven);
  const QString folder = QDir(Path).dirName();
  if (PathGiven.isEmpty() || !qucs_s::workspace::isLink(Path)) {
    QMessageBox::information(this, tr("Unlink Project"),
        tr("%1 is not linked into the workspace: only a project brought in with Link Project can be unlinked.").arg(folder));
    return false;
  }
  const QString target = QDir::toNativeSeparators(qucs_s::workspace::linkTarget(Path));

  // Open through the link, the project closes first (and its documents,
  // asked about). Documents open through it otherwise: their paths lead
  // nowhere once it goes - they close, unless one has unsaved changes.
  // (Through the link however it is spelled: the workspace by a link of
  // its own, /tmp for /private/tmp, another case.)
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
  const Qt::CaseSensitivity cs = Qt::CaseInsensitive;
#else
  const Qt::CaseSensitivity cs = Qt::CaseSensitive;
#endif
  const QString place = placeOf(Path);
  const bool isOpen = !ProjName.isEmpty() && placeOf(QucsSettings.QucsWorkDir.absolutePath()).compare(place, cs) == 0;
  QStringList through, unsaved;
  if (!isOpen)
    for (QucsDoc *doc : allDocuments())
      if (!doc->getDocName().isEmpty() && reachedThrough(doc->getDocName(), place, cs))
        (doc->getDocChanged() ? unsaved : through) << doc->getDocName();
  const auto names = [](const QStringList &paths) {
    QStringList list;
    for (const QString &p : paths) list << QFileInfo(p).fileName();
    return list.join(QStringLiteral(", "));
  };
  if (!unsaved.isEmpty()) {
    QMessageBox::information(this, tr("Unlink Project"),
        tr("%1 is open from it with unsaved changes: save or close it before the project is unlinked.").arg(names(unsaved)));
    return false;
  }

  QMessageBox box(QMessageBox::Question, tr("Unlink Project"),
                  tr("%1 is linked into the workspace from\n%2\n\nRemove the link? The project's files stay where they are.")
                      .arg(folder, target),
                  QMessageBox::Yes | QMessageBox::No, this);
  box.setObjectName(QStringLiteral("unlinkProject"));
  QStringList notes;
  if (isOpen) notes << tr("It is the open project: it closes first.");
  if (!through.isEmpty()) notes << tr("Documents open from it close: %1.").arg(names(through));
  notes << tr("Link Project brings it back.");
  box.setInformativeText(notes.join(QStringLiteral("\n\n")));
  if (box.exec() != QMessageBox::Yes) return false;

  if (isOpen) {
    slotMenuProjClose();
    if (!ProjName.isEmpty()) return false;   // (a document's changes were kept: not closed)
  }
  documentsTrashed(through);
  QString error;
  if (!qucs_s::workspace::removeLink(Path, &error)) {
    QMessageBox::warning(this, tr("Unlink Project"), error);
    return false;
  }
  a_proxyModel->refilter();   // (its row gone at once)
  statusBar()->showMessage(tr("%1 was unlinked; the project is still at %2.").arg(folder, target), 5000);
  return true;
}

// ----------------------------------------------------------
// The Projects panel's menu.
void QucsApp::slotProjectsContextMenu(const QPoint &pos)
{
  // The row right-clicked: a project there can be opened, a linked one
  // unlinked. (".." goes back up a folder: no project.)
  const QModelIndex row = Projects->indexAt(pos);
  const QString path = row.isValid() && row.data().toString() != QLatin1String("..")
                           ? QucsSettings.projsDir.filePath(row.data().toString())
                           : QString();

  QMenu menu(Projects);
  menu.addAction(projSwitchWorkspace);
  menu.addSeparator();
  menu.addAction(projImport);
  menu.addAction(projLink);
  QAction *unlink = menu.addAction(tr("&Unlink Project"));
  unlink->setObjectName(QStringLiteral("projUnlink"));
  unlink->setStatusTip(tr("Removes a linked project's link from the workspace; its files stay where they are"));
  unlink->setEnabled(!path.isEmpty() && qucs_s::workspace::isLink(path));
  connect(unlink, &QAction::triggered, this, [this, path] { unlinkProject(path); });
  menu.addSeparator();
  // Open Project: the project right-clicked, as a double-click opens it -
  // not the one open already. (The Project menu's asks for a folder.)
  QAction *open = menu.addAction(tr("&Open Project"));
  open->setObjectName(QStringLiteral("projOpenRow"));
  open->setStatusTip(tr("Opens the project right-clicked"));
  // (The same folder, however either is spelled: through a link, /tmp for
  // /private/tmp, another case.)
  const bool isOpenOne = !ProjName.isEmpty() && misc::isSameFile(QucsSettings.QucsWorkDir.absolutePath(), path);
  open->setEnabled(!path.isEmpty() && QFileInfo(path).isDir() && qucs_s::workspace::isProjectFolder(path) && !isOpenOne);
  connect(open, &QAction::triggered, this, [this, path] { openProject(path); });
  // The Project menu's Close Project: here, with no project open, nothing
  // to close (there it closes the documents all the same) - and on another
  // project's row it would close the open one, not that: only on the open
  // project's row, or on none.
  const bool closeEnabled = projClose->isEnabled();
  projClose->setEnabled(closeEnabled && !ProjName.isEmpty() && (path.isEmpty() || isOpenOne));
  menu.addAction(projClose);
  menu.exec(Projects->viewport()->mapToGlobal(pos));
  projClose->setEnabled(closeEnabled);
}

void QucsApp::slotSwitchWorkspace()
{
  const QString dir = QFileDialog::getExistingDirectory(
      this, tr("Choose the Workspace Folder"), QucsSettings.qucsWorkspaceDir.absolutePath(),
      QFileDialog::ShowDirsOnly);
  if (dir.isEmpty()) return;
  if (QDir(dir).canonicalPath() == QucsSettings.qucsWorkspaceDir.canonicalPath()) {
    statusBar()->showMessage(tr("%1 is the workspace already.").arg(QDir::toNativeSeparators(dir)), 5000);
    return;
  }
  if (switchWorkspace(dir))
    statusBar()->showMessage(tr("Workspace: %1").arg(QDir::toNativeSeparators(dir)), 5000);
}

void QucsApp::slotImportProject()
{
  const QString source = QFileDialog::getExistingDirectory(
      this, QucsSettings.AnyFolderIsProject ? tr("Choose a Project Folder to Copy into the Workspace")
                                            : tr("Choose a Project Folder (NAME_prj) to Copy into the Workspace"),
      QDir::homePath(),
      QFileDialog::ShowDirsOnly);
  if (source.isEmpty()) return;
  const QString path = bringProjectIn(source, false);
  if (!path.isEmpty())
    statusBar()->showMessage(tr("%1 was copied into the workspace.").arg(QDir(path).dirName()), 5000);
}

void QucsApp::slotLinkProject()
{
  const QString source = QFileDialog::getExistingDirectory(
      this, QucsSettings.AnyFolderIsProject ? tr("Choose a Project Folder to Link into the Workspace")
                                            : tr("Choose a Project Folder (NAME_prj) to Link into the Workspace"),
      QDir::homePath(),
      QFileDialog::ShowDirsOnly);
  if (source.isEmpty()) return;
  const QString path = bringProjectIn(source, true);
  if (!path.isEmpty())
    statusBar()->showMessage(tr("%1 is linked into the workspace from %2.")
                                 .arg(QDir(path).dirName(), QDir::toNativeSeparators(QDir(source).absolutePath())),
                             8000);
}

QString QucsApp::openFolderAsProject(const QString &folder)
{
  // The workspace's own already - its folder, or a link to it: shown, not
  // linked a second time.
  const QString there = qucs_s::workspace::projectInWorkspace(folder, QucsSettings.qucsWorkspaceDir.absolutePath());
  if (!there.isEmpty() && qucs_s::workspace::isProjectFolder(there)) {
    showProjectInList(there);
    statusBar()->showMessage(tr("%1 is a project of the workspace already.").arg(QDir(there).dirName()), 5000);
    return there;
  }
  const QString path = bringProjectIn(folder, true);
  if (!path.isEmpty())
    statusBar()->showMessage(tr("%1 is linked into the workspace from %2.")
                                 .arg(QDir(path).dirName(), QDir::toNativeSeparators(QDir(folder).absolutePath())),
                             8000);
  return path;
}

bool QucsApp::switchWorkspace(const QString &dir)
{
  if (!closeAllFiles()) return false;   // unsaved changes: asks first
  setWorkspace(dir);
  saveApplSettings();
  return true;
}

void QucsApp::setWorkspace(const QString &dir)
{
  QDir().mkpath(dir);
  QucsSettings.qucsWorkspaceDir.setPath(QDir(dir).absolutePath());
  QucsSettings.projsDir.setPath(QDir(dir).absolutePath());   // the folder the panel lists
  slotMenuProjClose();   // a project of the old workspace closes; the user libraries follow
  readProjects();
  refreshWorkspaces();
}

QString QucsApp::bringProjectIn(const QString &sourceGiven, bool link)
{
  // The folder dialog on macOS hands the folder over with a "/" at the end.
  const QString source = QDir::cleanPath(sourceGiven);
  const QString workspace = QucsSettings.qucsWorkspaceDir.absolutePath();
  const auto bring = [&](const QString &name) {
    QApplication::setOverrideCursor(Qt::WaitCursor);
    const qucs_s::workspace::Result r = link ? qucs_s::workspace::linkProject(source, workspace, name)
                                             : qucs_s::workspace::importProject(source, workspace, name);
    QApplication::restoreOverrideCursor();
    return r;
  };
  const QString title = link ? tr("Link Project") : tr("Import Project");
  qucs_s::workspace::Result r = bring(QString());
  // A link of that name that leads nowhere now: replaced, when the user
  // says so (its name stayed taken, the link listed nowhere).
  if (r.status == qucs_s::workspace::Result::Exists && qucs_s::workspace::isDanglingLink(r.path)) {
    QMessageBox box(QMessageBox::Question, title,
                    tr("The workspace has a link %1 to\n%2\nwhich is not there now.\n\nReplace the link with the project coming in?")
                        .arg(QDir(r.path).dirName(), QDir::toNativeSeparators(qucs_s::workspace::linkTarget(r.path))),
                    QMessageBox::Yes | QMessageBox::No, this);
    box.setObjectName(QStringLiteral("replaceDanglingLink"));
    if (box.exec() == QMessageBox::Yes) {
      QString error;
      if (!qucs_s::workspace::removeLink(r.path, &error)) {
        QMessageBox::warning(this, title, error);
        return QString();
      }
      r = bring(QString());
    }
  }
  // The workspace has a project of that name: another name, or nothing.
  while (r.status == qucs_s::workspace::Result::Exists) {
    QString name = qucs_s::workspace::freeName(workspace, QDir(source).dirName());
    // Asked without "_prj", as for a new project; a folder that is any
    // folder keeps its name as it is.
    if (!QucsSettings.AnyFolderIsProject) name = qucs_s::workspace::projectName(name);
    bool ok = false;
    name = QInputDialog::getText(this, title,
                                 tr("The workspace has a project named %1 already.\n"
                                    "Name of the one coming in:").arg(qucs_s::workspace::projectName(QDir(r.path).dirName())),
                                 QLineEdit::Normal, name, &ok).trimmed();
    if (!ok || name.isEmpty()) return QString();
    r = bring(qucs_s::workspace::folderFor(name));
  }
  if (r.status != qucs_s::workspace::Result::Done) {
    QMessageBox::warning(this, title, r.message);
    return QString();
  }
  showProjectInList(r.path);
  return r.path;
}

void QucsApp::showProjectInList(const QString &path)
{
  showSidePage(SidePage::Projects);
  if (QucsSettings.projsDir.absolutePath() != QucsSettings.qucsWorkspaceDir.absolutePath()) {
    QucsSettings.projsDir.setPath(QucsSettings.qucsWorkspaceDir.absolutePath());
    readProjects();
  }
  // The model reads the folder in the background: select the project once
  // it is listed.
  const auto select = [this, path] {
    const QModelIndex source = a_homeDirModel->index(path);
    if (!source.isValid()) return false;
    const QModelIndex shown = a_proxyModel->mapFromSource(source);
    if (!shown.isValid()) return false;
    Projects->setCurrentIndex(shown);
    Projects->scrollTo(shown);
    return true;
  };
  if (select()) return;
  auto *once = new QMetaObject::Connection;
  *once = connect(a_homeDirModel, &QFileSystemModel::directoryLoaded, this, [once, select](const QString &) {
    if (select()) {
      QObject::disconnect(*once);
      delete once;
    }
  });
}

// ----------------------------------------------------------
// Is called, when "Delete Project" menu is activated.
void QucsApp::slotMenuProjDel()
{
  QString d = QFileDialog::getExistingDirectory(
      this, tr("Choose Project Directory for Deleting"),
      QucsSettings.qucsWorkspaceDir.path(),
      QFileDialog::ShowDirsOnly
      | QFileDialog::DontResolveSymlinks);

  deleteProject(d);
}

// ----------------------------------------------------------
// Is called, when "Delete Project" button is pressed.
void QucsApp::slotButtonProjDel()
{
  QModelIndex idx = Projects->currentIndex();
  if(!idx.isValid()) {
    QMessageBox::information(this, tr("Info"),
        tr("No project is selected!"));
    return;
  }

  deleteProject(QucsSettings.projsDir.filePath(idx.data().toString()));
}


// ################################################################
// #####  Functions that handle the file operations for the   #####
// #####  documents.                                          #####
// ################################################################

void QucsApp::slotFileNew()
{
  statusBar()->showMessage(tr("Creating new schematic..."));
  slotHideEdit(); // disable text edit of component property

  Schematic *d = new Schematic(this, "");
  int i = addDocumentTab(d);
  DocumentTab->setCurrentIndex(i);

  statusBar()->clearMessage();
}

void QucsApp::slotSymbolNew()
{
  statusBar()->showMessage(tr("Creating new schematic..."));
  slotHideEdit(); // disable text edit of component property

  Schematic *d = new Schematic(this, "");
  int i = addDocumentTab(d);
  DocumentTab->setCurrentIndex(i);
  slotSymbolEdit();
  d->setIsSymbolOnly(true);
  statusBar()->clearMessage();
}

// --------------------------------------------------------------
void QucsApp::slotTextNew()
{
  statusBar()->showMessage(tr("Creating new text editor..."));
  slotHideEdit(); // disable text edit of component property
  TextDoc *d = new TextDoc(this, "");
  int i = addDocumentTab(d);
  DocumentTab->setCurrentIndex(i);

  statusBar()->clearMessage();
}

ZipDoc *QucsApp::newArchive(const QString &folder)
{
  slotHideEdit(); // disable text edit of component property
  const QDir dir(folder.isEmpty() ? QDir::homePath() : folder);
  // A name free there, and not offered to another new archive already.
  QStringList offered;
  for (QucsDoc *doc : allDocuments())
    if (auto *zip = dynamic_cast<ZipDoc *>(doc)) offered << zip->suggestedFile();
  QString file = dir.absoluteFilePath(tr("Archive") + QStringLiteral(".zip"));
  for (int n = 2; QFileInfo::exists(file) || offered.contains(file); ++n)
    file = dir.absoluteFilePath(tr("Archive %1").arg(n) + QStringLiteral(".zip"));
  auto *zip = new ZipDoc(this, QString());
  zip->startNew(file);
  const int i = addDocumentTab(zip);
  DocumentTab->setCurrentIndex(i);
  titleDocumentTab(zip);
  return zip;
}

// --------------------------------------------------------------
// Changes to the document "Name". If already open then it goes to it
// directly, otherwise it loads it.
bool QucsApp::gotoPage(const QString& Name, bool reloadPage, bool checkDataNames)
{
  int No = DocumentTab->currentIndex();

  int i = 0;
  QucsDoc * d = findDoc (Name, &i);  // search, if page is already loaded

  if(d) {   // open page found ?
    d->becomeCurrent(true);
    activatePaneOf(documentWidget(d));   // in whichever pane it is
    DocumentTab->setCurrentIndex(i);  // make new document the current
    // if reloadPage is set AND it's a textDocument AND it has changed on disk -> reload
    if (reloadPage) {
      QWidget *w = DocumentTab->currentWidget();
      if (auto *tDoc = qobject_cast<TextDoc*>(w)) {
        if (tDoc->hasFileChangedOnDisk()) {
          if(!tDoc -> reload()) {
            return false;
          }
          qDebug() << "Successfully reloaded textDocument";
        }
      }
    }
    return true;
  }

  // Kept running with its tab closed: the same document back, with its run
  // and its results - not a copy read from its file (qucs_runs.cpp).
  if (a_runs != nullptr)
    if (QWidget *kept = a_runs->parkedFile(Name)) return bringBackDocument(kept);

  QFileInfo Info(Name);
  // A pipe or a device with a document's name, as a project from anywhere can
  // hold: opening it would wait for ever, or never end.
  if (Info.exists() && !Info.isFile() && !Info.isDir()) {
    misc::reportError(tr("%1 is no file: it is not opened.").arg(QDir::toNativeSeparators(Name)));
    return false;
  }
  bool is_sch = false;
  bool is_pdf = false;
  // git's conflict marks in a schematic: no schematic reads them (unknown
  // components asked about, a document half made). What to do instead.
  if ((Info.suffix() == "sch" || Info.suffix() == "dpl" || Info.suffix() == "sym") && qucs_s::git::hasConflictMarkers(Name)) {
    const QString said = tr("%1 is in conflict: git left its conflict marks in it, which no schematic reads.").arg(Info.fileName());
    if (misc::ErrorCapture::active()) {
      misc::reportError(said + QLatin1Char(' ')
                        + tr("Resolve it first - git_resolve takes one side whole, or opens both versions - or open it as text."));
      return false;
    }
    QMessageBox box(QMessageBox::Warning, tr("Open"), said, QMessageBox::NoButton, this);
    box.setObjectName(QStringLiteral("conflictOnOpen"));
    box.setInformativeText(tr("Open both versions - yours and the one merged in - as schematics, or the file as text to "
                              "resolve its marks by hand. Git > Resolve Conflict keeps one side whole."));
    const QString root = qucs_s::git::topLevel(Name);
    QPushButton *both = root.isEmpty() ? nullptr : box.addButton(tr("Open Both Versions"), QMessageBox::AcceptRole);
    QPushButton *asText = box.addButton(tr("Open as Text"), QMessageBox::ActionRole);
    box.addButton(QMessageBox::Cancel);
    box.exec();
    if (both != nullptr && box.clickedButton() == both) qucs_s::git::Commands::instance()->openConflictVersions(root, Name);
    else if (box.clickedButton() == asText) openAsText(Name);
    return false;
  }
  if(Info.suffix() == "sch" || Info.suffix() == "dpl" ||
     Info.suffix() == "sym") {
    d = new Schematic(this, Name);
    i = addDocumentTab((Schematic *)d, Info.fileName());
    is_sch = true;
  }
#ifdef QUCS_HAVE_QTPDF
  else if (Info.suffix().compare("pdf", Qt::CaseInsensitive) == 0) {
    // Read in a tab of its own (pdfdoc.h), not edited as text.
    auto *pdf = new PdfDoc(this, Name);
    d = pdf;
    i = addDocumentTab(pdf, Info.fileName());
    is_pdf = true;
  }
#endif
  else if (isMultiphysicsFile(Name)) {
    // A multiphysics model: its view, its tree in the Multiphysics panel
    // (multiphysicsdoc.h).
    auto *model = new MultiphysicsDoc(this, Name);
    d = model;
    i = addDocumentTab(model, Info.fileName());
  }
  else if (isRf25File(Name)) {
    // An RF 2.5D model: its layout and stack, its tree in the RF 2.5D
    // panel (rf25doc.h).
    auto *model = new RF25Doc(this, Name);
    d = model;
    i = addDocumentTab(model, Info.fileName());
  }
  else if (isMultiphysics3DFile(Name)) {
    // A 3D multiphysics model: its 3D view, its tree in the Multiphysics 3D
    // panel (multiphysics3ddoc.h).
    auto *model = new Multiphysics3DDoc(this, Name);
    d = model;
    i = addDocumentTab(model, Info.fileName());
  }
  else if (isLayoutFile(Name)) {
    // A GDSII or OASIS layout, read in the background (layoutdoc.h).
    auto *layout = new LayoutDoc(this, Name);
    d = layout;
    i = addDocumentTab(layout, Info.fileName());
    is_pdf = true;   // (no word about simulating a read-only one)
  }
  else if (isImageFile(Name)) {
    // A picture: shown, zoomed, read (imagedoc.h).
    auto *image = new ImageDoc(this, Name);
    d = image;
    i = addDocumentTab(image, Info.fileName());
    is_pdf = true;   // (no word about simulating a read-only one)
  }
  else if (isPresentationFile(Name)) {
    // Its slides, their notes, played (pptxdoc.h).
    auto *deck = new PptxDoc(this, Name);
    d = deck;
    i = addDocumentTab(deck, Info.fileName());
    is_pdf = true;   // (no word about simulating a read-only one)
  }
  else if (isWordFile(Name)) {
    // Its pages, laid out as Word lays them (docxdoc.h).
    auto *word = new DocxDoc(this, Name);
    d = word;
    i = addDocumentTab(word, Info.fileName());
    is_pdf = true;   // (no word about simulating a read-only one)
  }
  else if (isSheetFile(Name)) {
    // Its cells in a table (sheetdoc.h).
    auto *sheet = new SheetDoc(this, Name);
    d = sheet;
    i = addDocumentTab(sheet, Info.fileName());
  }
  else if (isArchiveFile(Name)) {
    // Its files and folders (zipdoc.h).
    auto *zip = new ZipDoc(this, Name);
    d = zip;
    i = addDocumentTab(zip, Info.fileName());
    is_pdf = true;   // (no word about simulating a read-only one)
  }
  else if (isPythonFile(Name)) {
    // Checked as it is typed, run from the Python toolbar (pythondoc.h).
    auto *py = new PythonDoc(this, Name);
    connectPythonDoc(py);
    d = py;
    i = addDocumentTab(py, Info.fileName());
  }
  else if (isMarkdownFile(Name)) {
    // Its text and its rendering (markdowndoc.h).
    auto *md = new MarkdownDoc(this, Name);
    d = md;
    i = addDocumentTab(md, Info.fileName());
  }
  else if (qucs_s::xml::isXmlFile(Name)) {
    // Its text and its tree, checked as it is typed (xmldoc.h).
    auto *xml = new XmlDoc(this, Name);
    connect(xml, &XmlDoc::checked, this, [this, xml] {
      if (DocumentTab->currentWidget() == xml || messageDock->textProblemsDocument() == xml)
        messageDock->showTextProblems(xml, xml->diagnostics(), tr("XML"), false);
    });
    d = xml;
    i = addDocumentTab(xml, Info.fileName());
  }
  else {
    d = new TextDoc(this, Name);
    i = addDocumentTab((TextDoc *)d, Info.fileName());
  }
  DocumentTab->setCurrentIndex(i);

  // (Claude's tools say it in their answer: no box that no one answers.)
  if (!Info.isWritable() && !is_pdf && !misc::ErrorCapture::active()) {
      QMessageBox::warning(this,tr("Open file"),
                           tr("Document opened in read-only mode! "
                           "Simulation will not work. Please copy the document "
                           "to the directory where you have write permission!"));
      statusBar()->showMessage(tr("Read only"), 5000);
  }

  if(!d->load()) {    // load document if possible
    delete d;
    DocumentTab->setCurrentIndex(No);
    return false;
  }
  slotChangeView();
  // A multiphysics model: its tree in front.
  if (isMultiphysicsDocument(documentWidget(d))) showMultiphysicsPanel();
  // An RF 2.5D model: its own.
  if (isRf25Document(documentWidget(d))) showRf25Panel();
  // A 3D model: the Multiphysics 3D panel.
  if (isMultiphysics3DDocument(documentWidget(d))) showMultiphysics3DPanel();
  if (Info.suffix() == "sym") {
    // We dealing with a file containing *only* a symbol definition.
    // Because of that we want to switch straight to symbol editing mode
    // and skip any actions performed with a usual schematic.
    Schematic *sch = (Schematic *)d;
    slotSymbolEdit();
    sch->setIsSymbolOnly(true);
  } else if (is_sch) {
      Schematic *sch = (Schematic *)d;
      if (checkDataNames && sch->checkDplAndDatNames()) sch->setChanged(true,true);
  }

  // if only an untitled document was open -> close it
  if(getDoc(0) != nullptr && getDoc(0)->getDocName().isEmpty())
    if(!getDoc(0)->getDocChanged()) {
      slotHideEdit();   // it may be in that document's canvas
      delete DocumentTab->widget(0);
    }

  return true;
}

QString lastDirOpenSave; // to remember last directory and file

// --------------------------------------------------------------
void QucsApp::slotFileOpen()
{
  slotHideEdit(); // disable text edit of component property

  statusBar()->showMessage(tr("Opening file..."));

  QString s = QFileDialog::getOpenFileName(this, tr("Enter a Schematic Name"),
    lastDirOpenSave.isEmpty() ? QString(QDir::homePath()) : lastDirOpenSave, QucsFileFilter);

  if(s.isEmpty())
    statusBar()->showMessage(tr("Opening aborted"), 2000);
  else {
    updateRecentFilesList(s);

    gotoPage(s);
    lastDirOpenSave = s;   // remember last directory and file

    statusBar()->clearMessage();
  }
}

// --------------------------------------------------------------
bool QucsApp::saveFile(QucsDoc *Doc)
{
  return saveFile(Doc, false);
}

bool QucsApp::saveFile(QucsDoc *Doc, bool writeOverConflict)
{
  if(!Doc)
    Doc = getDoc();

  if(Doc->getDocName().isEmpty())
    return saveAs();

  // A schematic kept in its tab while git's merge left its conflict marks
  // in the file: written over it, the merge's other side is gone from the
  // file. Nobody to ask (Claude, a simulation's save under its tools):
  // not written.
  const QFileInfo onDisk(Doc->getDocName());
  const bool conflict = dynamic_cast<Schematic *>(Doc) != nullptr && onDisk.exists()
                        && qucs_s::git::hasConflictMarkers(onDisk.filePath());
  if (conflict && misc::ErrorCapture::active() && !writeOverConflict) {
    misc::reportError(tr("%1 is in conflict: git's merge left its conflict marks in the file, and this tab shows the version from "
                         "before. Saving would write that over the merge - resolve it first (git_resolve), or save with "
                         "'replace'.").arg(onDisk.fileName()));
    return false;
  }
  // Written by another program since it was loaded or saved here (Claude,
  // an editor) - its changes would be lost without a word: the user says.
  // (Claude's own save_document asks no one.)
  if (!misc::ErrorCapture::active() && onDisk.exists()
      && (conflict || (Doc->getLastSaved().isValid() && Doc->changedOnDisk(onDisk.lastModified())))) {
    QMessageBox box(QMessageBox::Warning, tr("Save"),
                    conflict ? tr("%1 is in conflict: git's merge left its conflict marks in the file.").arg(onDisk.fileName())
                             : tr("%1 was changed by another program since it was loaded here.").arg(onDisk.fileName()),
                    QMessageBox::NoButton, this);
    box.setObjectName(QStringLiteral("writeOverChanged"));
    box.setInformativeText(conflict ? tr("This tab shows the version from before the merge. Saving writes it over the file: "
                                         "the other side's changes are gone from it (git keeps them - Git > Resolve Conflict "
                                         "> Take Theirs brings them back).")
                                    : tr("Saving writes over those changes."));
    QPushButton *over = box.addButton(tr("Write Over It"), QMessageBox::DestructiveRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(QMessageBox::Cancel);
    box.exec();
    if (box.clickedButton() != over) return false;
  }

  int Result = Doc->save();
  if(Result < 0)  return false;
  qucs_s::autosave::remove(Doc->getDocName());
  qucs_s::git::Tracker::instance()->refresh(Doc->getDocName());   // (its git state)
  if (dynamic_cast<Schematic *>(Doc) != nullptr) syncProjectLibraries();

  // It's assumed that *.sym files contain *only* a symbol
  // definition. We don't want these files to be subject
  // of any activities or "optimizations" which may change
  // the symbol.
  if (!Doc->getDocName().endsWith(".sym")) {
    updatePortNumber(Doc, Result);
  }
  slotUpdateTreeview();
  return true;
}

// --------------------------------------------------------------
void QucsApp::slotFileSave()
{
  statusBar()->showMessage(tr("Saving file..."));
  DocumentTab->blockSignals(true);   // no user interaction during that time
  slotHideEdit(); // disable text edit of component property

  if(!saveFile()) {
    DocumentTab->blockSignals(false);
    statusBar()->showMessage(tr("Saving aborted"), 2000);
    return;
  }

  DocumentTab->blockSignals(false);
  statusBar()->clearMessage();

  if(!ProjName.isEmpty())
    slotUpdateTreeview();
}

// --------------------------------------------------------------
bool QucsApp::saveAs()
{
  QWidget *w = DocumentTab->currentWidget();
  QucsDoc *Doc = getDoc();

  int n = -1;
  QString s, Filter, selfilter;
  QStringList Filters;
  QFileInfo Info;
  while(true) {
    QString file_ext;
    s = Doc->getDocName();
    Info.setFile(s);
    auto *newZip = qobject_cast<ZipDoc *>(w);
    if (s.isEmpty() && newZip != nullptr && !newZip->suggestedFile().isEmpty()) {
      s = newZip->suggestedFile();   // (New Zip…: a free name in its folder)
    } else if(s.isEmpty()) {   // which is default directory ?
      if(ProjName.isEmpty()) {
        // With no project open and nothing opened or saved yet: the
        // workspace, as the open dialogs start in, rather than the home
        // folder, where nothing of the workspace's lives (for a new RF 2.5D
        // model, and every new document).
        if(lastDirOpenSave.isEmpty())  s = QucsSettings.qucsWorkspaceDir.absolutePath();
        else  s = lastDirOpenSave;
      }
      else s = QucsSettings.QucsWorkDir.path();
    } else {
      file_ext = QString("*.") + Info.suffix();
    }

    // list of known file extensions
    QString ext = "vhdl;vhd;v;va;sch;dpl;m;oct;net;qnet;ckt;cir;sp;txt;sym";
    QStringList extlist = ext.split (';');

    if (isPdfDocument (w)) {
      Filter = tr("PDF Documents") + " (*.pdf)";
      selfilter = Filter;
    } else if (isArchiveDocument (w)) {
      Filter = tr("ZIP Archives") + " (*.zip)";
      selfilter = Filter;
    } else if (isLayoutDocument (w)) {
      Filter = tr("Layouts") + " (*.gds *.gds2 *.gdsii *.gds.gz *.oas *.oasis)";
      selfilter = Filter;
    } else if (isMultiphysicsDocument (w)) {
      Filter = tr("Multiphysics models") + " (*.qfem)";
      selfilter = Filter;
    } else if (isRf25Document (w)) {
      Filter = tr("RF 2.5D models") + " (*.qrf25)";
      selfilter = Filter;
    } else if (isMultiphysics3DDocument (w)) {
      Filter = tr("3D multiphysics models") + " (*.qfem3d)";
      selfilter = Filter;
    } else if (isPresentationDocument (w)) {
      // A copy, of its kind.
      const QString own = Info.suffix().toLower();
      Filter = tr("Presentations") + " (*." + (own.isEmpty() ? QStringLiteral("pptx") : own) + ")";
      selfilter = Filter;
    } else if (isWordDocument (w)) {
      // A copy, of its kind.
      const QString own = Info.suffix().toLower();
      Filter = tr("Word Documents") + " (*." + (own.isEmpty() ? QStringLiteral("docx") : own) + ")";
      selfilter = Filter;
    } else if (isImageDocument (w)) {
      // Its own kind first (a copy); the others it is converted to.
      const QString own = Info.suffix().toLower();
      const QString same = tr("%1 Images").arg(own.toUpper()) + " (*." + own + ")";
      QStringList others = qucs_s::image::writableSuffixes();
      others.removeAll(own);
      Filter = same;
      if (!others.isEmpty())
        Filter += ";;" + tr("Converted") + " (*." + others.join(" *.") + ")";
      selfilter = same;
    } else if (isSheetDocument (w)) {
      const QString csv = tr("CSV Files") + " (*.csv)";
      const QString tsv = tr("Tab-Separated Files") + " (*.tsv)";
      const QString xlsx = tr("Excel Workbooks") + " (*.xlsx)";
      Filter = csv + ";;" + tsv + ";;" + xlsx;
      const QString now = Info.suffix().toLower();
      selfilter = now == "tsv" ? tsv : now.startsWith("xls") ? xlsx : csv;
    } else if(isTextDocument (w)) {
      Filters << tr("VHDL Sources")+" (*.vhdl *.vhd);;"
              << tr("Verilog Sources")+" (*.v);;"
              << tr("Verilog-A Sources")+" (*.va);;"
              << tr("Octave Scripts")+" (*.m *.oct);;"
              << tr("Qucs Netlist")+" (*.net *.qnet);;"
              << tr("SPICE Netlist")+" (*.ckt *.cir *.sp);;"
              << tr("Plain Text")+" (*.txt);;"
              << tr("Any File")+" (*)";
      Filter = Filters.join("");
      bool found = false;
      for (const auto &ss: Filters) {
        if (ss.contains(file_ext)) {
          found = true;
          selfilter = ss;
          selfilter.chop(2);
          break;
        }
      }
      if (!found) {
        selfilter = Filters.first();
      }
    } else {
      Schematic *sch = schematicIn (w);
      if (sch != nullptr && sch->getIsSymbolOnly()) {
        Filter = tr("Subcircuit symbol") + "(*.sym)";
        selfilter = tr("Subcircuit symbol") + "(*.sym)";
      } else {
        Filter = QucsFileFilter;
        selfilter = tr("Schematic") + " (*.sch)";
      }
    }

    s = misc::saveFileName(this, tr("Enter a Document Name"),
                                     s, Filter, &selfilter);
    if(s.isEmpty())  return false;
    Info.setFile(s);               // try to guess the best extension ...
    ext = Info.suffix();

    if (isPdfDocument (w)) {
      if (ext.compare("pdf", Qt::CaseInsensitive) != 0) s += ".pdf";
    }
    else if (isArchiveDocument (w)) {
      if (ext.compare("zip", Qt::CaseInsensitive) != 0) s += ".zip";
    }
    else if (isMultiphysicsDocument (w)) {
      if (ext.compare("qfem", Qt::CaseInsensitive) != 0) s += ".qfem";
    }
    else if (isRf25Document (w)) {
      if (ext.compare("qrf25", Qt::CaseInsensitive) != 0) s += ".qrf25";
    }
    else if (isMultiphysics3DDocument (w)) {
      if (ext.compare("qfem3d", Qt::CaseInsensitive) != 0) s += ".qfem3d";
    }
    else if (isPresentationDocument (w)) {
      // A copy of the file: of its kind.
      if (!isPresentationFile(s)) s += "." + QFileInfo(Doc->getDocName()).suffix();
    }
    else if (isWordDocument (w)) {
      // A copy of the file: of its kind.
      if (!isWordFile(s)) s += "." + QFileInfo(Doc->getDocName()).suffix();
    }
    else if (isImageDocument (w)) {
      // A picture: of its kind unless the name says another.
      if (!isImageFile(s)) s += "." + QFileInfo(Doc->getDocName()).suffix();
    }
    else if (isLayoutDocument (w)) {
      // A copy of the file: of its kind, as it is named.
      if (!isLayoutFile(s)) {
        const QString was = QFileInfo(Doc->getDocName()).fileName().toLower();
        s += was.endsWith(".gds.gz") ? ".gds.gz" : "." + QFileInfo(was).suffix();
      }
    }
    else if (isSheetDocument (w)) {
      // The filter chosen says which, when the name does not.
      if (!QStringList({"csv", "tsv", "xlsx", "xlsm"}).contains(ext.toLower()))
        s += selfilter.contains("*.xlsx") ? ".xlsx" : selfilter.contains("*.tsv") ? ".tsv" : ".csv";
    }
    else if(ext.isEmpty() || !extlist.contains(ext))
    {
      // if no extension was specified or is unknown
      if (!isTextDocument (w))
      {
        // if it's a symbol, we add .sym
        Schematic *sch = dynamic_cast<Schematic*>(Doc);
        if (sch != nullptr && sch->getIsSymbolOnly()) {
          s += ".sym";
        } else {
          // otherwise assume it is a schematic
          s += ".sch";
        }
      }
    }

    Info.setFile(s);
    // (Its suffix added: a library's Verilog-A the project keeps, asked again.)
    if (misc::refusesToWrite(this, tr("Enter a Document Name"), s)) continue;
    if(QFile::exists(s)) {
      n = QMessageBox::warning(this, tr("Warning"),
      tr("The file '")+Info.fileName()+tr("' already exists!\n")+
      tr("Saving will overwrite the old one! Continue?"),
        QMessageBox::Yes|QMessageBox::No|QMessageBox::Cancel,QMessageBox::Cancel);
      if(n == QMessageBox::Cancel) return false;    // cancel
      if(n == QMessageBox::No) continue;
    }

    // search, if document is open
    QucsDoc * d = findDoc (s);
    if(d) {
      QMessageBox::information(this, tr("Info"),
      tr("Cannot overwrite an open document"));
      return false;
    }

    break;
  }
  return saveDocumentAs(Doc, s);
}

bool QucsApp::saveDocumentAs(QucsDoc *Doc, const QString &fileName)
{
  QWidget *w = documentWidget(Doc);
  ContextMenuTabWidget *pane = paneOf(w);
  if (w == nullptr || pane == nullptr) return false;
  const QString s = QFileInfo(fileName).absoluteFilePath();
  const QString wasNamed = Doc->getDocName();
  // As it was, for a save that fails: named after a file it could not
  // write, every save after failed too.
  const QString wasDataSet = Doc->getDataSet(), wasDataDisplay = Doc->getDataDisplay(), wasScript = Doc->getScript();
  const QString wasDir = lastDirOpenSave;
  Doc->setName(s);
  titleDocumentTab(w);
  lastDirOpenSave = QFileInfo(s).absolutePath();  // remember last directory and file

  const int docIndex = allDocuments().indexOf(Doc);   // as autosaveAll() numbers it
  const int n = Doc->save();   // SAVE
  if(n < 0) {
    if (!wasNamed.isEmpty()) Doc->setName(wasNamed);
    else if (Schematic *sch = schematicIn(w)) sch->setFileInfo(QString());
    Doc->setDocName(wasNamed);
    Doc->setDataSet(wasDataSet);
    Doc->setDataDisplay(wasDataDisplay);
    Doc->setScript(wasScript);
    titleDocumentTab(w);
    lastDirOpenSave = wasDir;
    return false;
  }
  qucs_s::git::Tracker::instance()->refresh(s);
  if (wasNamed.isEmpty())
    qucs_s::autosave::removeUntitled(docIndex, schematicIn(w) != nullptr);   // it was untitled before
  qucs_s::autosave::remove(s);
  if (dynamic_cast<Schematic *>(Doc) != nullptr) syncProjectLibraries();

  // It's assumed that *.sym files contain *only* a symbol
  // definition. We don't want these files to be subject
  // of any activities or "optimizations" which may change
  // the symbol.
  if (!Doc->getDocName().endsWith(".sym")) {
    updatePortNumber(Doc, n);
  }

  slotUpdateTreeview();
  updateRecentFilesList(s);
  // A conversation pinned to it follows it.
  if (claudeTabs != nullptr && !wasNamed.isEmpty()) claudeTabs->documentRenamed(wasNamed, s);
  return true;
}

void QucsApp::documentsMoved(const QStringList &from, const QStringList &to)
{
  for (QucsDoc *doc : allDocuments()) {
    const QString was = doc->getDocName();
    if (was.isEmpty()) continue;
    for (qsizetype i = 0; i < from.size() && i < to.size(); ++i) {
      const QString moved = QDir::cleanPath(from.at(i));
      QString now;
      if (was == moved) now = to.at(i);
      else if (was.startsWith(moved + QLatin1Char('/'))) now = to.at(i) + was.mid(moved.size());   // in a folder moved
      else continue;
      doc->setName(now);
      QWidget *w = documentWidget(doc);
      titleDocumentTab(w);
      if (claudeTabs != nullptr) claudeTabs->documentRenamed(was, now);
      break;
    }
  }
}

void QucsApp::documentsTrashed(const QStringList &documents)
{
  // Each closed from its own pane; unchanged, so without a question.
  ContextMenuTabWidget *active = DocumentTab;
  for (QucsDoc *doc : allDocuments()) {
    if (doc->getDocChanged() || !documents.contains(doc->getDocName())) continue;
    QWidget *w = documentWidget(doc);
    ContextMenuTabWidget *pane = paneOf(w);
    if (pane == nullptr) continue;
    setActivePane(pane);
    closeFile(pane->indexOf(w));
  }
  if (panes().contains(active)) setActivePane(active);
}

// --------------------------------------------------------------
void QucsApp::slotFileSaveAs()
{
  statusBar()->showMessage(tr("Saving file under new filename..."));
  DocumentTab->blockSignals(true);   // no user interaction during the time
  slotHideEdit(); // disable text edit of component property

  if(!saveAs()) {
    DocumentTab->blockSignals(false);
    statusBar()->showMessage(tr("Saving aborted"), 3000);
    return;
  }

  DocumentTab->blockSignals(false);
  statusBar()->clearMessage();

  // refresh the schematic file path
  slotRefreshSchPath();

  if(!ProjName.isEmpty())
    slotUpdateTreeview();
}


// --------------------------------------------------------------
void QucsApp::slotFileSaveAll()
{
  statusBar()->showMessage(tr("Saving all files..."));
  slotHideEdit(); // disable text edit of component property
  DocumentTab->blockSignals(true);   // no user interaction during the time

  // Every document in every pane. An untitled one is made current (its
  // pane active) for the Save-as dialog; the active pane is restored after.
  ContextMenuTabWidget *activeBefore = DocumentTab;
  const int currentBefore = DocumentTab->currentIndex();
  for (ContextMenuTabWidget *pane : panes()) {
    pane->blockSignals(true);
    for (int i = 0; i < pane->count(); ++i) {
      QWidget *w = pane->widget(i);
      QucsDoc *Doc = docIn(w);
      if (Doc == nullptr || isPdfDocument(w) || isLayoutDocument(w) || isImageDocument(w) || isPresentationDocument(w) || isWordDocument(w)) continue;   // a PDF, a layout, a picture, a presentation, a Word document: only read
      // Unchanged, and its file there: nothing to write. (Written anyway, every
      // file open was given a new date, and an RF 2.5D model read its layout
      // and made its mesh again.) One with no file yet, or whose file has
      // gone, is saved as before.
      if (!Doc->getDocChanged() && !Doc->getDocName().isEmpty() && QFileInfo::exists(Doc->getDocName())) continue;
      if(Doc->getDocName().isEmpty()) {  // make document the current ?
        setActivePane(pane);
        pane->setCurrentIndex(i);
      }
      if (saveFile(Doc)) { // Hack! TODO: Maybe it's better to let slotFileChanged()
        setDocumentChanged(w, false); // know about Tab number?
      }
    }
    pane->blockSignals(false);
  }
  if (panes().contains(activeBefore)) {
    setActivePane(activeBefore);
    if (currentBefore >= 0 && currentBefore < activeBefore->count())
      activeBefore->setCurrentIndex(currentBefore);
  }

  DocumentTab->blockSignals(false);
  // Call update() to update subcircuit symbols in current Schematic document.
  // TextDoc has no viewport, it needs no update.
  QString tabType = DocumentTab->currentWidget()->metaObject()->className();

  if (tabType == "Schematic") {
    ((Q3ScrollView*)DocumentTab->currentWidget())->viewport()->update();
  }
  statusBar()->clearMessage();

  // refresh the schematic file path
  slotRefreshSchPath();
  slotUpdateTreeview();
}

// --------------------------------------------------------------
// Close the currently active file tab
void QucsApp::slotFileClose()
{
    // Using file index -1 closes the currently active file window
    closeFile(-1);
}

// --------------------------------------------------------------
// Close the file tab specified by its index
void QucsApp::slotFileClose(int index)
{
    // Call closeFile with a specific tab index
    closeFile(index);
    // Reset Tunerdialog
    if (TuningMode) tunerDia->slotResetTunerDialog();
}

// --------------------------------------------------------------
// Common function to close a file tab specified by its index
// checking for changes in the file before doing so. If called
// index == -1, the active document will be closed
void QucsApp::closeFile(int index)
{
    statusBar()->showMessage(tr("Closing file..."));

    slotHideEdit(); // disable text edit of component property

    if (index < 0)
      index = DocumentTab->currentIndex();
    QucsDoc *Doc = getDoc(index);
    if (Doc == nullptr)
      return;
    const QString closingName = Doc->getDocName();
    const bool closingSchematic = schematicIn(DocumentTab->widget(index)) != nullptr;
    const QString closingTitle = DocumentTab->tabText(index).replace(QLatin1String("&&"), QLatin1String("&"));
    // Still running: kept running without its tab, stopped, or not closed
    // (qucs_runs.cpp). Kept, nothing is lost - its changes neither.
    const RunningChoice running = askAboutRunning({Doc});
    if (running == RunningChoice::Cancel) {
      statusBar()->clearMessage();
      return;
    }
    const bool keepRunning = running == RunningChoice::Keep;
    if(Doc->getDocChanged() && !keepRunning) {
      switch(QMessageBox::warning(this,tr("Closing Qucs document"),
        tr("The document contains unsaved changes!\n")+
        tr("Do you want to save the changes before closing?"),
        QMessageBox::Save|QMessageBox::Discard|QMessageBox::Cancel)) {
        case QMessageBox::Save : slotFileSave();
                 break;
        case QMessageBox::Cancel : return;
        default: break;
      }
    }

    const int docIndex = allDocuments().indexOf(Doc);   // as autosaveAll() numbers it
    // The pane it is in, kept: as its tab goes, the focus can move to a
    // document in another pane, and make that pane the active one.
    ContextMenuTabWidget *pane = DocumentTab;
    // The maximized pane's last document: the panels come back.
    if (pane->count() == 1 && pane == a_maximizedPane) setDocumentMaximized(false);
    pane->removeTab(index);
    view->forgetDocumentElements();
    // (A multiphysics model waited for - a tool waiting on its geometry,
    // built in the background, or on its solve, the window going on -: its
    // work stopped, let go once the wait is over, not deleted under it.)
    if (keepRunning)
      keepRunningWithoutTab(Doc, closingTitle);   // (its autosave copy kept: its changes are not saved)
    else if (Doc->beingWaitedFor())
      Doc->closeWhenFree();
    else
      delete Doc;
    if (!keepRunning) {
      misc::releaseFreedMemory();   // (its parts' memory, offered back to the system)
      // Saved or discarded on purpose: the autosave copy is obsolete.
      if (closingName.isEmpty())
        qucs_s::autosave::removeUntitled(docIndex, closingSchematic);
      else
        qucs_s::autosave::remove(closingName);
      if (a_runs != nullptr) a_runs->noteClosed(closingName, closingTitle);   // (Reopen Closed Tab)
    }

    if(pane->count() < 1) {        // if no document left ...
      if (panes().size() > 1) {    // ... the pane goes, a neighbour takes over
        removePane(pane);
      } else {                     // ... create an untitled
        Schematic *d = new Schematic(this, "");
        addDocumentTab(d);
        DocumentTab->setCurrentIndex(0);
      }
    }

    statusBar()->clearMessage();
}


bool QucsApp::closeAllFiles(int exceptTab)
{
  // Every document in every pane, but the one to keep (a tab of the
  // active pane). The panes left empty go too, except the keeper's -
  // or, with nothing kept, the active one, where the caller's untitled
  // document then opens.
  QucsDoc *docToKeep = exceptTab >= 0 ? getDoc(exceptTab) : nullptr;
  const QList<QucsDoc *> docs = allDocuments();
  if (docs.isEmpty()) {
    return true;  // no documents to close
  }

  // Those still running: kept running without their tabs (their changes
  // kept with them, not asked about), stopped, or nothing closed.
  QList<QucsDoc *> closing;
  for (QucsDoc *doc : docs)
    if (doc != docToKeep) closing << doc;
  const RunningChoice running = askAboutRunning(closing);
  if (running == RunningChoice::Cancel) return false;
  QSet<QucsDoc *> keptRunning;
  if (running == RunningChoice::Keep)
    for (QucsDoc *doc : std::as_const(closing))
      if (a_runs->isBusy(doc)) keptRunning.insert(doc);

  SaveDialog *sd = new SaveDialog(this);
  sd->setApp(this);
  for (QucsDoc *doc : docs)
    if (doc->getDocChanged() && doc != docToKeep && !keptRunning.contains(doc))
      sd->addUnsavedDoc(doc);
  int Result = SaveDialog::DontSave;
  if(!sd->isEmpty())
    Result = sd->exec();
  delete sd;
  if(Result == SaveDialog::AbortClosing)
    return false;

  // As closeFile() does: the property editor may sit in a closing
  // document's canvas, which would take it along (and editText dangled)
  slotHideEdit();
  view->forgetDocumentElements();
  // A document that opened a dialog of its own is inside that dialog's
  // event loop, below this call on the stack, and such a dialog is often a
  // local object of the call that opened it: freeing the document now frees
  // what that call owns, and the program is killed for freeing a pointer it
  // never allocated. Such a document is freed once
  // its own call has returned; the others as before.
  for (QucsDoc *doc : docs)
    if (doc != docToKeep) {
      QWidget *w = documentWidget(doc);
      ContextMenuTabWidget *pane = paneOf(w);
      const QString title = pane != nullptr ? pane->tabText(pane->indexOf(w)).replace(QLatin1String("&&"), QLatin1String("&")) : QString();
      if (keptRunning.contains(doc)) {
        if (pane != nullptr) pane->removeTab(pane->indexOf(w));
        keepRunningWithoutTab(doc, title);
        continue;
      }
      if (a_runs != nullptr && !a_runs->quitting()) a_runs->noteClosed(doc->getDocName(), title);   // (Reopen Closed Tab)
      // (A model a tool still waits on: its tab taken away, and it deleted
      //  once the wait is over, not under it.)
      if (doc->beingWaitedFor()) {
        if (pane != nullptr) pane->removeTab(pane->indexOf(w));
        doc->closeWhenFree();
      } else if (doc->inADialog()) {
        w->deleteLater();
      } else {
        delete doc;
      }
    }

  ContextMenuTabWidget *stay = docToKeep != nullptr ? paneOf(documentWidget(docToKeep)) : DocumentTab;
  const QList<ContextMenuTabWidget *> all = panes();
  if (stay == nullptr || !all.contains(stay)) stay = all.first();
  for (ContextMenuTabWidget *pane : all)
    if (pane != stay && pane->count() == 0)
      removePane(pane);
  // The maximized pane emptied (Close All): the panels come back. With a
  // document kept (Close all but this), it stays maximized.
  if (stay == a_maximizedPane && stay->count() == 0) setDocumentMaximized(false);
  setActivePane(stay);

  switchEditMode(true);   // set schematic edit mode
  return true;
}


/**
 * @brief close Tabs in a specified range, optionally skipping a specified one
 * @param startTab first tab to be closed
 * @param stoptTab last tab to be closed
 * @param exceptTab tab to leave open, none if not specified
 */
bool QucsApp::closeTabsRange(int startTab, int stopTab, int exceptTab)
{
  if (stopTab < startTab)
    return false;
  // document to keep open, if any
  QucsDoc *docToKeep = nullptr;
  if (exceptTab >= 0) {
    docToKeep = getDoc(exceptTab);
  }

  SaveDialog *sd = new SaveDialog(this);
  sd->setApp(this);
  Q_ASSERT(startTab >= 0);
  Q_ASSERT(stopTab < DocumentTab->count());

  // Those still running: kept running without their tabs, stopped, or
  // nothing closed (as closeAllFiles()).
  QList<QucsDoc *> closing;
  for (int i = startTab; i <= stopTab; ++i)
    if (getDoc(i) != docToKeep) closing << getDoc(i);
  const RunningChoice running = askAboutRunning(closing);
  if (running == RunningChoice::Cancel) {
    delete sd;
    return false;
  }
  QSet<QucsDoc *> keptRunning;
  if (running == RunningChoice::Keep)
    for (QucsDoc *doc : std::as_const(closing))
      if (a_runs->isBusy(doc)) keptRunning.insert(doc);

  for(int i=startTab; i <= stopTab; ++i) {
    QucsDoc *doc = getDoc(i);
    if ((doc->getDocChanged()) && (doc != docToKeep) && !keptRunning.contains(doc))
      sd->addUnsavedDoc(doc);
  }
  int Result = SaveDialog::DontSave;
  if(!sd->isEmpty())
    Result = sd->exec();
  delete sd;
  if(Result == SaveDialog::AbortClosing)
    return false;
  // remove documents - the property editor out of their canvas first, as
  // in closeFile()
  slotHideEdit();
  view->forgetDocumentElements();
  QucsDoc *doc = nullptr;
  QucsDoc *stopDoc = getDoc(stopTab);
  int i = 0;
  do {
    doc = getDoc(startTab+i);
    const QString title = DocumentTab->tabText(startTab + i).replace(QLatin1String("&&"), QLatin1String("&"));
    if (doc == docToKeep) {
      i++; // skip to next doc
    } else if (keptRunning.contains(doc)) {
      DocumentTab->removeTab(startTab + i);   // (the next comes to this index, as when one is deleted)
      keepRunningWithoutTab(doc, title);
    } else {
      if (a_runs != nullptr) a_runs->noteClosed(doc->getDocName(), title);   // (Reopen Closed Tab)
      if (doc->beingWaitedFor()) {   // (as in closeAllFiles())
        DocumentTab->removeTab(startTab + i);
        doc->closeWhenFree();
      } else {
        delete doc;
      }
    }
  } while (doc != stopDoc);

  return true;
}
/**
 * @brief close all documents to the left of the specified one
 * @param index reference tab
 */
bool QucsApp::closeAllLeft(int index)
{
  return closeTabsRange(0, index-1);
}

/**
 * @brief close all documents to the right of the specified one
 * @param index reference tab
 */
bool QucsApp::closeAllRight(int index)
{
  return closeTabsRange(index+1, DocumentTab->count()-1);
}


void QucsApp::slotFileExamples() {
  statusBar()->showMessage(tr("Open example…"));

  auto exampleFile =
      QFileDialog::getOpenFileName(this, tr("Select example schematic"),
                                   QucsSettings.ExamplesDir, QucsFileFilter);

  if (exampleFile.isEmpty()) {
      statusBar()->showMessage(tr("Open example canceled"), 2000);
      return;
  }

  gotoPage(exampleFile);
  statusBar()->clearMessage();
}

void QucsApp::slotHelpTutorial()
{
  // pass the QUrl representation of a local file
  QUrl url = QUrl::fromLocalFile(QDir::cleanPath(QucsSettings.DocDir + "/tutorial/" + QObject::sender()->objectName()));
  QDesktopServices::openUrl(url);
}

void QucsApp::slotHelpTechnical()
{
  // pass the QUrl representation of a local file
  QUrl url = QUrl::fromLocalFile(QDir::cleanPath(QucsSettings.DocDir + "/technical/" + QObject::sender()->objectName()));
  QDesktopServices::openUrl(url);
}

void QucsApp::slotHelpReport()
{
  // pass the QUrl representation of a local file
  QUrl url = QUrl::fromLocalFile(QDir::cleanPath(QucsSettings.DocDir + "/report/" + QObject::sender()->objectName()));
  QDesktopServices::openUrl(url);
}



// --------------------------------------------------------------
// Is called when another document is selected via the TabBar.
void QucsApp::slotChangeView()
{
  QWidget *w = DocumentTab->currentWidget();
  editText->setHidden (true); // disable text edit of component property
  // The Python toolbar: shown for a script, and its problems listed.
  updatePythonToolbar();
  if (auto *py = qobject_cast<PythonDoc *>(w); py != nullptr && py->checked())
    messageDock->showTextProblems(py, py->diagnostics(), py->checkedBy(), false, py->lastCheck().failure);
  if (auto *xml = qobject_cast<XmlDoc *>(w))
    messageDock->showTextProblems(xml, xml->diagnostics(), tr("XML"), false);
  // The Multiphysics panel: the tree of the model in front, if one is.
  if (a_multiphysicsPanel != nullptr) a_multiphysicsPanel->setDocument(qobject_cast<MultiphysicsDoc *>(w));
  // The RF 2.5D panel: the same, for a model of its own.
  if (a_rf25Panel != nullptr) a_rf25Panel->setDocument(qobject_cast<RF25Doc *>(w));
  // The Multiphysics 3D panel: a 3D model's.
  if (a_multiphysics3DPanel != nullptr) a_multiphysics3DPanel->setDocument(qobject_cast<Multiphysics3DDoc *>(w));
  QucsDoc * Doc = docIn(w);
  if(w==nullptr || Doc==nullptr)return;
  // for text documents
  if (isTextDocument (w)) {
    // update menu entries, etc. if necessary
    magAll->setDisabled(true);
    magSel->setDisabled(true);
    if(cursorLeft->isEnabled())
      switchSchematicDoc (false);
    // After a PDF, too - not for a Python script: it has no skeleton, and
    // its Ctrl+Space is the completions' (the Python menu).
    insEntity->setEnabled(qobject_cast<PythonDoc *>(w) == nullptr);
    buildModule->setEnabled(true);
    editCopyImage->setEnabled(false);   // (after a picture)
    filePrintFit->setEnabled(false);
  }
  // for PDF documents: read; View All fits a page, Zoom to Selection the
  // width; for spreadsheets: cells; for a picture: Copy as Image copies
  // it, Print Fit prints it as large as the page goes
  else if (isPdfDocument (w) || isSheetDocument (w) || isArchiveDocument (w) || isLayoutDocument (w)
           || isImageDocument (w) || isMultiphysicsDocument (w) || isRf25Document (w) || isMultiphysics3DDocument (w)
           || isPresentationDocument (w) || isWordDocument (w)) {
    magAll->setDisabled(false);
    magSel->setDisabled(false);
    if(cursorLeft->isEnabled())
      switchSchematicDoc (false);
    insEntity->setEnabled(false);
    buildModule->setEnabled(false);
    editCopyImage->setEnabled(isImageDocument(w));
    filePrintFit->setEnabled(isImageDocument(w));
  }
  // for schematic documents
  else if (Schematic *d = schematicIn(w)) {
    magAll->setDisabled(false);
    magSel->setDisabled(false);
    // already in schematic?
    if(cursorLeft->isEnabled()) {
      // which mode: schematic or symbol editor ?
      if((CompChoose->count() > 1) == d->getSymbolMode())
        changeSchematicSymbolMode (d);
    }
    else {
      switchSchematicDoc(true);
      changeSchematicSymbolMode(d);
    }
  }
  updateGridAction();   // (a schematic's, the layouts', or none)
  updateCursorValuesAction();

  Doc->becomeCurrent(true);
  if (a_status != nullptr)   // not yet while the window is being built
    a_status->documentChanged();
  if (claudeTabs != nullptr)
    claudeTabs->refreshDocument();

//  TODO proper window title
//  QFileInfo Info (Doc-> getDocName());
//
//  if (!ProjName.isEmpty()) {
//    QDir parentDir = QucsSettings.QucsWorkDir;
//    parentDir.cdUp();
//    setWindowTitle(tr("Project: ") + ProjName + " (" + parentDir.absolutePath() + ") "
//                   + windowTitle);
//  } else {
//    setWindowTitle(Info.fileName() + " (" + Info.filePath() +") - " + windowTitle);
//  }

  HierarchyHistory.clear();
  popH->setEnabled(false);
}

// --------------------------------------------------------------
void QucsApp::slotFileSettings ()
{
  editText->setHidden (true); // disable text edit of component property

  QWidget * w = DocumentTab->currentWidget ();
  if (isPdfDocument (w) || isSheetDocument (w) || isArchiveDocument (w) || isLayoutDocument (w)
      || isImageDocument (w) || isMultiphysicsDocument (w) || isRf25Document (w) || isMultiphysics3DDocument (w)
      || isPresentationDocument (w) || isWordDocument (w)) return;   // nothing to set
  if (qobject_cast<PythonDoc *> (w)) {
    statusBar()->showMessage(tr("A Python script has no document settings: the Python toolbar chooses the Python it "
                                "runs with."), 5000);
    return;
  }
  if (isTextDocument (w)) {
    QucsDoc * Doc = (QucsDoc *) ((TextDoc *) w);
    QString ext = Doc->fileSuffix ();
    // Octave properties
    if (ext == "m" || ext == "oct") {
    }
    // Verilog-A properties
    else if (ext == "va") {
      VASettingsDialog * d = new VASettingsDialog ((TextDoc *) w);
      d->exec ();
    }
    // VHDL and Verilog-HDL properties
    else {
      DigiSettingsDialog * d = new DigiSettingsDialog ((TextDoc *) w);
      d->exec ();
    }
  }
  // schematic properties
  else if (Schematic *sch = schematicIn (w)) {
    SettingsDialog * d = new SettingsDialog (sch);
    d->exec ();

    // TODO: It would be better to emit a signal to notify all subscribers
    // that the diagram settings have changed.
    updateGridAction();
  }
}

// --------------------------------------------------------------
void QucsApp::slotApplSettings()
{
  slotHideEdit(); // disable text edit of component property

  QucsSettingsDialog *d = new QucsSettingsDialog(this);
  d->exec();
  updateConsolePrograms();   // the Python interpreter may have changed
  Content->applyRefreshSettings();
  // The workspace may have moved: Claude goes along, unless it works
  // in a folder of the user's choosing.
  claudeTabs->setDefaultDirectory(QucsSettings.qucsWorkspaceDir.absolutePath());
  fileBrowser->setHomePath(QucsSettings.qucsWorkspaceDir.absolutePath());
}

// --------------------------------------------------------------
void QucsApp::slotExportSettings()
{
  slotHideEdit();
  const QString title = tr("Export Settings");
  const QString folder = lastDir.isEmpty() ? QDir::homePath() : lastDir;
  QString path = misc::saveFileName(this, title, QDir(folder).filePath(QStringLiteral("qucs-s-settings.json")),
                                              tr("Qucs-S settings (*.json);;All files (*)"));
  if (path.isEmpty()) return;
  if (QFileInfo(path).suffix().isEmpty()) path += QStringLiteral(".json");
  lastDir = QFileInfo(path).absolutePath();
  QString error;
  if (!exportSettingsTo(path, &error)) {
    QMessageBox::critical(this, title, tr("The settings cannot be written to %1.\n%2")
                                           .arg(QDir::toNativeSeparators(path), error));
    return;
  }
  QMessageBox::information(this, title,
                           tr("The settings are in %1.\n\nFile > Import Settings takes them in, here or on "
                              "another computer. Where the windows were, the recent files and the last folders "
                              "are not in it.")
                               .arg(QDir::toNativeSeparators(path)));
}

bool QucsApp::exportSettingsTo(const QString &path, QString *error)
{
  saveApplSettings();   // what the application holds, in the store
  return qucs_s::settingsio::exportTo(path, error);
}

void QucsApp::slotImportSettings()
{
  slotHideEdit();
  const QString path = QFileDialog::getOpenFileName(this, tr("Import Settings"),
                                                    lastDir.isEmpty() ? QDir::homePath() : lastDir,
                                                    tr("Qucs-S settings (*.json);;All files (*)"));
  if (path.isEmpty()) return;
  lastDir = QFileInfo(path).absolutePath();
  importSettingsFrom(path);
}

bool QucsApp::importSettingsFrom(const QString &path, bool ask, QString *report)
{
  namespace settingsio = qucs_s::settingsio;
  const QString title = tr("Import Settings");
  const auto native = [](const QString &p) { return QDir::toNativeSeparators(p); };
  const auto fail = [&](const QString &text) {
    if (report != nullptr) *report = text;
    if (ask) QMessageBox::critical(this, title, text);
    return false;
  };

  settingsio::Import import;
  QString error;
  if (!settingsio::read(path, import, &error))
    return fail(tr("%1 cannot be imported.\n%2").arg(native(path), error));
  // The store as the application has it: what the file replaces is
  // worked out against it again, and the backup holds it all.
  saveApplSettings();
  if (!settingsio::read(path, import, &error))
    return fail(tr("%1 cannot be imported.\n%2").arg(native(path), error));
  const QString workspaceBefore = QucsSettings.qucsWorkspaceDir.absolutePath();
  const QString workspace = import.set.value(QStringLiteral("QucsHomeDir")).toString();
  const bool moves = !workspace.isEmpty()
                     && QDir(workspace).canonicalPath() != QDir(workspaceBefore).canonicalPath();

  if (ask) {
    QStringList info;
    if (!import.source.isEmpty())
      info << (import.count == 1 ? tr("Exported from %1; one setting.").arg(import.source)
                                 : tr("Exported from %1; %2 settings.").arg(import.source).arg(import.count));
    info << tr("They replace yours, which are saved first in %1: import that file to have them back.")
                .arg(native(settingsio::backupDirectory()));
    if (moves)
      info << tr("The workspace becomes %1: the open documents are closed, asking about unsaved changes first.")
                  .arg(native(workspace));
    if (!import.programs.isEmpty())
      info << tr("The programs Qucs-S runs become:") + QStringLiteral("\n    ")
                  + import.programs.join(QStringLiteral("\n    "));
    if (!import.kept.isEmpty())
      info << (import.kept.size() == 1 ? tr("One of them is not taken, yours stays (Show Details).")
                                       : tr("%1 of them are not taken, yours stay (Show Details).")
                                             .arg(import.kept.size()));
    QMessageBox box(QMessageBox::Question, title,
                    tr("Take in the settings in %1?").arg(QFileInfo(path).fileName()), QMessageBox::Cancel, this);
    box.setInformativeText(info.join(QStringLiteral("\n\n")));
    if (!import.kept.isEmpty()) box.setDetailedText(import.kept.join(QLatin1Char('\n')));
    QPushButton *go = box.addButton(tr("Import"), QMessageBox::AcceptRole);
    box.setDefaultButton(go);
    box.exec();
    if (box.clickedButton() != go) return false;
  }

  const QString saved = settingsio::backup(&error);
  if (saved.isEmpty())
    return fail(tr("Nothing was imported: your settings could not be saved first.\n%1").arg(error));

  // What takes effect at the next start, as it was.
  const QList<std::pair<QString, QString>> atStart = {
      {QStringLiteral("Language"), tr("the language")},
      {QStringLiteral("font"), tr("the schematic font")},
      {QStringLiteral("appFont"), tr("the application font")},
      {QStringLiteral("textFont"), tr("the text document font")},
      {QStringLiteral("AllowFlexibleWires"), tr("flexible wires")}};
  QVariantList before;
  for (const auto &[key, name] : atStart) before << QucsSettingsFile().value(key);

  settingsio::apply(import);
  QStringList notes = applyImportedSettings(workspaceBefore, moves ? workspace : QString());

  QStringList restart;
  for (int i = 0; i < atStart.size(); ++i)
    if (QucsSettingsFile().value(atStart.at(i).first) != before.at(i)) restart << atStart.at(i).second;
  if (!restart.isEmpty())
    notes << tr("At the next start: %1.").arg(restart.join(QStringLiteral(", ")));
  if (!import.kept.isEmpty())
    notes << tr("Not taken, yours stay:") + QStringLiteral("\n    ")
                 + import.kept.join(QStringLiteral("\n    "));
  notes << tr("Your previous settings: %1").arg(native(saved));

  const QString done = tr("The settings of %1 are in use.").arg(QFileInfo(path).fileName());
  if (report != nullptr) *report = done + QStringLiteral("\n\n") + notes.join(QStringLiteral("\n\n"));
  if (ask) {
    QMessageBox box(QMessageBox::Information, title, done, QMessageBox::Ok, this);
    box.setInformativeText(notes.join(QStringLiteral("\n\n")));
    box.exec();
  }
  return true;
}

QStringList QucsApp::applyImportedSettings(const QString &workspaceBefore, const QString &workspace)
{
  QStringList notes;
  // Read again; the workspace and the open project stay until switched.
  const QDir workDir = QucsSettings.QucsWorkDir;
  loadSettings();
  QucsSettings.qucsWorkspaceDir.setPath(workspaceBefore);
  QucsSettings.QucsWorkDir = workDir;
  if (!workspace.isEmpty() && !switchWorkspace(workspace)) {
    notes << tr("The workspace stays %1: the documents were not closed.")
                 .arg(QDir::toNativeSeparators(workspaceBefore));
    _settings::Get().setItem<QString>("QucsHomeDir", QucsSettings.qucsWorkspaceDir.canonicalPath());
  }

  // The look: the style, the theme and all that follows it, the paper,
  // the grid, the toolbars.
  qucs_s::apptheme::setNativeStyle(_settings::Get().item<QString>("AppStyle"));
  applyTheme(QucsSettings.Theme);
  applyGridSetting();
  setToolbarsLocked(QucsSettings.LockToolbars);
  const QColor grid = _settings::Get().item<QColor>("GridColor");
  for (QucsDoc *doc : allDocuments())
    if (Schematic *sch = schematicIn(documentWidget(doc))) sch->setGridColor(grid);

  // The editors, the projects, the Content panel, the docks' programs.
  applySyntaxSettings();
  applyProjectSettings();
  Content->applyRefreshSettings();
  updateConsolePrograms();
  const QString home = QucsSettings.qucsWorkspaceDir.absolutePath();
  claudeTabs->setDefaultDirectory(home);
  fileBrowser->setHomePath(home);

  // The simulators, the folders searched for subcircuits. (None found:
  // said in the report, not in a box over it.)
  if (!fillSimulatorsComboBox(false))
    notes << tr("No simulator was found at the paths these settings give: Simulation > Simulator Settings sets them.");
  simConsole->applyHostSetting();
  updatePathList(QStringList(qucsPathList));
  fillLibrariesTreeView();   // (the library search paths, as imported)
  // The components panel: its parts and their icons drawn as the settings
  // say new parts are (Component symbols).
  refreshComponentsPanel();

  // The shortcuts: the defaults, and those the settings change.
  QucsShortcutManager &shortcuts = QucsShortcutManager::instance();
  shortcuts.resetToDefaults();
  shortcuts.loadFromSettings();

  // Claude Code.
  const bool gitStatus = QucsSettingsFile().value(QStringLiteral("ClaudeCode/gitStatus"), true).toBool();
  if (gitStatus != ClaudeGitBar::isOn()) ClaudeGitBar::setOn(gitStatus);
  for (ClaudeCodePanel *panel : claudeTabs->panels()) panel->reloadSettings();
  // The names of files, cut as the settings say.
  titleFileNames();

  readProjects();
  slotUpdateTreeview();
  repaint();
  return notes;
}

// --------------------------------------------------------------
void QucsApp::toggleClaudeCode()
{
  // A conversation behind the others that waits for permission comes
  // forward first.
  ClaudeCodePanel *waiting = claudeTabs->needingAttention();
  if (claudeDock->isVisible() && !claudeDock->visibleRegion().isEmpty()) {
    if (waiting != nullptr && waiting != claudeTabs->current()) {
      claudeTabs->showConversation(waiting);
      return;
    }
    claudeDock->hide();
    return;
  }
  claudeDock->show();
  claudeDock->raise();
  if (waiting != nullptr) claudeTabs->showConversation(waiting);
  claudeTabs->focusComposer();
}

void QucsApp::reloadChangedFiles(const QStringList &files)
{
  // Not under a dialog waiting for an answer (editing a part of one of
  // them, say): loading again frees what it holds. Once it is closed.
  if (QApplication::activeModalWidget() != nullptr) {
    QTimer::singleShot(300, this, [this, files] { reloadChangedFiles(files); });
    return;
  }
  for (const QString &file : files) {
    const QString canonical = QFileInfo(file).canonicalFilePath();
    if (canonical.isEmpty()) continue;   // gone again
    for (QucsDoc *doc : allDocuments()) {
      if (doc->getDocName().isEmpty() || QFileInfo(doc->getDocName()).canonicalFilePath() != canonical) continue;
      const QString name = QFileInfo(file).fileName();
      if (doc->getDocChanged()) {
        claudeTabs->addNote(tr("%1 has unsaved changes in Qucs-S, so it was not loaded again: the window shows those, "
                               "not Claude's; saving it asks before writing over Claude's.").arg(name));
        tellClaudeNotLoaded(name);
        break;
      }
      // The edit is that conversation's (its Write or Edit), to the tools.
      const quint64 editor = QucsDoc::editor();
      const quint64 by = claudeTabs->reportingCaller();
      QucsDoc::setEditor(by != 0 ? by : QucsDoc::kOnDisk);
      const Reloaded how = reloadFromDisk(doc);
      QucsDoc::setEditor(editor);
      if (how == Reloaded::Yes) claudeTabs->addNote(tr("%1 loaded again with Claude's changes.").arg(name));
      else if (how == Reloaded::Failed) claudeTabs->addNote(tr("%1 could not be read again: the tab keeps what it had.").arg(name));
      else if (how == Reloaded::InConflict) {
        claudeTabs->addNote(keptInConflictText(name));
        if (auto *control = findChild<QucsControl *>()) control->noteForConversations(keptInConflictText(name));
      }
      break;
    }
  }
  if (a_status != nullptr) a_status->scheduleRefresh();
}

// A file changed on disk and not loaded again, as the document has unsaved
// changes: Claude is told with its next Qucs-S tool's result - an edit of
// its with Write, Edit or Bash was otherwise not shown, without a word.
void QucsApp::tellClaudeNotLoaded(const QString &name)
{
  if (auto *control = findChild<QucsControl *>())
    control->noteForConversations(
        tr("%1 was changed on disk but not loaded again: it has unsaved changes in Qucs-S, so the window shows those, "
           "not the file (a save there asks before writing over the file). Change it with the Qucs-S tools, or ask the "
           "user to save or discard those changes first.").arg(name));
}

bool QucsApp::reloadDocument(QucsDoc *doc)
{
  bool loaded = false;
  if (auto *schematic = dynamic_cast<Schematic *>(doc)) {
    // Loaded as a schematic; back to its symbol when that was being
    // edited (a .sym file is nothing else).
    const bool symbol = schematic->getSymbolMode();
    const bool current = schematic == currentSchematic();
    if (current) slotHideEdit();   // (the component edited goes)
    loaded = schematic->load();
    // Its diagrams are new either way - read, or what it held put back -
    // and their traces have no data: read it, as opening the file does.
    // load()'s becomeCurrent(false) does not, nor the one below (only for
    // the symbol, and not for a tab behind another), and the page came
    // back blank until Reload Simulation Data.
    // (load() left the schematic's lists in use: the symbol comes after.)
    schematic->reloadGraphs();
    if (symbol) {   // (also when the file did not read: what it held is back)
      schematic->switchPaintMode();
      if (current) changeSchematicSymbolMode(schematic);
      schematic->becomeCurrent(current);
    }
    // Loading made it the menus' document; the one in front is again.
    if (!current)
      if (Schematic *front = currentSchematic()) front->becomeCurrent(false);
    schematic->viewport()->update();
  } else if (auto *text = dynamic_cast<TextDoc *>(doc)) {
    // Where the user was: the cursor, and what was in sight.
    const int position = text->textCursor().position();
    const int scroll = text->verticalScrollBar()->value();
    loaded = text->reload();
    if (loaded) {
      QTextCursor cursor = text->textCursor();
      cursor.setPosition(std::min(position, text->document()->characterCount() - 1));
      text->setTextCursor(cursor);
      text->verticalScrollBar()->setValue(scroll);
    }
  } else if (auto *sheet = dynamic_cast<SheetDoc *>(doc)) {
    loaded = sheet->reload();   // (the sheet and the cell in front kept)
#ifdef QUCS_HAVE_QTPDF
  } else if (auto *pdf = dynamic_cast<PdfDoc *>(doc)) {
    loaded = pdf->reload();
#endif
  } else if (auto *zip = dynamic_cast<ZipDoc *>(doc)) {
    misc::ErrorCapture quiet;   // (half written: no box - it is read when it is whole)
    loaded = zip->load();
  } else if (auto *model = dynamic_cast<MultiphysicsDoc *>(doc)) {
    loaded = model->reload();   // (its view kept; the steps of Undo gone)
  } else if (auto *rf = dynamic_cast<RF25Doc *>(doc)) {
    loaded = rf->reload();      // (the node chosen kept; the steps of Undo gone)
  } else if (auto *model3 = dynamic_cast<Multiphysics3DDoc *>(doc)) {
    loaded = model3->reload();  // (its view kept; the steps of Undo gone)
  } else if (auto *layout = dynamic_cast<LayoutDoc *>(doc)) {
    loaded = layout->reload();   // (in the background, the cell and view kept)
  } else if (auto *image = dynamic_cast<ImageDoc *>(doc)) {
    loaded = image->reload();   // (the zoom, the turns, the frame kept)
  } else if (auto *deck = dynamic_cast<PptxDoc *>(doc)) {
    loaded = deck->reload();   // (the slide and the zoom kept)
  } else if (auto *word = dynamic_cast<DocxDoc *>(doc)) {
    loaded = word->reload();   // (the page and the zoom kept)
  }
  return loaded;
}

QucsApp::Reloaded QucsApp::reloadFromDisk(QucsDoc *doc)
{
  const QFileInfo info(doc->getDocName());
  const QString key = info.canonicalFilePath();
  const QDateTime stamp = info.lastModified();
  if (const auto it = a_notReloaded.constFind(key); it != a_notReloaded.cend() && it->first == stamp) return Reloaded::AsBefore;
  a_notReloaded.remove(key);
  // git's conflict marks read as a schematic: unknown components - asked
  // about, then a document half read. Kept as it is.
  if (dynamic_cast<Schematic *>(doc) != nullptr && qucs_s::git::hasConflictMarkers(info.filePath())) {
    a_notReloaded.insert(key, {stamp, Reloaded::InConflict});
    if (a_status != nullptr) a_status->scheduleRefresh();
    return Reloaded::InConflict;
  }
  if (reloadDocument(doc)) return Reloaded::Yes;
  a_notReloaded.insert(key, {stamp, Reloaded::Failed});
  return Reloaded::Failed;
}

bool QucsApp::keptInConflict(const QString &file) const
{
  const auto it = a_notReloaded.constFind(QFileInfo(file).canonicalFilePath());
  // (Until it is read again - its record gone - or its marks are.)
  return it != a_notReloaded.cend() && it->second == Reloaded::InConflict && qucs_s::git::hasConflictMarkers(file);
}

QString QucsApp::keptInConflictText(const QString &name)
{
  return tr("%1 is in conflict: git left its conflict marks in the file, which no schematic reads. The tab keeps the version "
            "it had, and does not write it over the file unless you say so. Resolve it with Git > Resolve Conflict: Keep "
            "Mine, Take Theirs, or Open Both Versions.").arg(name);
}

// Whether \a doc is one the window follows on disk: a PDF follows its file
// itself, and a document with no file has none to follow. (A 3D model
// among them: an RF 2.5D model's export written again over an open one,
// its tab built the old model until it was closed and opened again.)
bool QucsApp::followsItsFile(QucsDoc *doc)
{
  return doc != nullptr && !doc->getDocName().isEmpty()
         && (dynamic_cast<Schematic *>(doc) != nullptr || dynamic_cast<TextDoc *>(doc) != nullptr
             || dynamic_cast<SheetDoc *>(doc) != nullptr || dynamic_cast<ZipDoc *>(doc) != nullptr
             || dynamic_cast<MultiphysicsDoc *>(doc) != nullptr || dynamic_cast<Multiphysics3DDoc *>(doc) != nullptr
             || dynamic_cast<RF25Doc *>(doc) != nullptr);
}

// \a doc's file, \a info, read again if it changed since the tab read it.
// The one place that decides it, for the watcher and for a tool call alike.
void QucsApp::reloadOneIfChanged(QucsDoc *doc, const QFileInfo &info)
{
  // (Waiting on a job of its own: told so once, below.)
  const bool waited = a_waitingOnJob.remove(doc->getDocName());
  // Written by Qucs-S itself (saved), or loaded since.
  if (doc->getLastSaved().isValid() && !doc->changedOnDisk(info.lastModified())) return;
  const QString name = info.fileName();
  if (doc->getDocChanged()) {
    statusBar()->showMessage(tr("%1 was changed by another program; it has unsaved changes here, so it was not loaded again.")
                                 .arg(name), 8000);
    tellClaudeNotLoaded(name);   // (a Bash edit of Claude's comes this way)
    return;
  }
  // A solve, a build or a simulation of it is running: reading the file
  // again now would take the model or the schematic out from under the job,
  // which then finishes against what was written over it.
  // Left for when the job is over, and looked at again then
  // (lookAgainAfterJobs(), on the job's end). Not by the timer every
  // 400 ms till then: that said so again at each look, about 150 times a
  // minute, over whatever else the bar was saying.
  if (auto *control = findChild<QucsControl *>(); control != nullptr && control->busyWithAJob(doc)) {
    if (!waited)
      statusBar()->showMessage(tr("%1 was changed by another program; it is being computed, so it is loaded again when that ends.")
                                   .arg(name), 8000);
    a_waitingOnJob.insert(doc->getDocName());
    // (A simulation's end is told by QucsControl::simulationEnded.)
    if (auto *model = dynamic_cast<MultiphysicsDoc *>(doc))
      connect(model, &MultiphysicsDoc::stateChanged, this, &QucsApp::lookAgainAfterJobs, Qt::UniqueConnection);
    else if (auto *model3 = dynamic_cast<Multiphysics3DDoc *>(doc))
      connect(model3, &Multiphysics3DDoc::stateChanged, this, &QucsApp::lookAgainAfterJobs, Qt::UniqueConnection);
    return;
  }
  // The edit is the file's, to the tools: whoever wrote it (a command
  // of Claude's, another program) is not known.
  const quint64 editor = QucsDoc::editor();
  QucsDoc::setEditor(QucsDoc::kOnDisk);
  // A file half written, or damaged, makes the loader complain. A box here
  // runs its own event loop inside the reload, and three things followed
  // from that: the window could quit under the frame
  // that was loading (a heap-use-after-free as it unwound), the watcher
  // could fire in that loop and load again - which defeats load()'s own
  // "put back what it held", so the tab came out empty -, and a tool
  // call whose own reload raised the box never returned. What the
  // loader says is taken here instead, and told in the status bar and to
  // the conversations. (The ZIP branch of reloadDocument() already did
  // this for a half-written archive.)
  QString why;
  Reloaded how = Reloaded::AsBefore;
  {
    misc::ErrorCapture quiet;
    how = reloadFromDisk(doc);
    why = quiet.errors().join(QStringLiteral("; "));
  }
  QucsDoc::setEditor(editor);
  switch (how) {
  case Reloaded::Yes:
    statusBar()->showMessage(qucs_s::git::hasConflictMarkers(info.filePath())
                                 ? tr("%1 was changed by another program and is loaded again - git's conflict marks are in it.").arg(name)
                                 : tr("%1 was changed by another program and is loaded again.").arg(name),
                             5000);
    break;
  case Reloaded::Failed: {
    // Said to the conversations too: a tool call used to see nothing of it.
    const QString said = why.isEmpty() ? tr("it is damaged or half written") : why;
    statusBar()->showMessage(tr("%1 was changed by another program and could not be read (%2): the tab keeps what it had "
                                "(a Save asks before writing over the file).").arg(name, said),
                             10000);
    auto *control = findChild<QucsControl *>();
    if (control != nullptr)
      control->noteForConversations(tr("%1 was changed on disk but could not be read (%2), so the tab keeps what it had - "
                                       "which is not what the file holds. A save asks before writing over it.")
                                        .arg(name, said));
    // And shown to the user, as it always was - but queued, so the box
    // opens once this reload has finished rather than running its own
    // event loop inside the load, which is where F1, A5 and A6 came from.
    // Not where there is no user at the window: a box in a server is
    // answered by nobody, and every later call would queue behind it.
    if (!why.isEmpty() && (control == nullptr || !control->isHeadless()))
      QTimer::singleShot(0, this, [why] { misc::reportError(why); });
    break;
  }
  case Reloaded::InConflict:
    statusBar()->showMessage(keptInConflictText(name), 20000);
    if (auto *control = findChild<QucsControl *>()) control->noteForConversations(keptInConflictText(name));
    break;
  case Reloaded::AsBefore:
    break;
  }
}

void QucsApp::lookAgainAfterJobs()
{
  if (a_waitingOnJob.isEmpty()) return;
  auto *control = findChild<QucsControl *>();
  QSet<QString> still;
  bool over = false;
  for (QucsDoc *doc : allDocuments()) {
    const QString file = doc->getDocName();
    if (!a_waitingOnJob.contains(file)) continue;
    if (control != nullptr && control->busyWithAJob(doc)) {
      still.insert(file);
      continue;
    }
    a_changedOnDisk.insert(file);
    over = true;
  }
  // (A document closed meanwhile: forgotten with it.)
  a_waitingOnJob = still;
  if (over && a_changedTimer != nullptr) a_changedTimer->start();
}

void QucsApp::reloadChangedDocumentsNow()
{
  // (A dialog holds what it edits: the watcher waits for it, and so does
  // this - it would free what the dialog has in its hands.)
  if (QApplication::activeModalWidget() != nullptr) return;
  for (QucsDoc *doc : allDocuments()) {
    if (!followsItsFile(doc)) continue;
    const QFileInfo info(doc->getDocName());
    if (info.exists()) reloadOneIfChanged(doc, info);
  }
}

void QucsApp::watchDocuments()
{
  if (a_docWatcher == nullptr) return;
  QSet<QString> wanted;
  for (QucsDoc *doc : allDocuments())
    if (followsItsFile(doc) && QFileInfo::exists(doc->getDocName()))
      wanted.insert(doc->getDocName());
  const QStringList watched = a_docWatcher->files();
  QStringList gone;
  for (const QString &file : watched)
    if (!wanted.contains(file)) gone << file;
  if (!gone.isEmpty()) a_docWatcher->removePaths(gone);
  QStringList added;
  for (const QString &file : std::as_const(wanted))
    if (!watched.contains(file)) added << file;   // (and one written anew: its watch was lost)
  if (!added.isEmpty()) {
    a_docWatcher->addPaths(added);
    // Changed before its watch was set - a command's edit just after the
    // document was saved or opened: looked at as if seen (loaded again
    // only when newer than its last load or save).
    for (const QString &file : std::as_const(added)) a_changedOnDisk.insert(file);
    a_changedTimer->start();
  }
}

void QucsApp::documentsChangedOnDisk()
{
  // Not under a dialog waiting for an answer: loading again frees what it
  // holds. Once it is closed.
  if (QApplication::activeModalWidget() != nullptr) {
    a_changedTimer->start();
    return;
  }
  const QSet<QString> files = std::exchange(a_changedOnDisk, {});
  for (const QString &file : files) {
    const QFileInfo info(file);
    if (!info.exists()) continue;   // moved away, or written anew and not there yet (the watch is set again)
    for (QucsDoc *doc : allDocuments()) {
      if (doc->getDocName().isEmpty()
          || QFileInfo(doc->getDocName()).canonicalFilePath() != info.canonicalFilePath()) continue;
      reloadOneIfChanged(doc, info);
      break;
    }
  }
  watchDocuments();
  if (a_status != nullptr) a_status->scheduleRefresh();
}

// --------------------------------------------------------------
QString QucsApp::shellProgram()
{
#ifdef Q_OS_WIN
  return QStringLiteral("powershell.exe");
#else
  const QString shell = qEnvironmentVariable("SHELL");
  if (!shell.isEmpty() && QFileInfo(shell).isExecutable()) return shell;
  return QStringLiteral("/bin/sh");
#endif
}

QStringList QucsApp::shellArguments()
{
#ifdef Q_OS_WIN
  return {QStringLiteral("-NoLogo"), QStringLiteral("-Command"), QStringLiteral("-")};
#else
  return {QStringLiteral("-l")};   // a login shell: the user's PATH and profile
#endif
}

QString QucsApp::pythonProgram()
{
  const QString chosen = QucsSettings.PythonExecutable.trimmed();
  if (!chosen.isEmpty()) return chosen;
  QString found = QStandardPaths::findExecutable(QStringLiteral("python3"));
  if (found.isEmpty()) found = QStandardPaths::findExecutable(QStringLiteral("python"));
  return found.isEmpty() ? QStringLiteral("python3") : found;
}

void QucsApp::updateConsolePrograms()
{
  terminal->setProgram(shellProgram(), shellArguments());
  // (The qucs module on its path, and the runner of Run Selection and Run
  // Cell: pythondoc.h.)
  pythonShell->setProgram(pythonProgram(), {QStringLiteral("-i"), QStringLiteral("-u")},
                          QStringList{QStringLiteral("PYTHON_BASIC_REPL=1"), QStringLiteral("PYTHONIOENCODING=utf-8")}
                              + qucs_s::python::shellEnvironment());
}

// --------------------------------------------------------------
void QucsApp::slotRefreshSchPath()
{
  //this->updateSchNameHash();
  //this->updateSpiceNameHash();

  statusBar()->showMessage(tr("The schematic search path has been refreshed."), 2000);
}

// --------------------------------------------------------------
void QucsApp::updatePortNumber(QucsDoc *currDoc, int No)
{
  if(No<0) return;

  QString pathName = currDoc->getDocName();
  QString ext = currDoc->fileSuffix ();
  QFileInfo Info (pathName);
  QString Model, File, Name = Info.fileName();

  if (ext == "sch") {
    Model = "Sub";
  }
  else if (ext == "vhdl" || ext == "vhd") {
    Model = "VHDL";
  }
  else if (ext == "v") {
    Model = "Verilog";
  }

  // update all occurencies of subcircuit in all open documents
  No = 0;
  QWidget *w;

  const auto needToRecreate = [&Model, &Name, &pathName](const Component* c) {
    if (c->Model != Model || c->Props.isEmpty()) return false;
    auto file = c->Props.front()->Value;
    return file == pathName || file == Name;
  };

  while((w=DocumentTab->widget(No++)) != nullptr) {
    Schematic* Doc = schematicIn(w);
    if (Doc == nullptr) continue;   // a text or a PDF document

    // Possibly there are components which need to be recreated by calling
    // Schematic::recreateComponent on them. But there is a pitfall: invocation
    // of Schematic::recreateComponent removes the component from the list
    // of components, thus invalidating iterators to it. Because of that,
    // recreateComponent cannot be invoked while iterating over the list
    // of components. To circumvent this, pointers to relevant components are
    // copied to a separate container.
    // This is a nasty abstraction leak which has to be fixed somehow.
    std::vector<Component*> to_recreate;
    std::ranges::copy_if((*Doc->a_Components), std::back_inserter(to_recreate), needToRecreate);
    std::ranges::for_each(to_recreate, [Doc](Component* c) { Doc->recreateComponent(c); });
  }
}

// --------------------------------------------------------------
int QucsApp::addDocumentTab(QFrame* widget, const QString& title)
{
  return addDocumentTabTo(DocumentTab, widget, title);
}

int QucsApp::addDocumentTabTo(ContextMenuTabWidget* pane, QFrame* widget, const QString& title)
{
  int index = pane->addTab(widget, title.isEmpty() ? tr("untitled") : title);
#if __APPLE__
  // The "modified" marker, on the side the close button is not on: put
  // in the close button's place it took the button away.
  widget->setFrameStyle(QFrame::NoFrame);
  QTabBar* tabBar = pane->tabBar();
  QLabel* modifiedLabel = new QLabel(" ", tabBar);
  modifiedLabel->setObjectName(QStringLiteral("modifiedMarker"));
  modifiedLabel->setFixedWidth(10);
  const auto closeSide = QTabBar::ButtonPosition(
      tabBar->style()->styleHint(QStyle::SH_TabBar_CloseButtonPosition, nullptr, tabBar));
  tabBar->setTabButton(index, closeSide == QTabBar::LeftSide ? QTabBar::RightSide : QTabBar::LeftSide,
                       modifiedLabel);
#endif
  // (A document's: from its file, cut as the settings say.)
  if (docIn(widget) != nullptr) titleDocumentTab(widget);
  return index;
}

void QucsApp::titleDocumentTab(QWidget *w)
{
  ContextMenuTabWidget *pane = paneOf(w);
  QucsDoc *doc = docIn(w);
  if (pane == nullptr || doc == nullptr) return;
  const int index = pane->indexOf(w);
  const QString file = doc->getDocName();
  if (file.isEmpty()) {
    pane->setTabText(index, isArchiveDocument(w) ? tr("untitled.zip") : tr("untitled"));
    pane->setTabToolTip(index, QString());
    return;
  }
  // (An & of the name is the name's, not a shortcut's mark: "R&D.sch".)
  pane->setTabText(index, misc::shownFileName(file).replace(QLatin1Char('&'), QLatin1String("&&")));
  pane->setTabToolTip(index, QDir::toNativeSeparators(QFileInfo(file).absoluteFilePath()));
}

void QucsApp::titleFileNames()
{
  for (ContextMenuTabWidget *pane : panes())
    for (int i = 0; i < pane->count(); ++i) titleDocumentTab(pane->widget(i));
  if (claudeTabs != nullptr)
    for (ClaudeCodePanel *panel : claudeTabs->panels()) panel->refreshDocument();
}

// --------------------------------------------------------------
void QucsApp::setDocumentChanged(QWidget *document, bool changed)
{
  ContextMenuTabWidget *pane = paneOf(document);
  if (pane == nullptr) return;   // e.g. the document is being closed
  ContextMenuTabWidget *active = DocumentTab;
  DocumentTab = pane;            // setDocumentTabChanged() works on the active pane
  setDocumentTabChanged(pane->indexOf(document), changed);
  DocumentTab = active;
}

void QucsApp::setDocumentTabChanged(int index, bool changed)
{
  if (index < 0 || index >= DocumentTab->count())
    return;   // no such tab (e.g. the document is being closed)
#ifdef __APPLE__
  // The "modified" marker is a QLabel installed by addDocumentTab(), on
  // whichever side the close button is not; a tab added another way has
  // none, and a stale index yields nullptr. Both used to be dereferenced
  // blindly (segfault on every text tab close).
  for (auto side : {QTabBar::LeftSide, QTabBar::RightSide})
    if (auto *label = qobject_cast<QLabel *>(DocumentTab->tabBar()->tabButton(index, side)))
      label->setText(changed ? "\u26AB" : " ");
#else
    if (changed) {
        DocumentTab->setTabIcon(index,QIcon(":bitmaps/svg/filesave.svg"));
    } else {
        DocumentTab->setTabIcon(index,QIcon());
    }
#endif
}

// --------------------------------------------------------------
// printCurrentDocument: call printerwriter to print document
void QucsApp::printCurrentDocument(bool fitToPage)
{
  statusBar()->showMessage(tr("Printing..."));
  slotHideEdit(); // disable text edit of component property

  PrinterWriter *writer = new PrinterWriter();
  writer->setFitToPage(fitToPage);
  writer->print(DocumentTab->currentWidget());
  delete writer;

  statusBar()->clearMessage();
  return;
}

// --------------------------------------------------------------
void QucsApp::slotFilePrint()
{
  printCurrentDocument(false);
}

// --------------------------------------------------------------
// Fit printed content to page size.
void QucsApp::slotFilePrintFit()
{
  printCurrentDocument(true);
}

// --------------------------------------------------------------------
// Exits the application.
void QucsApp::slotFileQuit()
{
  statusBar()->showMessage(tr("Exiting application..."));
  slotHideEdit(); // disable text edit of component property

  saveSettings();
  // Runs going: asked first (qucs_runs.cpp).
  if (!confirmQuitWithRuns()) {
    statusBar()->clearMessage();
    return;
  }
  if(closeAllFiles()) {
    quitEnded(true);
    emit signalKillEmAll();   // kill all subprocesses
    qApp->quit();
  } else {
    quitEnded(false);
  }

  statusBar()->clearMessage();
}

//-----------------------------------------------------------------
// To get all close events.
void QucsApp::closeEvent(QCloseEvent* Event)
{
   saveWorkspace();   // what is open, before it is closed
   saveSettings();
   // Runs going: asked (qucs_runs.cpp). (After the workspace: a document
   // kept without its tab, brought back for its save question, is no tab of it.)
   if (!confirmQuitWithRuns()) {
      Event->ignore();
      return;
   }
   if(closeAllFiles()) {
      quitEnded(true);
      emit signalKillEmAll();   // kill all subprocesses
      Event->accept();
      // Quit only once this close event has been fully processed. Qt on
      // macOS implements quit() as [NSApp terminate:], and the close event
      // is itself delivered from inside AppKit's termination sequence
      // (Cmd-Q, the application menu, or an earlier quit()). Re-entering
      // terminate: from here makes AppKit call exit() directly, so
      // QApplication::exec() never returns and nothing after it in main()
      // runs: no aboutToQuit(), no clearing of the autosave copies, no
      // session-end marker for the crash handler.
      QTimer::singleShot(0, qApp, &QCoreApplication::quit);
   }
   else {
      quitEnded(false);
      Event->ignore();
   }
}

//-----------------------------------------------------------------
// Saves settings
void QucsApp::saveSettings()
{
  saveApplSettings();
}

// --------------------------------------------------------------------
// Is called when the toolbar button is pressed to go into a subcircuit.
void QucsApp::slotIntoHierarchy()
{
  slotHideEdit(); // disable text edit of component property

  Schematic *Doc = currentSchematic();
  if (Doc == nullptr) { return; }
  Component *pc = Doc->searchSelSubcircuit();
  if(pc == nullptr) {
    statusBar()->showMessage(tr("Select a subcircuit to go into first."), 3000);
    return;
  }

  QString s = pc->getSubcircuitFile();
  if(!gotoPage(s)) { return; }

  HierarchyHistory.push(Doc->getDocName()); //remember for the way back
  popH->setEnabled(true);
}

// --------------------------------------------------------------------
// Is called when the toolbar button is pressed to leave a subcircuit.
void QucsApp::slotPopHierarchy()
{
  slotHideEdit(); // disable text edit of component property

  if(HierarchyHistory.size() == 0) return;

  QString Doc = HierarchyHistory.pop();

  if(!gotoPage(Doc)) {
    HierarchyHistory.push(Doc);
    return;
  }

  if(HierarchyHistory.size() == 0) {
    popH->setEnabled(false);
  }
}

// --------------------------------------------------------------
void QucsApp::slotShowAll()
{
  slotHideEdit(); // disable text edit of component property
  getDoc()->showAll();
}

// --------------------------------------------------------------
void QucsApp::slotZoomToSelection()
{
    slotHideEdit(); // disable text edit of component property
    getDoc()->zoomToSelection();
}

// -----------------------------------------------------------
// Sets the scale factor to 1.
void QucsApp::slotShowOne()
{
  slotHideEdit(); // disable text edit of component property
  getDoc()->showNoZoom();
}

// -----------------------------------------------------------
void QucsApp::slotZoomOut()
{
  slotHideEdit(); // disable text edit of component property
  getDoc()->zoomBy(0.5f);
}

/*!
 * \brief QucsApp::slotTune
 *  is called when the tune toolbar button is pressed.
 */
void QucsApp::slotTune(bool checked)
{
    if (checked)
    {
        QWidget *w = DocumentTab->currentWidget(); // remember from which Tab the tuner was started
        if (schematicIn(w) == nullptr)
        {
            //Probably digital Simulation
            QMessageBox::warning(this, "Not implemented",
                                 "Currently tuning is not supported for this document type", QMessageBox::Ok);
            tune->blockSignals(true);
            tune->setChecked(false);
            tune->blockSignals(false);
            return;
        }

        Schematic* d(dynamic_cast<Schematic*>(w));
        QUCS_ASSERT(d);

        bool found = false;
        bool digi_found = false;
        bool exit = false;
        for (Component* pc : d->a_DocComps) {
            if (pc->isSimulation) {
                found = true;
            }
            if (pc->Type == isDigitalComponent) {
                digi_found = true;
                exit = true;
            }
        }
        if (!found) {
            QMessageBox::warning(this,tr("Error"),tr("No simulations found. Tuning not possible."
                                                     " Please add at least one simulation."));
            exit = true;
        }
        if (digi_found) {
            QMessageBox::warning(this,tr("Error"),tr("Tuning not possible for digital simulation. "
                                                     "Only analog simulation supported."));
        }
        if (d->a_Diagrams->empty() && !d->getSimOpenDpl()) {
            QMessageBox::warning(this,tr("Error"),tr("Tuning has no effect without diagrams. "
                                                     "Add at least one diagram on schematic."));
            exit = true;
        }

        if (exit) {
            tune->blockSignals(true);
            tune->setChecked(false);
            tune->blockSignals(false);
            return;
        }


        // instance of tuner, in its dock: beside the simulation output at
        // the bottom the first time, where the user left it after that
        TuningMode = true;
        if (tunerDock == nullptr) {
            auto *dock = new TunerDock(this);
            dock->setObjectName(QStringLiteral("TunerDock"));
            addDockWidget(Qt::BottomDockWidgetArea, dock, Qt::Horizontal);
            connect(dock, &TunerDock::closeRequested, this, [this] {
                if (tune->isChecked()) tune->setChecked(false);   // closes the tuner, which asks about its values
            });
            tunerDock = dock;
        }
        tunerDia = new TunerDialog(w, tunerDock);//The object can be instantiated here since when checked == false the memory will be freed
        tunerDock->setWidget(tunerDia);
        // inform the Tuner Dialog when a component is deleted
        connect(d, SIGNAL(signalComponentDeleted(Component *)),
                tunerDia, SLOT(slotComponentDeleted(Component *)));
        connect(d, SIGNAL(signalDocumentRebuilt(Schematic *)),
                tunerDia, SLOT(slotDocumentRebuilt(Schematic *)));
        connect(d, SIGNAL(destroyed()), tunerDia, SLOT(slotDocumentDestroyed()));

        slotHideEdit(); // disable text edit of component property
        simulateToolbar->setEnabled(false); // disable workToolbar to preserve TuneMouseAction

        MousePressAction = &MouseActions::MPressTune;
        MouseReleaseAction = nullptr; //While Tune is active release is not needed. This puts Press Action back to normal select

        tunerDia->show();
        tunerDock->show();
        tunerDock->raise();
        if (!tunerDock->isFloating())   // tall enough for the sliders
            resizeDocks({tunerDock}, {std::max(tunerDia->sizeHint().height(), 360)}, Qt::Vertical);
    }
    else
    {
        this->simulateToolbar->setEnabled(true);

        // MouseActions are reset in closing of tunerDialog class
        tunerDia->close();//According to QWidget documentation (http://doc.qt.io/qt-4.8/qwidget.html#close),
                          //the object is removed since it has the Qt::WA_DeleteOnClose flag
        if (tunerDock != nullptr) tunerDock->hide();
        TuningMode = false;
    }
}


QWidget *QucsApp::getSchematicWidget(QucsDoc *Doc)
{
    QWidget *w = nullptr;
    QFileInfo Info(QucsSettings.QucsWorkDir.filePath(Doc->getDataDisplay()));
    int z = 0;
    QFileInfo sch_inf(Doc->getDocName());
    QString sch_name = sch_inf.absolutePath() + QDir::separator() + Doc->getDataDisplay();
    QucsDoc *d = findDoc(sch_name, &z);  // check if schematic is already open in a Tab

    if (d)
    {
        // schematic already loaded (in whichever pane)
        // this should be the simulation schematic of this data display
        w = documentWidget(d);
    }
    else
    {
        // schematic not yet loaded
        int i = 0;
        int No = DocumentTab->currentIndex(); // remember current Tab
        if(Info.suffix() == "sch" || Info.suffix() == "dpl" ||
           Info.suffix() == "sym") {
          // (As every document's tab: titled from its file, and - on a
          // Mac - with the marker of unsaved changes.)
          d = new Schematic(this, Info.absoluteFilePath());
          i = addDocumentTab((Schematic *)d, Info.fileName());
        } else {
          d = new TextDoc(this, Info.absoluteFilePath());
          i = addDocumentTab((TextDoc *)d, Info.fileName());
        }
        DocumentTab->setCurrentIndex(i); // temporarily switch to the newly created Tab

        if(d->load()) {
          // document loaded successfully
          w = DocumentTab->widget(i);
        } else {
          // failed loading document
          // load() above has already shown a QMessageBox about not being able to load the file
          delete d;
          DocumentTab->setCurrentIndex(No);
        }
        DocumentTab->setCurrentIndex(No);
    }
    return w;
}

/*!
 * \brief QucsApp::slotSimulate
 *  is called when the simulate toolbar button is pressed.
*/
void QucsApp::slotSimulate(QWidget *w)
{

  if (w == nullptr)
      w = DocumentTab->currentWidget();
  // Reached by a call of Claude's that was not asked about what it runs (a
  // schematic's commands, a script): not run (the guards of the Claude
  // panel's Extras menu).
  // (Within the call, in its answer; set off after it returned - keys
  // given later -, told with its answer, no box waiting.)
  if (a_control != nullptr)
      if (const QString refused = a_control->runRefused(w); !refused.isEmpty()) {
          if (misc::ErrorCapture::active()) {
              misc::reportError(refused);
          } else {
              a_control->noteForCall(refused);
              statusBar()->showMessage(refused, 10000);
          }
          return;
      }
  // A Python script is run (the Python toolbar's Run).
  if (auto *py = qobject_cast<PythonDoc *>(w)) {
      runPython(py);
      return;
  }
  if (w == nullptr || isPdfDocument(w)) {
      statusBar()->showMessage(tr("A PDF document is not simulated."), 3000);
      return;
  }
  if (isSheetDocument(w)) {
      statusBar()->showMessage(tr("A spreadsheet is not simulated."), 3000);
      return;
  }
  if (isLayoutDocument(w)) {
      statusBar()->showMessage(tr("A layout is not simulated."), 3000);
      return;
  }
  if (auto *model = qobject_cast<MultiphysicsDoc *>(w)) {
      model->compute();   // its first study (Multiphysics > Compute)
      return;
  }
  if (isRf25Document(w)) {
      statusBar()->showMessage(tr("An RF 2.5D model has no solver in this build: its stack, its layout and its mesh are "
                                  "what it holds."), 5000);
      return;
  }
  if (auto *model3 = qobject_cast<Multiphysics3DDoc *>(w)) {
      model3->compute();   // its first study (Multiphysics 3D > Compute)
      return;
  }
  if (isImageDocument(w)) {
      statusBar()->showMessage(tr("A picture is not simulated."), 3000);
      return;
  }
  if (isPresentationDocument(w)) {
      statusBar()->showMessage(tr("A presentation is not simulated: Play shows its slides."), 3000);
      return;
  }
  if (isWordDocument(w)) {
      statusBar()->showMessage(tr("A Word document is not simulated."), 3000);
      return;
  }
  if (isArchiveDocument(w)) {
      statusBar()->showMessage(tr("An archive is not simulated: open a schematic of it."), 3000);
      return;
  }

  //Check is schematic digital
  bool isDigital = false;
  if (Schematic* schematicPtr = schematicIn(w)) {
      isDigital = schematicPtr->isDigitalCircuit();

      if (isDigital && schematicPtr->getShowBias() == 0) {
          QMessageBox::warning(this,tr("Simulate schematic"),
                                    tr("DC bias simulation mode is not supported "
                                       "for digital schematic!"));
          return;
      }
  }

  if (QucsSettings.DefaultSimulator!=spicecompat::simQucsator && !isDigital) {
      slotSimulateWithSpice();
      return;
  }

  slotHideEdit(); // disable text edit of component property

  QucsDoc *Doc;

  if(isTextDocument (w)) {
    Doc = (QucsDoc*)((TextDoc*)w);
    if(Doc->getSimTime().isEmpty() && ((TextDoc*)Doc)->simulation) {
      DigiSettingsDialog *d = new DigiSettingsDialog((TextDoc*)Doc);
      if(d->exec() == QDialog::Rejected)
        return;
    }
  }
  else
    Doc = (QucsDoc*)((Schematic*)w);

  if(Doc->getDocName().isEmpty()) // if document 'untitled' ...
    if(!saveAs()) return;    // ... save schematic before

  // Perhaps the document was modified from another program ?
  QFileInfo Info(Doc->getDocName());
  QString ext = Info.suffix();
  if(Doc->getLastSaved().isValid()) {
    if(Doc->changedOnDisk(Info.lastModified())) {
      int No = QMessageBox::warning(this, tr("Warning"),
               tr("The document was modified by another program !") + '\n' +
               tr("Do you want to reload or keep this version ?"),
               QMessageBox::Yes|QMessageBox::No);
      // (Read as a change on disk is: a schematic in conflict kept, a file
      // that does not read put back.)
      if (No == QMessageBox::Yes && reloadFromDisk(Doc) == Reloaded::InConflict)
        statusBar()->showMessage(keptInConflictText(Info.fileName()), 20000);
    }
  }

  if(Info.suffix() == "m" || Info.suffix() == "oct") {
    // It is an Octave script.
    if(Doc->getDocChanged())
      Doc->save();
    slotViewOctaveDock(true);
    octave->runOctaveScript(Doc->getDocName());
    return;
  }

  if (ext == "dpl") {
      // simulation started from Data Display: open referenced schematic
      w = getSchematicWidget(Doc);
  }

  SimMessage *sim = new SimMessage(w, this);
  sim->setDocWidget(w);
  // disconnect is automatically performed, if one of the involved objects
  // is destroyed !
  connect(sim, SIGNAL(SimulationEnded(int, SimMessage*)), this,
    SLOT(slotAfterSimulation(int, SimMessage*)));
  // ("Goto display page". The connect by name asked for a slot taking
  // QString& - the slot takes const QString& -, so it was never made, and
  // the button only closed the window.)
  connect(sim, &SimMessage::displayDataPage, this, &QucsApp::slotChangePage);

  if (TuningMode == true) {
      connect(sim, SIGNAL(progressBarChanged(int)), tunerDia, SLOT(slotUpdateProgressBar(int)));
  } else { //It doesn't make sense to connect the slot outside the tuning mode
      sim->show();
  }

  a_status->runStarted(Doc->getDocName());
  if(!sim->startProcess()) {
      if (TuningMode == true) sim->show();//The message window is hidden when the tuning mode is active, but in case of error such window pops up
      a_status->runEnded(StatusPanel::Outcome::Failed, 0);
      return;
  }

  if (a_runs != nullptr) a_runs->watchQucsatorRun(sim, w);   // (in the Jobs window)
  // to kill it before qucs ends
  connect(this, SIGNAL(signalKillEmAll()), sim, SLOT(slotClose()));
}

// ------------------------------------------------------------------------
// Is called after the simulation process terminates.
void QucsApp::slotDocumentRebuilt(Schematic *doc)
{
  view->forgetDocumentElements();

  if (doc != DocumentTab->currentWidget())
    return;

  // A drag that started on an element which no longer exists cannot be
  // completed. Paste keeps its floating elements and continues; every
  // other in-flight release handler is replaced by plain selection.
  const bool pasting = MouseMoveAction == &MouseActions::MMovePaste
                    || MouseMoveAction == &MouseActions::MMovePaste2
                    || MouseReleaseAction == &MouseActions::MReleasePaste;
  const bool dragging = MouseReleaseAction != nullptr
                     && MouseReleaseAction != &MouseActions::MReleaseSelect
                     && MouseReleaseAction != &MouseActions::MReleaseActivate;
  if (!pasting && (dragging || MouseMoveAction == &MouseActions::MMoveMoveTextB
                            || MouseMoveAction == &MouseActions::MMoveResizePainting)) {
    view->abortToSelectMode(doc);
    if (TuningMode) {
      MousePressAction = &MouseActions::MPressTune;
      MouseReleaseAction = nullptr;
    } else {
      // keep the toolbar in step with the handlers
      if (activeAction != nullptr && activeAction != select) {
        activeAction->blockSignals(true);
        activeAction->setChecked(false);
        activeAction->blockSignals(false);
      }
      activeAction = select;
      select->blockSignals(true);
      select->setChecked(true);
      select->blockSignals(false);
    }
  }
}

void QucsApp::slotAfterSimulation(int Status, SimMessage *sim)
{

  if(Status != 0) { // errors ocurred ?
      a_status->runEnded(StatusPanel::Outcome::Failed, 0);
      if (TuningMode) {
          sim->show();
          tunerDia->SimulationEnded();
      }
      return;
  }

  // The simulator's warnings, a line each.
  const int warnings = int(sim->ErrText->toPlainText().split(QLatin1Char('\n'), Qt::SkipEmptyParts).size());
  a_status->runEnded(warnings > 0 ? StatusPanel::Outcome::Warned : StatusPanel::Outcome::Succeeded, warnings);

  // Is the page still open? DocWidget is a QPointer and goes null when
  // the document is destroyed.
  QWidget *w = sim->DocWidget;
  // Kept running with its tab closed: its results loaded, nothing opened or
  // switched to for it (qucs_runs.cpp).
  const bool keptWithoutTab = a_runs != nullptr && w != nullptr && a_runs->isParked(w);

  if(sim->showBias == 0) {  // paint dc bias into schematic ?
    sim->slotClose();   // close and delete simulation window
    if(w && !keptWithoutTab) {  // schematic still open ?
      SweepDialog *Dia = new SweepDialog(sim->schematicDoc());

      // silence warning about unused variable.
      Q_UNUSED(Dia)
    }
  }
  else {
    if(sim->SimRunScript) {
      // run script
      octave->startOctave();
      octave->runOctaveScript(sim->Script);
    }
    if(sim->SimOpenDpl && !keptWithoutTab) {
      // switch to data display
      if(sim->DataDisplay.right(2) == ".m" ||
        sim->DataDisplay.right(4) == ".oct") {  // Is it an Octave script?
        octave->startOctave();
        octave->runOctaveScript(sim->DataDisplay);
      }
      else
        slotChangePage(sim->DocName, sim->DataDisplay);
      //sim->slotClose();   // close and delete simulation window
    }
    else {
        if(w) {
            if(!isTextDocument (sim->DocWidget)) {
                if (!keptWithoutTab) {
                  int idx = Category::getModulesNr (QObject::tr("diagrams"));
                  CompChoose->setCurrentIndex(idx);   // switch to diagrams
                  slotSetCompView (idx);
                }
                // load recent simulation data (if document is still open)
                if (Schematic *sch = sim->schematicDoc()) sch->reloadGraphs();
            }
        }
    }
  }

  if(!isTextDocument (sim->DocWidget)) {
    //((Schematic*)sim->DocWidget)->viewport()->update();
    if (Schematic *Doc = currentSchematic()) Doc->viewport()->update();
  }

  // Kill the simulation process, otherwise we have 200+++ sims in the background
  if(TuningMode) {
    sim->slotClose();
    tunerDia->SimulationEnded();
  }

  // Run the CMD blocks (system commands) present on the schematic
  if (!isTextDocument(sim->DocWidget)) {
    runPostSimCommands(sim->schematicDoc());
  }

}

// ------------------------------------------------------------------------
void QucsApp::slotDCbias()
{
  getDoc()->setShowBias(0);
  slotSimulate();
}

// ------------------------------------------------------------------------
// Changes to the corresponding data display page or vice versa.
void QucsApp::slotChangePage(const QString& DocName, const QString& DataDisplay)
{
  if(DataDisplay.isEmpty())  return;

  QFileInfo Info(DocName);
  QString Name = Info.path() + QDir::separator() + DataDisplay;

  QWidget  *w = DocumentTab->currentWidget();

  int z = 0;  // search, if page is already loaded
  QucsDoc * d = findDoc (Name, &z);

  if(d) {
    activatePaneOf(documentWidget(d));   // in whichever pane it is
    DocumentTab->setCurrentIndex(z);
  }
  else {   // no open page found ?
    QString ext = QucsDoc::fileSuffix (DataDisplay);

    int i = 0;
    if (ext != "vhd" && ext != "vhdl" && ext != "v" && ext != "va" &&
      ext != "oct" && ext != "m") {
      d = new Schematic(this, Name);
      i = addDocumentTab((Schematic *)d, DataDisplay);
    }
    else {
      d = new TextDoc(this, Name);
      i = addDocumentTab((TextDoc *)d, DataDisplay);
    }
    DocumentTab->setCurrentIndex(i);

    QFile file(Name);
    if(misc::isPlainFile(Name) && file.open(QIODevice::ReadOnly)) {      // try to load document
      file.close();
      if(!d->load()) {
        delete d;
        return;
      }
    }
    else {
      if(file.open(QIODevice::ReadWrite)) {  // if document doesn't exist, create
        d->setDataDisplay(Info.fileName());
        // A schematic's data display reads the schematic's dataset - the
        // one its Data Set names, not the one of the display's own name.
        if (auto *owner = dynamic_cast<Schematic *>(findDoc(DocName)); owner != nullptr && Name.endsWith(QLatin1String(".dpl")))
          d->setDataSet(owner->getDataSet());
        slotUpdateTreeview();
      }
      else {
        // (Its tab closed with it: it was left behind, a document of no
        // file. Claude's tools say why in their answer.)
        const QString why = file.errorString();
        delete d;
        misc::reportError(tr("Cannot create ") + QDir::toNativeSeparators(Name) + QStringLiteral(": ") + why);
        return;
      }
      file.close();
    }

    d->becomeCurrent(true);
  }


  if(DocumentTab->currentWidget() == w)      // if page not ...
    if(Schematic *sch = schematicIn (w))
      sch->reloadGraphs();  // ... changes, reload here !

  showSidePage(SidePage::Components);
  if (Name.right(4) == ".dpl") {
    int i = Category::getModulesNr (QObject::tr("diagrams"));
    CompChoose->setCurrentIndex(i);   // switch to diagrams
    slotSetCompView (i);
  }
}

// -------------------------------------------------------------------
// Changes to the data display of current page.
void QucsApp::slotToPage()
{
  QucsDoc *d = getDoc();
  if (d == nullptr || isPdfDocument(DocumentTab->currentWidget())
      || isSheetDocument(DocumentTab->currentWidget())
      || isArchiveDocument(DocumentTab->currentWidget())
      || isLayoutDocument(DocumentTab->currentWidget())
      || isImageDocument(DocumentTab->currentWidget())
      || isPresentationDocument(DocumentTab->currentWidget())
      || isWordDocument(DocumentTab->currentWidget())
      || isMultiphysicsDocument(DocumentTab->currentWidget())
      || isMultiphysics3DDocument(DocumentTab->currentWidget())) return;   // no data display
  if(d->getDataDisplay().isEmpty()) {
    QMessageBox::critical(this, tr("Error"), tr("No page set !"));
    return;
  }

  if(d->getDocName().right(2) == ".m" ||
     d->getDocName().right(4) == ".oct")
    slotViewOctaveDock(true);
  else
    slotChangePage(d->getDocName(), d->getDataDisplay());
}

// -------------------------------------------------------------------
// Called when file name in Project View is double-clicked
//   or open is selected in the context menu
void QucsApp::slotOpenContent(const QModelIndex &idx)
{
  editText->setHidden(true); // disable text edit of component property

  // Get the selection model
  QItemSelectionModel *selectionModel = Content->selectionModel();

  // Handle multiple selections if CTRL is pressed or from context menu
  // OR if Shift is pressed during double click
  if ((QApplication::keyboardModifiers() & (Qt::ControlModifier | Qt::ShiftModifier)) ||
      (sender() == ActionCMenuOpen && selectionModel->hasSelection())) {

    QModelIndexList selected = selectionModel->selectedIndexes();
    QSet<QString> openedFiles; // To avoid opening duplicates

     // We only want column 0 items (file names)
    for (const QModelIndex &index : selected) {
      const QString filename = Content->filePath(index);
      if (index.column() == 0 && !filename.isEmpty()) {
        QString note = index.sibling(index.row(), 1).data().toString();
        QFileInfo Info(QucsSettings.QucsWorkDir.filePath(filename));

        // Only open each file once
        if (!openedFiles.contains(Info.absoluteFilePath())) {
          openFileFromProjectView(Info, note);
          openedFiles.insert(Info.absoluteFilePath());
        }
      }
    }
    return;
  }

  const QString filename = Content->filePath(idx);
  if (filename.isEmpty()) {
    return;   // a category or folder row
  }

  QString note = idx.sibling(idx.row(), 1).data().toString();
  QFileInfo Info(QucsSettings.QucsWorkDir.filePath(filename));
  openFileFromProjectView(Info, note);
}

/**
 * Opens a file from the project view based on its file type
 * @param Info - QFileInfo object containing file information
 * @param note - Optional note from the project view (used for subcircuits)
 */
void QucsApp::openFileFromProjectView(const QFileInfo &Info, const QString &note)
{
  QString extName = Info.suffix().toLower();
  QString absolutePath = Info.absoluteFilePath();

  // Schematics, data displays and symbols: the schematic view.
  if (extName == "sch" || extName == "dpl" || extName == "sym") {
    openTextOrSchematicTab(absolutePath);
    // Special handling for subcircuits
    if (note.isEmpty() && extName == "sch") {
      return;
    }
    // Set selection mode if not in subcircuit
    select->blockSignals(true);
    select->setChecked(true);
    select->blockSignals(false);

    activeAction = select;
    MouseMoveAction = nullptr;
    MousePressAction = &MouseActions::MPressSelect;
    MouseReleaseAction = &MouseActions::MReleaseSelect;
    MouseDoubleClickAction = &MouseActions::MDoubleClickSelect;
    return;
  }

  // A program the user registered for the suffix (Application Settings,
  // File Types) wins over the defaults below; "qucs-editor" there means
  // Qucs' own text editor.
  const QString program = userProgramFor(extName);
  if (!program.isEmpty()) {
    if (program == QucsEditorProgram) {
      openTextOrSchematicTab(absolutePath);
    } else {
      launchUserProgram(program, absolutePath);
    }
    return;
  }

  // Spreadsheets (CSV files, Excel workbooks), Markdown, Python, XML,
  // archives, layouts and pictures: in tabs of their own (sheetdoc.h,
  // markdowndoc.h, pythondoc.h, xmldoc.h, zipdoc.h, layoutdoc.h,
  // imagedoc.h), whatever the text editor of the settings.
  if (isSheetFile(absolutePath) || isMarkdownFile(absolutePath) || isPythonFile(absolutePath) || qucs_s::xml::isXmlFile(absolutePath)
      || isArchiveFile(absolutePath) || isLayoutFile(absolutePath) || isImageFile(absolutePath)
      || isMultiphysicsFile(absolutePath) || isRf25File(absolutePath) || isMultiphysics3DFile(absolutePath)
      || isPresentationFile(absolutePath) || isWordFile(absolutePath)) {
    openTextOrSchematicTab(absolutePath);
    return;
  }

#ifdef QUCS_HAVE_QTPDF
  // PDF documents: read in a tab of their own (pdfdoc.h).
  if (extName == "pdf") {
    openTextOrSchematicTab(absolutePath);
    return;
  }
#endif

  // The text documents Qucs edits itself: HDL and Verilog-A sources,
  // Octave scripts, netlists, SPICE files.
  if (textDocumentSuffixes().contains(extName)) {
    openTextOrSchematicTab(absolutePath);
    return;
  }

  // A binary dataset (a large run's): no text to edit - offered as text.
  if (qucs_s::datasetfile::isBinary(absolutePath)) {
    QMessageBox box(QMessageBox::Information, tr("Binary Dataset"),
                    tr("%1 is a binary dataset: the simulator's numbers, every digit, which the diagrams and "
                       "Claude's tools read. Save it as text - a Qucs dataset - to read it with other programs?")
                        .arg(Info.fileName()),
                    QMessageBox::Cancel, this);
    QPushButton *save = box.addButton(tr("Save as Text…"), QMessageBox::AcceptRole);
    box.setDefaultButton(save);
    box.exec();
    if (box.clickedButton() == save) saveDatasetAsText(absolutePath);
    return;
  }

  // Handle data files and other text formats: the text editor from the
  // settings (the built-in one by default)
  if (extName == "dat" || textFileSuffixes().contains(extName)) {
    editFile(absolutePath);
    return;
  }

  // Handle S-parameter files
  if (extName == "s1p" || extName == "s2p" || extName == "s3p" || extName == "s4p") {
    QStringList args;
    args << absolutePath;
    launchTool(QUCS_NAME "spar-viewer", "s-parameter viewer", args);
    return;
  }

         // Fallback to system default handler
  QUrl fileUrl = QUrl::fromLocalFile(absolutePath);
  if (!QDesktopServices::openUrl(fileUrl)) {
    // If system handler fails, try opening as text file
    editFile(absolutePath);
  }
}

// The suffixes of the files Qucs opens in its own text editor by default.
const QStringList &QucsApp::textDocumentSuffixes()
{
  static const QStringList suffixes = {"v", "va", "vhd", "vhdl", "m", "oct", "net",
                                       "cir", "ckt", "sp"};
  return suffixes;
}

// Other text formats that open in the text editor from the settings (the
// built-in one unless an external editor is configured) rather than with
// the system's application for the suffix.
const QStringList &QucsApp::textFileSuffixes()
{
  static const QStringList suffixes = {
    // plain text and documentation
    "txt", "text", "md", "markdown", "rst", "tex", "bib", "log", "readme",
    // data and configuration
    "csv", "tsv", "json", "xml", "yaml", "yml", "toml", "ini", "cfg", "conf", "properties",
    // scripts and source code
    "py", "apml", "sh", "bash", "zsh", "bat", "cmd", "ps1", "pl", "rb", "lua", "tcl", "jl", "r",
    "c", "h", "cc", "cpp", "cxx", "hpp", "hh", "hxx", "js", "ts", "java", "go", "rs", "cs",
    "cmake", "mk", "make", "ninja", "gnuplot", "gp", "plt",
    // SPICE and HDL side files
    "lib", "mod", "inc", "spi", "spc", "sub", "sv", "svh", "vh", "ucf", "xdc", "sdc",
    // simulator output (ngspice raw plots are text with a text header),
    // the per-simulator datasets (name.dat.ngspice, .xyce, .spopus)
    "plot", "raw", "prn", "res", "noise", "print", "dc_op", "ngspice", "xyce", "spopus",
  };
  return suffixes;
}

// The program registered for a suffix under Application Settings, File
// Types ("suffix/program args"), or an empty string.
QString QucsApp::userProgramFor(const QString &suffix) const
{
  for (const QString &entry : QucsSettings.FileTypes)
    if (entry.section('/', 0, 0).toLower() == suffix)
      return entry.section('/', 1).trimmed();   // the program may be a path with slashes
  return QString();
}

// Opens a document in a tab (schematic view or text editor by suffix) and
// notes it among the recent files.
void QucsApp::openTextOrSchematicTab(const QString &absolutePath)
{
  gotoPage(absolutePath);
  updateRecentFilesList(absolutePath);
  slotUpdateRecentFiles();
}

bool QucsApp::openAsText(const QString &path)
{
  const QString file = QFileInfo(path).absoluteFilePath();
  QWidget *before = nullptr;
  if (QucsDoc *open = findDoc(file)) {
    if (qobject_cast<TextDoc *>(documentWidget(open)) != nullptr) return gotoPage(file);   // its text already
    if (open->getDocChanged()) return false;   // (a picture never is)
    before = documentWidget(open);
  }
  // Beside the picture's tab, which goes once the text is there.
  if (before != nullptr) activatePaneOf(before);
  auto *text = new TextDoc(this, file);
  DocumentTab->setCurrentIndex(addDocumentTab(text, QFileInfo(file).fileName()));
  if (!text->load()) {
    delete text;
    if (before != nullptr) DocumentTab->setCurrentIndex(DocumentTab->indexOf(before));
    return false;
  }
  if (before != nullptr) closeFile(DocumentTab->indexOf(before));
  DocumentTab->setCurrentIndex(DocumentTab->indexOf(text));
  slotChangeView();
  updateRecentFilesList(file);
  slotUpdateRecentFiles();
  return true;
}

// Starts a user-registered program ("prog arg arg") on a file.
void QucsApp::launchUserProgram(const QString &program, const QString &absolutePath)
{
  QStringList com = program.split(" ", Qt::SkipEmptyParts);
  if (com.isEmpty()) return;
  com << absolutePath;

  QProcess *Program = new QProcess();
  QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  env.insert("PATH", env.value("PATH"));
  Program->setProcessEnvironment(env);
  QString cmd = com.at(0);
  QStringList com_args = com;
  com_args.removeAt(0);
  Program->start(cmd, com_args);

  if (Program->state() != QProcess::Running &&
      Program->state() != QProcess::Starting) {
    QMessageBox::critical(this, tr("Error"),
                          tr("Cannot start \"%1\"!").arg(absolutePath));
    delete Program;
  }
}

// ---------------------------------------------------------
void QucsApp::openDroppedFiles(const QStringList &files, QWidget *target)
{
  if (files.isEmpty()) return;
  if (target != nullptr) activatePaneOf(target);   // they open where they were dropped
  // Not now: the widget the files were dropped on may be the untitled
  // document that opening the first file closes.
  QTimer::singleShot(0, this, [this, files] {
    for (const QString &file : files)
      openDroppedFile(file);
  });
}

int QucsApp::openFromSystem(const QStringList &items)
{
  qInfo().noquote() << "asked to open:" << items.join(QLatin1String(", "));
  QString project;
  QStringList files, missing, refused;
  for (const QString &item : items) {
    const QString path = qucs_s::systemopen::localPath(item);
    const QFileInfo info(path);
    if (path.isEmpty()) {
      refused << item;
    } else if (info.isDir()) {
      if (qucs_s::workspace::isProjectName(info.fileName()) && project.isEmpty())
        project = path;
      else
        refused << QDir::toNativeSeparators(path);
    } else if (!info.exists()) {
      missing << QDir::toNativeSeparators(path);
    } else if (!files.contains(path)) {
      files << path;
    }
  }

  int opened = 0;
  if (!project.isEmpty()) {
    openProject(project);
    if (QDir(QucsSettings.QucsWorkDir).absolutePath() == QDir(project).absolutePath())
      ++opened;
  }
  for (QString file : files) {
    // Already open, maybe under another name of the same file (a link, or
    // macOS' /var for /private/var): that document comes to the front.
    const QString real = QFileInfo(file).canonicalFilePath();
    for (QucsDoc *doc : allDocuments())
      if (!doc->getDocName().isEmpty() && QFileInfo(doc->getDocName()).canonicalFilePath() == real) {
        file = doc->getDocName();
        break;
      }
    // Outside a project, file dialogs start where the document is.
    if (ProjName.isEmpty())
      QucsSettings.QucsWorkDir.setPath(QFileInfo(file).absolutePath());
    if (gotoPage(file)) ++opened;
  }

  if (!missing.isEmpty() || !refused.isEmpty()) {
    QStringList lines;
    if (!missing.isEmpty())
      lines << tr("No such file:") << missing;
    if (!refused.isEmpty())
      lines << (QucsSettings.AnyFolderIsProject ? tr("Not a document, or a project past the first (one opens at a time):")
                                                : tr("Not a document or a project directory (its name ends in \"_prj\"):"))
            << refused;
    QMessageBox::warning(this, tr("Open"), lines.join('\n'));
  }
  if (opened > 0) {
    if (isMinimized()) showNormal();
    raise();
    activateWindow();
  }
  return opened;
}

void QucsApp::openDroppedFile(const QString &file)
{
  const QFileInfo info(file);
  if (!info.isFile()) return;
  const QString ext = info.suffix().toLower();
  const bool known = ext == "sch" || ext == "dpl" || ext == "sym" || ext == "dat"
                     || textDocumentSuffixes().contains(ext) || textFileSuffixes().contains(ext)
                     || isImageFile(file)   // (an SVG is text: its picture all the same)
                     || isMultiphysicsFile(file) || isRf25File(file) || isMultiphysics3DFile(file)   // (JSON, read as a model and not as text)
                     || isPresentationFile(file) || isWordFile(file)
                     || !userProgramFor(ext).isEmpty();
  if (known || !misc::isTextFile(info.absoluteFilePath()))
    openFileFromProjectView(info, QString());   // its viewer, the user's or the system's handler
  else
    editFile(info.absoluteFilePath());          // any other text: the text editor from the settings
}

// ---------------------------------------------------------
// Is called when the mouse is clicked within the Content QListView.
void QucsApp::slotSelectSubcircuit(const QModelIndex &idx)
{
  editText->setHidden(true); // disable text edit of component property

  if(!idx.isValid()) {   // mouse button pressed not over an item ?
    Content->clearSelection();  // deselect component in ListView
    return;
  }

  bool isVHDL = false;
  bool isVerilog = false;
  QString filename = Content->filePath(idx);   // relative to the project
  if(filename.isEmpty()) { return; }            // a category or folder row

  switch (Content->categoryOf(idx)) {
  case ProjectView::Schematics:
    if(idx.sibling(idx.row(), 1).data().toString().isEmpty())
      return;   // return, if not a subcircuit
    break;
  case ProjectView::VHDL:
    isVHDL = true;
    break;
  case ProjectView::Verilog:
    isVerilog = true;
    break;
  default:
    return;
  }

  QString note = idx.sibling(idx.row(), 1).data().toString();
  // Forbid to paste subcircuit into itself (its file's name, not its
  // tab's: a long one is cut there).
  if (QucsDoc *front = DocumentTab->count() > 0 ? getDoc() : nullptr;
      front != nullptr && !front->getDocName().isEmpty()
      && QFileInfo(filename).fileName() == QFileInfo(front->getDocName()).fileName())
    return;

  // delete previously selected elements
  if(view->selElem != nullptr)  delete view->selElem;
  view->selElem = nullptr;

  // toggle last toolbar button off
  if(activeAction) {
    activeAction->blockSignals(true); // do not call toggle slot
    activeAction->setChecked(false);       // set last toolbar button off
    activeAction->blockSignals(false);
  }
  activeAction = nullptr;

  Component *Comp;
  if(isVHDL)
    Comp = new VHDL_File();
  else if(isVerilog)
    Comp = new Verilog_File();
  else
    Comp = new Subcircuit();
  Comp->Props.first()->Value = filename;
  Comp->recreate();
  view->selElem = Comp;

  MouseMoveAction = &MouseActions::MMoveElement;
  MousePressAction = &MouseActions::MPressElement;
  a_status->scheduleRefresh();   // the hint: click to place it
  MouseReleaseAction = nullptr;
  MouseDoubleClickAction = nullptr;
}

// ---------------------------------------------------------
// Is called when the mouse is clicked within the Content QListView.
void QucsApp::slotSelectLibComponent(QTreeWidgetItem *item)
{
    // get the current document
    Schematic *Doc = currentSchematic();

    // if the current document is a schematic activate the paste
    if(Doc != nullptr)
    {
        // if there's not a higher level item, this is a top level item,
        // not a component item so return
        if(item->parent() == nullptr) return;
        if(item->text(1).isEmpty()) return;   // return, if not a subcircuit

        // copy the subcircuit schematic to the clipboard
        QClipboard *cb = QApplication::clipboard();
        QString model = item->text(1);
        QString name = item->text(0);
        QString list = item->text(2);
        QString lib = item->text(3);
        cb->setText(item->text(1));
        qDebug()<<name<<lib;

        QString content;
        CompDescr->clear();

        CompDescr->setText("Name: " + name);
        CompDescr->append("Library: " + lib);
        CompDescr->append("----------------------------");
        if(!getSection("Description", list, content)) {
            QMessageBox::critical(this, tr("Error"), tr("Library is corrupt."));
            return;
        }
        CompDescr->append(content);
        CompDescr->moveCursor(QTextCursor::Start);

        if(getSection("Model", list, content)) {
            Symbol->ModelString = content;
        }

        if(getSection("Spice", list, content)) {
            Symbol->SpiceString = content;
        }

        if(getSection("VHDLModel", list, content)) {
            Symbol->VHDLModelString = content;
        }

        if(getSection("VerilogModel", list, content)) {
            Symbol->VerilogModelString = content;
        }

        if(!getSection("Symbol", list, content)) {
            QMessageBox::critical(this, tr("Error"), tr("Library is corrupt."));
            return;
        }
        Symbol->setSymbol(content,lib,name);

        // activate the paste command
        slotEditPaste (true);
    }

}


// ---------------------------------------------------------
// This function is called if the document type changes, i.e.
// from schematic to text document or vice versa.
void QucsApp::switchSchematicDoc (bool SchematicMode)
{
  // switch our scroll key actions on/off according to SchematicMode
  cursorLeft->setEnabled(SchematicMode);
  cursorRight->setEnabled(SchematicMode);
  cursorUp->setEnabled(SchematicMode);
  cursorDown->setEnabled(SchematicMode);

  // text document
  if (!SchematicMode) {
    if (activeAction) {
      activeAction->blockSignals (true); // do not call toggle slot
      activeAction->setChecked(false);       // set last toolbar button off
      activeAction->blockSignals (false);
    }
    activeAction = select;
    select->blockSignals (true);
    select->setChecked(true);
    select->blockSignals (false);
  }
  // schematic document
  else {
    MouseMoveAction = nullptr;
    MousePressAction = &MouseActions::MPressSelect;
    MouseReleaseAction = &MouseActions::MReleaseSelect;
    MouseDoubleClickAction = &MouseActions::MDoubleClickSelect;
  }

  selectMarker->setEnabled (SchematicMode);
  alignTop->setEnabled (SchematicMode);
  alignBottom->setEnabled (SchematicMode);
  alignLeft->setEnabled (SchematicMode);
  alignRight->setEnabled (SchematicMode);
  centerHor->setEnabled (SchematicMode);
  centerVert->setEnabled (SchematicMode);
  distrHor->setEnabled (SchematicMode);
  distrVert->setEnabled (SchematicMode);
  onGrid->setEnabled (SchematicMode);
  moveText->setEnabled (SchematicMode);
  filePrintFit->setEnabled (SchematicMode);
  editRotate->setEnabled (SchematicMode);
  editMirror->setEnabled (SchematicMode);
  editMirrorY->setEnabled (SchematicMode);
  intoH->setEnabled (SchematicMode);
  popH->setEnabled (SchematicMode);
  dcbias->setEnabled (SchematicMode);
  insWire->setEnabled (SchematicMode);
  insLabel->setEnabled (SchematicMode);
  insPort->setEnabled (SchematicMode);
  insGround->setEnabled (SchematicMode);
  insEquation->setEnabled (SchematicMode);
  setMarker->setEnabled (SchematicMode);
  setDiagramLimits->setEnabled (SchematicMode);

  exportAsImage->setEnabled (SchematicMode); // only export schematic, no text
  editCopyImage->setEnabled (SchematicMode);

  editFind->setEnabled (true);   // text search, or the schematic's find bar
  insEntity->setEnabled (!SchematicMode);

  buildModule->setEnabled(!SchematicMode); // only build if VA document
}

// ---------------------------------------------------------
void QucsApp::switchEditMode(bool SchematicMode)
{
  fillComboBox(SchematicMode);
  slotSetCompView(0);

  intoH->setEnabled(SchematicMode);
  popH->setEnabled(SchematicMode);
  editActivate->setEnabled(SchematicMode);
  changeProps->setEnabled(SchematicMode);
  insEquation->setEnabled(SchematicMode);
  insGround->setEnabled(SchematicMode);
  insWire->setEnabled(SchematicMode);
  insLabel->setEnabled(SchematicMode);
  setMarker->setEnabled(SchematicMode);
  setDiagramLimits->setEnabled(SchematicMode);
  selectMarker->setEnabled(SchematicMode);
  simulate->setEnabled(SchematicMode);
  // no search in "symbol painting mode" as only paintings should be used
  CompSearch->setEnabled(SchematicMode);
  CompSearchClear->setEnabled(SchematicMode);
}

// ---------------------------------------------------------
void QucsApp::refreshComponentsPanel()
{
  if (const Schematic *front = schematicIn(DocumentTab->currentWidget()); front != nullptr && front->getSymbolMode()) return;
  slotSetCompView(fillComboBox(true));
}

// ---------------------------------------------------------
void QucsApp::changeSchematicSymbolMode(Schematic *Doc)
{
  if(Doc->getSymbolMode()) {
    // go into select modus to avoid placing a forbidden element
    select->setChecked(true);

    switchEditMode(false);
  }
  else
    switchEditMode(true);
}

// ---------------------------------------------------------
bool QucsApp::isTextDocument(QWidget *w) {
  return w != nullptr && w->inherits("QPlainTextEdit");
}

bool QucsApp::isPdfDocument(QWidget *w) {
  return w != nullptr && w->inherits("PdfDoc");
}

bool QucsApp::isSheetDocument(QWidget *w) {
  return w != nullptr && w->inherits("SheetDoc");
}

bool QucsApp::isSheetFile(const QString &name) {
  static const QStringList suffixes = {"csv", "tsv", "xlsx", "xlsm", "xls"};
  return suffixes.contains(QFileInfo(name).suffix().toLower());
}

bool QucsApp::isArchiveDocument(QWidget *w) {
  return w != nullptr && w->inherits("ZipDoc");
}

bool QucsApp::isArchiveFile(const QString &name) {
  return QFileInfo(name).suffix().compare(QLatin1String("zip"), Qt::CaseInsensitive) == 0;
}

bool QucsApp::isLayoutDocument(QWidget *w) {
  return w != nullptr && w->inherits("LayoutDoc");
}

bool QucsApp::isLayoutFile(const QString &name) {
  return qucs_s::layout::isLayoutFile(name);
}

bool QucsApp::isImageDocument(QWidget *w) {
  return w != nullptr && w->inherits("ImageDoc");
}

bool QucsApp::isPresentationDocument(QWidget *w) {
  return w != nullptr && w->inherits("PptxDoc");
}

bool QucsApp::isPresentationFile(const QString &name) {
  return qucs_s::pptx::isPresentationFile(name);
}

bool QucsApp::isWordDocument(QWidget *w) {
  return w != nullptr && w->inherits("DocxDoc");
}

bool QucsApp::isWordFile(const QString &name) {
  return qucs_s::docx::isWordFile(name);
}

bool QucsApp::isImageFile(const QString &name) {
  return qucs_s::image::isImageFile(name);
}

bool QucsApp::isMarkdownFile(const QString &name) {
  const QString suffix = QFileInfo(name).suffix().toLower();
  return suffix == QLatin1String("md") || suffix == QLatin1String("markdown");
}

Schematic *QucsApp::schematicIn(QWidget *w) {
  return qobject_cast<Schematic *>(w);
}

QucsDoc *QucsApp::docIn(QWidget *w) {
  return dynamic_cast<QucsDoc *>(w);
}

// ---------------------------------------------------------
// Is called if the "symEdit" action is activated, i.e. if the user
// switches between the two painting mode: Schematic and (subcircuit)
// symbol.
// -----------------------------------------------------------
// The document whose symbol these commands work on: a schematic that is
// a subcircuit, not a text document and not a symbol file of its own.
Schematic* QucsApp::symbolDocument()
{
  QWidget* w = DocumentTab->currentWidget();
  if (isTextDocument(w)) {
    QMessageBox::information(this, tr("Symbol"),
        tr("A text document has no circuit symbol of its own."));
    return nullptr;
  }

  Schematic* Doc = schematicIn(w);
  if (Doc == nullptr) return nullptr;   // a PDF document
  if (Doc->getIsSymbolOnly()) {
    QMessageBox::information(this, tr("Symbol"),
        tr("This document is a symbol already; it has no schematic to read the ports from."));
    return nullptr;
  }
  return Doc;
}

// -----------------------------------------------------------
// Throws the symbol's drawing away and lays the ports out around a fresh
// box. Switches into symbol mode first, so the result is on screen.
void QucsApp::slotSymbolRecreate()
{
  Schematic* Doc = symbolDocument();
  if (Doc == nullptr) return;

  if (QMessageBox::question(this, tr("Recreate Circuit Symbol"),
          tr("Everything drawn in the symbol is replaced by a box with the ports "
             "around it. Go ahead?"),
          QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes)
    return;

  if (!Doc->getSymbolMode()) {
    slotSymbolEdit();
    Doc = currentSchematic();
    if (Doc == nullptr || !Doc->getSymbolMode()) return;
  }

  if (!Doc->recreateSubcircuitSymbol()) {
    QMessageBox::information(this, tr("Recreate Circuit Symbol"),
        tr("This schematic has no ports, so it has no symbol to draw."));
    return;
  }

  Doc->updateAllBoundingRect();
  Doc->setChanged(true, true);
  Doc->viewport()->update();
}

// -----------------------------------------------------------
void QucsApp::slotSymbolPinOrder()
{
  Schematic* Doc = symbolDocument();
  if (Doc == nullptr) return;

  PinOrderDialog dialog(Doc, this);
  if (dialog.exec() != QDialog::Accepted) return;
  if (!dialog.changedAnything()) return;

  Doc->setChanged(true, true);
  Doc->viewport()->update();
}

// -----------------------------------------------------------
// Writes the symbol of this schematic into a file of its own, so another
// schematic can take it.
void QucsApp::slotSymbolSaveAs()
{
  Schematic* Doc = symbolDocument();
  if (Doc == nullptr) return;

  QFileInfo info(Doc->getDocName());
  const QString suggestion =
      (info.path().isEmpty() ? QucsSettings.QucsWorkDir.path() : info.path())
      + QDir::separator() + info.completeBaseName() + ".sym";

  const QString file = misc::saveFileName(this, tr("Save Symbol As"), suggestion,
                                                    tr("Symbol files") + " (*.sym)");
  if (file.isEmpty()) return;

  if (!Doc->saveSymbolToFile(file))
    QMessageBox::critical(this, tr("Error"), tr("Cannot write \"%1\"!").arg(file));
}

// -----------------------------------------------------------
// Replaces the drawing of this schematic's symbol with the one in
// another file; this schematic's ports stay, moved to where that symbol
// puts the port of the same number.
void QucsApp::slotSymbolLoad()
{
  Schematic* Doc = symbolDocument();
  if (Doc == nullptr) return;

  QFileInfo info(Doc->getDocName());
  const QString where = info.path().isEmpty() ? QucsSettings.QucsWorkDir.path() : info.path();
  const QString file = QFileDialog::getOpenFileName(this, tr("Load Symbol"), where,
      tr("Symbol and schematic files") + " (*.sym *.sch);;" + tr("All files") + " (*)");
  if (file.isEmpty()) return;

  if (!Doc->getSymbolMode()) {
    slotSymbolEdit();
    Doc = currentSchematic();
    if (Doc == nullptr || !Doc->getSymbolMode()) return;
  }

  const QString trouble = Doc->loadSymbolFromFile(file);
  if (!trouble.isEmpty()) {
    QMessageBox::critical(this, tr("Error"), trouble);
    return;
  }

  Doc->updateAllBoundingRect();
  Doc->setChanged(true, true);
  Doc->viewport()->update();
}

void QucsApp::slotSymbolEdit()
{
  QWidget *w = DocumentTab->currentWidget();

  // in a text document (e.g. VHDL)
  if (isTextDocument (w)) {
    TextDoc *TDoc = (TextDoc*)w;
    if (!TDoc->getDocName().endsWith(".va")) {
        QMessageBox::warning(this,tr("Error"),
                tr("Symbol editing supported only for schematics and Verilog-A documents!"));
        return;
    } else {
      QMessageBox::warning(this,tr("Warning"),
                tr("Attaching symbols to Verilog-A sources is deprecated and not recommended "
                   "for new designs. Use SPICE generic device instead. See the documentation "
                   "for more details."));
    }
    // set 'DataDisplay' document of text file to symbol file
    QFileInfo Info(TDoc->getDocName());
    QString sym = Info.completeBaseName()+".sym";
    TDoc->setDataDisplay(sym);

    // symbol file already loaded?
    int paint_mode = 0;
    if (!findDoc (QucsSettings.QucsWorkDir.filePath(sym)))
      paint_mode = 1;

    // change current page to appropriate symbol file
    slotChangePage(TDoc->getDocName(),TDoc->getDataDisplay());

    // set 'DataDisplay' document of symbol file to original text file
    Schematic *SDoc = currentSchematic();
    if (SDoc == nullptr) return;
    SDoc->setDataDisplay(Info.fileName());

    // change into symbol mode
    if (paint_mode) // but only switch coordinates if newly loaded
      SDoc->switchPaintMode();
    SDoc->setSymbolMode(true);
    changeSchematicSymbolMode(SDoc);
    SDoc->becomeCurrent(true);
    SDoc->viewport()->update();
  }
  // in a normal schematic, symbol file
  else if (Schematic *SDoc = schematicIn(w)) {
    if (!SDoc->getIsSymbolOnly()) {
      slotHideEdit(); // disable text edit of component property
      SDoc->switchPaintMode();   // twist the view coordinates
      changeSchematicSymbolMode(SDoc);
      SDoc->becomeCurrent(true);
      SDoc->viewport()->update();
    }
  }
}

// -----------------------------------------------------------
void QucsApp::slotPowerMatching()
{
  QWidget *w = DocumentTab->currentWidget(); // remember from which Tab the tuner was started
  if (schematicIn(w) == nullptr) return;
  view->dropStaleElements(currentSchematic());
  if(!view->focusElement) return;
  if(view->focusElement->Type != isMarker) return;
  Marker *pm = (Marker*)view->focusElement;

//  double Z0 = 50.0;
  QString Var = pm->pGraph->Var;
  double Imag = pm->powImag();
  if(Var == "Sopt")  // noise matching ?
    Imag *= -1.0;

  MatchDialog *Dia = new MatchDialog(this);
//  Dia->Ref1Edit->setText(QString::number(Z0));
  Dia->setS11LineEdits(pm->powReal(), Imag);
  Dia->setFrequency(pm->powFreq());
  Dia->setTwoPortMatch(false); // will also cause the corresponding impedance LineEdit to be updated

  Schematic *sch = dynamic_cast<Schematic*>(w);
  if (sch->getSimOpenDpl() || sch->getDocName().endsWith(".dpl")) {
      slotToPage();
  }
  if(Dia->exec() != QDialog::Accepted)
    return;
}

// -----------------------------------------------------------
void QucsApp::slot2PortMatching()
{
  QWidget *w = DocumentTab->currentWidget(); // remember from which Tab the tuner was started
  if (schematicIn(w) == nullptr) return;
  view->dropStaleElements(currentSchematic());
  if(!view->focusElement) return;
  if(view->focusElement->Type != isMarker) return;
  Marker *pm = (Marker*)view->focusElement;

  QString DataSet;
  Schematic *Doc = currentSchematic();
  if (Doc == nullptr) return;
  int z = pm->pGraph->Var.indexOf(':');
  if(z <= 0)  DataSet = Doc->getDataSet();
  else  DataSet = pm->pGraph->Var.mid(z+1);
  double Freq = pm->powFreq();

  QFileInfo Info(Doc->getDocName());
  DataSet = Info.path()+QDir::separator()+DataSet;

  Diagram *Diag = new Diagram();

  // FIXME: use normal Diagrams.
  Graph *pg = new Graph(Diag, "S[1,1]");
  Diag->Graphs.append(pg);
  if(!pg->loadDatFile(DataSet)) {
    QMessageBox::critical(0, tr("Error"), tr("Could not load S[1,1]."));
    return;
  }

  pg = new Graph(Diag, "S[1,2]");
  Diag->Graphs.append(pg);
  if(!pg->loadDatFile(DataSet)) {
    QMessageBox::critical(0, tr("Error"), tr("Could not load S[1,2]."));
    return;
  }

  pg = new Graph(Diag, "S[2,1]");
  Diag->Graphs.append(pg);
  if(!pg->loadDatFile(DataSet)) {
    QMessageBox::critical(0, tr("Error"), tr("Could not load S[2,1]."));
    return;
  }

  pg = new Graph(Diag, "S[2,2]");
  Diag->Graphs.append(pg);
  if(!pg->loadDatFile(DataSet)) {
    QMessageBox::critical(0, tr("Error"), tr("Could not load S[2,2]."));
    return;
  }

  DataX const *Data = Diag->Graphs.first()->axis(0);
  if(Data->Var != "frequency") {
    QMessageBox::critical(0, tr("Error"), tr("Wrong dependency!"));
    return;
  }

  double *Value = Data->Points;
  // search for values for chosen frequency
  for(z=0; z<Data->count; z++)
    if(*(Value++) == Freq) break;

  // get S-parameters
  double S11real = *(Diag->Graphs.at(0)->cPointsY + 2*z);
  double S11imag = *(Diag->Graphs.at(0)->cPointsY + 2*z + 1);
  double S12real = *(Diag->Graphs.at(1)->cPointsY + 2*z);
  double S12imag = *(Diag->Graphs.at(1)->cPointsY + 2*z + 1);
  double S21real = *(Diag->Graphs.at(2)->cPointsY + 2*z);
  double S21imag = *(Diag->Graphs.at(2)->cPointsY + 2*z + 1);
  double S22real = *(Diag->Graphs.at(3)->cPointsY + 2*z);
  double S22imag = *(Diag->Graphs.at(3)->cPointsY + 2*z + 1);
  delete Diag;

  MatchDialog *Dia = new MatchDialog(this);
  Dia->setTwoPortMatch(true);
  Dia->setFrequency(Freq);
  Dia->setS11LineEdits(S11real, S11imag);
  Dia->setS12LineEdits(S12real, S12imag);
  Dia->setS21LineEdits(S21real, S21imag);
  Dia->setS22LineEdits(S22real, S22imag);

  Schematic *sch = dynamic_cast<Schematic*>(w);
  if (sch->getSimOpenDpl() || sch->getDocName().endsWith(".dpl")) {
      slotToPage();
  }
  if(Dia->exec() != QDialog::Accepted)
    return;
}

// -----------------------------------------------------------
// Is called if the "edit" action is clicked on right mouse button menu.
void QucsApp::slotEditElement()
{
  Schematic *Doc = currentSchematic();
  if(view->focusMEvent && Doc != nullptr)
    view->editElement(Doc, view->focusMEvent);
}

// -----------------------------------------------------------
// Hides the edit for component property. Called e.g. if QLineEdit
// looses the focus.
void QucsApp::slotHideEdit()
{
  editText->setParent(this, Qt::WindowFlags());
  editText->setHidden(true);
}

// -----------------------------------------------------------
// set document tab icon to smallsave_xpm or empty_xpm
void QucsApp::slotFileChanged(bool changed)
{
  // Mark the tab of the document that emitted the signal, not whatever tab
  // happens to be current: a document being destroyed or a background
  // document may emit it too.
  if (auto *doc = qobject_cast<QWidget *>(sender()))
    setDocumentChanged(doc, changed);
  if (a_status != nullptr)
    a_status->scheduleRefresh();   // saved, or not
}

// -----------------------------------------------------------
// Update project view by call refresh function
// looses the focus.
void QucsApp::slotUpdateTreeview()
{
  Content->refresh();
}
/*
// -----------------------------------------------------------
// Searches the qucs path list for all schematic files and creates
// a hash for lookup later
void QucsApp::updateSchNameHash(void)
{
    // update the list of paths to search in qucsPathList, this
    // removes nonexisting entries
    updatePathList();

    // now go through the paths creating a map to all the schematic files
    // found in the directories. Note that we go through the list of paths from
    // first index to last index. Since keys are unique it means schematic files
    // in directories at the end of the list take precedence over those at the
    // start of the list, we should warn about shadowing of schematic files in
    // this way in the future
    QStringList nameFilter;
    nameFilter << "*.sch";

    // clear out any existing hash table entries
    schNameHash.clear();

    for (const QString& qucspath : qucsPathList) {
        QDir thispath(qucspath);
        // get all the schematic files in the directory
        QFileInfoList schfilesList = thispath.entryInfoList( nameFilter, QDir::Files );
        // put each one in the hash table with the unique key the base name of
        // the file, note this will overwrite the value if the key already exists
        for (const QFileInfo& schfile : schfilesList) {
            schNameHash[schfile.completeBaseName()] = schfile.absoluteFilePath();
        }
    }

    // finally check the home/working directory
    QDir thispath(QucsSettings.QucsWorkDir);
    QFileInfoList schfilesList = thispath.entryInfoList( nameFilter, QDir::Files );
    // put each one in the hash table with the unique key the base name of
    // the file, note this will overwrite the value if the key already exists
    for (const QFileInfo& schfile : schfilesList) {
        schNameHash[schfile.completeBaseName()] = schfile.absoluteFilePath();
    }
}
*/
/*
// -----------------------------------------------------------
// Searches the qucs path list for all spice files and creates
// a hash for lookup later
void QucsApp::updateSpiceNameHash()
{
    // update the list of paths to search in qucsPathList, this
    // removes nonexisting entries
    updatePathList();

    // now go through the paths creating a map to all the spice files
    // found in the directories. Note that we go through the list of paths from
    // first index to last index. Since keys are unique it means spice files
    // in directories at the end of the list take precedence over those at the
    // start of the list, we should warn about shadowing of spice files in
    // this way in the future

    // clear out any existing hash table entries
    spiceNameHash.clear();

    for (const QString& qucspath : qucsPathList) {
        QDir thispath(qucspath);
        // get all the schematic files in the directory
        QFileInfoList spicefilesList = thispath.entryInfoList( QucsSettings.spiceExtensions, QDir::Files );
        // put each one in the hash table with the unique key the base name of
        // the file, note this will overwrite the value if the key already exists
        for (const QFileInfo& spicefile : spicefilesList) {
            schNameHash[spicefile.completeBaseName()] = spicefile.absoluteFilePath();
        }
    }

    // finally check the home/working directory
    QDir thispath(QucsSettings.QucsWorkDir);
    QFileInfoList spicefilesList = thispath.entryInfoList( QucsSettings.spiceExtensions, QDir::Files );
    // put each one in the hash table with the unique key the base name of
    // the file, note this will overwrite the value if the key already exists
    for (const QFileInfo& spicefile : spicefilesList) {
        spiceNameHash[spicefile.completeBaseName()] = spicefile.absoluteFilePath();
    }
}
*/
// -----------------------------------------------------------
// update the list of paths, pruning non-existing paths
void QucsApp::updatePathList()
{
    // check each path actually exists, if not remove it
    QMutableListIterator<QString> i(qucsPathList);
    while (i.hasNext()) {
        i.next();
        QDir thispath(i.value());
        if (!thispath.exists())
        {
            // the path does not exist, remove it from the list
            i.remove();
        }
    }
}

// replace the old path list with a new one
void QucsApp::updatePathList(QStringList newPathList)
{
    // clear out the old path list
    qucsPathList.clear();

    // copy the new path into the path list
    for (const QString& path : newPathList)
    {
        qucsPathList.append(path);
    }
    // do the normal path update operations
    updatePathList();
}


void QucsApp::updateRecentFilesList(QString s)
{
  QSettings* settings = new QucsSettingsFile;
  QucsSettings.RecentDocs.removeAll(s);
  QucsSettings.RecentDocs.prepend(s);
  if (QucsSettings.RecentDocs.size() > MaxRecentFiles) {
    QucsSettings.RecentDocs.removeLast();
  }
  settings->setValue("RecentDocs",QucsSettings.RecentDocs.join("*"));
  delete settings;
  slotUpdateRecentFiles();
}

void QucsApp::forgetRecentFile(const QString &s)
{
  if (QucsSettings.RecentDocs.removeAll(s) == 0) return;
  QSettings* settings = new QucsSettingsFile;
  settings->setValue("RecentDocs",QucsSettings.RecentDocs.join("*"));
  delete settings;
  slotUpdateRecentFiles();
}

void QucsApp::updateRecentProjectsList()
{
  QSettings* settings = new QucsSettingsFile;
  settings->setValue("RecentProjects",QucsSettings.RecentProjects.join("*"));
  delete settings;
  slotUpdateRecentProjects();
}

void QucsApp::updateRecentProjectsList(QString pathToProj)
{
  QSettings* settings = new QucsSettingsFile;
  QucsSettings.RecentProjects.removeAll(pathToProj);
  QucsSettings.RecentProjects.prepend(pathToProj);
  if (QucsSettings.RecentProjects.size() > MaxRecentFiles) {
    QucsSettings.RecentProjects.removeLast();
  }
  settings->setValue("RecentProjects",QucsSettings.RecentProjects.join("*"));
  delete settings;
  slotUpdateRecentProjects();
}

void QucsApp::slotSaveDiagramToGraphicsFile()
{
  slotSaveSchematicToGraphicsFile(true);
}

void QucsApp::slotSaveSchematicToGraphicsFile(bool diagram)
{
  ImageWriter writer(lastExportFilename);
  writer.setDiagram(diagram);
  if (!writer.print(DocumentTab->currentWidget())) {
    if (writer.copied()) {
      statusBar()->showMessage(tr("Copied into the clipboard as a picture"), 3000);
    } else {
      lastExportFilename = writer.getLastSavedFile();
      statusBar()->showMessage(tr("Exported to %1").arg(QDir::toNativeSeparators(lastExportFilename)), 4000);
    }
  }
}

// The selection - everything when nothing is selected - into the clipboard
// as a picture, drawn as the export dialog last had it (colours,
// background), the image at twice the size of the schematic.
namespace {
// A picture for the clipboard: twice the schematic's resolution, the colours
// and paper the Export dialog last had.
qucs_s::graphicsexport::Options clipboardOptions()
{
  using namespace qucs_s::graphicsexport;
  Options options;
  options.scale = 2.0;
  QucsSettingsFile settings;
  settings.beginGroup(QStringLiteral("Export"));
  const int colours = settings.value(QStringLiteral("Colours"), 0).toInt();
  if (colours >= int(Colours::Colour) && colours <= int(Colours::Monochrome))
    options.colours = Colours(colours);
  options.transparent = settings.value(QStringLiteral("Transparent"), false).toBool();
  settings.endGroup();
  return options;
}
} // namespace

void QucsApp::slotEditCopyImage()
{
  // A picture: itself (or its selection).
  if (auto *image = qobject_cast<ImageDoc *>(DocumentTab->currentWidget())) {
    image->copyImage();
    return;
  }
  Schematic *doc = currentSchematic();
  if (doc == nullptr)
    return;
  using namespace qucs_s::graphicsexport;
  Options options = clipboardOptions();
  options.selectionOnly = !area(doc, true).isEmpty();
  if (area(doc, options.selectionOnly).isEmpty()) {
    statusBar()->showMessage(tr("Nothing to copy: the document is empty"), 3000);
    return;
  }
  QGuiApplication::clipboard()->setMimeData(mimeData(doc, options));
  statusBar()->showMessage(options.selectionOnly
                               ? tr("The selection is in the clipboard as a picture")
                               : tr("The document is in the clipboard as a picture"),
                           3000);
}

// The circuit alone - drawn as a selection of it, the selection there was
// given back after - whatever is selected.
void QucsApp::slotEditCopyCircuitImage()
{
  Schematic *doc = currentSchematic();
  if (doc == nullptr)
    return;
  using namespace qucs_s::graphicsexport;
  Options options = clipboardOptions();
  options.selectionOnly = true;
  QMimeData *data = nullptr;
  {
    const CircuitAsSelection circuit(doc);
    if (!circuit.empty() && !area(doc, true).isEmpty()) data = mimeData(doc, options);
  }
  if (data == nullptr) {
    statusBar()->showMessage(tr("Nothing to copy: the document has no circuit"), 3000);
    return;
  }
  QGuiApplication::clipboard()->setMimeData(data);
  statusBar()->showMessage(tr("The circuit is in the clipboard as a picture, without diagrams or netlist blocks"), 3000);
}


void QucsApp::slotSimSettings()
{
    SimSettingsDialog *SetDlg = new SimSettingsDialog(this);
    SetDlg->exec();
    delete SetDlg;
    fillSimulatorsComboBox();
    simConsole->applyHostSetting();   // dock or window, as chosen
    recheckProblems();   // a ground symbol required or not
}

void QucsApp::slotSimulateWithSpice()
{
    if (Schematic* schematic = schematicIn(DocumentTab->currentWidget()))
    {
        if (TuningMode)
        {
            QFileInfo Info(schematic->getDocName());
            QString ext = Info.suffix();
            if (ext == "dpl")
            {
                QucsDoc *doc(dynamic_cast<QucsDoc*>(schematic));
                Q_ASSERT(doc != nullptr);
                schematic = dynamic_cast<Schematic*>(getSchematicWidget(doc));
                if (schematic == nullptr)
                {
                    return;
                }
            }
        }

        if (schematic->getDocName().isEmpty())
        {
            auto biasState = schematic->getShowBias();
            QMessageBox::warning(
                    this,
                    tr("Simulate schematic"),
                    tr("Schematic not saved! Simulation of unsaved schematic "
                      "not possible. Save schematic first!"));
            slotFileSaveAs();
            schematic->setShowBias(biasState);
            if (schematic->getDocName().isEmpty())
                return;   // not saved after all: nothing to simulate (and no Scratch/untitled)
        }
        // The pre-flight check: what the simulator would fail on is
        // listed on the Problems tab; errors bring the tab up. The run
        // goes ahead regardless (the simulator has the last word).
        if (!TuningMode)
            checkSchematic(schematic, false);
        // The run goes to the simulation console (a dock, not a modal
        // dialog): the console is brought up for an ordinary simulation,
        // left alone for DC bias display and tuner steps.
        SimulationRun *run = simConsole->startRun(schematic, !TuningMode && schematic->getShowBias() != 0);
        if (run == nullptr)
            return;   // another simulation is still running; the console says so
        a_lastSimulatedDoc = schematic->getDocName();
        // An optimization component optimizes (ngspice), but not in a DC
        // bias run or a tuner step.
        run->setOptimizationAllowed(!TuningMode && schematic->getShowBias() != 0);
        connect(run, &SimulationRun::simulated, this, &QucsApp::slotAfterSpiceSimulation);
        a_status->watchRun(run, schematic->getDocName());
        if (a_runs != nullptr) a_runs->watchSpiceRun(run, schematic);   // (in the Jobs window)
        run->start();
        simConsole->runLegacyWindow();   // legacy mode: modal until closed
    }
    else
    {
        QMessageBox::warning(
                this,
                tr("Simulate schematic"),
                tr("Simulation of text document is not possible!"));
    }
}

void QucsApp::slotSaveNetlist()
{
    if (QucsSettings.DefaultSimulator == spicecompat::simQucsator)
    {
        QMessageBox::information(
                this,
                tr("Save netlist"),
                tr("This action is supported only for SPICE simulators!"));
        return;
    }

    if (Schematic* schematic = schematicIn(DocumentTab->currentWidget()))
    {
        SimulationRun run(schematic, a_netlist2Console);   // netlist only: nothing attached
        run.saveNetlist();
    }
}

void QucsApp::slotGenerateNetlist()
{
    Schematic* schematic = currentSchematic();
    if (schematic == nullptr)
    {
        QMessageBox::information(this, tr("Generate netlist"), tr("Not a schematic tab!"));
        return;
    }
    if (QucsSettings.DefaultSimulator == spicecompat::simQucsator)
    {
        QMessageBox::information(
                this,
                tr("Generate netlist"),
                tr("This action is supported only for SPICE simulators!"));
        return;
    }
    if (schematic->getDocName().isEmpty())
    {
        QMessageBox::warning(
                this,
                tr("Generate netlist"),
                tr("Schematic not saved! The netlist goes to the schematic's "
                   "Scratch folder. Save schematic first!"));
        slotFileSaveAs();
        if (schematic->getDocName().isEmpty())
            return;
    }

    // What a run would flag, listed first (the netlist is written regardless).
    checkSchematic(schematic, false);

    const QString folder = misc::scratchDirFor(schematic->getDocName());
    QDir().mkpath(folder);
    const QString filename = QDir::toNativeSeparators(folder + "/spice4qucs.cir");
    SimulationRun run(schematic, false);   // netlist only: nothing attached
    if (!run.writeNetlist(filename))
    {
        QMessageBox::critical(this, tr("Generate netlist"),
                              tr("Could not write the netlist to %1").arg(filename));
        return;
    }
    a_lastSimulatedDoc = schematic->getDocName();   // Show Last Netlist finds it
    slotUpdateTreeview();                            // the Scratch category shows it
    editFile(filename, /*reloadFile=*/true);
    statusBar()->showMessage(tr("Netlist written to %1").arg(filename), 4000);
}

void QucsApp::slotCdlSettings()
{
    std::unique_ptr<CdlSettingsDialog> dlg(new CdlSettingsDialog(this));
    dlg->exec();
}

void QucsApp::slotSaveCdlNetlist()
{
    if (Schematic* schematic = schematicIn(DocumentTab->currentWidget()))
    {
        if (a_netlist2Console)
        {
            QString netlistString;
            {
                QTextStream netlistStream(&netlistString);
                CdlNetlistWriter cdlWriter(netlistStream, schematic, QucsSettings.ResolveSpicePrefix);
                if (!cdlWriter.write())
                {
                    QMessageBox::critical(
                            this,
                            tr("Save CDL netlist"),
                            tr("Save CDL netlist failed!"),
                            QMessageBox::Ok);
                }
                printf("\nCDL netlist:\n%s\n", netlistString.toUtf8().constData());
                Content->refresh();
            }
        }
        else
        {
            QFileInfo inf(schematic->getDocName());
            QString filename = misc::saveFileName(
                    this,
                    tr("Save CDL netlist"),
                    inf.path() + QDir::separator() + "netlist.cdl",
                    "CDL netlist (*.cdl)");

            if (filename.isEmpty())
            {
                return;
            }

            QFile netlistFile(filename);
            if (netlistFile.open(QIODevice::WriteOnly))
            {
                QTextStream netlistStream(&netlistFile);
                CdlNetlistWriter cdlWriter(netlistStream, schematic, QucsSettings.ResolveSpicePrefix);
                if (!cdlWriter.write())
                {
                    QMessageBox::critical(
                            this,
                            tr("Save CDL netlist"),
                            tr("Save CDL netlist failed!"),
                            QMessageBox::Ok);
                }
                netlistFile.close();
                Content->refresh();
            }
        }
    }
}

void QucsApp::slotAfterSpiceSimulation(SimulationRun *run)
{
    // The schematic that was simulated, which is not necessarily the one
    // in the current tab: the user may have switched tabs meanwhile - or
    // closed it, in which case there is nothing to show.
    Schematic *sch = run->schematic();
    if (sch == nullptr) return;
    if (TuningMode && run->hasError()) {
        simConsole->showConsole();
        return;
    }
    // Kept running with its tab closed: its graphs and scripts as ever, but
    // no data page opened, no palette switched for it (qucs_runs.cpp).
    const bool keptWithoutTab = a_runs != nullptr && a_runs->isParked(sch);
    if (run->wasSimulated() && !keptWithoutTab) {
        if(sch->getSimOpenDpl()) {
            if (sch->getShowBias() < 1) {
                if (!TuningMode) {
                    slotChangePage(sch->getDocName(),sch->getDataDisplay());
                } else if (!sch->getDocName().endsWith(".dpl")) {
                    slotChangePage(sch->getDocName(),sch->getDataDisplay());
                }
            }
        } else {
            if (sch->getShowBias() < 1  && !TuningMode) {
                int idx = Category::getModulesNr (QObject::tr("diagrams"));
                CompChoose->setCurrentIndex(idx);   // switch to diagrams
                slotSetCompView (idx);
            }
        }
    }

    // A DC bias run: the operating point of its devices on the tab (not
    // brought up - the labels on the schematic are what was asked for).
    if (run->wasSimulated() && sch->getShowBias() > 0 && !keptWithoutTab)
        messageDock->showOperatingPoint(sch, false);

    sch->reloadGraphs();
    sch->viewport()->update();
    if(sch->getSimRunScript()) {
      // run script
      octave->startOctave();
      octave->runOctaveScript(sch->getScript());
    }
    if (TuningMode) {
        tunerDia->SimulationEnded();
    }

    // Run post-simulation system commands
    runPostSimCommands(sch);

    // The dataset and the Scratch files are new: show them (not on every
    // tuner step, though).
    if (!TuningMode) Content->refresh();
}

void QucsApp::slotBuildVAModule()
{
    if (Schematic *Sch = currentSchematic()) {

        QFileInfo inf(Sch->getDocName());
        QString filename = misc::saveFileName(this,tr("Save Verilog-A module"),
                                                        inf.path()+QDir::separator()+"testmodule.va",
                                                        "Verilog-A (*.va)");
        if (filename.isEmpty()) return;

        QFile f(filename);
        if (f.open(QIODevice::WriteOnly)) {
            QTextStream stream(&f);
            VerilogAwriter *writer = new VerilogAwriter;
            if (!writer->createVA_module(stream,Sch)) {
                QMessageBox::critical(this,tr("Build Verilog-A module"),
                                      tr("This schematic is not a subcircuit!\n"
                                         "Use subcircuit to crete Verilog-A module!"),
                                          QMessageBox::Ok);
            }
            delete writer;
            f.close();
            Content->refresh();
        }
    }

}

void QucsApp::slotShowModel()
{
    DisplayDialog *dlg = new DisplayDialog(this,Symbol->ModelString,
                                           Symbol->SpiceString);
    dlg->exec();
    delete dlg;
}

void QucsApp::slotSearchLibComponent(const QString &comp)
{
    if (comp.isEmpty()) {
        QTreeWidgetItemIterator top_itm(libTreeWidget);
        while (*top_itm) {
            (*top_itm)->setExpanded(false);
            (*top_itm)->setHidden(false);
            for (int i = 0; i < (*top_itm)->childCount(); i++ ) {
                auto itm = (*top_itm)->child(i);
                itm->setHidden(false);
            }
            top_itm++;
        }
        return;
    }

    // (Every library's parts, those of the library search paths too.)
    for (int i = 0; i < libTreeWidget->topLevelItemCount(); i++) readLibraryParts(libTreeWidget->topLevelItem(i));
    QTreeWidgetItemIterator top_itm(libTreeWidget);
    while (*top_itm) {
        bool found = false;
        int cnt = (*top_itm)->childCount();
        if (cnt < 1) {
            top_itm++;
            continue;
        }
        for (int i = 0; i < cnt; i++ ) {
            auto itm = (*top_itm)->child(i);
            QString name =itm->text(0);
            if (name.contains(comp,Qt::CaseInsensitive)) {
                itm->setHidden(false);
                found=true;
            } else {
                itm->setHidden(true);
            }
        }
        if (found) {
            (*top_itm)->setExpanded(true);
            (*top_itm)->setHidden(false);
        } else {
            (*top_itm)->setExpanded(false);
            (*top_itm)->setHidden(true);
        }
        top_itm++;
    }
}

void QucsApp::slotSearchLibClear()
{
    LibCompSearch->clear();
    slotSearchLibComponent("");
}

// Close all documents except the current one
void QucsApp::slotFileCloseOthers()
{
  closeAllFiles(DocumentTab->currentIndex());
}

// Close all documents to the left of the current one
void QucsApp::slotFileCloseAllLeft()
{
  closeAllLeft(DocumentTab->currentIndex());
}

// Close all documents to the right of the current one
void QucsApp::slotFileCloseAllRight()
{
  closeAllRight(DocumentTab->currentIndex());
}

// Close all documents
void QucsApp::slotFileCloseAll()
{
  // close all tabs
  closeAllFiles();
  // create empty schematic
  slotFileNew();
}

void QucsApp::runPostSimCommands(Schematic* sch)
{
  if (!sch) {
    return;
  }
  for (Component* c : sch->a_DocComps) {
    // Process "system command" components (CMD) only
    if (c->Model != "CMD") {
      continue;
    }

    // Discard if the component is disabled
    if (c->isActive != COMP_IS_ACTIVE) {
      continue;
    }

    if (c->Props.isEmpty()) {
      continue;
    }
    // Command line content
    QString cmd     = c->Props.at(0)->Value.trimmed();
    // Open a terminal to run the commands
    QString console = c->Props.count() > 1 ? c->Props.at(1)->Value.trimmed() : "no";
    // Keep the terminal open after execution
    QString hold    = c->Props.count() > 2 ? c->Props.at(2)->Value.trimmed() : "no";
    if (cmd.isEmpty()) {
      continue;
    }

    // Expand ~ to the user's home directory
    if (cmd.startsWith("~/") || cmd == "~")
      cmd.replace(0, 1, QDir::homePath());

    // Join multi-line commands into a single shell statement, skipping comments and blank lines
    QStringList lines = cmd.split('\n', Qt::SkipEmptyParts);
    QStringList filteredLines;
    for (const QString& line : qAsConst(lines)) {
      QString trimmed = line.trimmed();
      if (trimmed.isEmpty() || trimmed.startsWith('#'))
        continue;
    filteredLines.append(line);
    }
    QString shellCmd = filteredLines.join(" && ");

    if (console == "yes") {
      #if defined(Q_OS_WIN)
        // Expand %USERPROFILE% for ~ on Windows
        QString winCmd = shellCmd;
        winCmd.replace("~", "%USERPROFILE%");

        if (console == "yes") {
          // /K keeps the window open after execution regardless of the "hold" flag,
          // since on Windows there is no clean way to conditionally close cmd.exe.
          QProcess::startDetached("cmd.exe", {"/K", winCmd});
        } else {
          QProcess::startDetached("cmd.exe", {"/C", winCmd});
        }
      #elif defined(Q_OS_MACOS)
            // macOS: use osascript to open Terminal.app and run the command
            QString script = QString("tell application \"Terminal\" to do script \"%1\"").arg(shellCmd);
            QProcess::startDetached("osascript", {"-e", script});
      #else
      // Linux: try common terminal emulators in order of preference
      QStringList terms = {"konsole", "gnome-terminal", "xfce4-terminal", "lxterminal", "xterm"};
      bool launched = false;
      for (const QString& term : terms) {
        QString exe = QStandardPaths::findExecutable(term);
        if (exe.isEmpty()) {
          continue;
        }
        // Launch with a clean environment. Otherwise conflicts between the Qt version of Qucs-S and the terminal emulator arise
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove("LD_LIBRARY_PATH");
        env.remove("LD_PRELOAD");
        process.setProcessEnvironment(env);
        process.setProgram(exe);
        process.setArguments(term == "gnome-terminal"
                                 ? QStringList{"--", "/bin/bash", "-c", hold == "yes" ? shellCmd + "; exec bash" : shellCmd}
                                 : QStringList{"-e", "/bin/bash", "-c", hold == "yes" ? shellCmd + "; exec bash" : shellCmd});
        launched = process.startDetached();
        if (launched) {
          break;
        }
      }
      if (!launched) {
        QMessageBox::warning(nullptr, tr("System Command"),
                             tr("Could not find a terminal emulator. Tried: xterm, konsole, gnome-terminal.\n"
                                "Install one or run without console mode."));
      }
#endif
    } else {
#ifdef Q_OS_WIN
      QProcess::startDetached("cmd.exe", {"/C", shellCmd});
#else
      QProcess::startDetached("/bin/bash", {"-c", shellCmd});
#endif
    }
  }
}

void QucsFileSystemModel::setOpenProject(const QString &path)
{
  a_openProject = path.isEmpty() ? QString() : QDir::cleanPath(path);
  a_openProjectCanonical = path.isEmpty() ? QString() : QFileInfo(path).canonicalFilePath();
}

QVariant QucsFileSystemModel::data( const QModelIndex& index, int role ) const
{
    if (role == ProjectStateRole || role == RowStateRole || role == Qt::ToolTipRole) {
        ProjectState state = NoProject;
        const QString path = filePath(index);
        if (isDir(index) && qucs_s::workspace::isProjectFolder(path)) {   // (".." never is)
            const bool open = !a_openProject.isEmpty()
                              && (QDir::cleanPath(path) == a_openProject
                                  || (!a_openProjectCanonical.isEmpty() && QFileInfo(path).canonicalFilePath() == a_openProjectCanonical));
            state = open ? OpenProject : ClosedProject;
        }
        if (role == ProjectStateRole) return int(state);
        if (role == RowStateRole)
            return state == NoProject ? QString()
                 : qucs_s::workspace::isDanglingLink(path) ? QStringLiteral("missing")
                 : state == OpenProject ? QStringLiteral("open") : QStringLiteral("closed");
        // What its dot says, and where a linked project is from.
        QStringList lines;
        if (state != NoProject) lines << (state == OpenProject ? tr("The project open now") : tr("A project, not open"));
        if (qucs_s::workspace::isDanglingLink(path))
            lines << tr("Linked from %1, which is not there now (moved, deleted, or on a drive not mounted).\n"
                        "Unlink Project (right-click) removes the link.")
                         .arg(QDir::toNativeSeparators(qucs_s::workspace::linkTarget(path)));
        else if (qucs_s::workspace::isLink(path))
            lines << tr("Linked from %1").arg(QDir::toNativeSeparators(qucs_s::workspace::linkTarget(path)));
        if (!lines.isEmpty()) return lines.join(QLatin1Char('\n'));
        return QFileSystemModel::data(index, role);
    }
    if (role == Qt::DecorationRole) { // it's an icon
        if (isDir(index) && qucs_s::workspace::isProjectFolder(filePath(index))) { // it's a Qucs project
            // for some reason SVG does not always work on Windows, so use PNG
            return QIcon(":bitmaps/hicolor/128x128/apps/qucs.png");
        }
    }
    // A link that leads nowhere now: greyed.
    if (role == Qt::ForegroundRole && qucs_s::workspace::isDanglingLink(filePath(index)))
        return QApplication::palette().brush(QPalette::Disabled, QPalette::Text);
    // A project linked into the workspace (Link Project): in italics (and
    // where it is as the tooltip, above).
    if (role == Qt::FontRole) {
        const QString path = filePath(index);
        if (qucs_s::workspace::isLink(path)) {
            QFont font = QFileSystemModel::data(index, role).value<QFont>();
            font.setItalic(true);
            return font;
        }
    }
    // return default system icon
    return QFileSystemModel::data(index, role);
}

void QucsSortFilterProxyModel::refilter()
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
  beginFilterChange();
  endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
  invalidateFilter();
#endif
}

void QucsSortFilterProxyModel::setNameFilter(const QString &text)
{
  if (text == a_nameFilter) return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
  beginFilterChange();
  a_nameFilter = text;
  a_nameMatcher = qucs_s::files::NameFilter(text);
  endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
  a_nameFilter = text;
  a_nameMatcher = qucs_s::files::NameFilter(text);
  invalidateFilter();
#endif
}

bool QucsSortFilterProxyModel::filterAcceptsRow(int row, const QModelIndex &parent) const
{
  const auto *model = qobject_cast<const QFileSystemModel *>(sourceModel());
  if (model == nullptr) return true;
  // Folders, and a link that leads nowhere now (to be unlinked) - not the
  // system's other files (a FIFO, a socket) that listing it brings.
  const QModelIndex index = model->index(row, 0, parent);
  if (!model->isDir(index) && !qucs_s::workspace::isDanglingLink(model->filePath(index))) return false;
  // (Gone since the model read it - and no link, which a link that leads
  // nowhere is: not there.)
  if (const QFileInfo there(model->filePath(index)); !there.exists() && !there.isSymLink()) return false;
  if (a_nameFilter.isEmpty()) return true;
  // Only the folder shown is filtered: those on the way to it hold it.
  if (parent != model->index(model->rootPath())) return true;
  const QString name = model->fileName(model->index(row, 0, parent));
  return name == QLatin1String("..") || a_nameMatcher.matches(name);
}

// function below is adapted from https://stackoverflow.com/questions/10789284/qfilesystemmodel-sorting-dirsfirst
bool QucsSortFilterProxyModel::lessThan(const QModelIndex &left, const QModelIndex &right) const
{
    // if sorting by file names column
    if (sortColumn() == 0) {
        QucsFileSystemModel *model = qobject_cast<QucsFileSystemModel*>(sourceModel());
        // get the current sort order (do we need this ?)
        bool asc = sortOrder() == Qt::AscendingOrder;

        QFileInfo leftFileInfo = model->fileInfo(left);
        QFileInfo rightFileInfo = model->fileInfo(right);

        // If DotAndDot move in the beginning
        if (sourceModel()->data(left).toString() == "..")
            return asc;
        if (sourceModel()->data(right).toString() == "..")
            return !asc;

        // move dirs upper
        if (!leftFileInfo.isDir() && rightFileInfo.isDir()) {
            return !asc;
        }
        if (leftFileInfo.isDir() && !rightFileInfo.isDir()) {
            return asc;
        }
        // move projects upper
        if (leftFileInfo.isDir() && rightFileInfo.isDir()) {
            const bool leftProject = qucs_s::workspace::isProjectFolder(leftFileInfo.absoluteFilePath());
            const bool rightProject = qucs_s::workspace::isProjectFolder(rightFileInfo.absoluteFilePath());
            if (!leftProject && rightProject) {
                return !asc;
            }
            if (leftProject && !rightProject) {
                return asc;
            }
        }
    }

    return QSortFilterProxyModel::lessThan(left, right);
}

ContextMenuTabWidget::ContextMenuTabWidget(QucsApp *parent) : QTabWidget(parent)
{
  App = parent;
  setContextMenuPolicy(Qt::CustomContextMenu);
  connect(this, SIGNAL(customContextMenuRequested(const QPoint&)), this, SLOT(showContextMenu(const QPoint&)));
  setAcceptDrops(true);
}

void ContextMenuTabWidget::dragEnterEvent(QDragEnterEvent *event)
{
  if (misc::localFiles(event->mimeData()).isEmpty()) {
    event->ignore();
    return;
  }
  event->setDropAction(Qt::CopyAction);
  event->accept();
}

void ContextMenuTabWidget::dragMoveEvent(QDragMoveEvent *event)
{
  event->setDropAction(Qt::CopyAction);
  event->accept();
}

void ContextMenuTabWidget::dropEvent(QDropEvent *event)
{
  const QStringList files = misc::localFiles(event->mimeData());
  if (files.isEmpty() || App == nullptr) {
    event->ignore();
    return;
  }
  event->setDropAction(Qt::CopyAction);
  event->accept();
  App->openDroppedFiles(files, this);
}

void ContextMenuTabWidget::showContextMenu(const QPoint& point)
{
  if (point.isNull()) {
    qDebug() << "ContextMenuTabWidget::showContextMenu() : point is null!";
    return;
  }

  contextTabIndex = tabBar()->tabAt(point);
  qDebug() << "contextTabIndex =" << contextTabIndex;
  App->setActivePane(this);   // the menu's actions work on the active pane
  if (contextTabIndex >= 0) { // clicked over a tab
    QMenu menu(this);

#define APPEND_MENU(action, slot, text)         \
    {                                           \
          QAction *action = new QAction(tr(text), &menu);    \
          connect(action, SIGNAL(triggered()), SLOT(slot())); \
          menu.addAction(action); \
    }

    APPEND_MENU(ActionCxMenuClose, slotCxMenuClose, "Close")
    APPEND_MENU(ActionCxMenuCloseOthers, slotCxMenuCloseOthers, "Close all but this")
    APPEND_MENU(ActionCxMenuCloseOthers, slotCxMenuCloseLeft, "Close all to the left")
    APPEND_MENU(ActionCxMenuCloseOthers, slotCxMenuCloseRight, "Close all to the right")
    APPEND_MENU(ActionCxMenuCloseAll, slotCxMenuCloseAll, "Close all")
    menu.addSeparator();
    APPEND_MENU(ActionCxMenuMoveToPane, slotCxMenuMoveToNextPane, "Move to next pane")
    if (QAction *maximize = App->maximizeDocumentAction()) menu.addAction(maximize);
    menu.addSeparator();
    APPEND_MENU(ActionCxMenuCopyPath, slotCxMenuCopyPath, "Copy full path")
    APPEND_MENU(ActionCxMenuOpenFolder, slotCxMenuOpenFolder, "Open containing folder")
#undef APPEND_MENU

    menu.exec(tabBar()->mapToGlobal(point));
  }
}

void ContextMenuTabWidget::slotCxMenuClose()
{
  // close tab where the context menu was opened
  App->slotFileClose(contextTabIndex);
}

void ContextMenuTabWidget::slotCxMenuCloseOthers()
{
  // close all tabs, except the one where the context menu was opened
  App->closeAllFiles(contextTabIndex);
}

void ContextMenuTabWidget::slotCxMenuCloseLeft()
{
  // close all tabs to the left of the current one
  App->closeAllLeft(contextTabIndex);
}

void ContextMenuTabWidget::slotCxMenuCloseRight()
{
  // close all tabs to the right of the current one
  App->closeAllRight(contextTabIndex);
}

void ContextMenuTabWidget::slotCxMenuCloseAll()
{
  App->slotFileCloseAll();
}

void ContextMenuTabWidget::slotCxMenuMoveToNextPane()
{
  // The document under the menu goes to the next pane (a new one to the
  // right, or below, when this is the only pane).
  setCurrentIndex(contextTabIndex);
  App->slotMoveDocumentToNextPane();
}

void ContextMenuTabWidget::slotCxMenuCopyPath()
{
  // get the document where the context menu was opened
  QucsDoc *d = App->getDoc(contextTabIndex);
  // copy the document full path to the clipboard
  QClipboard *cb = QApplication::clipboard();
  cb->setText(d->getDocName());
}

void ContextMenuTabWidget::slotCxMenuOpenFolder()
{
  // get the document where the context menu was opened
  QucsDoc *d = App->getDoc(contextTabIndex);
  QString dName = d->getDocName();
  // a not-yet-saved document does not have a DocName
  if (!dName.isEmpty()) {
    QFileInfo Info(dName);
    QDesktopServices::openUrl(QUrl::fromLocalFile(Info.canonicalPath()));
  }
}
