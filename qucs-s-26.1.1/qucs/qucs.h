/***************************************************************************
                                   qucs.h
                                  --------
    begin                : Thu Aug 28 2003
    copyright            : (C) 2003 by Michael Margraf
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

#ifndef QUCS_H
#define QUCS_H

#include "dialogs/qucsshortcutdialog.h"
#include "qucsshortcutmanager.h"
#include "namefilter.h"
#include "projectlibraries.h"
#include <QFileSystemModel>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHash>
#include <QMainWindow>
#include <QPointer>
#include <QProcess>
#include <QSortFilterProxyModel>
#include <QStack>
#include <QString>

#include <utility>

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

class QucsDoc;
class Schematic;
namespace qucs_s::session { struct Workspace; }
class TextDoc;
class SimMessage;
class MouseActions;
class SearchDialog;
class OctaveWindow;
class MessageDock;
class ProjectView;
class ContextMenuTabWidget;
class TunerDialog;
class tunerElement;
class SimulationRun;
class SimulationConsole;
class ProcessConsole;
class PythonDataViewer;
class PythonDoc;
class PythonPlotsPane;
class PythonRunConsole;
class PythonVariablesPane;
class QActionGroup;
class QucsControl;
class QJsonObject;
class QImage;
namespace qucs_s::python { class Exchange; }
namespace qucs_s::runs { class Tracker; }
namespace qucs_s::claude::jobs { struct Job; }
class ClaudeCodeTabs;
class FileBrowser;
class ZipDoc;
class PptxDoc;
class DocxDoc;
class MultiphysicsDoc;
class MultiphysicsPanel;
class RF25Doc;
class RF25Panel;
class Multiphysics3DDoc;
class Multiphysics3DPanel;
class StatusPanel;

class QLabel;
class QAction;
class QActionGroup;
class QLineEdit;
class QComboBox;
class QTabWidget;
class QSplitter;
class PaneWidget;
class FindBar;
class FindReplaceDialog;
class QDir;
class QMouseEvent;
class QCloseEvent;
class QMenu;
class QToolBar;
class QToolButton;
class QSettings;
class QListWidgetItem;
class QTreeWidget;
class QTreeWidgetItem;
class QListWidget;
class QShortcut;
class QListView;
class QModelIndex;
class QPushButton;
class QTextEdit;
class QFrame;
class QTimer;
class QFileSystemWatcher;
namespace qucs_s { namespace autosave { struct Entry; } }

class SymbolWidget;

typedef bool (Schematic::*pToggleFunc)();
typedef void (MouseActions::*pMouseFunc)(Schematic *, QMouseEvent *);
typedef void (MouseActions::*pMouseFunc2)(Schematic *, QMouseEvent *, float,
                                          float);

class QucsFileSystemModel : public QFileSystemModel {
  Q_OBJECT
public:
  explicit QucsFileSystemModel(QObject *parent = nullptr)
      : QFileSystemModel(parent){};
  QVariant data(const QModelIndex &index, int role) const override;

  /// What a row is as a project (ProjectStateRole): none (a file, "..", a
  /// folder that is no project), a project, or the project open now.
  enum ProjectState { NoProject = 0, ClosedProject, OpenProject };
  static constexpr int ProjectStateRole = Qt::UserRole + 100;
  /// What a row of the Projects or Workspaces panel is, in a word: "open"
  /// (the one open now), "closed", or "missing" (its folder is not there).
  /// The panels draw it as a dot and as grey text; get_ui reads this, so a
  /// reader of the window is told what a viewer sees.
  static constexpr int RowStateRole = Qt::UserRole + 101;
  /// The project open now, by its folder (empty: none). A row is it when it
  /// is that folder - or leads to it, as a linked project does.
  void setOpenProject(const QString &path);
  QString openProject() const { return a_openProject; }

private:
  QString a_openProject;           // as given, cleaned
  QString a_openProjectCanonical;  // the folder it is
};

class QucsSortFilterProxyModel : public QSortFilterProxyModel {
  Q_OBJECT

public:
  explicit QucsSortFilterProxyModel(QObject *parent = nullptr)
      : QSortFilterProxyModel(parent){};

  /// Lists only the entries of the folder shown whose names \a text finds
  /// - names that hold it, or in which it finds a match as a regular
  /// expression (qucs_s::files::NameFilter), without regard to case -
  /// ".." always; empty: all of them. The folders above it are never left
  /// out (they hold it).
  void setNameFilter(const QString &text);
  QString nameFilter() const { return a_nameFilter; }
  /// The rows looked at again: one whose file is gone (a link unlinked,
  /// a project deleted) goes at once - the model's watcher took a second
  /// or three, the row's entries off meanwhile.
  void refilter();

protected:
  bool lessThan(const QModelIndex &left,
                const QModelIndex &right) const override;
  bool filterAcceptsRow(int row, const QModelIndex &parent) const override;

private:
  QString a_nameFilter;
  qucs_s::files::NameFilter a_nameMatcher;   // a_nameFilter's
};

class QucsApp : public QMainWindow {
  Q_OBJECT
public:
  QucsApp(bool netlist2Console);
  ~QucsApp();
  bool eventFilter(QObject *watched, QEvent *event) override;
  bool closeTabsRange(int startTab, int stopTab, int exceptTab = -1);
  bool closeAllFiles(int exceptTab = -1);
  bool closeAllLeft(int);
  bool closeAllRight(int);
  /// Loads a document into a tab. With \a checkDataNames the user is asked to
  /// rename dataset/display files that do not match the schematic's name.
  bool gotoPage(const QString &, bool reloadPage = false, bool checkDataNames = true);
  /// A new ZIP archive in a tab, with nothing in it yet and no file (the
  /// File Browser's New Zip…): files and folders dropped in or added, it
  /// is saved where Save As says - offering \a folder and a name free
  /// there (Archive.zip, Archive 2.zip, ...).
  ZipDoc *newArchive(const QString &folder);
  /// Saves a document (the current one by default) to its file; Save As
  /// for one without.
  bool saveFile(QucsDoc *Doc = 0);
  /// The same; a schematic whose file holds git's conflict marks (kept in
  /// its tab as it was) written over its file only with \a writeOverConflict
  /// when nobody can be asked (Claude's save_document's 'replace').
  bool saveFile(QucsDoc *Doc, bool writeOverConflict);
  bool saveAs();
  /// Saves \a Doc under \a fileName from now on (Save As without its
  /// dialogs: the caller checked the name).
  bool saveDocumentAs(QucsDoc *Doc, const QString &fileName);
  /// \a s taken out of Recent Documents (a file saved for a tool's own
  /// use - an untitled schematic in the scratch folder, to be simulated).
  void forgetRecentFile(const QString &s);
  /// The document in tab \a No of the active pane; the current one for
  /// No < 0.
  QucsDoc *getDoc(int No = -1);
  /// The open document with this file name, in any pane; \a Pos gets its
  /// tab index within its pane (paneOf() names the pane).
  QucsDoc *findDoc(QString, int *Pos = 0);
  /// The open text document with this file name, or nullptr if it is not
  /// open or the open document with that name is a schematic.
  TextDoc *findTextDoc(const QString &fileName);
  /// The schematic shown in the current tab, or nullptr when the tab holds
  /// a text document (or there is no tab). Use this instead of casting
  /// DocumentTab->currentWidget().
  Schematic *currentSchematic() const;

  // --- Editor panes. Documents open in tab widgets ("panes") laid out in
  // up to a 2x2 grid; DocumentTab is the active pane, where documents
  // open and the actions apply. A pane is a ContextMenuTabWidget inside a
  // PaneWidget (which draws the active-pane marker) inside a row
  // QSplitter inside the vertical splitter that is the central widget.
  ContextMenuTabWidget *activePane() const { return DocumentTab; }
  /// The panes, row by row, left to right.
  QList<ContextMenuTabWidget *> panes() const;
  /// The pane a document widget is in, or nullptr.
  ContextMenuTabWidget *paneOf(QWidget *document) const;
  /// Makes a pane the active one (the UI follows its current document).
  void setActivePane(ContextMenuTabWidget *pane);
  /// Makes the pane holding this widget the active one.
  void activatePaneOf(QWidget *widget);
  /// Puts an open document in front: its pane active, its tab current.
  void showDocument(QWidget *document);

  // --- Runs (qucs_runs.cpp, simulationruns.h): every simulation, solve,
  // sweep and optimization in the Jobs window, a document kept running with
  // its tab closed, the tabs closed lately.
  qucs_s::runs::Tracker *runTracker() const { return a_runs; }
  /// The Jobs window, opened or brought forward.
  void showRunningJobs();
  /// A document kept running without its tab, back in a tab of the active
  /// pane and in front; false when it is not one kept so.
  bool bringBackDocument(QWidget *document);
  /// The job's document in front: kept without a tab, brought back; open,
  /// shown; else its file opened. With \a show false, whether it could be.
  bool showJobDocument(const qucs_s::claude::jobs::Job &job, bool show = true);
  /// The \a index-th tab closed lately (0: the last) opened again.
  bool reopenClosedTab(int index = 0);
  QAction *showJobsAction = nullptr;       // Simulation > Running Jobs..., the toolbar's Jobs
  QAction *reopenClosedAction = nullptr;   // File > Reopen Closed Tab (Ctrl+Shift+T)
  QMenu *recentlyClosedMenu = nullptr;     // File > Recently Closed Tabs
  QToolBar *runsToolbar = nullptr;
  /// Quitting with runs going: asked; false to stay. Those kept without a tab
  /// with changes come back to be asked about.
  bool confirmQuitWithRuns();
  /// After closeAllFiles() for a quit: \a quitting, those kept let go; else
  /// back to normal.
  void quitEnded(bool quitting);
  /// The document view maximized: the active pane fills the window, the
  /// other panes and the docked panels hidden; the menus, toolbars and
  /// status bar stay, as do floating panels (a tab double-clicked, View >
  /// Panes > Maximize Document). Turned off, the panels come back as they
  /// were, with any that came up in the meantime (a simulation's console),
  /// and the panes at their sizes.
  void setDocumentMaximized(bool on);
  bool isDocumentMaximized() const;
  /// View > Panes > Maximize Document, also in a tab's menu.
  QAction *maximizeDocumentAction() const { return maximizeDocument; }
  /// The binary dataset \a path (datasetfile.h) written out as text, where
  /// a file dialog says (into \a target without one); false when it is not.
  bool saveDatasetAsText(const QString &path, const QString &target = QString());
  /// Gives every open schematic the paper of the settings and the theme
  /// (misc::paperColor()), and the inline text editor with it.
  void applyPaper();
  /// Puts \a theme on the application (apptheme::apply()), keeps it in the
  /// settings and brings everything that depends on it in line.
  void applyTheme(int theme);
  /// What depends on the theme, after it changed: the component list's
  /// colours and icons, the paper, the text editors, the tabs' close
  /// buttons, View > Theme.
  void applyLook();
  /// Draws every open schematic again with the grid the settings say
  /// (QucsSettings.GridMode), and brings View > Show Grid in line.
  void applyGridSetting();
  /// The tab of the document \a w: its file's name, cut as the settings
  /// say (QucsSettings.FileNameCap, misc::shownFileName()), its whole path
  /// as its tooltip; "untitled" without a file.
  void titleDocumentTab(QWidget *w);
  /// Every document's tab, and the Claude Code panels' names of files,
  /// titled again (the cap of file names changed).
  void titleFileNames();
  /// View > Show Grid: for the current document, or - when the settings
  /// show or hide the grid everywhere - for all schematics.
  void updateGridAction();
  /// Values at the Marker: checked as the schematic in front shows them.
  void updateCursorValuesAction();
  /// Locks the toolbars where they are - none can be dragged elsewhere,
  /// one left floating goes back to the window - or unlocks them; kept in
  /// the settings (View > Toolbars > Lock Toolbars).
  void setToolbarsLocked(bool locked);
  bool toolbarsLocked() const;
  /// The window's toolbars: File, Edit, View, Work, Simulate, Hierarchy.
  QList<QToolBar *> toolbars() const;
  /// The find bar under a pane's documents.
  FindBar *findBarOf(ContextMenuTabWidget *pane) const;
  /// All open documents, pane by pane, in tab order.
  QList<QucsDoc *> allDocuments() const;
  /// The revision of the pen's drawing on the open layout or presentation
  /// \a file (nought: none open, or never drawn on) and, when that is not
  /// \a known, the drawing read, a stroke a line - what a prompt to Claude
  /// tells of it.
  std::pair<quint64, QString> drawingsOf(const QString &file, quint64 known = 0) const;
  /// The Simulate toolbar's list of the simulators installed (its items'
  /// data: spicecompat::Simulator).
  QComboBox *simulatorList() const { return simulatorsCombobox; }
  /// Every text document highlighted again, as the settings now say (the
  /// formats, the language chosen for each suffix); the status bar too.
  void applySyntaxSettings();
  /// The widget a document is shown in (a Schematic or a TextDoc).
  static QWidget *documentWidget(QucsDoc *doc);
  bool canSplitRight() const;
  bool canSplitDown() const;
  bool canClosePane() const { return panes().size() > 1; }
  /// Moves a document to another pane, keeping its tab title and marker.
  void moveDocument(QWidget *document, ContextMenuTabWidget *to);
  /// Where a pane is in the grid: its row and column, from 0.
  QPoint paneCell(ContextMenuTabWidget *pane) const;
  /// A pane's rectangle in the window, its tabs and all.
  QRect paneRect(ContextMenuTabWidget *pane) const;

  ProjectView *projectView() const { return Content; }
  QListView *projectsView() const { return Projects; }
  MessageDock *messages() const { return messageDock; }
  /// The status bar's hint and chips (statusbar.h).
  StatusPanel *statusPanel() const { return a_status; }
  SimulationConsole *simulationConsole() const { return simConsole; }
  /// The Terminal dock's shell and the Python Shell dock's interpreter.
  ProcessConsole *terminalConsole() const { return terminal; }
  ProcessConsole *pythonConsole() const { return pythonShell; }
  OctaveWindow *octaveWindow() const { return octave; }
  QDockWidget *terminalDockWidget() const { return terminalDock; }
  QDockWidget *pythonDockWidget() const { return pythonDock; }
  /// The Claude Code dock (claudecodetabs.h): conversations with Claude
  /// Code, a tab each, in the workspace folder unless another is chosen.
  ClaudeCodeTabs *claudeCode() const { return claudeTabs; }
  FileBrowser *fileBrowserPanel() const { return fileBrowser; }
  /// The pages of the left dock. They were jumped to by bare number, so a
  /// page added before another moved every jump to the wrong panel - and
  /// the number a session kept meant another page the next time; each is
  /// looked up by page now.
  enum class SidePage { Workspaces, Projects, Content, Components, Libraries, FileBrowser, Multiphysics, Rf25, Multiphysics3D };
  /// Where \a page is in the dock, or -1 when this build has it not.
  int sidePage(SidePage page) const;
  /// Shows \a page; false when it is not there.
  bool showSidePage(SidePage page);
  /// \a page as a session file names it ("content"); empty for none.
  static QString sidePageName(SidePage page);
  /// The page in front, as a session file names it.
  QString currentSidePageName() const;
  /// Shows the page of that name (sidePageName's); false when there is no
  /// such page.
  bool showSidePageNamed(const QString &name);
  /// The Workspaces panel's list: the workspaces opened before, the one
  /// open now marked as the Projects panel marks the open project.
  QListWidget *workspacesPanel() const { return Workspaces; }
  /// The Workspaces list filled again: the history newest first, the one
  /// open now with its dot, and one whose folder is gone greyed.
  void refreshWorkspaces();
  /// The workspace a row of that panel names.
  QString workspaceOfRow(const QListWidgetItem *item) const;
  /// The open project's folder in the File Browser (the Content panel's
  /// Open in File Browser): the tab showing it, else a new one; the File
  /// Browser in front. Nothing without a project open.
  void showProjectInFileBrowser();
  /// The Multiphysics tab of the left dock (multiphysicspanel.h).
  MultiphysicsPanel *multiphysicsPanel() const { return a_multiphysicsPanel; }
  QMenu *multiphysicsMenu() const { return a_multiphysicsMenu; }
  /// The RF 2.5D tab of the left dock (rf25panel.h).
  RF25Panel *rf25Panel() const { return a_rf25Panel; }
  QMenu *rf25Menu() const { return a_rf25Menu; }
  /// The Multiphysics 3D tab of the left dock (multiphysics3dpanel.h).
  Multiphysics3DPanel *multiphysics3DPanel() const { return a_multiphysics3DPanel; }
  QMenu *multiphysics3DMenu() const { return a_multiphysics3DMenu; }
  QDockWidget *claudeDockWidget() const { return claudeDock; }
  /// The dock the tuner is shown in while tuning is on (made the first time).
  QDockWidget *tunerDockWidget() const { return tunerDock; }
  /// Shows the Claude Code dock, the prompt ready; hides it when it shows.
  void toggleClaudeCode();
  /// Claude changed \a files: those open in Qucs-S without changes of
  /// their own are loaded again, the others left as they are.
  void reloadChangedFiles(const QStringList &files);
  /// Loads an open document again from its file, where the user was in
  /// it (a text document keeps its cursor and scroll). False when it could
  /// not be read.
  bool reloadDocument(QucsDoc *doc);
  /// How reloadFromDisk() went.
  enum class Reloaded { Yes, Failed, InConflict, AsBefore };
  /// \a doc read again from its file (reloadDocument()), unless it cannot
  /// be: a schematic, data display or symbol whose file holds git's
  /// conflict marks (a merge in conflict) is kept as it is (InConflict),
  /// and one whose file did not read has what it held put back (Failed).
  /// Either is tried, and said, once a state of the file: not again until
  /// the file changes (AsBefore).
  Reloaded reloadFromDisk(QucsDoc *doc);
  /// Whether the tab of \a file was kept as it was, its file in conflict.
  bool keptInConflict(const QString &file) const;
  /// What is said of a tab kept so.
  static QString keptInConflictText(const QString &name);
  /// The files of the open documents changed on disk by another program
  /// (a script, a shell command, OpenVAF): each without unsaved changes is
  /// loaded again, as Claude's changes are; one with them is left, and
  /// the status bar says so.
  void documentsChangedOnDisk();
  /// The shell the Terminal dock runs: $SHELL (or /bin/sh) as a login
  /// shell on Unix, PowerShell on Windows.
  static QString shellProgram();
  static QStringList shellArguments();
  /// The interpreter the Python Shell dock runs: the one set under
  /// Application Settings, Locations, else python3 (or python) on PATH.
  static QString pythonProgram();
  /// Points the docks at the programs the settings name now (they take
  /// effect at the next Restart).
  void updateConsolePrograms();
  /// File > Export Settings: every preference into \a path (settingsio.h),
  /// the application's in the store first.
  bool exportSettingsTo(const QString &path, QString *error = nullptr);
  /// File > Import Settings: the settings in \a path replace the current
  /// ones, which are saved first as a backup, and the application is
  /// brought in line - asking first, with what it changes, and telling
  /// what came of it when \a ask; \a report says it too. False when
  /// nothing was imported.
  bool importSettingsFrom(const QString &path, bool ask = true, QString *report = nullptr);
  /// The program name that, registered for a suffix under Application
  /// Settings, File Types, opens the file in Qucs' own text editor.
  static constexpr const char *QucsEditorProgram = "qucs-editor";
  /// The suffixes Qucs opens in its own text editor by default (its own
  /// document types: HDL, Verilog-A, Octave, netlists, SPICE).
  static const QStringList &textDocumentSuffixes();
  /// Other text formats, opened with the text editor from the settings
  /// (the built-in one unless an external editor is configured).
  static const QStringList &textFileSuffixes();
  /// The program registered for a suffix under File Types, or empty.
  QString userProgramFor(const QString &suffix) const;
  /// Opens the project directory (".../name_prj", or any folder when
  /// QucsSettings.AnyFolderIsProject - workspace.h): closes the open
  /// documents, points the work directory, the Content panel and the
  /// Scratch folder at it.
  void openProject(const QString &);
  /// Moves the project folder \a path to the trash after asking (the
  /// question names the folder and what is in it; a deletion for good only
  /// where there is no trash, asked for again) - or, for a project linked
  /// into the workspace, removes the link only. Refused while a document
  /// open from it has unsaved changes; the others close.
  bool deleteProject(const QString &path);
  /// Removes the link \a path of a project linked into the workspace (Link
  /// Project) after asking; the project's files stay where they are. Open
  /// through it, the project closes first (asking about unsaved changes:
  /// false when that is refused); documents open through it otherwise
  /// close, refused while one has unsaved changes.
  bool unlinkProject(const QString &path);
  /// The workspace becomes \a dir (made if missing): the Projects panel
  /// lists it, the open project and documents are closed (asking about
  /// unsaved changes first - false when that is refused), and the setting
  /// is saved.
  bool switchWorkspace(const QString &dir);
  /// Makes \a dir the workspace and shows it in the Projects panel (the
  /// documents are closed by the caller).
  void setWorkspace(const QString &dir);
  /// Copies (or, with \a link, links) the project folder \a source into
  /// the workspace (workspace.h), asking for another name when the
  /// workspace has one of its name, and selects it in the Projects panel.
  /// Returns the project in the workspace; empty if nothing came in.
  QString bringProjectIn(const QString &source, bool link);
  /// The File Browser's "Open as Project": the folder \a folder linked into
  /// the workspace (Link Project's) and selected in the Projects panel - or,
  /// when the workspace has it already (its own folder, or a link to it),
  /// selected there as it is. Returns the project in the workspace; empty
  /// if nothing came in (why said).
  QString openFolderAsProject(const QString &folder);
  /// Lists the workspace in the Projects panel with \a path selected.
  void showProjectInList(const QString &path);
  /// Files and folders moved (the File Browser): \a from[i] is \a to[i]
  /// now - the documents open from them follow, their tabs renamed.
  void documentsMoved(const QStringList &from, const QStringList &to);
  /// The File Browser trashed files or a folder holding these open
  /// documents (none with unsaved changes): their tabs close.
  void documentsTrashed(const QStringList &documents);
  /// Opens a file the way a double-click in the Content panel does: by its
  /// suffix, in the schematic view, the text editor, a registered program
  /// or the system's application. \a note is the panel's note column
  /// ("2-port" for a subcircuit schematic).
  void openFileFromProjectView(const QFileInfo &Info, const QString &note);
  /// Opens files dropped on the document area (from the Content panel or a
  /// file manager), each in its viewer: schematics, data displays and
  /// symbols in the schematic view, Qucs text documents and any other text
  /// file in the text editor, the rest as a double-click in the Content
  /// panel would. Deferred to the event loop, so the tab the drop landed on
  /// may be closed by it (an untitled, unchanged document).
  /// Opens files dropped on \a target (a document or a pane's tabs) - in
  /// the pane the target is in; the active pane when there is no target.
  void openDroppedFiles(const QStringList &files, QWidget *target = nullptr);
  void openDroppedFile(const QString &file);
  /// Opens what the system hands over - the command line, the Finder or
  /// the Dock (QFileOpenEvent), a desktop's file manager: paths or file:
  /// URLs of documents, and of a project directory (its name ends in
  /// "_prj"; any folder when QucsSettings.AnyFolderIsProject), which opens
  /// as the project first. Brings the window to the
  /// front. Returns how many documents and projects were opened.
  int openFromSystem(const QStringList &items);
  QString fileType(const QString &);
  static bool isTextDocument(QWidget *);
  /// Whether a tab holds a PDF document (pdfdoc.h), read and not edited.
  static bool isPdfDocument(QWidget *);
  /// Whether a file is Markdown (.md, .markdown): opened in a MarkdownDoc.
  static bool isMarkdownFile(const QString &name);
  /// Whether a file is a Python script (.py, .pyw, a .pyi stub): opened in
  /// a PythonDoc.
  static bool isPythonFile(const QString &name);
  /// The Python toolbar (qucs_python.cpp): the interpreter of the script
  /// in front, Run, Stop, Run in Shell, Check, Messages at Line Ends -
  /// shown while a Python script is in front, unless it was hidden from
  /// the Toolbars menu.
  QToolBar *pythonToolbarWidget() const { return pythonToolbar; }
  /// The Python menu: a menu of its own, right of View.
  QMenu *pythonMenu() const { return a_pythonMenu; }
  /// The Git menu, left of Help (qucs_git.cpp): on gitRoot().
  QMenu *gitMenuWidget() const { return gitMenu; }
  /// What the Git menu works on: the document in front's file (empty when
  /// it has none); its folder - else the File Browser's, the project's,
  /// the workspace; the git repository that is in.
  QString gitFile();
  QString gitFolder();
  QString gitRoot();
  /// The Git menu's commands enabled as they apply now.
  void updateGitMenu();
  QComboBox *pythonInterpreterList() const { return pythonInterpreters; }
  /// The console of a script's run (Run, F2), and its dock.
  PythonRunConsole *pythonRunConsole() const { return pythonRun; }
  QDockWidget *pythonRunDockWidget() const { return pythonRunDock; }
  /// Runs \a doc - saved first - with its interpreter in its folder, its
  /// output in the Python Run console; false when it was not saved or not
  /// started.
  bool runPython(PythonDoc *doc);
  /// Runs \a doc - saved first - in the Python Shell, in its folder, its
  /// variables left there.
  bool runPythonInShell(PythonDoc *doc);
  /// Runs \a code, lines of \a doc from \a firstLine, in the Python Shell
  /// - in its variables, in the script's folder, a traceback at the
  /// script's lines -, said there as \a what (Run Selection or Line, Run
  /// Cell).
  bool runPythonLines(PythonDoc *doc, int firstLine, const QString &code, const QString &what);
  /// Runs \a doc - saved first - under the debugger, stopping at the
  /// breakpoints of every script open (their conditions, hits, messages),
  /// where an exception is raised when Break on Raised Exceptions is on -
  /// and once at \a runToLine of \a doc (0: nowhere).
  bool debugPython(PythonDoc *doc, int runToLine = 0);
  /// Python Plots (matplotlib's figures), Python Variables (the Python
  /// Shell's) and their docks; the folders scripts reach Qucs-S through.
  PythonPlotsPane *pythonPlots() const { return a_pythonPlots; }
  QDockWidget *pythonPlotsDockWidget() const { return a_pythonPlotsDock; }
  PythonVariablesPane *pythonVariables() const { return a_pythonVariables; }
  QDockWidget *pythonVariablesDockWidget() const { return a_pythonVariablesDock; }
  qucs_s::python::Exchange *pythonExchange() const { return a_pythonExchange; }
  /// The Data Viewer of the Python Shell's \a expression (View as Table).
  PythonDataViewer *viewShellTable(const QString &expression);
  /// qucs.display()'s request: the dataset shown in its data display (made
  /// when there is none) - a diagram of its traces placed, unless one
  /// showing them is there already. Its answer: an error, or empty. A
  /// display of its own ("replace"): \a removed says its diagrams taken
  /// away, of traces its dataset no longer has.
  /// \a removed: the diagrams of the display taken away, said; \a kept:
  /// what of it was left as the user set it and not written over (an axis
  /// label of their own words).
  QString showPythonDisplay(const QJsonObject &request, QStringList *removed = nullptr, QStringList *kept = nullptr);
  /// The other files a rename of \a doc's name changes, changed (opened,
  /// left unsaved, one edit each); why not, or empty.
  QString applyPythonRename(PythonDoc *doc);
  /// Shows \a line, \a column (1-based; column 0: the line's start) of
  /// the text document \a document - or, without one, of the file \a path,
  /// opened when it is not.
  void showTextPlace(QWidget *document, const QString &path, int line, int column);
  /// Whether a tab holds a spreadsheet (sheetdoc.h).
  static bool isSheetDocument(QWidget *);
  /// Whether a file is a spreadsheet (.csv, .tsv, .xlsx, .xlsm, .xls):
  /// opened in a SheetDoc.
  static bool isSheetFile(const QString &name);
  /// Whether \a w is a ZIP archive in a tab (zipdoc.h).
  static bool isArchiveDocument(QWidget *);
  /// Whether a file of that name is an archive opened in a ZipDoc (.zip).
  static bool isArchiveFile(const QString &name);
  /// Whether \a w is a GDSII or OASIS layout in a tab (layoutdoc.h).
  static bool isLayoutDocument(QWidget *);
  /// Whether a file of that name is a layout opened in a LayoutDoc (.gds,
  /// .gds2, .gdsii, .gds.gz, .oas, .oasis).
  static bool isLayoutFile(const QString &name);
  /// Whether \a w is a PowerPoint presentation in a tab (pptxdoc.h).
  static bool isPresentationDocument(QWidget *);
  /// Whether a file of that name is a presentation opened in a PptxDoc
  /// (.pptx, .pptm, .ppsx, .ppsm, .potx, .potm).
  static bool isPresentationFile(const QString &name);
  /// Whether \a w is a Word document in a tab (docxdoc.h).
  static bool isWordDocument(QWidget *);
  /// Whether a file of that name is a Word document opened in a DocxDoc
  /// (.docx, .docm, .dotx, .dotm).
  static bool isWordFile(const QString &name);
  /// Whether \a w is a picture in a tab (imagedoc.h).
  static bool isImageDocument(QWidget *);
  /// Whether a file of that name is a picture opened in an ImageDoc (.png,
  /// .jpg, .svg, .gif... what this Qt reads; imagedoc.h's suffixes()).
  static bool isImageFile(const QString &name);
  /// Whether \a w is a multiphysics model in a tab (multiphysicsdoc.h).
  static bool isMultiphysicsDocument(QWidget *);
  /// Whether a file of that name is a multiphysics model (.qfem).
  static bool isMultiphysicsFile(const QString &name);
  /// A new multiphysics model in a tab, untitled; the Multiphysics panel
  /// shown.
  MultiphysicsDoc *newMultiphysicsModel();
  /// The left dock's Multiphysics tab brought to the front.
  void showMultiphysicsPanel();
  /// Whether \a w is an RF 2.5D model in a tab (rf25doc.h).
  static bool isRf25Document(QWidget *);
  /// Whether a file of that name is an RF 2.5D model (.qrf25). The one
  /// place that decides it: File > Open, a drop on the tabs, the project
  /// view and Save As all ask here.
  static bool isRf25File(const QString &name);
  /// A new RF 2.5D model in a tab, untitled; the RF 2.5D panel shown.
  RF25Doc *newRf25Model();
  /// RF 2.5D > Export HFSS™ 3D Layout, Import HFSS™ 3D Layout and Compare With
  /// Touchstone: a file asked for, and the tool that does it.
  void exportRf25Hfss();
  void exportRf25Palace();
  void importRf25Hfss();
  void compareRf25WithTouchstone();
  /// The left dock's RF 2.5D tab brought to the front.
  void showRf25Panel();
  /// Whether \a w is a 3D multiphysics model in a tab (multiphysics3ddoc.h).
  static bool isMultiphysics3DDocument(QWidget *);
  /// Whether a file of that name is a 3D multiphysics model (.qfem3d).
  static bool isMultiphysics3DFile(const QString &name);
  /// A new 3D multiphysics model in a tab, untitled; its panel shown.
  Multiphysics3DDoc *newMultiphysics3DModel();
  /// The left dock's Multiphysics 3D tab brought to the front.
  void showMultiphysics3DPanel();
  /// Opens \a path in the text editor whatever its kind - an SVG's text -
  /// in place of its picture's tab when that is open. False when it could
  /// not be read.
  bool openAsText(const QString &path);
  /// The schematic (or data display, or symbol) a tab holds; nullptr for
  /// a text or a PDF document.
  static Schematic *schematicIn(QWidget *);
  /// The document a tab holds, whichever kind it is.
  static QucsDoc *docIn(QWidget *);
  /// Whether the window follows \a doc's file on disk (a PDF follows its
  /// own, and a document with no file has none).
  static bool followsItsFile(QucsDoc *doc);
  /// Every open document whose file changed on disk since it was read,
  /// read again at once - what the watcher does a moment later. A tool
  /// call does this as it begins, so that one made straight after a write
  /// sees the file and not what was there before; a tab with unsaved
  /// changes keeps them, and the conversation is told.
  void reloadChangedDocumentsNow();

  QString ProjName; // name of the project, that is open
  /// The Scratch folder of the schematic in front - or, with a text
  /// document (a netlist, say) in front, of the last simulated schematic.
  QString currentScratchDir() const;
  // QHash<QString,QString> schNameHash; // QHash for the schematic files lookup
  // QHash<QString,QString> spiceNameHash; // QHash for the spice files lookup

  QLineEdit *editText;     // for edit component properties on schematic
  SearchDialog *SearchDia; // global in order to keep values
  /// Edit > Replace for schematics, made when first asked for.
  FindReplaceDialog *findReplaceDialog() const { return a_findReplace; }
  TunerDialog *tunerDia;   // global in order to keep values
  SimMessage *sim;         // global in order to keep values

  // current mouse methods
  void (MouseActions::*MouseMoveAction)(Schematic *, QMouseEvent *);
  void (MouseActions::*MousePressAction)(Schematic *, QMouseEvent *, float,
                                         float);
  void (MouseActions::*MouseDoubleClickAction)(Schematic *, QMouseEvent *);
  void (MouseActions::*MouseReleaseAction)(Schematic *, QMouseEvent *);

  /**
   * @brief Registers the default keyboard shortcuts
   */
  void setDefaultShortcut();

