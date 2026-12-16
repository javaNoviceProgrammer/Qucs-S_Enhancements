/***************************************************************************
                                  misc.h
                                 --------
    begin                : Wed Nov 12 2004
    copyright            : (C) 2014 by YodaLee
    email                : lc85301@gmail.com
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#ifndef MISC_H
#define MISC_H

/*!
 * \file misc.h
 * \Declaration of some miscellaneous function
 */

#include <functional>
#include <QDateTime>
#include <QElapsedTimer>
#include <QTimer>
#include <QFileDialog>
#include <QPushButton>

#define Q_UINT32 uint32_t

class QDir;
class QMimeData;
class QWheelEvent;
class QWidget;
class Schematic;

class QProcess;

namespace misc {
  QString complexRect(double, double, int Precision=3);
  QString complexDeg (double, double, int Precision=3);
  QString complexRad (double, double, int Precision=3);
  QString StringNum  (double, char form='g', int Precision=3);
  void    str2num    (const QString&, double&, QString&, double&);
  QString num2str    (double, int Precision = -1, QString unit="");
  /// Asks the allocator to hand back to the system the memory freed but
  /// kept, after a large simulation's data or a closed document: glibc's
  /// does (malloc_trim). macOS's may decline: on macOS 26 its pressure
  /// relief returned nothing, and the freed blocks stay with the process
  /// for its next allocations (its footprint, not its memory in use).
  void releaseFreedMemory();
  /// How many times releaseFreedMemory() has been called (tests).
  int memoryReleases();
  /// Waits on the GUI thread, the GUI going on, until \a going says no or
  /// \a ms have passed: in an event loop that sleeps between events,
  /// looking each 20 ms, and at once where \a wake connects a signal to the
  /// look it is given (with \a context, the loop, as the connection's
  /// context, so that it goes with the wait). Not a loop of processEvents:
  /// that never sleeps, and on macOS a window opened meanwhile - a Save
  /// panel - never reaches the screen, which Core Animation draws as the
  /// run loop goes to sleep.
  void waitWhile(const std::function<bool()>& going, int ms,
                 const std::function<void(QObject* context, const std::function<void()>& look)>& wake = {});
  QColor ColorFromString(const QString& color);
  /// \a timer started again - a file changed, written in pieces maybe -
  /// but not past \a most ms after the first change it waits for
  /// (\a first): where each change is told at once (Linux's inotify), a
  /// file or a folder written to all the time held it off for good.
  inline void restartUpTo(QTimer* timer, QElapsedTimer& first, qint64 most)
  {
    if (!timer->isActive()) first.start();
    if (!timer->isActive() || first.elapsed() < most) timer->start();
  }
  QString StringNiceNum(double);
  void    convert2Unicode(QString&);
  void    convert2ASCII(QString&);
  QString properName(const QString&);
  /// The font a symbol writes its pin names in: the application font, a
  /// little smaller, so a name fits between two pins.
  QFont pinFont();
  /// \a font as the canvas draws with it: antialiased in grey, never in a
  /// screen's subpixel colours. A gesture's held scene is an image, whose
  /// texts Qt draws in grey; on the widget, where fontconfig asks for
  /// subpixel antialiasing (Linux), it drew them in colours, and the two
  /// differed.
  QFont canvasFont(QFont font);
  QString properAbsFileName(const QString&, Schematic* sch = nullptr);
  /// properAbsFileName() for a schematic in \a folder (its file's folder;
  /// empty: no schematic) - for a schematic read as text, not loaded.
  QString properAbsFileNameIn(const QString& filename, const QString& folder);
  /// Every file properAbsFileNameIn() could take for \a filename, in the
  /// order it looks, each once (their real paths) - an absolute path that
  /// is there first, then the files of its name: those of one name that a
  /// library part chooses from (LibComp::libraryFileOf()).
  QStringList properAbsFileNamesIn(const QString& filename, const QString& folder);
  /// Of properAbsFileNamesIn(), the first \a wanted takes - looked at in
  /// that order, no further; empty when it takes none.
  QString properAbsFileNameWhere(const QString& filename, const QString& folder,
                                 const std::function<bool(const QString&)>& wanted);
  /// The folders of component libraries, each once, in the order a placed
  /// part's library is looked for by its name: the installed libraries,
  /// the open project's folder (\a project), the workspace's user_lib, the
  /// library search paths (QucsSettings.LibraryPaths). Those that exist.
  QStringList libraryFolders(bool project = true);
  QString properFileName(const QString&);
  /// A file's name as a tab or the Claude Code panel shows it: cut after
  /// \a cap characters (as the reader counts them: an accented letter, an
  /// emoji, one each), "…" for the rest, its extension whole -
  /// "a_very_long_na….sch"; whole when it is not longer, or \a cap is 0.
  /// \a path may be a path or a name alone.
  QString shownFileName(const QString& path, int cap);
  /// ... with the cap of the settings (Application Settings > Appearance).
  QString shownFileName(const QString& path);
  /// The files of a project: every regular file below root, at any depth,
  /// as paths relative to root ("models/bjt.va"). Hidden directories,
  /// symbolic links to directories and folders other programs fill with
  /// untold files (node_modules, __pycache__, venv, a CMake build tree)
  /// are not entered. With nameFilters ("*.va") only matching names are
  /// returned. Sorted with the root's own files first, then directory by
  /// directory. At most MaxProjectEntries files and folders are looked at
  /// - a whole home folder opened as a project took half a minute -:
  /// \a complete, when given, says whether that was all of them.
  QStringList projectFiles(const QDir& root, const QStringList& nameFilters = QStringList(), bool* complete = nullptr);
  constexpr int MaxProjectEntries = 20000;
  /// The canonical path of a folder setting, empty while it is not set: a
  /// QDir given an empty path (the AdmsXml and ASCO folders of most
  /// configurations) keeps it, and its canonicalPath() warns.
  QString canonicalDir(const QDir& dir);
  /// The folder inside a project that takes its temporary files (netlists,
  /// simulator output, logs), listed by the Content panel as "Scratch".
  inline const char* const ScratchFolder = "Scratch";
  /// Where a simulation writes its temporary files: the open project's
  /// Scratch folder, otherwise (no project, headless) the simulator work
  /// directory from the settings.
  QString scratchDir();
  /// The Scratch folder of the project in \a projectDir: in it for a
  /// NAME_prj project (made for Qucs) or one that has a Scratch folder
  /// already; for any other folder opened as a project (a git checkout, a
  /// folder of one's own) a folder in the cache directory - nothing is
  /// written into the user's folder.
  QString projectScratch(const QString& projectDir);
  /// Where temporary files go that belong to no project folder: the cache
  /// directory - or, in a run given --workspace, spice4qucs in that
  /// workspace, so that two runs (or a run and the user's window) do not
  /// write over each other's. QUCS_CACHE_DIR, when set, is it (a test's).
  QString cacheDir();
  /// The folder of the programs the Tools menu runs (qucs-sfilter and the
  /// others): the application's own folder when that is a bin folder (a
  /// prefix install's prefix/bin), else bin in \a qucsDir (an app bundle's
  /// Contents/MacOS/bin). A "bin" further up \a applicationDir - a folder
  /// of that name above the bundle, a user called robin - is not it.
  QString binDirOf(const QString& applicationDir, const QDir& qucsDir);
  /// Where the simulations of one schematic write their temporary files:
  /// a folder of the schematic's name (its path relative to the project,
  /// without the extension - "amp" for amp.sch, "sub/amp" for sub/amp.sch)
  /// inside scratchDir(), so every simulated schematic has a folder of
  /// its own and a new run of the same schematic updates the same folder.
  /// "untitled" for a schematic without a name, and one in the Scratch
  /// folder (saved there to be simulated) by its place there. A schematic
  /// outside the project writes nothing into it: a folder of its name in
  /// S4Qworkdir, where schematics of no project go. Without a project it is
  /// scratchDir() itself, as headless runs expect.
  QString scratchDirFor(const QString& docName);
  /// The netlist the SPICE run that wrote \a dataset was given, kept for
  /// it (in cacheDir()/netlists, one for each dataset): what a dataset is
  /// of, to be told whether it still is of the circuit. keepRunNetlist
  /// writes it - its first line the dataset's time and size, then the
  /// netlist, whose first line (* Qucs <version> <schematic>) names
  /// \a schematic when given; \a when, when valid, is the record's time.
  /// runNetlistOf reads it: empty unless it is of \a dataset as it is now.
  QString runNetlistFile(const QString& dataset);
  bool    keepRunNetlist(const QString& dataset, const QString& netlist, const QString& schematic = QString(),
                         const QDateTime& when = QDateTime());
  QString runNetlistOf(const QString& dataset, QDateTime* kept = nullptr);
  /// Whether the file looks like text: readable and no NUL byte in its
  /// first 8 KiB. Decides what a dropped file of unknown type opens with.
  bool    isTextFile(const QString& path);
  /// The local files a drag carries (file:// URLs), empty for any other
  /// kind of drag.
  QStringList localFiles(const QMimeData* data);
  /// Whether two paths name the same file or folder - also when they are
  /// spelt differently: another case on a case-insensitive file system
  /// (macOS, Windows), a symbolic link, /tmp and /private/tmp. Compares
  /// the files themselves (device and inode, or volume and file index);
  /// a path that does not exist is the same only as its own spelling.
  bool    isSameFile(const QString& a, const QString& b);
  /// Moves \a path to the trash: the system's, or the folder QUCS_TRASH_DIR
  /// names (a run kept apart - a test's - fills no one's trash). Its place
  /// there in \a where when known. False, and nothing deleted, when it
  /// cannot.
  bool    moveToTrash(const QString& path, QString* where = nullptr);
  /// Whether \a path is a regular file, a link followed. To ask before reading
  /// what a project holds: opening a pipe waits for a writer that never comes,
  /// and a device such as /dev/zero has no end.
  bool    isPlainFile(const QString& path);
  /// Copies \a source over \a target so that a copy that fails leaves
  /// target as it was: the copy is written beside target under another
  /// name, then renamed over it. Nothing is done (true) when they are
  /// the same file. \a error, when given, is set to why it failed.
  bool    copyFileOver(const QString& source, const QString& target, QString* error = nullptr);
  /// QFileDialog::getSaveFileName, asked again while the file chosen is
  /// one not to write: a library's Verilog-A a project keeps - written
  /// through its link, the library's own file would change
  /// (projectlibraries::notToWrite(), said in a message).
  QString saveFileName(QWidget* parent, const QString& caption, const QString& dir, const QString& filter,
                       QString* selectedFilter = nullptr, QFileDialog::Options options = {});
  /// When \a file is one not to write (projectlibraries::notToWrite()):
  /// says why, in a message box titled \a title, and is true.
  bool    refusesToWrite(QWidget* parent, const QString& title, const QString& file);
  bool    VHDL_Time(QString&, const QString&);
  bool    VHDL_Delay(QString&, const QString&);
  bool    Verilog_Time(QString&, const QString&);
  bool    Verilog_Delay(QString&, const QString&);
  QString Verilog_Param(const QString);
  bool    checkVersion(QString&);
  void    reportError(const QString& text);
  /// While one is alive, reportError() keeps its texts here instead of
  /// showing them in a message box, and a file's unknown component is an
  /// error rather than a question: for Claude's tools, which tell Claude
  /// what went wrong and must not wait for a dialog. They nest.
  class ErrorCapture {
  public:
    ErrorCapture();
    ~ErrorCapture();
    ErrorCapture(const ErrorCapture&) = delete;
    ErrorCapture& operator=(const ErrorCapture&) = delete;
    QStringList errors() const { return a_errors; }
    /// Whether one is alive (and none of its calls waits: Waiting).
    static bool active();
    /// Whether there is no user at the window (a server's: --mcp-server).
    static void setNoUser(bool none);
    /// While a call of a tool waits in an event loop of its own - for a
    /// solve, for a script's call -, what happens is the user's: closing a
    /// tab, quitting or saving asks as it does when no tool is called. None
    /// is active until the wait ends, but where there is no user to ask.
    class Waiting {
    public:
      Waiting();
      ~Waiting();
      Waiting(const Waiting&) = delete;
      Waiting& operator=(const Waiting&) = delete;
    private:
      ErrorCapture* a_was;
    };
  private:
    friend void reportError(const QString& text);
    QStringList a_errors;
    ErrorCapture* a_outer;
  };
  /// Coordinates read from a file are limited to this range so that the
  /// arithmetic done on them afterwards (bounding boxes, margins, zoom,
  /// printing scale) cannot overflow int. 16.7 M units is far beyond any
  /// schematic; only damaged files get clamped.
  constexpr int MaxCoordinate = 1 << 24;
  inline int clampCoordinate(int v)
  { return v < -MaxCoordinate ? -MaxCoordinate : (v > MaxCoordinate ? MaxCoordinate : v); }
  /// s[i], or def when the string is shorter: for fields parsed out of a
  /// file, where at() would index past the end.
  inline QChar charAt(const QString& s, qsizetype i, QChar def = QChar())
  { return i < s.size() ? s.at(i) : def; }
  QString expandEnvVars(const QString&);