protected:
  void closeEvent(QCloseEvent *);
  /// The right click on the toolbars or the docks' titles: the toolbars
  /// and docks to show or hide, and Lock Toolbars.
  QMenu *createPopupMenu() override;

public slots:
  void slotFileNew();         // generate a new schematic in the view TabBar
  void slotTextNew();         // generate a new text editor in the view TabBar
  void slotSymbolNew();       // create new symbol
  void slotFileOpen();        // open a document
  void slotFileSave();        // save a document
  void slotFileSaveAs();      // save a document under a different filename
  void slotFileSaveAll();     // save all open documents
  void slotFileClose();       // close the actual file
  void slotFileCloseOthers(); // close all documents except the current one
  void
  slotFileCloseAllLeft(); // close all documents to the left of the current one
  void slotFileCloseAllRight(); // close all documents to the right of the
                                // current one
  void slotFileCloseAll();      //  close all documents
  // Panes (View > Panes, and the tab context menu)
  void slotSplitPaneRight();    //  a new pane to the right of the active one
  void slotSplitPaneDown();     //  a new row of panes below
  void slotClosePane();         //  the active pane's documents go to a neighbour
  void slotMoveDocumentToNextPane();   // the current document, to the next pane (splitting first if there is one pane)
  void slotNextPane();          //  the next pane becomes active
  void slotFileExamples();      // show the examples in a file browser
  void slotHelpTutorial();      // Open a pdf tutorial
  void slotHelpReport();        // Open a pdf report
  void slotHelpTechnical();     // Open a pdf technical document
  void slotFileClose(int);      // close the file with given index
  Schematic* symbolDocument();  // the schematic the symbol commands work on
  void slotSymbolEdit();        // edit the symbol for the schematic
  void slotSymbolRecreate();    // draw the symbol for the schematic anew
  void slotSymbolPinOrder();    // set the order of the subcircuit's pins
  void slotSymbolSaveAs();      // write the symbol into a .sym file
  void slotSymbolLoad();        // take the symbol from a .sym file
  void slotFileSettings();      // open dialog to change file settings
  void slotFilePrint();         // print the current file
  void slotFilePrintFit();      // Print and fit to page
  void slotFileQuit();          // exits the application
  void slotApplSettings();      // open dialog to change application settings
  void slotExportSettings();    // File > Export Settings: the settings into a file
  void slotImportSettings();    // File > Import Settings: the settings of a file taken in
  void slotRefreshSchPath();    // refresh the schematic path hash

  void slotIntoHierarchy();
  void slotPopHierarchy();

  void slotShowAll();
  void slotZoomToSelection();
  void slotShowOne();
  void slotZoomIn();  // Zoom in by a step, as slotZoomOut() out
  void slotZoomOut(); // Zoom out by 2

  void slotToPage();
  void slotSelectComponent(QListWidgetItem *);
  void slotSearchComponent(const QString &);
  void slotSearchClear();

  void slotEditElement();
  void slotPowerMatching();
  void slot2PortMatching();

  // for menu that appears by right click in content ListView
  void slotShowContentMenu(const QPoint &);

  void slotCMenuBuildAllVerilogA();
  /// "Compile" on a .va file of the Content panel: OpenVAF on that file,
  /// or on the .va files selected with it.
  void slotCMenuCompileVerilogA();
  void slotCMenuContentView(QAction *mode);
  void slotVerilogABuildOutput();
  void slotVerilogABuildFinished(int exitCode, QProcess::ExitStatus status);
  void slotVerilogABuildError(QProcess::ProcessError error);

  void slotCMenuOpen();
  /// "Save as Text…" on a binary dataset of the Content panel.
  void slotCMenuSaveAsText();
  void slotCMenuCopy();
  void slotCMenuRename();
  void slotCMenuDelete();
  void slotCMenuInsert();

  void slotUpdateTreeview();

  void slotMenuProjClose();

  void slotSimulate(QWidget *w = nullptr);
  void slotSimulateWithSpice();
  void slotTune(bool checked);
  /// Every element of \a doc was destroyed and recreated (undo, redo,
  /// reload): drop cached pointers and abandon any drag in progress.
  void slotDocumentRebuilt(Schematic *doc);

  /// Writes an autosave copy of every modified document. Returns how many
  /// were written. With \a emergency set it is running inside the crash
  /// handler and must not touch the UI.
  int autosaveAll(bool emergency = false);
  /// Offers to restore documents left behind by a previous session
  /// (autosave copies), and reports a crash of that session if there was
  /// one. True when the user chose to restore them.
  bool recoverPreviousSession(bool crashedLastTime);

public:
  // --- The workspace kept from one run to the next (workspacesession.h,
  // Application Settings > Workspace).
  /// What is open now: the project, the documents pane by pane (those
  /// with a file), the panes' sizes, the left dock's page.
  qucs_s::session::Workspace currentWorkspace() const;
  /// Keeps it and the window's docks and toolbars in the settings - at
  /// the close, and with each autosave, so that a crash loses little. Only
  /// for the window of the application itself (setWorkspaceKept()).
  void saveWorkspace();
  /// Brings back the kept workspace as far as the settings say: the
  /// panels and toolbars, the project (not when \a projectGiven - one
  /// named on the command line opens instead), the documents in their panes
  /// as they were split and sized. A file gone, or one in \a skip (its
  /// autosaved copy is offered instead), is not opened; those skipped for
  /// \a skip are returned. With \a askFirst (the last run did not end
  /// cleanly) the user is asked before the project and documents open. Said
  /// in the status bar.
  QStringList restoreWorkspace(bool projectGiven = false, const QSet<QString> &skip = {}, bool askFirst = false);
  /// Opens \a workspace's documents in panes laid out as its were (the
  /// window's panes then are the placeholder's alone): restoreWorkspace()'s
  /// work, and a test's. How many opened.
  int openWorkspaceDocuments(const qucs_s::session::Workspace &workspace, const QSet<QString> &skip,
                             QStringList *skipped, QStringList *gone);
  /// Whether this window keeps the workspace: main() says so for the
  /// application's own; tests and --mcp-server keep none.
  static void setWorkspaceKept(bool on);
  static bool workspaceKept();