  inline const QColor getWidgetForegroundColor(const QWidget *q)
  { return q->palette().color(q->foregroundRole()); }

  inline const QColor getWidgetBackgroundColor(const QWidget *q)
  { return q->palette().color(q->backgroundRole()); }

  inline void setWidgetForegroundColor(QWidget *q, const QColor &c)
  { QPalette p = q->palette(); p.setColor(q->foregroundRole(), c); q->setPalette(p); }

  inline void setWidgetBackgroundColor(QWidget *q, const QColor &c)
  { QPalette p = q->palette(); p.setColor(q->backgroundRole(), c); q->setPalette(p); }

  inline void setPickerColor(QPushButton *p, const QColor &c)
    {
        // set color, to be able to get it later
        setWidgetBackgroundColor(p, c);

        // draw pixmap, background color is not being rendered on some platforms
        QPixmap pixmap(35, 10);
        pixmap.fill(c);
        QIcon icon(pixmap);
        p->setIcon(icon);
        p->setIconSize(pixmap.rect().size());
    }

  QStringList parseCmdArgs(const QString &program);
  /// \a process, started after this, leads a process group of its own
  /// (Unix; Windows: nothing), so that killProcessGroup() ends what it
  /// starts too: the simulator a script runs, mpirun's ranks.
  void ownProcessGroup(QProcess* process);
  /// Kills \a process at once, and the rest of its group with it when it
  /// leads one of its own (ownProcessGroup()); never Qucs-S's group.
  void killProcessGroup(QProcess* process);
  /// The groups of processes ownProcessGroup() gave one, while they run. A
  /// terminal's Ctrl+C, quit key or hangup, and a SIGTERM, reach Qucs-S's group
  /// alone: these are killed before Qucs-S ends of it (where nothing else
  /// handles the signal - nohup's ignored hangup stays ignored).
  QList<qint64> ownProcessGroups();
  /// Kills them all now (what the signals do).
  void killOwnProcessGroups();
  QString getIconPath(const QString &file);
  bool isDarkTheme();
  /// The paper of the schematic canvas: the background colour from the
  /// settings, or - when the settings say the paper follows the theme -
  /// the theme's paper (a designed theme's own, the dark paper in the dark
  /// theme; a light platform theme has none).
  QColor paperColor();
  /// The colour the canvas' grid is drawn in: the designed theme's when
  /// the paper follows the theme, otherwise \a setting fitted to the paper
  /// (ink::on()).
  QColor gridColor(const QColor& setting);
  QString getWindowTitle();
  /// This build, as what it made says it: its version and commit, "27.0.5 (934b0de)".
  QString buildName();
  QString wildcardToRegularExpression(const QString &wc_str, const bool enableEscaping);