public slots:

private slots:
  void slotMenuProjOpen();
  void slotMenuProjDel();
  /// The Projects panel's menu (right-click): Switch Workspace, Import
  /// Project, Link Project.
  void slotProjectsContextMenu(const QPoint &pos);
  void slotSwitchWorkspace();
  void slotImportProject();
  void slotLinkProject();
  void slotListProjOpen(const QModelIndex &);
  void slotSelectSubcircuit(const QModelIndex &);
  void slotSelectLibComponent(QTreeWidgetItem *);
  void slotOpenContent(const QModelIndex &);
  void slotSetCompView(int);
  void slotChangeSimulator(int);
  void slotButtonProjNew();
  void slotButtonProjOpen();
  void slotButtonProjDel();
  void slotChangeView();
  void slotPythonRun();
  void slotPythonStop();
  void slotPythonRunInShell();
  void slotPythonCheck();
  void slotPythonInterpreterChosen(int index);
  void slotPythonLineEnds(bool on);
  void slotPythonComplete();
  void slotPythonSignature();
  void slotPythonDebug();
  void slotPythonDebugStep();   // Continue, Step Over, Step Into, Step Out: the sender's
  void slotPythonRunSelection();
  void slotPythonRunCell(bool advance);
  void slotPythonToggleBreakpoint();
  void slotPythonDefinition();
  void slotPythonBack();
  void slotPythonFormat();
  void slotPythonFix();
  void slotPythonReferences();
  void slotPythonRename();
  void slotPythonSymbols();
  void slotPythonRunToCursor();
  void slotPythonEditBreakpoint();
  void slotPythonRunSettings();
  void slotPythonQuickFix();
  void showPythonPlot(const QImage &picture, const QString &title);   // the Data Viewer's plot, in Python Plots
  void showPythonInlineValues();   // the debugger's frame's values at its lines' ends
  void slotAfterSimulation(int, SimMessage *);
  void slotDCbias();
  void slotChangePage(const QString &, const QString &);
  void slotHideEdit();
  void slotFileChanged(bool);
  void slotSimSettings();
  void slotSaveNetlist();
  /// Simulation > Generate Netlist: writes the schematic's netlist into
  /// its Scratch folder (spice4qucs.cir, as a run would) and opens it.
  void slotGenerateNetlist();
  void slotSaveCdlNetlist();
  void slotCdlSettings();
  void slotAfterSpiceSimulation(SimulationRun *run);
  void slotBuildVAModule();
  /*void slotBuildXSPICEIfs(int mode = 0);
  void slotEDDtoIFS();
  void slotEDDtoMOD();*/
  void slotShowModel();
  void slotSearchLibComponent(const QString &);
  void slotSearchLibClear();

  // Tab navigation
  ///
  /// \brief Go to the first tab
  ///
  void slotFirstTab();

  ///
  /// \brief Go to the next tab
  ///
  void slotNextTab();

  ///
  /// \brief Go to the previous tab
  ///
  void slotPreviousTab();

  ///
  /// \brief Go to the last tab
  ///
  void slotLastTab();

  void slotSwitchToTab(int index);
  void slotAutosave();

signals:
  void signalKillEmAll();

public:
  /// The components panel made again, in the category it shows: its parts
  /// and icons as the settings now say (Component symbols). Not while a
  /// symbol is edited - its panel has the paintings only, and the parts
  /// are made again when the schematic is back.
  void refreshComponentsPanel();
  MouseActions *view;
  ContextMenuTabWidget *DocumentTab;   // the active pane
  QSplitter *a_paneArea = nullptr;     // rows of panes (the central widget)
  QListWidget *CompComps = nullptr;
  QTreeWidget *libTreeWidget;
  QTextEdit *CompDescr;
  QLineEdit *LibCompSearch;
  SymbolWidget *Symbol;
  QPushButton *btnShowModel;

  // menu appearing by right mouse button click on a file in the content
  // listview, ...
  QMenu *ContentMenu;
  // ...on its "Verilog-A" category row, ...
  QMenu *ContentVerilogAMenu;
  // ...and on its empty area (the panel's own settings)
  QMenu *ContentPanelMenu;
  // its "Toggle hierarchy search view" sub-menu
  QMenu *ContentViewMenu;

  // corresponding actions
  QAction *ActionCMenuOpen, *ActionCMenuCopy, *ActionCMenuRename,
      *ActionCMenuDelete, *ActionCMenuInsert, *ActionCMenuBuildAllVerilogA,
      *ActionCMenuCompileVerilogA, *ActionCMenuSaveAsText,
      *ActionCMenuViewFlat, *ActionCMenuViewTree, *ActionCMenuRefresh,
      *ActionCMenuOpenInFileBrowser;

  // "Build All" for Verilog-A: the files still to compile with OpenVAF,
  // the running compiler, and the tally for the summary line.
  QStringList a_vaBuildQueue;
  QProcess *a_vaBuilder = nullptr;
  int a_vaBuildTotal = 0;
  int a_vaBuildFailed = 0;
  void startNextVerilogABuild();
  /// Compiles \a files (absolute paths) with OpenVAF one after the other,
  /// the output in the message dock, after the checks: no build running,
  /// OpenVAF usable, open documents with changes saved (or compiled as
  /// they are on disk). \a title names the job, \a heading starts the
  /// output.
  void buildVerilogA(const QStringList &files, const QString &title, const QString &heading);
  // The .va files the Content panel's menu was opened on.
  QStringList a_contentMenuVaFiles;
  // The binary dataset it was opened on (Save as Text), or empty.
  QString a_contentMenuDataset;

  QAction *fileNew, *textNew, *symNew, *fileOpen, *fileSave,
      *fileSaveAs, *fileSaveAll, *fileClose, *fileCloseOthers,
      *fileCloseAllLeft, *fileCloseAllRight, *fileCloseAll, *fileExamples,
      *fileSettings, *filePrint, *fileQuit, *projNew, *projOpen, *projDel,
      *projClose, *projImport, *projLink, *projSwitchWorkspace, *applSettings, *exportSettings, *importSettings, *refreshSchPath, *editCut, *editCopy, *magAll,
      *magSel, *magOne, *magMinus, *filePrintFit, *tune, *symEdit, *intoH,
      *popH, *simulate, *save_netlist, *generateNetlist, *dpl_sch, *undo, *redo, *dcbias,
      *saveCdlNetlist, *cdlSettings,
      *symRecreate, *symPinOrder, *symSaveAs, *symLoad;

  // Navigate tabs
  QAction *TabFirstAction;    /// Action for raising the first document tab
  QAction *TabLastAction;     /// Action for raising the last document tab
  QAction *TabNextAction;     /// Action for raising the next document tab
  QAction *TabPreviousAction; /// Action for raising the previous document tab

  QAction *exportAsImage;
  QAction *importLTspice = nullptr;   // File > Import LTspice Schematic
  QAction *importLumerical = nullptr; // File > Import Lumerical Project
  QAction *colourWires = nullptr;     // View > Colour Wires by Net
  QAction *exportDiagramAsImage;   // a diagram's context menu: the diagram alone
  QAction *exportGraphics;         // the canvas' context menu: the export dialog
  QAction *editCopyImage;          // the selection, or everything, on the clipboard as a picture
  QAction *editCopyCircuitImage; // the circuit alone (no diagrams, no netlist blocks) as a picture

  QAction *activeAction; // pointer to the action selected by the user
  bool TuningMode;
  QString windowTitle;