  bool simulatorExists(const QString &exe_file);
  QString unwrapExePath(const QString &exe_file);

  void draw_richtext(QPainter* painter, int x, int y, const QString& text, QRectF* br = nullptr);
  void draw_resize_handle(QPainter* painter, const QPointF& center);

  void getSymbolPatternsList(QStringList &symbols);
  QString formatValue(const QString& input, int precision);

  // What a turn of the wheel does on a schematic or a layout: zoom (true)
  // or scroll. A mouse wheel zooms or scrolls as the settings say
  // (QucsSettings.WheelZooms), and with Ctrl the other; a touchpad's two
  // fingers scroll, as everywhere (its pinch zooms), and with Ctrl zoom.
  bool wheelZooms(const QWheelEvent* event);

  // Text one reads, not edits: a read-only text view (the Claude Code
  // dock's conversation, a log, a preview), a label whose text can be
  // chosen. The window's editing keys are its own there (QucsApp's
  // filter): Copy and Select All its text's, Cut, Paste and Delete nothing.
  bool isReadOnlyText(const QWidget* widget);

}

/*! handle the application version string
 *
 *  loosely modeled after the standard Semantic Versioning
 */
class VersionTriplet {
 public:
  VersionTriplet();
  VersionTriplet(const QString&);

  bool operator==(const VersionTriplet& v2);
  bool operator>(const VersionTriplet& v2);
  bool operator<(const VersionTriplet& v2);
  bool operator>=(const VersionTriplet& v2);
  bool operator<=(const VersionTriplet& v2);

  QString toString();

 private:
  int major, minor, patch;
};

#endif