private:
  // ********* Widgets on the main area **********************************
  QDockWidget *dock;
  QTabWidget *TabView;
  QDockWidget *octDock;
  OctaveWindow *octave;
  MessageDock *messageDock;
  // the simulation console dock (the external simulators' output)
  SimulationConsole *simConsole;
  QDockWidget *terminalDock;
  ProcessConsole *terminal;
  QDockWidget *pythonDock;
  ProcessConsole *pythonShell;
  // The Python toolbar and the console of a script's run (qucs_python.cpp).
  QToolBar *pythonToolbar = nullptr;
  QComboBox *pythonInterpreters = nullptr;
  QAction *pythonRunAction = nullptr;
  QAction *pythonStopAction = nullptr;
  QAction *pythonShellAction = nullptr;
  QAction *pythonCheckAction = nullptr;
  QAction *pythonLineEndsAction = nullptr;
  QAction *pythonCompleteAction = nullptr;
  QAction *pythonAsYouTypeAction = nullptr;
  QAction *pythonSignatureAction = nullptr;
  QAction *pythonDebugAction = nullptr;
  QAction *pythonContinueAction = nullptr;
  QAction *pythonStepOverAction = nullptr;
  QAction *pythonStepIntoAction = nullptr;
  QAction *pythonStepOutAction = nullptr;
  QAction *pythonBreakpointAction = nullptr;
  QAction *pythonRunSelectionAction = nullptr;
  QAction *pythonRunCellAction = nullptr;
  QAction *pythonRunCellAdvanceAction = nullptr;
  QAction *pythonDefinitionAction = nullptr;
  QAction *pythonBackAction = nullptr;
  QAction *pythonFormatAction = nullptr;
  QAction *pythonFixAction = nullptr;
  QAction *pythonPauseAction = nullptr;
  QAction *pythonRunToCursorAction = nullptr;
  QAction *pythonRaisedAction = nullptr;
  QAction *pythonEditBreakpointAction = nullptr;
  QAction *pythonReferencesAction = nullptr;
  QAction *pythonRenameAction = nullptr;
  QAction *pythonSymbolsAction = nullptr;
  QAction *pythonFoldAction = nullptr;
  QAction *pythonCommentAction = nullptr;   // Cmd+/ (Ctrl+/): lines made comments, or not
  QAction *pythonUnfoldAction = nullptr;
  QAction *pythonFoldAllAction = nullptr;
  QAction *pythonUnfoldAllAction = nullptr;
  QAction *pythonAutoCloseAction = nullptr;
  QAction *pythonInlinePlotsAction = nullptr;
  QAction *pythonRunSettingsAction = nullptr;
  QAction *pythonInlineValuesAction = nullptr;
  QAction *pythonInterruptAction = nullptr;
  QAction *pythonLibraryAction = nullptr;
  QAction *pythonQuickFixAction = nullptr;
  QAction *pythonImportsAction = nullptr;
  QAction *pythonFormatSelectionAction = nullptr;
  QAction *pythonFormatOnSaveAction = nullptr;
  QActionGroup *pythonTypeCheckers = nullptr;
  QMenu *a_pythonMenu = nullptr;
  QMenu *gitMenu = nullptr;
  void initGitMenu();
  MultiphysicsPanel *a_multiphysicsPanel = nullptr;   // the left dock's Multiphysics tab
  QMenu *a_multiphysicsMenu = nullptr;
  RF25Panel *a_rf25Panel = nullptr;                   // the left dock's RF 2.5D tab
  QMenu *a_rf25Menu = nullptr;
  Multiphysics3DPanel *a_multiphysics3DPanel = nullptr;   // the left dock's Multiphysics 3D tab
  QMenu *a_multiphysics3DMenu = nullptr;
  void initMultiphysics();   // its tab and menu (qucs_multiphysics.cpp)
  void updateMultiphysicsMenu();
  void initRf25();           // its tab and menu (qucs_rf25.cpp)
  void updateRf25Menu();
  void initMultiphysics3D(); // its tab and menu (qucs_multiphysics3d.cpp)
  void updateMultiphysics3DMenu();
  PythonPlotsPane *a_pythonPlots = nullptr;
  QDockWidget *a_pythonPlotsDock = nullptr;
  PythonVariablesPane *a_pythonVariables = nullptr;
  QDockWidget *a_pythonVariablesDock = nullptr;
  qucs_s::python::Exchange *a_pythonExchange = nullptr;
  // The Data Viewers waiting for rows: by the request's id (the shell's,
  // the debugger's).
  QHash<int, QPointer<PythonDataViewer>> a_shellTables;
  QHash<int, QPointer<PythonDataViewer>> a_debugTables;
  // A hover's value asked of the debugger: the script that asked, by id.
  QHash<int, QPointer<PythonDoc>> a_pythonValues;
  QucsControl *a_control = nullptr;   // Claude's tools, which add_diagram is (showPythonDisplay())
  // Runs (qucs_runs.cpp).
  qucs_s::runs::Tracker *a_runs = nullptr;
  enum class RunningChoice { Keep, Stop, Cancel };
  /// Of \a docs those running: asked whether to keep them running without
  /// their tabs, stop them (stopped here) or not close. Stop when none runs.
  RunningChoice askAboutRunning(const QList<QucsDoc *> &docs);
  /// \a doc, its tab just removed, held with its run going on.
  void keepRunningWithoutTab(QucsDoc *doc, const QString &title);
  void initRuns();
  /// The window going: nothing about the jobs reaches it any more.
  void endRuns();
  void updateRunsActions();
  void releaseClearedDocuments();
  void fillRecentlyClosedMenu(QMenu *menu);
  QDockWidget *pythonRunDock = nullptr;
  PythonRunConsole *pythonRun = nullptr;
  bool a_pythonCheckRaises = false;   // Check: the next answer brings the Problems tab up
  bool a_pythonFailureSaid = false;   // no Python to check with: said once
  int a_pythonJobs = 0;               // the Python Shell's runs of lines, numbered
  // Go Back: the places Go to Definition left, the last last.
  QList<QPair<QPointer<TextDoc>, int>> a_pythonBack;
  void initPythonToolbar();
  void initPythonConsole();
  /// The Python toolbar as the document in front says: shown for a Python
  /// script, its interpreters, Stop while a run goes.
  void updatePythonToolbar();
  PythonDoc *currentPythonDoc() const;
  /// A check of \a doc answered: its problems on the Problems tab.
  void pythonChecked(PythonDoc *doc);
  /// A PythonDoc made: its answers to the window (gotoPage()).
  void connectPythonDoc(PythonDoc *doc);
  /// Go to Definition answered for \a doc: there, or why not.
  void pythonDefinitionFound(PythonDoc *doc);
  /// The debugger's line: \a line of \a file (0: none anywhere).
  void showPythonExecution(const QString &file, int line, bool top);
  QDockWidget *claudeDock = nullptr;
  QDockWidget *tunerDock = nullptr;
  ClaudeCodeTabs *claudeTabs = nullptr;
  QFileSystemWatcher *a_docWatcher = nullptr;   // the open documents' files
  QSet<QString> a_changedOnDisk;                // changed, waiting for the files to settle
  QHash<QString, std::pair<QDateTime, Reloaded>> a_notReloaded;   // a file's state that was not read, and why
  QTimer *a_changedTimer = nullptr;
  QElapsedTimer a_changedFirst;                 // since the first change it waits for
  QSet<QString> a_waitingOnJob;                 // changed while a job of theirs runs: looked at when it ends
  void lookAgainAfterJobs();                    // those whose job is over: among the changed again
  void watchDocuments();                        // the watched files: the open documents
  void tellClaudeNotLoaded(const QString &name); // a file changed on disk, not loaded: Claude told
  /// \a doc read again if its file, \a info, changed since the tab read
  /// it: what the watcher and a tool call both decide here.
  void reloadOneIfChanged(QucsDoc *doc, const QFileInfo &info);
  FileBrowser *fileBrowser = nullptr;   // the left dock's File Browser tab

  QListView *Projects;
  ProjectView *Content;
  QListWidget *Workspaces = nullptr;   // the left dock's Workspaces tab
  QHash<int, QWidget *> a_sidePages;   // SidePage to the dock's page
  void initWorkspacesPanel();          // the Workspaces tab (qucs_workspace.cpp)
  /// \a dir into the history, newest first, and written to the settings.
  void rememberWorkspace(const QString &dir);

  QLineEdit *CompSearch;
  QPushButton *CompSearchClear;
  QComboBox *CompChoose;

  // ********** Properties ************************************************
  QStack<QString> HierarchyHistory; // keeps track of "go into subcircuit"
  QString QucsFileFilter;
  QucsFileSystemModel *a_homeDirModel;
  QucsSortFilterProxyModel *a_proxyModel;
  int ccCurIdx; // CompChooser current index (used during search)
  bool a_netlist2Console;

  // ********** Methods ***************************************************
  void initView();
  void initCursorMenu();

  void initPaneArea();   // the central widget: one pane to begin with
  void startPaneWithUntitled(ContextMenuTabWidget *pane);
  void dropPlaceholder(ContextMenuTabWidget *pane, QWidget *keep);
  ContextMenuTabWidget *createPane();
  /// A pane's tab buttons where its style wants them: the close button on
  /// the side the style puts it (Qt takes a click on it only there), the
  /// "modified" marker (macOS) on the other. Again after a theme or style
  /// change, which can move that side: the macOS style closes on the left,
  /// Fusion and the designed themes on the right.
  void placeTabButtons(ContextMenuTabWidget *pane);
  void removePane(ContextMenuTabWidget *pane);   // an empty pane; a neighbour becomes active
  QSplitter *rowOf(ContextMenuTabWidget *pane) const;
  PaneWidget *frameOf(ContextMenuTabWidget *pane) const;
  FindReplaceDialog *a_findReplace = nullptr;
  // While the document view is maximized: its pane, what turning it off
  // puts back (the docks and toolbars, saveState()), and the panes' sizes
  // from before for a workspace kept meanwhile.
  bool a_documentMaximized = false;
  QPointer<ContextMenuTabWidget> a_maximizedPane;
  QByteArray a_layoutBeforeMaximized;
  QList<int> a_rowSizesBeforeMaximized;
  QList<QList<int>> a_columnSizesBeforeMaximized;
  QPointer<QToolButton> a_restorePanelsButton;   // in the pane's tab corner
  void updatePaneActions();
  void slotFocusChanged(QWidget *old, QWidget *now);
  int addDocumentTab(QFrame *widget, const QString &title = QString());
  int addDocumentTabTo(ContextMenuTabWidget *pane, QFrame *widget, const QString &title = QString());
  void setDocumentTabChanged(int index, bool changed);
  /// The modified marker of a document's tab, in whichever pane it is.
  void setDocumentChanged(QWidget *document, bool changed);
  void printCurrentDocument(bool);
  void updatePortNumber(QucsDoc *, int);
  int fillComboBox(bool);
  /// The simulators found, in the toolbar's list. With none, a box says so
  /// - once, until one is found again, and only when \a tellWhenNone (an
  /// import says it in its report); returns whether any was found.
  bool fillSimulatorsComboBox(bool tellWhenNone = true);
  void switchSchematicDoc(bool);
  void switchEditMode(bool);
  void changeSchematicSymbolMode(Schematic *);
  static bool recurRemove(const QString &);
  void closeFile(int);

  void updateRecentFilesList(QString s);

  void updateRecentProjectsList(QString pathToProj);
  void updateRecentProjectsList();
  void successExportMessages(bool ok);
  bool populateLibTreeFromDir(const QString &LibDirPath,
                              QList<QTreeWidgetItem *> &topitems,
                              bool relpath = false);
  // The folders of libraries the panel shows, watched: a library copied
  // in, made, renamed or taken away by anyone (Claude Code's own tools, the
  // Finder) shows without a restart.
  QFileSystemWatcher *a_libraryWatcher = nullptr;
  QTimer *a_libraryRefresh = nullptr;
  QString a_librarySignature;   // their .lib files as they were last shown
  qucs_s::projectlibraries::Report a_librarySync;   // lastLibrarySync()
  QString librarySignature() const;
  void saveSettings();
  QWidget *getSchematicWidget(QucsDoc *Doc);
  /// After an import wrote the store: the settings read again and put on
  /// the running application - the look, the editors, the simulators, the
  /// shortcuts, Claude Code, the workspace (\a workspace when it moves,
  /// from \a workspaceBefore). What did not come about, as notes.
  QStringList applyImportedSettings(const QString &workspaceBefore, const QString &workspace);

public:
  void readProjects();
  /// The Libraries panel filled anew: the installed libraries, the user's
  /// (user_lib), each folder of the library search paths, the project's.
  void fillLibrariesTreeView(void);
  /// The parts of \a library, a library of the library search paths, read
  /// and put under it (once: when it is opened or searched); false when it
  /// cannot be read (it is greyed, and its tool tip says why).
  bool readLibraryParts(QTreeWidgetItem *library);
  /// The Libraries panel's tree (the tests read it).
  QTreeWidget *librariesTree() const { return libTreeWidget; }
  /// The open project's folders of library Verilog-A brought up to date
  /// (projectlibraries::sync()) with its saved schematics and those open -
  /// \a also too, a schematic being simulated that no tab has: a link to
  /// the source of each library device one uses, those no one uses taken
  /// away. The Content panel shows it, the status bar says what changed.
  /// After a schematic is saved, when the project opens, before an ngspice
  /// simulation compiles its Verilog-A. Nothing without a project.
  qucs_s::projectlibraries::Report syncProjectLibraries(Schematic *also = nullptr);
  /// What the last syncProjectLibraries() did.
  const qucs_s::projectlibraries::Report &lastLibrarySync() const { return a_librarySync; }
  /// Which folders are projects changed (QucsSettings.AnyFolderIsProject):
  /// the Projects panel sorts and marks them anew, the file browser too.
  void applyProjectSettings();
  void
  updatePathList(void); // update the list of paths, pruning non-existing paths
  void updatePathList(QStringList);
  // void updateSchNameHash(void); // maps all schematic files in the path list
  // void updateSpiceNameHash(void); // maps all spice files in the path list

  /* **************************************************
   *****  The following methods are located in  *****
   *****  "qucs_init.cpp".                      *****
   ************************************************** */

public slots:
  void printCursorPosition(int, int, QString);
  void slotUpdateUndo(bool); // update undo available state
  void slotUpdateRedo(bool); // update redo available state

private slots:
  void slotViewBrowseDock(bool toggle); // toggle the dock window
  void slotViewOctaveDock(bool);        // toggle the dock window
  void slotToggleOctave(bool);
  void slotToggleDock(bool);
  void slotHelpAbout(); // shows an about dialog

  ///
  /// @brief Opens the shortcut editor dialog
  ///
  void slotShortcutDialog();

private:
  void initActions();   // initializes all QActions of the application
  void initMenuBar();   // creates the menu_bar and inserts the menuitems
  void initToolBar();   // creates the toolbars
  void initStatusBar(); // setup the statusbar

  void openTextOrSchematicTab(const QString &absolutePath);
  void launchUserProgram(const QString &program, const QString &absolutePath);
  void useProjectScratch(bool on);

  QAction *helpAboutApp, *helpAboutQt, *viewBrowseDock, *viewOctaveDock;
  QAction *splitPaneRight = nullptr, *splitPaneDown = nullptr, *closePaneAction = nullptr,
          *moveDocumentToNextPane = nullptr, *nextPaneAction = nullptr, *maximizeDocument = nullptr;

  // menus contain the items of their menubar
  enum { MaxRecentFiles = 8, MaxRecentProjects = 8, MaxRecentWorkspaces = 20 };
  QMenu *fileMenu, *editMenu, *insMenu, *projMenu, *recentProjMenu, *simMenu,
      *viewMenu, *helpMenu, *alignMenu, *toolMenu, *recentFilesMenu, *cmMenu,
      *symbolMenu;
  QMenu *themeMenu = nullptr;          // View > Theme
  QMenu *toolbarsMenu = nullptr;       // View > Toolbars
  QAction *lockToolbars = nullptr;     // View > Toolbars > Lock Toolbars
  QActionGroup *themeActions = nullptr;
  QAction *fileRecentAction[MaxRecentFiles];
  QAction *fileClearRecent;

  QAction *projRecentActions[MaxRecentProjects];
  QAction *projClearRecent;

  // submenus for the PDF documents
  QMenu *helpTechnical, *helpReport, *helpTutorial;

  QComboBox *simulatorsCombobox;
  QToolBar *fileToolbar, *editToolbar, *viewToolbar, *workToolbar,
      *simulateToolbar, *hierarchyToolbar;

  // Shortcuts for scrolling schematic / TextEdit
  // This is rather cumbersome -> Make this with a QScrollView instead??
  QShortcut *cursorUp, *cursorLeft, *cursorRight, *cursorDown;

  StatusPanel *a_status = nullptr;   // the status bar's hint and chips
  bool a_noSimulatorTold = false;    // "No simulation backend found" said, none found since

  /* **************************************************
   *****  The following methods are located in  *****
   *****  "qucs_actions.cpp".                   *****
   ************************************************** */

public:
  void editFile(const QString &, bool reloadFile = false);

  QAction *insWire, *insBus = nullptr, *insLabel, *insGround, *insPort, *insEquation, *magPlus,
      *editRotate, *editMirror, *editMirrorY, *editPaste, *select, *editStretch,
      *editMove, *editActivate, *editDelete, *setMarker, *probeAction, *cursorValuesAction = nullptr,
      *setDiagramLimits, *resetDiagramLimits, *showGrid, *onGrid, *moveText,
      *helpIndex, *helpGetStart, *callEditor, *callFilter, *callLine,
      *callActiveFilter, *showMsg, *showNet, *reloadSimData, *checkSchematicAction, *checkHierarchyAction, *alignTop, *alignBottom,
      *alignLeft, *alignRight, *distrHor, *distrVert, *selectAll, *callMatch,
      *changeProps, *addToProj, *editFind, *insEntity, *selectMarker,
      *createLib, *callConverter, *graph2csv, *callAtt, *centerHor, *centerVert,
      *loadModule, *buildModule, *callPwrComb, *callRFLayout, *callSPAR_Viewer,
      *callRxcalc;

  QAction *helpQucsIndex;
  QAction *simSettings;
  QAction *buildVAModule;
  QAction *ShortcutManagerAction; /// Action to open the keyboard shortcut
                                  /// manager dialog

public slots:
  void slotEditRotate(bool);  // rotate the selected items
  void slotEditMirrorX(bool); // mirror the selected items about X axis
  void slotEditMirrorY(bool); // mirror the selected items about Y axis
  void slotEditCut();         // put marked object into clipboard and delete it
  void slotEditCopy();        // put the marked object into the clipboard
  void slotEditPaste(bool);   // paste the clipboard into the document
  void slotEditDelete(bool);  // delete the selected items
  void slotInsertEquation(bool);
  void slotInsertGround(bool);
  void slotInsertPort(bool);
  void slotInsertEntity();
  void slotSetWire(bool);
  void slotEscape();
  void slotSelect(bool);
  void slotEditActivate(bool);
  void slotEditStretch(bool); // move selection of components w/wire stretching
  void slotEditMove(bool); // move selection of components and disconnect wires.
  void slotInsertLabel(bool);
  void slotSetMarker(bool);
  void slotProbe(bool);
  void slotCursorValues(bool);
  void slotInsertBus();
  void slotImportLTspice();
  void slotImportLumerical();
  void slotColourWires(bool on);   // every schematic's wires by their nets' kinds, or not   // an .asc made a schematic (as import_netlist makes it)   // a bus to draw: a thick line named for the nets it gathers   // the named nets' values where a marker is, on the schematic
  void slotSetDiagramLimits(bool);
  void slotResetDiagramLimits();
  void slotShowGrid();     // turn the grid on or off
  void slotOnGrid(bool);   // set selected elements on grid
  void slotMoveText(bool); // move property text of components
  void slotEditUndo();     // makes the last operation undone
  void slotEditRedo();     // makes the last undo undone
  void slotEditFind();     // searches for a piece of text
  void slotAlignTop();     // align selected elements with respect to top
  void slotAlignBottom();  // align selected elements with respect to bottom
  void slotAlignLeft();    // align selected elements with respect to left
  void slotAlignRight();   // align selected elements with respect to right
  void slotDistribHoriz(); // distribute horizontally selected elements
  void slotDistribVert();  // distribute vertically selected elements
  void slotCenterHorizontal();
  void slotCenterVertical();
  void slotSelectAll();
  void slotSelectMarker();
  void slotShowLastMsg();
  void slotShowLastNetlist();
  /// Simulation > Reload Simulation Data: every open document's diagrams
  /// read their datasets again (a simulation outside Qucs-S, a blank plot).
  void slotReloadSimulationData();
  /// Simulation > Check Schematic: the electrical rule check of the
  /// schematic in front, listed on the Problems tab of the message dock.
  void slotCheckSchematic();
  /// The same for the schematic in front and every subcircuit it uses,
  /// at any depth (open documents as they are, the others from disk).
  void slotCheckHierarchy();
  /// A row of the Problems tab: selects the component (if one is meant)
  /// and centres the schematic on the place.
  void slotLocateProblem(int index);
  /// Selects and centres the component of that name in the schematic of
  /// the Operating Point tab.
  void slotShowOperatingPointComponent(const QString &component);
private:
  QString a_lastSimulatedDoc;   // for currentScratchDir()
  /// Runs the check on \a doc and shows the result; the dock comes up
  /// when there are errors (always when \a always). Returns the error count.
  int checkSchematic(Schematic* doc, bool always);
  /// The check of \a doc and of every subcircuit it uses, shown on the
  /// Problems tab; the dock comes up when \a raise.
  void checkHierarchy(Schematic* doc, bool raise);
  /// The Problems tab's check run again, as the settings now say (after
  /// Simulators Settings: a ground symbol required or not); the status
  /// bar's too.
  void recheckProblems();
public slots:
  void slotCallEditor();
  void slotCallFilter();
  void slotCallActiveFilter();
  void slotCallLine();
  void slotCallMatch();
  void slotCallAtt();
  void slotCallPwrComb();
  void slotCallSPAR_Viewer();
  void slotCallRxCalc();
  void slotCallRFLayout();
  void slotHelpIndex(); // shows a HTML docu: Help Index
  void slotHelpQucsIndex();
  void slotGettingStarted(); // shows a HTML docu: Getting started
  void slotChangeProps();
  void slotAddToProject();
  void slotApplyCompText();
  void slotOpenRecentFile();
  void slotOpenRecentProject();
  void slotSaveDiagramToGraphicsFile();
  void slotSaveSchematicToGraphicsFile(bool diagram = false);
  void slotEditCopyImage();
  void slotEditCopyCircuitImage();

private slots:
  void slotCursorLeft(bool left = true);
  void slotCursorRight() { return slotCursorLeft(false); }
  void slotCursorUp(bool up = true);
  void slotCursorDown() { return slotCursorUp(false); }
  void slotResizePropEdit(const QString &);
  void slotCreateLib();
  void slotImportData();
  void slotExportGraphAsCsv();
  void slotUpdateRecentFiles();
  void slotClearRecentFiles();
  void slotWorkspacesContextMenu(const QPoint &point);
  void slotUpdateRecentProjects();
  void slotClearRecentProjects();
  void slotLoadModule();
  void slotBuildModule();

private:
  void buildWithOpenVAF();
  bool performToggleAction(bool, QAction *, pToggleFunc, pMouseFunc,
                           pMouseFunc2);
  void launchTool(const QString &, const QString &,
                  const QStringList & = QStringList(),
                  bool qucs_tool = false); // tool, description and args
  friend class SaveDialog;
  friend class StatusPanel;   // the simulator, the theme menu, the rule check

  /// @brief Scans the schematic for CMD components and executes their commands
  ///        after simulation completes.
  ///
  ///
  /// Multi-line commands are joined with @c && so that they run sequentially
  /// in the same shell session. Comment lines (starting with @c #) and blank
  /// lines are stripped before joining. The @c ~ home-directory shorthand is
  /// expanded before the command is passed to the shell.
  ///
  /// On Linux, different terminal emulators are tried:
  /// konsole, gnome-terminal, xfce4-terminal, lxterminal, xterm. Each is
  /// launched with a clean environment (without @c LD_LIBRARY_PATH and
  /// @c LD_PRELOAD) to avoid Qt library version conflicts between Qucs-S and
  /// the terminal emulator.
  ///
  /// @param sch  Pointer to the schematic to scan. If @c nullptr, returns
  ///             immediately without doing anything.
  ///
  /// @note This method is called from both @c slotAfterSimulation() and
  ///       @c slotAfterSpiceSimulation(), covering all simulation backends.
  void runPostSimCommands(Schematic* sch);

  QString lastExportFilename;
  QTimer *autosaveTimer = nullptr;

public:
  /// Opens the autosaved copies as their original documents, marked
  /// modified, without asking. recoverPreviousSession() asks first.
  void restoreAutosaved(const QList<qucs_s::autosave::Entry> &entries);
};

/** \brief Provide a template to declare singleton classes.
 *
 * Classes implemented using this template will be singletons (i.e., only
 * one instance of the class will exist per invokation). Primarily this
 * is used to support static / access to an application-wide function, e.g.
 * settings.
 *
 */
template <typename T> class QucsSingleton final {
public:
  static T &Get() {
    static T instance;
    return instance;
  }

  // Prevent overriding default ctor, dtor, copying, or multiple instances.
private:
  QucsSingleton() = default;
  ~QucsSingleton() = default;

  QucsSingleton(const QucsSingleton &) = delete;
  QucsSingleton &operator=(const QucsSingleton &) = delete;
  QucsSingleton(QucsSingleton &&) = delete;
  QucsSingleton &operator=(QucsSingleton &&) = delete;
};

class ContextMenuTabWidget : public QTabWidget {
  Q_OBJECT
public:
  ContextMenuTabWidget(QucsApp *parent = 0);
public slots:
  void showContextMenu(const QPoint &point);

protected:
  // Files dropped on the tab bar, or on the empty area when no document
  // is open, are opened; the documents handle drops on themselves.
  void dragEnterEvent(QDragEnterEvent *event) override;
  void dragMoveEvent(QDragMoveEvent *event) override;
  void dropEvent(QDropEvent *event) override;

private:
  int contextTabIndex; // index of tab where context menu was opened
  QucsApp *App;        // the main application - parent widget
private slots:
  void slotCxMenuClose();
  void slotCxMenuCloseOthers();
  void slotCxMenuCloseAll();
  void slotCxMenuCloseRight();
  void slotCxMenuCloseLeft();
  void slotCxMenuCopyPath();
  void slotCxMenuOpenFolder();
  void slotCxMenuMoveToNextPane();
};

#endif /* QUCS_H */
