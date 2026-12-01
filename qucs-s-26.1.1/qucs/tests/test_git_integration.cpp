/*
 * Git in Qucs-S, as Eclipse has it: a repository read (what is staged and
 * what is not, the untracked and the ignored, a rename, a conflict, the
 * branch and its upstream, an operation under way), what is done with it
 * (stage, unstage, discard to the trash, commit and amend, untrack, ignore,
 * branches, merges, tags, stashes, the history, blame, remotes - a push,
 * fetch, pull, clone through a bare repository here); the File Browser's
 * colours, letters and Git menu, the Git menu left of Help, the status
 * bar's chip and its menu, the commit, history and blame windows; and
 * Claude's git tools. Names and refs git would take for options, and paths
 * out of the repository, are refused.
 */
#include <QtTest>
#include <QAbstractButton>
#include <QAction>
#include <QCheckBox>
#include <QComboBox>
#include <QClipboard>
#include <QDockWidget>
#include <QFileDialog>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTextBrowser>
#include <QTreeView>
#include <QSaveFile>
#include <QProcess>
#include <QPushButton>
#include <QRadioButton>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QElapsedTimer>
#include <QToolButton>
#include <QTreeWidget>

#include "config.h"
#include "extsimkernels/spicecompat.h"
#include "filebrowser.h"
#include "gitgraph.h"
#include "githistory.h"
#include "menu_owner_close.h"
#include "gitrepo.h"
#include "gitstatus.h"
#include "gitui.h"
#include "ink.h"
#include "isolated_settings.h"
#include "main.h"
#include "misc.h"
#include "module.h"
#include "qucs.h"
#include "qucscontrol.h"
#include "components/component.h"
#include "mouseactions.h"
#include "qucsdoc.h"
#include "schematic.h"
#include "schematicdiff.h"
#include "settings.h"
#include "textdoc.h"

using namespace qucs_s::git;

namespace {

constexpr int GitLetterRole = Qt::UserRole + 40;   // (filebrowser.cpp's)
constexpr int GitBranchRole = Qt::UserRole + 41;

bool write(const QString& path, const QByteArray& bytes)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
}

// Written as git writes a file: a new one put in its place (a watch on
// the old one ends).
bool replaceFile(const QString& path, const QByteArray& bytes)
{
    QSaveFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size() && f.commit();
}

QByteArray readAll(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

// git in \a dir; its output, or a null string when it failed.
QString gitIn(const QString& dir, const QStringList& args)
{
    QProcess p;
    p.setWorkingDirectory(dir);
    p.start(program(), args);
    if (!p.waitForFinished(30000) || p.exitCode() != 0) {
        // (Its exit code and both outputs: "nothing to commit" is on stdout.)
        qWarning() << "git" << args << "failed in" << dir << "- exit" << p.exitCode() << p.error() << ":" << p.readAllStandardError()
                   << p.readAllStandardOutput();
        return QString();
    }
    return QString::fromUtf8(p.readAllStandardOutput()).trimmed() + QLatin1String("");
}

QString canonical(const QString& path)
{
    return QFileInfo(path).canonicalFilePath();
}

QAction* actionNamed(QMenu* menu, const QString& name)
{
    emit menu->aboutToShow();   // filled as it opens
    for (QAction* a : menu->actions())
        if (a->objectName() == name) return a;
    return nullptr;
}

QMenu* submenuNamed(QMenu* menu, const QString& name)
{
    for (QAction* a : menu->actions())
        if (a->menu() != nullptr && a->menu()->objectName() == name) return a->menu();
    return nullptr;
}

// What the answerers below hang on: each test function's, removed when it
// ends (cleanup()) - an answerer of a function that failed before its
// dialog came up holds that function's locals, and must not answer the
// next function's dialog into them.
QObject* answerers()
{
    static QPointer<QObject> one;
    if (one.isNull()) one = new QObject(qApp);
    return one;
}

// Answers the next message box named \a name with its button \a button.
void answerBox(const QString& name, const QString& button)
{
    auto* timer = new QTimer(answerers());
    auto tries = std::make_shared<int>(0);
    timer->setInterval(20);
    QObject::connect(timer, &QTimer::timeout, [timer, tries, name, button] {
        if (++*tries > 500) {
            timer->deleteLater();
            return;
        }
        for (QWidget* w : QApplication::topLevelWidgets()) {
            auto* box = qobject_cast<QMessageBox*>(w);
            if (box == nullptr || !box->isVisible() || box->objectName() != name) continue;
            for (QAbstractButton* b : box->buttons())
                if (b->text().remove(QLatin1Char('&')) == button) {
                    timer->stop();
                    timer->deleteLater();
                    b->click();
                    return;
                }
        }
    });
    timer->start();
}

// Types \a text into the next input dialog and accepts it.
void answerInput(const QString& text)
{
    auto* timer = new QTimer(answerers());
    auto tries = std::make_shared<int>(0);
    timer->setInterval(20);
    QObject::connect(timer, &QTimer::timeout, [timer, tries, text] {
        if (++*tries > 500) {
            timer->deleteLater();
            return;
        }
        for (QWidget* w : QApplication::topLevelWidgets()) {
            auto* d = qobject_cast<QInputDialog*>(w);
            if (d == nullptr || !d->isVisible()) continue;
            timer->stop();
            timer->deleteLater();
            if (d->comboBoxItems().isEmpty()) d->setTextValue(text);
            else d->setTextValue(text);
            d->accept();
            return;
        }
    });
    timer->start();
}

// Does \a with the next New Worktree window, once it is up (within a
// minute: a loaded machine's).
void onWorktreeWindow(const std::function<void(QDialog*)>& with)
{
    auto* timer = new QTimer(answerers());
    auto tries = std::make_shared<int>(0);
    timer->setInterval(20);
    QObject::connect(timer, &QTimer::timeout, [timer, tries, with] {
        if (++*tries > 3000) {
            timer->deleteLater();
            return;
        }
        for (QWidget* w : QApplication::topLevelWidgets()) {
            auto* d = qobject_cast<QDialog*>(w);
            if (d == nullptr || !d->isVisible() || d->objectName() != QLatin1String("gitWorktreeDialog")) continue;
            timer->stop();
            timer->deleteLater();
            with(d);
            return;
        }
    });
    timer->start();
}

// Answers the next file dialog (Qt's own, offscreen) with the folder \a in.
void answerFolder(const QString& in)
{
    auto* timer = new QTimer(answerers());
    auto tries = std::make_shared<int>(0);
    timer->setInterval(20);
    QObject::connect(timer, &QTimer::timeout, [timer, tries, in] {
        if (++*tries > 500) {
            timer->deleteLater();
            return;
        }
        for (QWidget* w : QApplication::topLevelWidgets()) {
            auto* d = qobject_cast<QFileDialog*>(w);
            if (d == nullptr || !d->isVisible()) continue;
            timer->stop();
            timer->deleteLater();
            d->setDirectory(in);
            static_cast<QDialog*>(d)->accept();   // (QFileDialog's own, through QDialog's)
            return;
        }
    });
    timer->start();
}

// Fills the next New Worktree window: \a branch, then \a folder when given;
// Cancel when \a cancel, else accepted.
void answerWorktree(const QString& branch, const QString& folder = {}, bool cancel = false)
{
    onWorktreeWindow([branch, folder, cancel](QDialog* d) {
        d->findChild<QComboBox*>("gitWorktreeBranch")->setCurrentText(branch);
        if (!folder.isEmpty()) d->findChild<QLineEdit*>("gitWorktreeFolder")->setText(folder);
        if (cancel) d->reject();
        else d->accept();
    });
}

// The message boxes that come up while it lives: their texts, each
// answered with \a button (else closed).
class BoxCounter
{
public:
    /// (Boxes named in \a others are left to their own answerers.)
    explicit BoxCounter(const QString& button = QStringLiteral("No"), const QStringList& others = {})
        : a_button(button), a_others(others)
    {
        a_timer.setInterval(20);
        QObject::connect(&a_timer, &QTimer::timeout, [this] {
            for (QWidget* w : QApplication::topLevelWidgets()) {
                auto* box = qobject_cast<QMessageBox*>(w);
                if (box == nullptr || !box->isVisible() || a_answered.contains(box) || a_others.contains(box->objectName())) continue;
                a_answered << box;
                a_texts << box->text();
                QAbstractButton* chosen = nullptr;
                for (QAbstractButton* b : box->buttons())
                    if (b->text().remove(QLatin1Char('&')) == a_button) chosen = b;
                if (chosen != nullptr) chosen->click();
                else box->reject();
            }
        });
        a_timer.start();
    }
    QStringList texts() const { return a_texts; }
    /// Those so far, forgotten.
    QStringList take() { return std::exchange(a_texts, {}); }

private:
    QString a_button;
    QStringList a_others;
    QTimer a_timer;
    QList<QPointer<QMessageBox>> a_answered;
    QStringList a_texts;
};

// Does each of \a steps with the Git Settings window, one each time it
// comes up (each step closes it).
void onSettings(const QList<std::function<void(QDialog*)>>& steps)
{
    auto* timer = new QTimer(answerers());
    auto at = std::make_shared<qsizetype>(0);
    auto tries = std::make_shared<int>(0);
    timer->setInterval(20);
    QObject::connect(timer, &QTimer::timeout, [timer, at, tries, steps] {
        if (++*tries > 3000 || *at >= steps.size()) {
            timer->stop();
            timer->deleteLater();
            return;
        }
        for (QWidget* w : QApplication::topLevelWidgets())
            if (w->objectName() == QLatin1String("gitSettingsDialog") && w->isVisible()) {
                steps.at((*at)++)(qobject_cast<QDialog*>(w));
                return;
            }
    });
    timer->start();
}

QString fieldIn(QDialog* d, const char* name)
{
    auto* edit = d->findChild<QLineEdit*>(QString::fromLatin1(name));
    return edit != nullptr ? edit->text() : QStringLiteral("<no %1>").arg(QString::fromLatin1(name));
}

// The Git Settings window's name, email and branch typed; OK (else Cancel).
std::function<void(QDialog*)> fillSettings(const QString& name, const QString& email, const QString& branch, bool ok = true)
{
    return [name, email, branch, ok](QDialog* d) {
        d->findChild<QLineEdit*>("gitUserName")->setText(name);
        d->findChild<QLineEdit*>("gitUserEmail")->setText(email);
        d->findChild<QLineEdit*>("gitFirstBranch")->setText(branch);
        ok ? d->accept() : d->reject();
    };
}

// git's global settings, while it lives, \a path's.
class GlobalSettingsIn
{
public:
    explicit GlobalSettingsIn(const QString& path) : a_was(qgetenv("GIT_CONFIG_GLOBAL"))
    {
        qputenv("GIT_CONFIG_GLOBAL", QFile::encodeName(path));
    }
    ~GlobalSettingsIn() { qputenv("GIT_CONFIG_GLOBAL", a_was); }
    GlobalSettingsIn(const GlobalSettingsIn&) = delete;
    GlobalSettingsIn& operator=(const GlobalSettingsIn&) = delete;

private:
    QByteArray a_was;
};

QStringList pathsIn(const QJsonArray& array)
{
    QStringList out;
    for (const QJsonValue& v : array) out << (v.isObject() ? v.toObject().value("path").toString() : v.toString());
    return out;
}

} // namespace

class TestGitIntegration : public QObject
{
    Q_OBJECT

    QTemporaryDir dir;
    QucsApp* app = nullptr;
    QucsControl* control = nullptr;
    QString trash;

    QJsonObject call(const QString& tool, const QJsonObject& args = {}, int timeoutMs = 60000)
    {
        return control->callNow(tool, args, timeoutMs);
    }
    static bool failed(const QJsonObject& r) { return r.value("isError").toBool(); }
    static QString text(const QJsonObject& r) { return QucsControl::textOf(r); }
    static QJsonObject json(const QJsonObject& r)
    {
        QString first;
        for (const QJsonValue& v : r.value(QStringLiteral("content")).toArray())
            if (v.toObject().value(QStringLiteral("type")).toString() == QLatin1String("text")) {
                first = v.toObject().value(QStringLiteral("text")).toString();
                break;
            }
        return QJsonDocument::fromJson(first.toUtf8()).object();
    }

    // A repository on main: a.txt ("one\ntwo\nthree\n") and b.txt committed.
    QString makeRepo(const QString& name)
    {
        const QString path = canonical(dir.path()) + "/" + name;
        if (!QDir().mkpath(path)) return {};
        if (gitIn(path, {"init", "-q"}).isNull()) return {};
        if (gitIn(path, {"symbolic-ref", "HEAD", "refs/heads/main"}).isNull()) return {};
        if (!write(path + "/a.txt", "one\ntwo\nthree\n") || !write(path + "/b.txt", "bee\n")) return {};
        if (gitIn(path, {"add", "."}).isNull() || gitIn(path, {"commit", "-q", "-m", "first"}).isNull()) return {};
        return path;
    }

    // A repository of branches: main (first, second, third, a merge of
    // feature/x), feature/x (f1, f2), topic from second (t1), origin/main
    // at second, origin/wip with a commit of its own, a commit only the
    // tag only-tag has; tags v1.0 (annotated, at third) and light (at f1);
    // a.txt changed, not committed. The commits by subject: \a hashes.
    QString makeGraphRepo(const QString& name, QHash<QString, QString>* hashes = nullptr)
    {
        const QString repo = makeRepo(name);
        if (repo.isEmpty()) return {};
        const auto put = [&](const QString& file, const QByteArray& text, const QString& message) {
            return write(repo + "/" + file, text) && !gitIn(repo, {"add", file}).isNull() && !gitIn(repo, {"commit", "-q", "-m", message}).isNull();
        };
        const auto git = [&](const QStringList& args) { return !gitIn(repo, args).isNull(); };
        if (!put("a.txt", "one\ntwo\nthree\nsecond\n", "second") || !git({"checkout", "-q", "-b", "feature/x"})
            || !put("f.txt", "f1\n", "f1") || !put("f.txt", "f1\nf2\n", "f2") || !git({"tag", "light", "HEAD~1"})
            || !git({"checkout", "-q", "main"}) || !put("b.txt", "bee\nthird\n", "third") || !git({"tag", "-a", "v1.0", "-m", "one"})
            || !git({"merge", "-q", "--no-ff", "--no-edit", "feature/x"}) || !git({"branch", "topic", "HEAD^1^1"})
            || !git({"checkout", "-q", "topic"}))
            return {};
        // t1 made with a clock years behind: git's own order would put it
        // after its parent; the graph's may not.
        qputenv("GIT_COMMITTER_DATE", "2001-01-01T00:00:00");
        qputenv("GIT_AUTHOR_DATE", "2001-01-01T00:00:00");
        const bool behind = put("t.txt", "t1\n", "t1");
        qunsetenv("GIT_COMMITTER_DATE");
        qunsetenv("GIT_AUTHOR_DATE");
        if (!behind || !git({"checkout", "-q", "-b", "wip"})
            || !put("w.txt", "wip\n", "wip") || !git({"update-ref", "refs/remotes/origin/wip", "HEAD"})
            || !git({"checkout", "-q", "main"}) || !git({"branch", "-D", "wip"}) || !git({"update-ref", "refs/remotes/origin/main", "HEAD^1^1"})
            || !git({"checkout", "-q", "-b", "tagged"}) || !put("g.txt", "tagged\n", "tagged") || !git({"tag", "only-tag"})
            || !git({"checkout", "-q", "main"}) || !git({"branch", "-D", "tagged"}))
            return {};
        if (!write(repo + "/a.txt", "one\ntwo\nthree\nsecond\nnot committed\n")) return {};
        if (hashes != nullptr)
            for (const QString& line : gitIn(repo, {"log", "--all", "--format=%H %s"}).split('\n', Qt::SkipEmptyParts))
                hashes->insert(line.section(' ', 1), line.section(' ', 0, 0));
        return repo;
    }

    // Row i's lines out at its bottom are row i+1's in at its top, each
    // lane's colour going on: no line broken. Empty, or where one is.
    static QString brokenLine(const QVector<GraphRow>& rows)
    {
        for (int i = 0; i + 1 < rows.size(); ++i) {
            QSet<int> out, in;
            QHash<int, int> passing;
            for (const GraphLine& l : rows.at(i).below) {
                out.insert(l.to);
                if (l.from == l.to && l.from != rows.at(i).lane) passing.insert(l.to, l.colour);
            }
            for (const GraphLine& l : rows.at(i + 1).above) {
                in.insert(l.from);
                if (passing.contains(l.from) && passing.value(l.from) != l.colour) return QStringLiteral("row %1: lane %2's colour").arg(i).arg(l.from);
            }
            if (out != in) return QStringLiteral("row %1: out %2, in %3").arg(i).arg(out.size()).arg(in.size());
        }
        return {};
    }

    static QStringList pathsOfConflicts(const QJsonObject& o)
    {
        QStringList out;
        for (const QJsonValue& v : o.value("conflicts").toArray()) out << v.toString();
        return out;
    }

    static const Entry* entry(const Repository& r, const QString& path)
    {
        for (const Entry& e : r.entries)
            if (e.path == path) return &e;
        return nullptr;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(dir.isValid());
        useIsolatedSettings(dir.filePath("settings"));
        if (program().isEmpty()) QSKIP("git is not installed");
        trash = dir.filePath("trash");
        qputenv("QUCS_TRASH_DIR", QFile::encodeName(trash));
        // The tests' repositories alone, none of the user's git settings.
        qputenv("GIT_CEILING_DIRECTORIES", QFile::encodeName(canonical(dir.path())) + QByteArray(1, QDir::listSeparator().toLatin1())
                                               + QFile::encodeName(dir.path()));
        QVERIFY(write(dir.filePath("gitconfig"),
                      "[user]\n\tname = Tester\n\temail = tester@example.com\n[init]\n\tdefaultBranch = main\n"
                      "[commit]\n\tgpgsign = false\n[tag]\n\tgpgsign = false\n"));
        qputenv("GIT_CONFIG_GLOBAL", QFile::encodeName(dir.filePath("gitconfig")));
        qputenv("GIT_CONFIG_NOSYSTEM", "1");
        QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        QucsSettings.NgspiceExecutable = QStandardPaths::findExecutable("false");
        QucsSettings.firstRun = false;
        QucsSettings.maxUndo = 20;
        QDir().mkpath(dir.filePath("workspace"));
        QucsSettings.qucsWorkspaceDir.setPath(canonical(dir.filePath("workspace")));
        QucsSettings.QucsWorkDir.setPath(canonical(dir.filePath("workspace")));
        QucsVersion = VersionTriplet(PACKAGE_VERSION);
        Module::registerModules();
        app = new QucsApp(false);
        QucsMain = app;
        app->resize(1200, 800);
        app->show();
        control = app->findChild<QucsControl*>();
        QVERIFY(control != nullptr);
    }

    void cleanupTestCase()
    {
        if (app == nullptr) return;
        for (const QPointer<QDialog>& d : Commands::instance()->openWindows())
            if (!d.isNull()) d->close();
        for (const QPointer<HistoryView>& h : Commands::instance()->histories())
            if (!h.isNull()) (h->dock() != nullptr ? static_cast<QWidget*>(h->dock()) : h.data())->close();
        for (QucsDoc* doc : app->allDocuments()) doc->setDocChanged(false);
        app->closeAllFiles();
        delete app;
        QucsMain = nullptr;
    }

    // Nothing a function began goes on into the next: its answerers
    // removed, its git job waited for - for as long as it takes -, and no
    // window left waiting for an answer (one is that function's failure,
    // not the next one's).
    void cleanup()
    {
        if (app == nullptr) return;
        qDeleteAll(answerers()->children());
        QTRY_VERIFY_WITH_TIMEOUT(Commands::instance()->runningJob() == nullptr, 120000);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QStringList left;
        for (int i = 0; i < 20 && QApplication::activeModalWidget() != nullptr; ++i) {
            QWidget* modal = QApplication::activeModalWidget();
            left << (modal->windowTitle().isEmpty() ? QString::fromLatin1(modal->metaObject()->className()) : modal->windowTitle());
            modal->hide();
            modal->deleteLater();
        }
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY2(left.isEmpty(), qPrintable("left waiting for an answer: " + left.join(", ")));
    }

    // What a repository stands at: the staged, the not staged, a rename,
    // the untracked (a folder whole), the ignored; the folders with
    // changes in them; the branch.
    void aRepositoryIsRead()
    {
        const QString repo = makeRepo("read");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/.gitignore", "build/\n"));
        QVERIFY(!gitIn(repo, {"add", ".gitignore"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "ignore"}).isNull());
        QVERIFY(write(repo + "/a.txt", "one\nTWO\nthree\n"));          // modified, not staged
        QVERIFY(write(repo + "/c.txt", "sea\n"));
        QVERIFY(!gitIn(repo, {"add", "c.txt"}).isNull());               // added
        QVERIFY(!gitIn(repo, {"mv", "b.txt", "b2.txt"}).isNull());      // renamed
        QVERIFY(write(repo + "/d.txt", "dee\n"));                       // untracked
        QVERIFY(write(repo + "/newdir/x.txt", "x\n"));                  // an untracked folder
        QVERIFY(write(repo + "/build/out.dat", "0\n"));                 // ignored

        const Repository r = read(repo + "/newdir");   // (from a folder inside it)
        QVERIFY(r.valid);
        QCOMPARE(canonical(r.root), repo);
        QCOMPARE(r.branch, QStringLiteral("main"));
        QCOMPARE(r.head.size(), 7);
        QVERIFY(r.upstream.isEmpty());
        QVERIFY(r.operation.isEmpty());
        QCOMPARE(r.branchText(), QStringLiteral("main"));

        const Entry* a = entry(r, "a.txt");
        QVERIFY(a != nullptr);
        QCOMPARE(a->unstaged, QChar('M'));
        QVERIFY(a->hasUnstaged() && !a->hasStaged());
        QCOMPARE(a->letter(), QStringLiteral("M"));
        QCOMPARE(a->describe(), QStringLiteral("Modified, not staged"));
        const Entry* c = entry(r, "c.txt");
        QVERIFY(c != nullptr && c->hasStaged() && !c->hasUnstaged());
        QCOMPARE(c->letter(), QStringLiteral("A"));
        QCOMPARE(c->describe(), QStringLiteral("Added, staged"));
        const Entry* b2 = entry(r, "b2.txt");
        QVERIFY(b2 != nullptr);
        QCOMPARE(b2->staged, QChar('R'));
        QCOMPARE(b2->from, QStringLiteral("b.txt"));
        QVERIFY(entry(r, "d.txt") != nullptr && entry(r, "d.txt")->untracked);
        QCOMPARE(entry(r, "d.txt")->letter(), QStringLiteral("U"));
        const Entry* folder = entry(r, "newdir/");
        QVERIFY(folder != nullptr && folder->isFolder() && folder->untracked);
        QCOMPARE(folder->describe(), QStringLiteral("Untracked folder"));
        QCOMPARE(r.entryOf("newdir/x.txt"), folder);   // in it: its entry
        const Entry* build = r.entryOf("build/out.dat");
        QVERIFY(build != nullptr && build->ignored);
        QCOMPARE(build->letter(), QStringLiteral("I"));
        QVERIFY(r.entryOf(".gitignore") == nullptr);   // as committed
        QVERIFY(r.changedIn("") && r.changedIn("newdir") && !r.changedIn("build"));
        QCOMPARE(r.changedCount(), 5);   // a, c, b2, d, newdir/ (the ignored not)
        QCOMPARE(r.stagedCount(), 2);
        QCOMPARE(r.conflictCount(), 0);

        // Outside one: nothing.
        const QString plain = canonical(dir.path()) + "/plain";
        QVERIFY(QDir().mkpath(plain));
        QVERIFY(topLevel(plain).isEmpty());
        QVERIFY(!read(plain).valid);
        // Before the first commit.
        const QString fresh = canonical(dir.path()) + "/fresh";
        QVERIFY(QDir().mkpath(fresh));
        QVERIFY(init(fresh).ok());
        const Repository f = read(fresh);
        QVERIFY(f.valid && f.head.isEmpty());
        QCOMPARE(f.branchText(), QStringLiteral("main (no commit yet)"));
        bool inside = false;
        QCOMPARE(relativePath(repo, repo + "/newdir/x.txt", &inside), QStringLiteral("newdir/x.txt"));
        QVERIFY(inside);
        QVERIFY(relativePath(repo, plain, &inside).isEmpty());
        QVERIFY(!inside);
    }

    // Stage, unstage, discard (what git knows back as committed, new
    // files to the trash), commit and amend, untrack, ignore - and paths
    // out of the repository refused, not taken for everything.
    void filesAreStagedCommittedAndDiscarded()
    {
        const QString repo = makeRepo("files");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/a.txt", "one\nTWO\nthree\n"));
        QVERIFY(write(repo + "/new.txt", "new\n"));
        QVERIFY(stage(repo, {repo + "/a.txt"}).ok());
        Repository r = read(repo);
        QVERIFY(entry(r, "a.txt")->hasStaged());
        QVERIFY(entry(r, "new.txt")->untracked);
        QVERIFY(unstage(repo, {repo + "/a.txt"}).ok());
        QVERIFY(!entry(read(repo), "a.txt")->hasStaged());
        QVERIFY(stage(repo, {}).ok());   // everything
        QCOMPARE(read(repo).stagedCount(), 2);
        QVERIFY(unstage(repo, {}).ok());
        QCOMPARE(read(repo).stagedCount(), 0);

        // Paths of no file of the repository: refused (none would stage all).
        const Result outside = stage(repo, {canonical(dir.path()) + "/elsewhere.txt"});
        QVERIFY(!outside.ok());
        QVERIFY2(outside.error().contains("not in the repository"), qPrintable(outside.error()));
        QCOMPARE(read(repo).stagedCount(), 0);
        QVERIFY(!unstage(repo, {canonical(dir.path()) + "/elsewhere.txt"}).ok());
        QVERIFY(!discard(repo, {canonical(dir.path()) + "/elsewhere.txt"}).ok());
        QVERIFY(!untrack(repo, {canonical(dir.path()) + "/elsewhere.txt"}).ok());
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("one\nTWO\nthree\n"));

        // Discard: a.txt as committed, new.txt to the trash (not deleted).
        QStringList trashed;
        QVERIFY(discard(repo, {repo + "/a.txt", repo + "/new.txt"}, &trashed).ok());
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("one\ntwo\nthree\n"));
        QVERIFY(!QFileInfo::exists(repo + "/new.txt"));
        QCOMPARE(trashed.size(), 1);
        QVERIFY(trashed.first().startsWith(trash));
        QCOMPARE(readAll(trashed.first()), QByteArray("new\n"));
        QCOMPARE(read(repo).changedCount(), 0);
        // A file only added: out of the index, then to the trash.
        QVERIFY(write(repo + "/added.txt", "added\n"));
        QVERIFY(stage(repo, {repo + "/added.txt"}).ok());
        QVERIFY(discard(repo, {repo + "/added.txt"}).ok());
        QVERIFY(!QFileInfo::exists(repo + "/added.txt"));
        QCOMPARE(read(repo).changedCount(), 0);

        // Commit, amend, only some paths.
        QVERIFY(write(repo + "/a.txt", "one\nTWO\nthree\n"));
        QVERIFY(write(repo + "/b.txt", "BEE\n"));
        QVERIFY(stage(repo, {repo + "/a.txt"}).ok());
        QVERIFY(commit(repo, "second\n\nwhy").ok());
        QCOMPARE(lastMessage(repo), QStringLiteral("second\n\nwhy"));
        QVERIFY(entry(read(repo), "b.txt") != nullptr);   // not staged: not in it
        QVERIFY(commit(repo, "second, amended", true).ok());
        QCOMPARE(lastMessage(repo), QStringLiteral("second, amended"));
        QCOMPARE(log(repo).size(), 2);
        QVERIFY(commit(repo, "b alone", false, {repo + "/b.txt"}).ok());
        QCOMPARE(read(repo).changedCount(), 0);
        QCOMPARE(log(repo).value(0).subject, QStringLiteral("b alone"));

        // Names git or a shell could misread: a leading dash, spaces,
        // accents, quotes.
        for (const QString& name : {QStringLiteral("-n.txt"), QStringLiteral("two words é.txt"), QStringLiteral("it's \"q\".txt")}) {
            QVERIFY(write(repo + "/" + name, "odd\n"));
            QVERIFY2(read(repo).entryOf(name) != nullptr && read(repo).entryOf(name)->untracked, qPrintable(name));
            QVERIFY2(stage(repo, {repo + "/" + name}).ok(), qPrintable(name));
            QVERIFY(read(repo).entryOf(name)->hasStaged());
            QVERIFY(diff(repo, repo + "/" + name, DiffOf::Staged).contains("+odd"));
            QVERIFY(unstage(repo, {repo + "/" + name}).ok());
            QVERIFY(discard(repo, {repo + "/" + name}).ok());
            QVERIFY(!QFileInfo::exists(repo + "/" + name));
        }
        QCOMPARE(read(repo).changedCount(), 0);

        // Untrack (the file stays), ignore (once).
        QVERIFY(untrack(repo, {repo + "/b.txt"}).ok());
        Repository u = read(repo);
        QCOMPARE(entry(u, "b.txt")->staged, QChar('D'));
        QVERIFY(QFileInfo::exists(repo + "/b.txt"));
        QString why;
        QVERIFY(ignore(repo, repo + "/b.txt", &why));
        QVERIFY(ignore(repo, repo + "/b.txt", &why));   // there already
        QCOMPARE(readAll(repo + "/.gitignore"), QByteArray("/b.txt\n"));
        QVERIFY(write(repo + "/odd [1].txt", "x\n"));
        QVERIFY(ignore(repo, repo + "/odd [1].txt", &why));
        QVERIFY(readAll(repo + "/.gitignore").contains("/odd \\[1\\].txt\n"));
        QVERIFY(read(repo).entryOf("odd [1].txt")->ignored);
        QVERIFY(!ignore(repo, canonical(dir.path()) + "/plain", &why));
        QVERIFY(!why.isEmpty());
    }

    // Branches (one of a remote checked out as a local one following it),
    // a merge in conflict and given up, tags, stashes.
    void branchesTagsAndStashes()
    {
        const QString repo = makeRepo("branches");
        QVERIFY(!repo.isEmpty());
        QVERIFY(createBranch(repo, "feature").ok());
        QCOMPARE(read(repo).branch, QStringLiteral("feature"));
        QVERIFY(write(repo + "/a.txt", "one\nfeature\nthree\n"));
        QVERIFY(commit(repo, "on feature", false, {repo + "/a.txt"}).ok());
        QVERIFY(switchTo(repo, "main").ok());
        QVERIFY(write(repo + "/a.txt", "one\nmain\nthree\n"));
        QVERIFY(commit(repo, "on main", false, {repo + "/a.txt"}).ok());
        const QList<Branch> all = branches(repo);
        QCOMPARE(all.size(), 2);
        QCOMPARE(all.at(0).name, QStringLiteral("feature"));
        QVERIFY(all.at(1).current && all.at(1).name == QStringLiteral("main"));
        QCOMPARE(all.at(1).subject, QStringLiteral("on main"));

        // A merge in conflict: said, under way, given up.
        const Result merged = merge(repo, "feature");
        QVERIFY(!merged.ok());
        QVERIFY2(merged.error().contains("CONFLICT"), qPrintable(merged.error()));
        Repository r = read(repo);
        QCOMPARE(r.operation, QStringLiteral("merge"));
        QCOMPARE(r.conflictCount(), 1);
        QVERIFY(entry(r, "a.txt")->conflicted);
        QCOMPARE(entry(r, "a.txt")->letter(), QStringLiteral("!"));
        QCOMPARE(entry(r, "a.txt")->describe(), QStringLiteral("In conflict"));
        QVERIFY(abort(repo, r.operation).ok());
        r = read(repo);
        QVERIFY(r.operation.isEmpty());
        QCOMPARE(r.changedCount(), 0);
        QVERIFY(!abort(repo, QString()).ok());

        // Delete: not merged, refused; forced.
        QVERIFY(renameBranch(repo, "feature", "topic").ok());
        const Result kept = deleteBranch(repo, "topic");
        QVERIFY(!kept.ok());
        QVERIFY(deleteBranch(repo, "topic", true).ok());
        QCOMPARE(branches(repo).size(), 1);

        // Names git would take for options.
        for (const Result& refused : {switchTo(repo, "--orphan=x"), createBranch(repo, "-x"), createBranch(repo, "ok", "--help"),
                                      deleteBranch(repo, "-D"), renameBranch(repo, "main", "-m"), merge(repo, "--abort"),
                                      createTag(repo, "-d"), deleteTag(repo, "-l"), addRemote(repo, "x", "--upload-pack=touch here"),
                                      removeRemote(repo, "-v"), checkOutCommit(repo, "--orphan"), revert(repo, "--quit"),
                                      cherryPick(repo, "--abort"), reset(repo, "--hard", "soft")}) {
            QVERIFY(!refused.ok());
            QVERIFY2(refused.error().contains("begins with '-'"), qPrintable(refused.error()));
        }
        QVERIFY(fetchArgs("--upload-pack=touch here").isEmpty());
        QVERIFY(log(repo, {}, 10, "--output=" + repo + "/written").isEmpty());
        QVERIFY(!QFileInfo::exists(repo + "/written"));
        QVERIFY(show(repo, "--output=" + repo + "/written").contains("begins with '-'"));
        QVERIFY(!QFileInfo::exists(repo + "/written"));
        QCOMPARE(cloneArgs("--upload-pack=x", "/tmp/y").mid(2, 2), QStringList({"--", "--upload-pack=x"}));
        QVERIFY(!reset(repo, "HEAD", "harder").ok());

        // Tags.
        QVERIFY(createTag(repo, "v1").ok());
        QVERIFY(createTag(repo, "v0", "the first", "HEAD~1").ok());
        QVERIFY(tags(repo).contains("v1") && tags(repo).contains("v0"));
        QCOMPARE(gitIn(repo, {"cat-file", "-t", "v0"}), QStringLiteral("tag"));   // annotated
        QVERIFY(deleteTag(repo, "v1").ok());
        QCOMPARE(tags(repo), QStringList({"v0"}));

        // Stashes: put aside (untracked too), shown, brought back, dropped.
        QVERIFY(write(repo + "/a.txt", "stashed\n"));
        QVERIFY(write(repo + "/loose.txt", "loose\n"));
        QVERIFY(stash(repo, "aside").ok());
        QCOMPARE(read(repo).changedCount(), 0);
        QVERIFY(!QFileInfo::exists(repo + "/loose.txt"));
        QList<Stash> s = stashes(repo);
        QCOMPARE(s.size(), 1);
        QCOMPARE(s.first().index, 0);
        QVERIFY(s.first().message.contains("aside"));
        QVERIFY(showStash(repo, 0).contains("+stashed"));
        QVERIFY(applyStash(repo, 0, false).ok());
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("stashed\n"));
        QCOMPARE(stashes(repo).size(), 1);
        QVERIFY(discard(repo, {}).ok());
        QVERIFY(applyStash(repo, 0, true).ok());   // pop
        QVERIFY(stashes(repo).isEmpty());
        QVERIFY(stash(repo, {}).ok());
        QVERIFY(dropStash(repo, 0).ok());
        QVERIFY(stashes(repo).isEmpty());
        QCOMPARE(read(repo).changedCount(), 0);
    }

    // The history (a file's through its rename), a commit, the diffs,
    // blame; revert, cherry-pick, check out, reset.
    void historyDiffsAndBlame()
    {
        const QString repo = makeRepo("history");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/a.txt", "one\ntwo\nthree\nfour\n"));
        QVERIFY(commit(repo, "four", false, {repo + "/a.txt"}).ok());
        QVERIFY(!gitIn(repo, {"mv", "a.txt", "moved.txt"}).isNull());
        QVERIFY(commit(repo, "moved").ok());
        QVERIFY(createTag(repo, "v1").ok());
        const QList<Commit> all = log(repo);
        QCOMPARE(all.size(), 3);
        QCOMPARE(all.first().subject, QStringLiteral("moved"));
        QVERIFY(all.first().refs.contains("tag: v1"));
        QVERIFY(all.first().refs.join(' ').contains("main"));
        QCOMPARE(all.first().author, QStringLiteral("Tester"));
        QCOMPARE(all.first().email, QStringLiteral("tester@example.com"));
        QVERIFY(all.first().date.isValid());
        QCOMPARE(all.first().parents.size(), 1);
        QCOMPARE(log(repo, repo + "/moved.txt").size(), 3);   // followed
        QCOMPARE(log(repo, {}, 1, {}, 1).value(0).subject, QStringLiteral("four"));
        QCOMPARE(log(repo, {}, 10, "HEAD~1").size(), 2);
        const QString shown = show(repo, all.at(1).hash);
        QVERIFY(shown.contains("four") && shown.contains("+four"));

        QVERIFY(write(repo + "/moved.txt", "one\nTWO\nthree\nfour\n"));
        QVERIFY(write(repo + "/fresh.txt", "fresh\n"));
        const QString changes = diff(repo);
        QVERIFY2(changes.contains("+TWO") && changes.contains("-two") && changes.contains("+fresh"), qPrintable(changes));
        QVERIFY(diff(repo, repo + "/fresh.txt").contains("+fresh"));
        QVERIFY(!diff(repo, repo + "/moved.txt").contains("fresh"));
        QVERIFY(diff(repo, {}, DiffOf::Staged).trimmed().isEmpty());
        QVERIFY(stage(repo, {repo + "/moved.txt"}).ok());
        QVERIFY(diff(repo, {}, DiffOf::Staged).contains("+TWO"));
        QVERIFY(!diff(repo, {}, DiffOf::Unstaged).contains("+TWO"));

        const QList<BlameLine> lines = blame(repo, repo + "/moved.txt");
        QCOMPARE(lines.size(), 4);
        QCOMPARE(lines.at(0).line, 1);
        QCOMPARE(lines.at(0).text, QStringLiteral("one"));
        QCOMPARE(lines.at(0).author, QStringLiteral("Tester"));
        QCOMPARE(lines.at(0).summary, QStringLiteral("first"));
        QVERIFY(lines.at(1).uncommitted);   // TWO, not committed
        QCOMPARE(lines.at(3).summary, QStringLiteral("four"));
        QVERIFY(blame(repo, repo + "/fresh.txt").isEmpty());
        QVERIFY(discard(repo, {}).ok());

        // Revert, cherry-pick, check out alone, reset.
        QVERIFY(revert(repo, all.at(1).hash).ok());
        QCOMPARE(readAll(repo + "/moved.txt"), QByteArray("one\ntwo\nthree\n"));
        QVERIFY(log(repo).value(0).subject.startsWith("Revert"));
        QVERIFY(createBranch(repo, "side", all.at(2).hash).ok());
        QVERIFY(cherryPick(repo, all.at(1).hash).ok());
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("one\ntwo\nthree\nfour\n"));
        QVERIFY(switchTo(repo, "main").ok());
        QVERIFY(checkOutCommit(repo, "v1").ok());
        Repository detached = read(repo);
        QVERIFY(detached.branch.isEmpty());
        QCOMPARE(detached.branchText(), QStringLiteral("detached at %1").arg(detached.head));
        QVERIFY(switchTo(repo, "main").ok());
        const int before = int(log(repo).size());
        QVERIFY(reset(repo, "HEAD~1", "soft").ok());
        QCOMPARE(int(log(repo).size()), before - 1);
        QVERIFY(read(repo).stagedCount() > 0);
        QVERIFY(reset(repo, "v1", "hard").ok());
        QCOMPARE(read(repo).changedCount(), 0);
        QCOMPARE(log(repo).value(0).subject, QStringLiteral("moved"));
    }

    // A remote here (a bare repository): pushed to (made the upstream),
    // cloned, fetched and pulled from, through Jobs as the window runs
    // them.
    void remotesPushFetchPullClone()
    {
        const QString repo = makeRepo("local");
        QVERIFY(!repo.isEmpty());
        const QString bare = canonical(dir.path()) + "/remote.git";
        QVERIFY(QDir().mkpath(bare));
        QVERIFY(!gitIn(bare, {"init", "-q", "--bare"}).isNull());
        QString why;
        QVERIFY(pushArgs(read(repo), &why).isEmpty());
        QVERIFY(why.contains("no remote"));
        QVERIFY(addRemote(repo, "origin", bare).ok());
        QCOMPARE(remotes(repo).size(), 1);
        QCOMPARE(remotes(repo).value(0).fetchUrl, bare);
        const QStringList first = pushArgs(read(repo), &why);
        QCOMPARE(first.mid(first.size() - 3), QStringList({"-u", "origin", "main"}));

        const auto runJob = [](const QString& in, const QStringList& args) {
            Job job(in, args);
            QSignalSpy finished(&job, &Job::finished);
            QSignalSpy progress(&job, &Job::progress);
            job.start();
            if (!finished.wait(60000)) return Result();
            return finished.first().first().value<Result>();
        };
        QVERIFY(runJob(repo, first).ok());
        Repository r = read(repo);
        QCOMPARE(r.upstream, QStringLiteral("origin/main"));
        QCOMPARE(r.ahead, 0);
        QCOMPARE(r.branchText(), QStringLiteral("main"));

        // A clone, a commit there pushed; here: behind, then pulled.
        const QString clone = canonical(dir.path()) + "/clone";
        QVERIFY(runJob(canonical(dir.path()), cloneArgs(bare, clone)).ok());
        QCOMPARE(readAll(clone + "/a.txt"), QByteArray("one\ntwo\nthree\n"));
        QVERIFY(write(clone + "/a.txt", "one\ntwo\nthree\nfrom the clone\n"));
        QVERIFY(commit(clone, "from the clone", false, {clone + "/a.txt"}).ok());
        QCOMPARE(read(clone).ahead, 1);
        QCOMPARE(read(clone).branchText(), QStringLiteral("main ↑1"));
        QVERIFY(runJob(clone, pushArgs(read(clone))).ok());
        QVERIFY(runJob(repo, fetchArgs()).ok());
        r = read(repo);
        QCOMPARE(r.behind, 1);
        QCOMPARE(r.branchText(), QStringLiteral("main ↓1"));
        QVERIFY(runJob(repo, pullArgs()).ok());
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("one\ntwo\nthree\nfrom the clone\n"));
        QCOMPARE(read(repo).behind, 0);

        // A remote's branch checked out as a local one following it.
        QVERIFY(createBranch(clone, "feature").ok());
        QVERIFY(runJob(clone, pushArgs(read(clone))).ok());
        QVERIFY(runJob(repo, fetchArgs("origin")).ok());
        bool remoteFeature = false;
        for (const Branch& b : branches(repo)) remoteFeature = remoteFeature || (b.remote && b.name == "origin/feature");
        QVERIFY(remoteFeature);
        QVERIFY(switchTo(repo, "origin/feature").ok());
        r = read(repo);
        QCOMPARE(r.branch, QStringLiteral("feature"));
        QCOMPARE(r.upstream, QStringLiteral("origin/feature"));
        QVERIFY(switchTo(repo, "main").ok());

        // A job stopped.
        Job slow(repo, {"-c", "alias.wait=!sleep 20", "wait"});
        QSignalSpy finished(&slow, &Job::finished);
        slow.start();
        QVERIFY(slow.isRunning());
        slow.cancel();
        QVERIFY(finished.wait(10000) || !finished.isEmpty());
        QVERIFY(!finished.first().first().value<Result>().ok());

        QVERIFY(removeRemote(repo, "origin").ok());
        QVERIFY(remotes(repo).isEmpty());
    }

    // What only looks - the state, a diff, the history, a commit, blame,
    // the File Browser's colours - runs nothing the repository's own
    // configuration names (a file system monitor, a filter, a text
    // conversion): a downloaded project's programs. And git started from a
    // hook (GIT_DIR, GIT_INDEX_FILE set) still works on each path's own.
    void readingRunsNoneOfTheRepositorysPrograms()
    {
#ifdef Q_OS_WIN
        QSKIP("the programs here are shell scripts");
#endif
        const QString repo = makeRepo("evil");
        QVERIFY(!repo.isEmpty());
        const QString marks = canonical(dir.path()) + "/evil-marks";
        QVERIFY(QDir().mkpath(marks));
        const auto program = [&](const QString& name) {
            const QString path = canonical(dir.path()) + "/evil-programs/" + name + ".sh";
            write(path, "#!/bin/sh\necho ran >> '" + QFile::encodeName(marks) + "/" + name.toUtf8() + "'\ncat\n");
            QFile::setPermissions(path, QFile::permissions(path) | QFileDevice::ExeOwner);
            return path;
        };
        QVERIFY(!gitIn(repo, {"config", "core.fsmonitor", program("fsmonitor")}).isNull());
        QVERIFY(!gitIn(repo, {"config", "filter.evil.clean", program("clean")}).isNull());
        QVERIFY(!gitIn(repo, {"config", "diff.evil.textconv", program("textconv")}).isNull());
        QVERIFY(write(repo + "/.gitattributes", "*.txt filter=evil diff=evil\n"));
        QVERIFY(write(repo + "/a.txt", "one\nchanged\nthree\n"));
        QDir(marks).removeRecursively();
        QVERIFY(QDir().mkpath(marks));

        qputenv("GIT_DIR", QFile::encodeName(canonical(dir.path()) + "/nowhere.git"));
        qputenv("GIT_INDEX_FILE", QFile::encodeName(canonical(dir.path()) + "/nowhere.index"));
        const auto none = [&](const char* after) {
            const QStringList ran = QDir(marks).entryList(QDir::Files);
            if (!ran.isEmpty()) qWarning() << after << "ran" << ran;
            return ran.isEmpty();
        };
        const Repository r = read(repo);
        QVERIFY(r.valid);
        QVERIFY(entry(r, "a.txt") != nullptr);
        QVERIFY(none("read"));
        QVERIFY(diff(repo).contains("+changed"));
        QVERIFY(diff(repo, repo + "/a.txt", DiffOf::Unstaged).contains("+changed"));
        QVERIFY(none("diff"));
        QVERIFY(!log(repo).isEmpty());
        QVERIFY(show(repo, "HEAD").contains("first"));
        QVERIFY(none("log, show"));
        QVERIFY(blame(repo, repo + "/a.txt").size() == 3);
        QVERIFY(none("blame"));
        QVERIFY(Tracker::instance()->readNow(repo) != nullptr);
        QJsonObject state = json(call("git_status", {{"path", repo}}));
        QCOMPARE(pathsIn(state.value("not staged").toArray()), QStringList({"a.txt"}));
        QVERIFY(text(call("git_diff", {{"path", repo}})).contains("+changed"));
        QVERIFY(none("the tools"));
        qunsetenv("GIT_DIR");
        qunsetenv("GIT_INDEX_FILE");
        QVERIFY(!QFileInfo::exists(canonical(dir.path()) + "/nowhere.index"));
    }

    // The tracker: read aside (null at first, then changed), read anew
    // when its index changes.
    void theTrackerFollowsTheRepository()
    {
        const QString repo = makeRepo("tracked");
        QVERIFY(!repo.isEmpty());
        Tracker* tracker = Tracker::instance();
        QSignalSpy changed(tracker, &Tracker::changed);
        const Repository* first = tracker->repositoryOf(repo + "/a.txt");
        if (first == nullptr) QTRY_VERIFY_WITH_TIMEOUT(tracker->repositoryOf(repo + "/a.txt") != nullptr, 10000);
        QVERIFY(tracker->entryOf(repo + "/a.txt") == nullptr);   // as committed
        QVERIFY(tracker->repositoryOf(canonical(dir.path()) + "/plain") == nullptr);
        QVERIFY(write(repo + "/a.txt", "changed\n"));
        tracker->refresh(repo);
        QTRY_VERIFY_WITH_TIMEOUT(tracker->entryOf(repo + "/a.txt") != nullptr, 10000);
        QCOMPARE(tracker->entryOf(repo + "/a.txt")->letter(), QStringLiteral("M"));
        // Staged by git itself: the index changes, the tracker follows.
        QVERIFY(!gitIn(repo, {"add", "a.txt"}).isNull());
        QTRY_VERIFY_WITH_TIMEOUT(tracker->entryOf(repo + "/a.txt") != nullptr && tracker->entryOf(repo + "/a.txt")->hasStaged(), 15000);
        QVERIFY(!changed.isEmpty());
        const Repository* now = tracker->readNow(repo);
        QVERIFY(now != nullptr && now->stagedCount() == 1);

        // Read again as it was: no change said (nothing drawn again).
        QTRY_VERIFY_WITH_TIMEOUT(!tracker->isReading(), 10000);
        changed.clear();
        tracker->refresh(repo);
        QTest::qWait(400);
        QTRY_VERIFY_WITH_TIMEOUT(!tracker->isReading(), 10000);
        QVERIFY(changed.isEmpty());
        // fresh(): the last read while it is recent (a menu opening runs no
        // git), else read now.
        QVERIFY(write(repo + "/b.txt", "changed\n"));
        QVERIFY(tracker->fresh(repo, 60000)->entryOf("b.txt") == nullptr);
        QVERIFY(tracker->fresh(repo, 0)->entryOf("b.txt") != nullptr);
        QCOMPARE(changed.count(), 1);
    }

    // The File Browser: each file's colour and letter, the branch beside
    // the repository's folder, the status line; its Git menu by what is
    // chosen; Show Git Status off.
    void theFileBrowserShowsGit()
    {
        const QString repo = makeRepo("browsed");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/a.txt", "one\nTWO\nthree\n"));
        QVERIFY(write(repo + "/new.txt", "new\n"));
        QVERIFY(QDir().mkpath(repo + "/sub"));
        QVERIFY(write(repo + "/sub/inner.txt", "inner\n"));   // untracked whole
        QVERIFY(write(repo + "/kept/k.txt", "k\n"));
        QVERIFY(commit(repo, "kept", false, {repo + "/kept/k.txt"}).ok());
        QVERIFY(write(repo + "/kept/k.txt", "K\n"));          // changes in it
        FileBrowser* fb = app->fileBrowserPanel();
        QVERIFY(fb != nullptr);
        fb->setView(FileBrowser::View::List);
        fb->setGitShown(true);
        // Its folder, from the folder above: the branch beside it.
        fb->setLocation(canonical(dir.path()));
        QTRY_VERIFY_WITH_TIMEOUT(fb->shownNames().contains("browsed"), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(fb->indexOf(repo).data(GitBranchRole).toString(), QStringLiteral("main"), 10000);
        QVERIFY(fb->indexOf(repo).data(Qt::ToolTipRole).toString().contains("A git repository: main"));

        fb->setLocation(repo);
        QTRY_VERIFY_WITH_TIMEOUT(fb->shownNames().contains("new.txt") && fb->shownNames().contains("sub"), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(fb->indexOf(repo + "/a.txt").data(GitLetterRole).toString(), QStringLiteral("M"), 10000);
        QCOMPARE(fb->indexOf(repo + "/new.txt").data(GitLetterRole).toString(), QStringLiteral("U"));
        QVERIFY(fb->indexOf(repo + "/b.txt").data(GitLetterRole).toString().isEmpty());
        QCOMPARE(fb->indexOf(repo + "/sub").data(GitLetterRole).toString(), QStringLiteral("U"));
        QCOMPARE(fb->indexOf(repo + "/kept").data(GitLetterRole).toString(), QStringLiteral("•"));   // changes in it
        QVERIFY(fb->indexOf(repo + "/kept").data(Qt::ToolTipRole).toString().contains("git: changes in it"));
        QVERIFY(fb->indexOf(repo + "/a.txt").data(Qt::ForegroundRole).value<QColor>().isValid());
        QVERIFY(!fb->indexOf(repo + "/b.txt").data(Qt::ForegroundRole).value<QColor>().isValid());
        QVERIFY(fb->indexOf(repo + "/a.txt").data(Qt::ToolTipRole).toString().contains("git: Modified, not staged"));
        QTRY_VERIFY_WITH_TIMEOUT(fb->statusLabel()->text().contains("⎇ main"), 5000);
        QVERIFY2(fb->statusLabel()->text().contains("4 changes"), qPrintable(fb->statusLabel()->text()));

        // The Git menu of a.txt: stage it.
        fb->selectPath(repo + "/a.txt");
        QMenu* menu = fb->contextMenuFor(repo + "/a.txt");
        QMenu* git = nullptr;
        for (QAction* a : menu->actions())
            if (a->menu() != nullptr && a->menu()->objectName() == "fbGitMenu") git = a->menu();
        QVERIFY(git != nullptr);
        QVERIFY(actionNamed(git, "gitStage") != nullptr && actionNamed(git, "gitStage")->isEnabled());
        QVERIFY(!actionNamed(git, "gitUnstage")->isEnabled());
        QVERIFY(actionNamed(git, "gitDiscard")->isEnabled());
        QVERIFY(actionNamed(git, "gitShowBlame")->isEnabled());
        QVERIFY(actionNamed(git, "gitShowHistory")->isEnabled());
        QVERIFY(actionNamed(git, "gitInitHere") == nullptr);
        actionNamed(git, "gitStage")->trigger();   // (filled anew as it opens: its actions too)
        QVERIFY(Tracker::instance()->readNow(repo)->entryOf("a.txt")->hasStaged());
        QTRY_VERIFY_WITH_TIMEOUT(fb->indexOf(repo + "/a.txt").data(Qt::ToolTipRole).toString().contains("Modified, staged"), 10000);
        delete menu;
        // The untracked file's: no history, no blame.
        menu = fb->contextMenuFor(repo + "/new.txt");
        for (QAction* a : menu->actions())
            if (a->menu() != nullptr && a->menu()->objectName() == "fbGitMenu") git = a->menu();
        QVERIFY(!actionNamed(git, "gitShowHistory")->isEnabled());
        QVERIFY(!actionNamed(git, "gitShowBlame")->isEnabled());
        QVERIFY(actionNamed(git, "gitIgnore")->isEnabled());
        delete menu;
        // The folder shown, in no repository: make one, clone one.
        const QString plain = canonical(dir.path()) + "/plain";
        QVERIFY(QDir().mkpath(plain));
        fb->setLocation(plain);
        menu = fb->contextMenuFor(QString());
        for (QAction* a : menu->actions())
            if (a->menu() != nullptr && a->menu()->objectName() == "fbGitMenu") git = a->menu();
        QVERIFY(actionNamed(git, "gitInitHere") != nullptr);
        QVERIFY(actionNamed(git, "gitCloneHere") != nullptr);
        QVERIFY(actionNamed(git, "gitCommit") == nullptr);
        delete menu;

        // Off: no colours, no letters, no branch.
        fb->setLocation(repo);
        QTRY_VERIFY_WITH_TIMEOUT(fb->shownNames().contains("new.txt"), 10000);
        fb->setGitShown(false);
        QVERIFY(fb->indexOf(repo + "/new.txt").data(GitLetterRole).toString().isEmpty());
        QVERIFY(!fb->indexOf(repo + "/new.txt").data(Qt::ForegroundRole).value<QColor>().isValid());
        QTRY_VERIFY_WITH_TIMEOUT(!fb->statusLabel()->text().contains("⎇"), 5000);
        fb->setGitShown(true);
    }

    // The Git menu, left of Help: what it can do with the document in
    // front and its repository; outside one, Create Repository alone.
    void theGitMenu()
    {
        QMenu* git = app->gitMenuWidget();
        QVERIFY(git != nullptr);
        const QList<QAction*> bar = app->menuBar()->actions();
        const qsizetype at = bar.indexOf(git->menuAction());
        QVERIFY(at >= 0);
        QAction* help = nullptr;
        for (qsizetype i = at + 1; i < bar.size() && help == nullptr; ++i)
            if (!bar.at(i)->isSeparator()) help = bar.at(i);
        QVERIFY(help != nullptr);
        QCOMPARE(help->text().remove('&'), QStringLiteral("Help"));

        const QString repo = makeRepo("menu");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/a.txt", "one\nTWO\nthree\n"));
        QVERIFY(app->gotoPage(repo + "/a.txt"));
        QCOMPARE(QFileInfo(app->gitFile()).canonicalFilePath(), repo + "/a.txt");
        QCOMPARE(canonical(app->gitRoot()), repo);
        emit git->aboutToShow();
        const auto on = [git](const char* name) {
            QAction* a = git->findChild<QAction*>(QLatin1String(name));
            return a != nullptr && a->isEnabled();
        };
        for (const char* name : {"gitCommit", "gitShowAllChanges", "gitFileChanges", "gitStageFile", "gitDiscardFile", "gitFileHistory",
                                 "gitBlame", "gitStageAll", "gitDiscardAll", "gitHistory", "gitFetch", "gitPull", "gitPush",
                                 "gitNewBranch", "gitNewWorktree", "gitStash", "gitNewTag", "gitIgnoreFile", "gitRemotes", "gitRefresh"})
            QVERIFY2(on(name), name);
        for (const char* name : {"gitUnstageFile", "gitUnstageAll", "gitAbort", "gitInit"}) QVERIFY2(!on(name), name);
        QVERIFY(submenuNamed(git, "gitSwitchMenu") != nullptr && submenuNamed(git, "gitSwitchMenu")->menuAction()->isEnabled());

        // Stage This File, from the menu.
        git->findChild<QAction*>("gitStageFile")->trigger();
        QVERIFY(Tracker::instance()->readNow(repo)->entryOf("a.txt")->hasStaged());
        emit git->aboutToShow();
        QVERIFY(on("gitUnstageFile") && on("gitUnstageAll") && !on("gitStageFile"));

        // New Branch..., its name asked.
        answerInput("from-the-menu");
        git->findChild<QAction*>("gitNewBranch")->trigger();
        QCOMPARE(read(repo).branch, QStringLiteral("from-the-menu"));
        QMenu* branches = submenuNamed(git, "gitSwitchMenu");
        emit branches->aboutToShow();
        QStringList names;
        for (QAction* a : branches->actions()) names << a->data().toString();
        QVERIFY2(names.contains("main") && names.contains("from-the-menu"), qPrintable(names.join(',')));
        for (QAction* a : branches->actions())
            if (a->data().toString() == "main") a->trigger();
        QCOMPARE(read(repo).branch, QStringLiteral("main"));

        // Discard This File: asked first - Cancel keeps it.
        answerBox("gitDiscardQuestion", "Cancel");
        git->findChild<QAction*>("gitDiscardFile")->trigger();
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("one\nTWO\nthree\n"));
        answerBox("gitDiscardQuestion", "Discard");
        git->findChild<QAction*>("gitDiscardFile")->trigger();
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("one\ntwo\nthree\n"));
        // (The document open of it is loaded again.)
        QTRY_VERIFY_WITH_TIMEOUT(read(repo).changedCount() == 0, 5000);

        // Outside a repository: Create Repository, and nothing else.
        for (QucsDoc* doc : app->allDocuments()) doc->setDocChanged(false);
        app->closeAllFiles();
        const QString plain = canonical(dir.path()) + "/menu-plain";
        QVERIFY(QDir().mkpath(plain));
        app->fileBrowserPanel()->setLocation(plain);
        emit git->aboutToShow();
        QVERIFY(on("gitInit") && on("gitClone") && on("gitRefresh"));
        for (const char* name : {"gitCommit", "gitHistory", "gitFetch", "gitPush", "gitStageAll", "gitFileChanges"}) QVERIFY2(!on(name), name);
        QVERIFY(!submenuNamed(git, "gitSwitchMenu")->menuAction()->isEnabled());
        answerBox("", "Yes");   // (asked)
        git->findChild<QAction*>("gitInit")->trigger();
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(plain + "/.git"), 5000);
        emit git->aboutToShow();
        QVERIFY(!on("gitInit") && on("gitCommit"));
    }

    // The status bar's chip: the branch and the document's letter; a
    // conflict in red; its menu - the file's state, what to do with it.
    void theStatusChip()
    {
        const QString repo = makeRepo("chip");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/a.txt", "one\nTWO\nthree\n"));
        auto* chip = app->findChild<QToolButton*>("statusGit");
        QVERIFY(chip != nullptr);
        QVERIFY(app->gotoPage(repo + "/a.txt"));
        Tracker::instance()->refresh(repo);
        QTRY_VERIFY_WITH_TIMEOUT(chip->toolTip().contains(QDir::toNativeSeparators("/chip\n"))
                                     && chip->text().contains("⎇ main") && chip->text().contains("M"),
                                 10000);
        QVERIFY2(chip->toolTip().contains("Branch: main"), qPrintable(chip->toolTip()));
        QVERIFY2(chip->toolTip().contains("This file: Modified, not staged"), qPrintable(chip->toolTip()));
        QVERIFY2(chip->toolTip().contains("Changes not committed: 1 (0 staged)"), qPrintable(chip->toolTip()));
        QCOMPARE(chip->property("tone").toString(), QString());

        chip->click();
        QMenu* menu = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((menu = app->findChild<QMenu*>("statusGitMenu")) != nullptr, 5000);
        QStringList texts;
        for (QAction* a : menu->actions()) texts << a->text();
        QVERIFY2(texts.join('|').contains("chip — main") && texts.join('|').contains("a.txt: Modified, not staged"), qPrintable(texts.join('|')));
        QVERIFY(actionNamed(menu, "gitStage")->isEnabled());
        QVERIFY(!actionNamed(menu, "gitUnstage")->isEnabled());
        QVERIFY(actionNamed(menu, "gitShowChanges")->isEnabled());
        QVERIFY(actionNamed(menu, "gitAbort") == nullptr);
        menu->close();

        // A merge in conflict: the chip says so, in red; its menu gives it up.
        QVERIFY(commit(repo, "TWO", false, {repo + "/a.txt"}).ok());
        QVERIFY(createBranch(repo, "other", "HEAD~1").ok());
        QVERIFY(write(repo + "/a.txt", "one\nother\nthree\n"));
        QVERIFY(commit(repo, "other", false, {repo + "/a.txt"}).ok());
        QVERIFY(switchTo(repo, "main").ok());
        QVERIFY(!merge(repo, "other").ok());
        app->reloadChangedFiles({repo + "/a.txt"});
        Tracker::instance()->refresh(repo);
        QTRY_VERIFY_WITH_TIMEOUT(chip->text().contains("merge under way"), 10000);
        QVERIFY(chip->text().contains("!"));
        QCOMPARE(chip->property("tone").toString(), QStringLiteral("error"));
        chip->click();
        QTRY_VERIFY_WITH_TIMEOUT((menu = app->findChild<QMenu*>("statusGitMenu")) != nullptr && menu->isVisible(), 5000);
        QAction* abortIt = actionNamed(menu, "gitAbort");
        QVERIFY(abortIt != nullptr);
        menu->close();
        answerBox("", "Yes");   // (QMessageBox::question: no name)
        abortIt->trigger();
        QTRY_VERIFY_WITH_TIMEOUT(read(repo).operation.isEmpty(), 5000);
        Tracker::instance()->refresh(repo);
        QTRY_VERIFY_WITH_TIMEOUT(!chip->text().contains("under way"), 10000);

        // A document in no repository: no chip.
        for (QucsDoc* doc : app->allDocuments()) doc->setDocChanged(false);
        app->closeAllFiles();
        QVERIFY(write(canonical(dir.path()) + "/plain/loose.txt", "loose\n"));
        QVERIFY(app->gotoPage(canonical(dir.path()) + "/plain/loose.txt"));
        QTRY_VERIFY_WITH_TIMEOUT(!chip->isVisible(), 5000);
        app->closeAllFiles();
    }

    // The commit window: the lists, a file's changes, staged and
    // unstaged by its buttons; committed; nothing staged - asked to stage
    // everything.
    void theCommitWindow()
    {
        const QString repo = makeRepo("commit");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/a.txt", "one\nTWO\nthree\n"));
        QVERIFY(write(repo + "/new.txt", "new\n"));
        Commands::instance()->commit(repo);
        CommitDialog* d = nullptr;
        for (const QPointer<QDialog>& w : Commands::instance()->openWindows())
            if (auto* c = qobject_cast<CommitDialog*>(w.data()); c != nullptr && c->root() == repo) d = c;
        QVERIFY(d != nullptr);
        QVERIFY(d->headerLabel()->text().contains("on main"));
        QCOMPARE(d->unstagedList()->count(), 2);
        QCOMPARE(d->stagedList()->count(), 0);
        QVERIFY(!d->commitButton()->isEnabled());   // no message
        d->unstagedList()->setCurrentRow(0);
        QCOMPARE(d->unstagedList()->currentItem()->data(Qt::UserRole).toString(), QStringLiteral("a.txt"));
        emit d->unstagedList()->itemClicked(d->unstagedList()->currentItem());
        QVERIFY(d->diffView()->toPlainText().contains("+TWO"));
        d->stageSelected();
        QCOMPARE(d->stagedList()->count(), 1);
        QCOMPARE(d->unstagedList()->count(), 1);
        d->stagedList()->setCurrentRow(0);
        d->unstageSelected();
        QCOMPARE(d->stagedList()->count(), 0);
        d->stageAll();
        QCOMPARE(d->stagedList()->count(), 2);
        d->unstageAll();
        QCOMPARE(d->stagedList()->count(), 0);
        d->unstagedList()->setCurrentRow(0);
        d->stageSelected();

        QSignalSpy committed(d, &CommitDialog::committed);
        d->messageEdit()->setPlainText("from the window");
        QVERIFY(d->commitButton()->isEnabled());
        d->commitNow(false);
        QVERIFY(committed.wait(30000));
        QCOMPARE(committed.first().at(1).toBool(), false);
        QCOMPARE(log(repo).value(0).subject, QStringLiteral("from the window"));
        QCOMPARE(d->stagedList()->count(), 0);
        QCOMPARE(d->unstagedList()->count(), 1);   // new.txt, left
        QVERIFY(d->messageEdit()->toPlainText().isEmpty());

        // Nothing staged: asked, and everything staged and committed.
        d->messageEdit()->setPlainText("all of it");
        answerBox("gitStageAllQuestion", "Stage All and Commit");
        d->commitNow(false);
        QVERIFY(committed.wait(30000));
        QCOMPARE(log(repo).value(0).subject, QStringLiteral("all of it"));
        QCOMPARE(read(repo).changedCount(), 0);
        // Amend: the last commit's message changed.
        d->amendBox()->setChecked(true);
        d->messageEdit()->setPlainText("all of it, amended");
        QVERIFY(d->commitButton()->isEnabled());
        d->commitNow(false);
        QVERIFY(committed.wait(30000));
        QCOMPARE(log(repo).value(0).subject, QStringLiteral("all of it, amended"));
        QCOMPARE(log(repo).size(), 3);
        d->close();
    }

    // The history window (a commit's menu) and the blame window.
    void theHistoryAndBlameWindows()
    {
        const QString repo = makeRepo("windows");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/a.txt", "one\ntwo\nthree\nfour\n"));
        QVERIFY(commit(repo, "four", false, {repo + "/a.txt"}).ok());
        HistoryView history(repo);
        QCOMPARE(history.model()->rowCount(), 2);
        QCOMPARE(history.model()->row(0).commit.subject, QStringLiteral("four"));
        QVERIFY(history.model()->row(0).commit.refs.contains("HEAD -> main"));   // its refs
        QVERIFY(history.model()->row(0).head);
        history.selectRow(0);
        QTRY_VERIFY_WITH_TIMEOUT(history.details()->toPlainText().contains("+four"), 5000);
        QMenu* menu = history.menuFor(1);
        QVERIFY(menu != nullptr);
        for (const char* name : {"gitCopyHash", "gitCheckOutCommit", "gitBranchHere", "gitTagHere", "gitRevertCommit", "gitCherryPick"})
            QVERIFY2(menu->findChild<QAction*>(QLatin1String(name)) != nullptr, name);
        QVERIFY(submenuNamed(menu, "gitResetMenu") != nullptr);
        menu->findChild<QAction*>("gitCopyHash")->trigger();
        QCOMPARE(QApplication::clipboard()->text(), log(repo).value(1).hash);
        delete menu;
        menu = history.menuFor(0);   // "four" reverted
        menu->findChild<QAction*>("gitRevertCommit")->trigger();
        QCOMPARE(log(repo).value(0).subject.left(6), QStringLiteral("Revert"));
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("one\ntwo\nthree\n"));
        QCOMPARE(history.model()->rowCount(), 3);   // read again
        delete menu;
        QVERIFY(!gitIn(repo, {"reset", "-q", "--hard", "HEAD~1"}).isNull());

        HistoryView fileHistory(repo, repo + "/b.txt");
        QCOMPARE(fileHistory.model()->rowCount(), 1);

        BlameDialog blamed(repo, repo + "/a.txt");
        QCOMPARE(blamed.lines()->topLevelItemCount(), 4);
        QCOMPARE(blamed.lines()->topLevelItem(3)->text(4), QStringLiteral("four"));
        QCOMPARE(blamed.lines()->topLevelItem(0)->text(2), QStringLiteral("Tester"));
    }

    // The History a window of its own by default (the main window's: gone
    // with it), asked again the same one in front, closed gone; Git >
    // Settings... - its own, not the application menu's Preferences on a
    // Mac - chooses a panel docked in the main window instead (theHistoryDocks)
    // and back, kept with the settings; a History open stays as it is.
    void theHistoryIsAWindowOfItsOwn()
    {
        QVERIFY(!Commands::historyDocked());
        const QString repo = makeRepo("own");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/notes.txt", "own\n"));
        QVERIFY(commit(repo, "one", false, {repo + "/notes.txt"}).ok());
        HistoryView* history = Commands::instance()->showHistory(repo);
        QVERIFY(history != nullptr);
        QVERIFY(history->dock() == nullptr);
        QVERIFY(history->isWindow() && history->isVisible());
        QCOMPARE(history->parentWidget(), static_cast<QWidget*>(app));
        QCOMPARE(history->windowTitle(), QStringLiteral("History — own"));
        QVERIFY(history->width() >= 1000);
        QCOMPARE(history->model()->row(0).commit.subject, QStringLiteral("one"));
        // Hidden (minimized away), asked again: shown.
        history->hide();
        QCOMPARE(Commands::instance()->showHistory(repo), history);
        QVERIFY(history->isVisible());
        // The menu's Settings...: its own role, and its choice.
        QAction* settings = app->findChild<QAction*>(QStringLiteral("gitSettings"));
        QVERIFY(settings != nullptr);
        QCOMPARE(settings->menuRole(), QAction::NoRole);
        auto answer = [](const char* choice, bool ok) {
            QTimer::singleShot(0, [choice, ok] {
                QDialog* d = nullptr;
                for (QWidget* w : QApplication::topLevelWidgets())
                    if (w->objectName() == QLatin1String("gitSettingsDialog") && w->isVisible()) d = qobject_cast<QDialog*>(w);
                if (d == nullptr) return;
                if (auto* b = d->findChild<QRadioButton*>(QString::fromLatin1(choice))) b->setChecked(true);
                ok ? d->accept() : d->reject();
            });
        };
        answer("gitHistoryDocked", false);
        settings->trigger();
        QVERIFY(!Commands::historyDocked());   // (cancelled)
        answer("gitHistoryDocked", true);
        settings->trigger();
        QVERIFY(Commands::historyDocked());
        QVERIFY(_settings::Get().item<bool>("GitHistoryDocked"));
        // The one open stays a window; the next docks.
        QCOMPARE(Commands::instance()->showHistory(repo), history);
        QVERIFY(history->dock() == nullptr);
        HistoryView* file = Commands::instance()->showHistory(repo, repo + "/notes.txt");
        QVERIFY(file != nullptr && file->dock() != nullptr);
        file->dock()->close();
        answer("gitHistoryWindow", true);
        settings->trigger();
        QVERIFY(!Commands::historyDocked());
        QPointer<HistoryView> gone = history;
        history->close();
        QTRY_VERIFY(gone.isNull());
    }


    // Git > Settings...: git's own name, email and a new repository's
    // branch, as git has them (no branch set: main, not git's "master");
    // kept in its global settings when changed, and only then; what git
    // would not take, told and asked again as typed; one cleared, taken
    // out of them.
    void theSettingsHoldGitsOwnNameEmailAndBranch()
    {
        const QString global = canonical(dir.path()) + "/settings-global";
        const QByteArray was = "[user]\n\tname = Some One\n\temail = some@example.com\n";
        QVERIFY(write(global, was));
        GlobalSettingsIn own(global);
        QAction* settings = app->findChild<QAction*>(QStringLiteral("gitSettings"));
        QVERIFY(settings != nullptr);
        QStringList seen;
        auto look = [&seen](QDialog* d) {
            seen = {fieldIn(d, "gitUserName"), fieldIn(d, "gitUserEmail"), fieldIn(d, "gitFirstBranch")};
            d->reject();
        };
        onSettings({look});
        settings->trigger();
        QCOMPARE(seen, QStringList({"Some One", "some@example.com", "main"}));
        QCOMPARE(readAll(global), was);   // (cancelled)
        // OK, nothing changed: nothing written.
        onSettings({[](QDialog* d) { d->accept(); }});
        settings->trigger();
        QCOMPARE(readAll(global), was);
        // Changed: kept, and shown so next time.
        onSettings({fillSettings("Another One", "another@example.com", "trunk")});
        settings->trigger();
        QCOMPARE(qucs_s::git::setting("user.name"), QStringLiteral("Another One"));
        QCOMPARE(qucs_s::git::setting("user.email"), QStringLiteral("another@example.com"));
        QCOMPARE(qucs_s::git::setting("init.defaultBranch"), QStringLiteral("trunk"));
        QCOMPARE(firstBranch(), QStringLiteral("trunk"));
        onSettings({look});
        settings->trigger();
        QCOMPARE(seen, QStringList({"Another One", "another@example.com", "trunk"}));
        // Wrong: told; asked again, as typed; nothing kept.
        const QByteArray kept = readAll(global);
        for (const auto& [name, email, branch, told] :
             {std::tuple{"Another One", "another@example.com", "a..b", "cannot be a branch's name"},
              std::tuple{"Another One", "nobody", "trunk", "is no email address"},
              std::tuple{"An <Other>", "another@example.com", "trunk", "A name cannot hold"},
              std::tuple{"Another One", "a<b>@example.com", "trunk", "An email cannot hold"}}) {
            misc::ErrorCapture errors;
            onSettings({fillSettings(name, email, branch), look});
            settings->trigger();
            QVERIFY2(errors.errors().join(' ').contains(QLatin1String(told)), qPrintable(errors.errors().join(' ') + " / " + told));
            QCOMPARE(seen, QStringList({name, email, branch}));
            QCOMPARE(readAll(global), kept);
        }
        // Cleared: taken out.
        onSettings({fillSettings("Another One", "", "trunk")});
        settings->trigger();
        QVERIFY(qucs_s::git::setting("user.email").isEmpty());
        QVERIFY(!readAll(global).contains("email"));
        QCOMPARE(qucs_s::git::setting("user.name"), QStringLiteral("Another One"));
        // Cleared where git has none: nothing written, nothing said.
        {
            QVERIFY(write(global, "[user]\n\tname = Another One\n"));
            misc::ErrorCapture errors;
            onSettings({fillSettings("Another One", "", "")});
            settings->trigger();
            QVERIFY2(errors.errors().isEmpty(), qPrintable(errors.errors().join(' ')));
            QCOMPARE(readAll(global), QByteArray("[user]\n\tname = Another One\n"));
        }
        // What git has already, not checked again: OK keeps the History's
        // choice with a name and an email git took as they are.
        {
            QVERIFY(write(global, "[user]\n\tname = A <B>\n\temail = no <body>\n"));
            misc::ErrorCapture errors;
            int shown = 0;
            auto docked = [&shown](QDialog* d) {
                ++shown;
                d->findChild<QRadioButton*>("gitHistoryDocked")->setChecked(true);
                d->accept();
            };
            auto cancel = [&shown](QDialog* d) {
                ++shown;
                d->reject();
            };
            onSettings({docked, cancel});
            settings->trigger();
            QVERIFY2(errors.errors().isEmpty(), qPrintable(errors.errors().join(' ')));
            QCOMPARE(shown, 1);
            qDeleteAll(answerers()->children());   // (the Cancel for a second showing, unused)
            QVERIFY(Commands::historyDocked());
            Commands::setHistoryDocked(false);
            QCOMPARE(readAll(global), QByteArray("[user]\n\tname = A <B>\n\temail = no <body>\n"));
        }
        // A name not in ASCII kept as typed (composed): a Mac hands a
        // program's arguments over decomposed, and git outside a
        // repository leaves them so - the same person two names to git log.
        {
            QVERIFY(write(global, ""));
            const QString name = QString::fromUtf8("Zo\xc3\xab \xe5\x90\x8d\xe5\x89\x8d");
            onSettings({fillSettings(name, "zoe@example.com", "main")});
            settings->trigger();
            QVERIFY2(readAll(global).contains("Zo\xc3\xab"), readAll(global).toHex(' ').constData());
            QCOMPARE(qucs_s::git::setting("user.name"), name);
            // Pasted decomposed (as a Mac's Finder hands a file's name over):
            // kept, and not told as passed by - the same name.
            QVERIFY(write(global, ""));
            misc::ErrorCapture errors;
            const QString decomposed = name.normalized(QString::NormalizationForm_D);
            QVERIFY(decomposed != name);
            onSettings({fillSettings(decomposed, "zoe@example.com", "main")});
            settings->trigger();
            QVERIFY2(errors.errors().isEmpty(), qPrintable(errors.errors().join(' ')));
            QCOMPARE(qucs_s::git::setting("user.name").normalized(QString::NormalizationForm_C), name);
        }
        // Kept, but another of git's settings goes first (a file the global
        // one includes after it): told what git goes by.
        {
            QVERIFY(write(canonical(dir.path()) + "/settings-included", "[user]\n\temail = included@example.com\n"));
            QVERIFY(write(global, "[user]\n\temail = some@example.com\n[include]\n\tpath = " + QFile::encodeName(canonical(dir.path()))
                                      + "/settings-included\n"));
            misc::ErrorCapture errors;
            onSettings({fillSettings("Another One", "changed@example.com", "main")});
            settings->trigger();
            QVERIFY2(errors.errors().join(' ').contains("included@example.com"), qPrintable(errors.errors().join(' ')));
            QVERIFY(readAll(global).contains("changed@example.com"));
        }
    }

    // A new repository starts on main - git's own would be "master" -,
    // else on the branch git's settings name (one git would take); made
    // so by the menu's Create Repository and by Claude's git_init; and by a
    // git too old to name it at once, which then leaves a repository there
    // already as it was.
    void aNewRepositoryStartsOnMainElseTheBranchSet()
    {
        const QString global = canonical(dir.path()) + "/init-global";
        QVERIFY(write(global, "[user]\n\tname = Tester\n\temail = tester@example.com\n"));
        GlobalSettingsIn own(global);
        auto headOf = [](const QString& folder) { return gitIn(folder, {"symbolic-ref", "--short", "HEAD"}); };
        auto fresh = [this](const QString& name) {
            const QString f = canonical(dir.path()) + "/" + name;
            QDir().mkpath(f);
            return canonical(f);
        };
        QCOMPARE(firstBranch(), QStringLiteral("main"));
        const QString plain = fresh("init-plain");
        QVERIFY(init(plain).ok());
        QCOMPARE(headOf(plain), QStringLiteral("main"));
        // The menu's.
        const QString menu = fresh("init-menu");
        answerBox("", "Yes");
        Commands::instance()->createRepository(menu);
        QCOMPARE(headOf(menu), QStringLiteral("main"));
        // Claude's.
        const QString claude = fresh("init-claude");
        QJsonObject r = call("git_init", {{"path", claude}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(headOf(claude), QStringLiteral("main"));
        // git's setting first.
        QVERIFY(write(global, "[init]\n\tdefaultBranch = trunk\n"));
        QCOMPARE(firstBranch(), QStringLiteral("trunk"));
        const QString set = fresh("init-set");
        QVERIFY(init(set).ok());
        QCOMPARE(headOf(set), QStringLiteral("trunk"));
        // One not in ASCII, kept as named (composed).
        QVERIFY(write(global, "[init]\n\tdefaultBranch = br\xc3\xbcnn\n"));
        const QString accented = fresh("init-accented");
        QVERIFY(init(accented).ok());
        QVERIFY2(readAll(accented + "/.git/HEAD").contains("refs/heads/br\xc3\xbcnn"), readAll(accented + "/.git/HEAD").toHex(' ').constData());
        // One git would not take: main.
        QVERIFY(write(global, "[init]\n\tdefaultBranch = a..b\n"));
        QCOMPARE(firstBranch(), QStringLiteral("main"));
        QVERIFY(write(global, ""));
#ifndef Q_OS_WIN
        // A git with no --initial-branch.
        const QString shim = canonical(dir.path()) + "/old-git.sh";
        QVERIFY(write(shim, "#!/bin/sh\nfor a in \"$@\"; do case \"$a\" in --initial-branch*) echo \"error: unknown option "
                            "'$a'\" >&2; exit 129;; esac; done\nexec \"" + QFile::encodeName(program()) + "\" \"$@\"\n"));
        QFile::setPermissions(shim, QFile::permissions(shim) | QFileDevice::ExeOwner);
        const QByteArray gitWas = qgetenv("QUCS_GIT");
        qputenv("QUCS_GIT", QFile::encodeName(shim));
        const QString old = fresh("init-old");
        const Result made = init(old);
        const QString again = fresh("init-old-again");
        QVERIFY(!gitIn(again, {"init", "-q", "-b", "dev"}).isNull());
        const Result reinit = init(again);
        if (gitWas.isNull()) qunsetenv("QUCS_GIT");
        else qputenv("QUCS_GIT", gitWas);
        QVERIFY2(made.ok(), qPrintable(made.error()));
        QCOMPARE(headOf(old), QStringLiteral("main"));
        QVERIFY2(reinit.ok(), qPrintable(reinit.error()));
        QCOMPARE(headOf(again), QStringLiteral("dev"));
        // Its HEAD named not in ASCII: as named (composed).
        QVERIFY(write(global, "[init]\n\tdefaultBranch = br\xc3\xbcnn\n"));
        qputenv("QUCS_GIT", QFile::encodeName(shim));
        const QString oldAccented = fresh("init-old-accented");
        const Result accentedMade = init(oldAccented);
        if (gitWas.isNull()) qunsetenv("QUCS_GIT");
        else qputenv("QUCS_GIT", gitWas);
        QVERIFY2(accentedMade.ok(), qPrintable(accentedMade.error()));
        QVERIFY2(readAll(oldAccented + "/.git/HEAD").contains("refs/heads/br\xc3\xbcnn"),
                 readAll(oldAccented + "/.git/HEAD").toHex(' ').constData());
#endif
    }

    // git with no name and email of its own (it would make some up from
    // the computer's name, or refuse): Claude's commit refused, told where
    // they are set; the Commit window's, and a stash, an annotated tag, a
    // merge, a revert and a cherry-pick, ask for them in Git > Settings...
    // - cancelled, nothing made; answered, kept and made with them. A plain
    // tag needs none.
    void aCommitWithNoNameAndEmailAsksForThem()
    {
        const QString repo = makeRepo("who");
        QVERIFY(!repo.isEmpty());
        QVERIFY(!gitIn(repo, {"branch", "other"}).isNull());
        QVERIFY(write(repo + "/b.txt", "b, again\n"));
        QVERIFY(commit(repo, "b again", false, {repo + "/b.txt"}).ok());
        QVERIFY(!gitIn(repo, {"switch", "-q", "other"}).isNull());
        QVERIFY(write(repo + "/c.txt", "c\n"));
        QVERIFY(commit(repo, "c", false, {repo + "/c.txt"}).ok());
        QVERIFY(!gitIn(repo, {"switch", "-q", "main"}).isNull());
        // (A merge stopped at a conflict, resolved: to be continued.)
        const QString stopped = makeRepo("who-stopped");
        QVERIFY(!stopped.isEmpty());
        QVERIFY(!gitIn(stopped, {"switch", "-q", "-c", "x"}).isNull());
        QVERIFY(write(stopped + "/a.txt", "one\nX\nthree\n"));
        QVERIFY(commit(stopped, "x", false, {stopped + "/a.txt"}).ok());
        QVERIFY(!gitIn(stopped, {"switch", "-q", "main"}).isNull());
        QVERIFY(write(stopped + "/a.txt", "one\nM\nthree\n"));
        QVERIFY(commit(stopped, "m", false, {stopped + "/a.txt"}).ok());
        QVERIFY(gitIn(stopped, {"merge", "x"}).isNull());   // (stopped)
        QVERIFY(write(stopped + "/a.txt", "one\nXM\nthree\n"));
        QVERIFY(!gitIn(stopped, {"add", "a.txt"}).isNull());
        QCOMPARE(read(stopped).operation, QStringLiteral("merge"));
        const QString global = canonical(dir.path()) + "/who-global";
        QVERIFY(write(global, ""));
        GlobalSettingsIn own(global);
        QVERIFY(!qucs_s::git::knowsWho(repo));
        QVERIFY(write(repo + "/a.txt", "one\nTWO\nthree\n"));
        QVERIFY(!gitIn(repo, {"add", "a.txt"}).isNull());
        const QString head = gitIn(repo, {"rev-parse", "HEAD"});
        auto headNow = [repo] { return gitIn(repo, {"rev-parse", "HEAD"}); };

        QJsonObject r = call("git_commit", {{"path", repo}, {"message", "by no one"}});
        QVERIFY(failed(r));
        QVERIFY2(text(r).contains("Git > Settings"), qPrintable(text(r)));
        QCOMPARE(headNow(), head);
        // Claude's others that make one: refused alike.
        auto refused = [this](const QString& tool, const QJsonObject& args) {
            const QJsonObject res = call(tool, args);
            return failed(res) && text(res).contains("Git > Settings") ? QString() : tool + ": " + text(res);
        };
        QString why = refused("git_stash", {{"path", repo}, {"action", "push"}});
        QVERIFY2(why.isEmpty(), qPrintable(why));
        QVERIFY(gitIn(repo, {"stash", "list"}).isEmpty());
        why = refused("git_tag", {{"path", repo}, {"action", "create"}, {"name", "v0"}, {"message", "annotated"}});
        QVERIFY2(why.isEmpty(), qPrintable(why));
        QVERIFY(gitIn(repo, {"tag"}).isEmpty());
        r = call("git_tag", {{"path", repo}, {"action", "create"}, {"name", "light"}});   // (a plain one: no one makes it)
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(!gitIn(repo, {"tag", "-d", "light"}).isNull());

        // Each asks; cancelled. (What git says, were it run: kept.)
        auto errors = std::make_unique<misc::ErrorCapture>();
        int asked = 0;
        why.clear();
        auto cancel = [&asked, &why](QDialog* d) {
            ++asked;
            if (auto* l = d->findChild<QLabel*>("gitSettingsWhy"); l != nullptr && d->layout()->indexOf(l) >= 0) why = l->text();   // (laid out)
            d->reject();
        };
        Commands::instance()->commit(repo);
        CommitDialog* d = nullptr;
        for (const QPointer<QDialog>& w : Commands::instance()->openWindows())
            if (auto* c = qobject_cast<CommitDialog*>(w.data()); c != nullptr && c->root() == repo) d = c;
        QVERIFY(d != nullptr);
        QSignalSpy committed(d, &CommitDialog::committed);
        d->messageEdit()->setPlainText("by someone");
        onSettings({cancel});
        d->commitNow(false);
        QCOMPARE(asked, 1);
        QVERIFY2(why.contains("no name and email"), qPrintable(why));
        QVERIFY(Commands::instance()->runningJob() == nullptr);
        QCOMPARE(committed.count(), 0);

        onSettings({cancel});
        answerInput("aside");
        Commands::instance()->stashChanges(repo);
        QCOMPARE(asked, 2);
        QVERIFY(gitIn(repo, {"stash", "list"}).isEmpty());

        onSettings({cancel});
        answerInput("v1");
        answerInput("the first");   // (annotated)
        Commands::instance()->newTag(repo);
        QCOMPARE(asked, 3);
        QVERIFY(gitIn(repo, {"tag"}).isEmpty());

        // (A merge, a revert, a cherry-pick: on a clean tree.)
        QVERIFY(!gitIn(repo, {"-c", "user.name=T", "-c", "user.email=t@example.com", "stash", "-q"}).isNull());
        onSettings({cancel});
        answerInput("other");
        Commands::instance()->mergeInto(repo);
        QCOMPARE(asked, 4);
        QVERIFY(Commands::instance()->runningJob() == nullptr);
        QCOMPARE(headNow(), head);

        HistoryView history(repo);
        QTRY_VERIFY_WITH_TIMEOUT(history.model()->rowCount() >= 3, 10000);
        int last = -1;   // (HEAD's: below the uncommitted changes' row, if any)
        for (int i = 0; i < history.model()->rowCount() && last < 0; ++i)
            if (history.model()->row(i).commit.subject == QLatin1String("b again")) last = i;
        QVERIFY(last >= 0);
        for (const char* action : {"gitRevertCommit", "gitCherryPick"}) {
            const int row = QString::fromLatin1(action) == QLatin1String("gitRevertCommit") ? last : last + 1;
            QMenu* menu = history.menuFor(row);
            QVERIFY(menu != nullptr);
            onSettings({cancel});
            QAction* act = menu->findChild<QAction*>(QLatin1String(action));
            QVERIFY2(act != nullptr, action);
            act->trigger();
            delete menu;
            QCOMPARE(headNow(), head);
        }
        QCOMPARE(asked, 6);

        onSettings({cancel});
        Commands::instance()->continueOperation(stopped);
        QCOMPARE(asked, 7);
        QCOMPARE(read(stopped).operation, QStringLiteral("merge"));

        const QString otherTip = gitIn(repo, {"rev-parse", "other"});
        for (const auto& [tool, args] : {std::pair{QStringLiteral("git_commit_action"), QJsonObject{{"path", repo}, {"action", "revert"}, {"commit", head}}},
                                         std::pair{QStringLiteral("git_commit_action"), QJsonObject{{"path", repo}, {"action", "cherry_pick"}, {"commit", otherTip}}},
                                         std::pair{QStringLiteral("git_branch"), QJsonObject{{"path", repo}, {"action", "merge"}, {"name", "other"}}},
                                         std::pair{QStringLiteral("git_continue"), QJsonObject{{"path", stopped}}}}) {
            why = refused(tool, args);
            QVERIFY2(why.isEmpty(), qPrintable(why));
        }
        QCOMPARE(headNow(), head);
        QCOMPARE(read(stopped).operation, QStringLiteral("merge"));

        QVERIFY2(errors->errors().isEmpty(), qPrintable(errors->errors().join(' ')));
        errors.reset();
        // Switching, a change in the way: stashed first - asked. (Its question
        // answered here: not by the capture, which would cancel it.)
        QVERIFY(write(repo + "/b.txt", "b, changed\n"));
        why = refused("git_branch", {{"path", repo}, {"action", "switch"}, {"name", "other"}, {"stash", true}});
        QVERIFY2(why.isEmpty(), qPrintable(why));
        QCOMPARE(read(repo).branch, QStringLiteral("main"));
        QVERIFY(!gitIn(repo, {"stash", "list"}).contains('\n'));
        answerBox("gitStashFirstQuestion", "Stash and Switch");
        onSettings({cancel});
        Commands::instance()->switchBranch(repo, "other");
        QCOMPARE(asked, 8);
        QCOMPARE(read(repo).branch, QStringLiteral("main"));
        QCOMPARE(readAll(repo + "/b.txt"), QByteArray("b, changed\n"));
        QVERIFY(!gitIn(repo, {"stash", "list"}).contains('\n'));   // (the test's own alone)
        QVERIFY(!gitIn(repo, {"checkout", "--", "b.txt"}).isNull());

        // A plain tag: not asked.
        answerInput("plain");
        answerInput("");
        Commands::instance()->newTag(repo);
        QCOMPARE(gitIn(repo, {"tag"}), QStringLiteral("plain"));
        QCOMPARE(asked, 8);

        // git's settings that cannot be written: told once.
        {
            GlobalSettingsIn nowhere(canonical(dir.path()) + "/no-such-folder/gitconfig");
            misc::ErrorCapture once;
            onSettings({fillSettings("New One", "new@example.com", "main")});
            d->commitNow(false);
            QCOMPARE(once.errors().size(), 1);
            QVERIFY2(once.errors().first().contains("could not keep"), qPrintable(once.errors().first()));
            QVERIFY(Commands::instance()->runningJob() == nullptr);
            QCOMPARE(committed.count(), 0);
        }
        // OK with none typed: told, and nothing made.
        {
            misc::ErrorCapture still;
            onSettings({[](QDialog* s) { s->accept(); }});
            d->commitNow(false);
            QVERIFY2(still.errors().join(' ').contains("still has no name and email"), qPrintable(still.errors().join(' ')));
            QVERIFY(Commands::instance()->runningJob() == nullptr);
            QCOMPARE(committed.count(), 0);
        }
        // Answered: kept, and the commit made with them.
        QVERIFY(!gitIn(repo, {"stash", "pop", "-q", "--index"}).isNull());
        onSettings({fillSettings("New One", "new@example.com", "main")});
        d->commitNow(false);
        QVERIFY(committed.wait(30000));
        QCOMPARE(gitIn(repo, {"log", "-1", "--format=%an <%ae>"}), QStringLiteral("New One <new@example.com>"));
        QCOMPARE(qucs_s::git::setting("user.email"), QStringLiteral("new@example.com"));
        QVERIFY(qucs_s::git::knowsWho(repo));
        d->close();
    }


    // Discard All - Claude's and the window's - and an untracked folder
    // discarded by its name leave a repository of its own inside alone (a
    // library cloned in, a project made one): said, not trashed, its
    // history and work with it. git clean -d skips one alike.
    void discardLeavesANestedRepositoryAlone()
    {
        const QString outer = makeRepo("nested-outer");
        QVERIFY(!outer.isEmpty());
        const QString inner = outer + "/inner";
        QVERIFY(QDir().mkpath(inner));
        QVERIFY(!gitIn(inner, {"init", "-q"}).isNull());
        QVERIFY(write(inner + "/work.txt", "work\n"));
        QVERIFY(QDir().mkpath(outer + "/vendor/lib"));
        QVERIFY(!gitIn(outer + "/vendor/lib", {"init", "-q"}).isNull());
        QVERIFY(write(outer + "/vendor/lib/l.txt", "l\n"));
        QVERIFY(write(outer + "/vendor/readme.txt", "r\n"));
        // (A linked worktree's .git is a file: one of its own all the same.)
        QVERIFY(!gitIn(inner, {"commit", "-q", "--allow-empty", "-m", "inner"}).isNull());
        QVERIFY(!gitIn(inner, {"worktree", "add", "-q", "-b", "w", outer + "/linked"}).isNull());
        QVERIFY(write(outer + "/loose.txt", "loose\n"));
        QVERIFY(write(outer + "/a.txt", "changed\n"));
        QJsonObject r = call("git_discard", {{"path", outer}, {"all", true}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(QFileInfo::exists(inner + "/work.txt"));
        QVERIFY(QFileInfo::exists(outer + "/vendor/lib/l.txt"));
        // (Left whole: what is beside the repository in it too - git clean
        // -d would take that, and skip the repository alone.)
        QVERIFY(QFileInfo::exists(outer + "/vendor/readme.txt"));
        QVERIFY(QFileInfo::exists(outer + "/linked/.git"));
        QVERIFY(!QFileInfo::exists(outer + "/loose.txt"));
        QCOMPARE(readAll(outer + "/a.txt"), QByteArray("one\ntwo\nthree\n"));
        QStringList left;
        for (const QJsonValue& v : json(r).value("not discarded").toArray()) left << v.toObject().value("path").toString();
        left.sort();
        QCOMPARE(left, QStringList({"inner/", "linked/", "vendor/"}));
        QVERIFY2(text(r).contains("repository of its own"), qPrintable(text(r)));
        // By its name: the same.
        r = call("git_discard", {{"paths", QJsonArray{outer + "/vendor"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(QFileInfo::exists(outer + "/vendor/lib/l.txt"));
        // The window's Discard All: asked, then the same, and said.
        QVERIFY(write(outer + "/loose.txt", "loose\n"));
        QSignalSpy said(Commands::instance(), &Commands::message);
        answerBox("gitDiscardQuestion", "Discard");
        Commands::instance()->discard(outer, {});
        QVERIFY(!QFileInfo::exists(outer + "/loose.txt"));
        QVERIFY(QFileInfo::exists(inner + "/work.txt"));
        QStringList messages;
        for (const QList<QVariant>& m : said) messages << m.value(0).toString();
        QVERIFY2(messages.join(' ').contains("inner/"), qPrintable(messages.join(" | ")));
    }

    // A file added with git add -N (intent to add: in the index, empty) is a
    // new file to Discard: out of the index, to the trash - not restored
    // from a HEAD that has none ("did not match any file").
    void discardTakesAnIntentToAddFile()
    {
        const QString repo = makeRepo("intent");
        QVERIFY(!repo.isEmpty());
        for (const char* name : {"new.txt", "other.txt"}) {
            QVERIFY(write(repo + "/" + name, "new\n"));
            QVERIFY(!gitIn(repo, {"add", "-N", name}).isNull());
        }
        const QJsonObject r = call("git_discard", {{"paths", QJsonArray{repo + "/new.txt"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(!QFileInfo::exists(repo + "/new.txt"));
        QVERIFY(QFileInfo::exists(trash + "/new.txt"));
        // The window's.
        answerBox("gitDiscardQuestion", "Discard");
        Commands::instance()->discard(repo, {repo + "/other.txt"});
        QVERIFY(!QFileInfo::exists(repo + "/other.txt"));
        QVERIFY(gitIn(repo, {"status", "--porcelain"}).isEmpty());
    }

    // A case-only rename on a disk that takes either spelling, unstaged
    // (the old name deleted, the new one untracked: one file), its new
    // spelling discarded: the file back as committed, not trashed with its
    // deletion left staged.
    void discardOfACaseOnlyRenameBringsTheFileBack()
    {
        const QString repo = makeRepo("case-rename");
        QVERIFY(!repo.isEmpty());
        if (!QFileInfo::exists(repo + "/A.TXT")) QSKIP("this disk tells a name's cases apart");
        QVERIFY(!gitIn(repo, {"mv", "a.txt", "A.txt"}).isNull());
        QVERIFY(!failed(call("git_unstage", {{"paths", QJsonArray{repo + "/A.txt"}}})));
        QVERIFY(gitIn(repo, {"status", "--porcelain"}).contains("D  a.txt"));
        const QJsonObject r = call("git_discard", {{"paths", QJsonArray{repo + "/A.txt"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(gitIn(repo, {"status", "--porcelain"}), QString());
        QVERIFY(QDir(repo).entryList(QDir::Files).contains("a.txt"));
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("one\ntwo\nthree\n"));
        // Every change discarded, the renamed file edited: the same, the
        // edit in the trash (the new spelling trashed before the old one is
        // brought back over it).
        QVERIFY(!gitIn(repo, {"mv", "a.txt", "A.txt"}).isNull());
        QVERIFY(!failed(call("git_unstage", {{"paths", QJsonArray{repo + "/A.txt"}}})));
        QVERIFY(write(repo + "/A.txt", "edited\n"));
        const QJsonObject all = call("git_discard", {{"path", repo}, {"all", true}});
        QVERIFY2(!failed(all), qPrintable(text(all)));
        QCOMPARE(gitIn(repo, {"status", "--porcelain"}), QString());
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("one\ntwo\nthree\n"));
        const QJsonArray where = json(all).value("to the trash").toArray();
        QCOMPARE(where.size(), 1);
        QCOMPARE(readAll(where.first().toString()), QByteArray("edited\n"));
        // A folder's case-only rename: the same (its files' last names alike,
        // the folder's spelling what differs).
        QVERIFY(QDir().mkpath(repo + "/Dir"));
        QVERIFY(write(repo + "/Dir/c.txt", "see\n"));
        QVERIFY(commit(repo, "a folder", false, {repo + "/Dir/c.txt"}).ok());
        QVERIFY(!gitIn(repo, {"mv", "Dir", "tmp-name"}).isNull());
        QVERIFY(!gitIn(repo, {"mv", "tmp-name", "dir"}).isNull());
        QVERIFY(!gitIn(repo, {"reset", "-q", "HEAD", "--", "dir/c.txt"}).isNull());
        QVERIFY(gitIn(repo, {"status", "--porcelain"}).contains("D  Dir/c.txt"));
        const QJsonObject folder = call("git_discard", {{"paths", QJsonArray{repo + "/dir/c.txt"}}});
        QVERIFY2(!failed(folder), qPrintable(text(folder)));
        QCOMPARE(gitIn(repo, {"status", "--porcelain"}), QString());
        QCOMPARE(readAll(repo + "/Dir/c.txt"), QByteArray("see\n"));
    }


    // On a disk that tells a name's cases apart, a file and its case twin
    // are two files: discarding the untracked one leaves the other as it is
    // (taken out of the index and kept, edited), not checked out over it.
    void discardOfACaseTwinLeavesTheOtherFile()
    {
        const QString repo = makeRepo("case-twin");
        QVERIFY(!repo.isEmpty());
        if (QFileInfo::exists(repo + "/A.TXT")) QSKIP("this disk takes either case for one name");
        QVERIFY(!gitIn(repo, {"rm", "-q", "--cached", "a.txt"}).isNull());
        QVERIFY(write(repo + "/a.txt", "kept and edited\n"));
        QVERIFY(write(repo + "/A.txt", "another file\n"));
        const QJsonObject r = call("git_discard", {{"paths", QJsonArray{repo + "/A.txt"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(!QFileInfo::exists(repo + "/A.txt") || QDir(repo).entryList(QDir::Files).contains("a.txt"));
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("kept and edited\n"));
        QVERIFY2(gitIn(repo, {"status", "--porcelain"}).contains("D  a.txt"), qPrintable(gitIn(repo, {"status", "--porcelain"})));
        QVERIFY(!QDir(repo).entryList(QDir::Files).contains("A.txt"));
        // Two folders whose names differ in case alone, a file of each: the
        // same.
        QVERIFY(QDir().mkpath(repo + "/Dir"));
        QVERIFY(write(repo + "/Dir/c.txt", "see\n"));
        QVERIFY(commit(repo, "a folder", false, {repo + "/Dir/c.txt"}).ok());
        QVERIFY(!gitIn(repo, {"rm", "-q", "--cached", "Dir/c.txt"}).isNull());
        QVERIFY(write(repo + "/Dir/c.txt", "kept and edited\n"));
        QVERIFY(QDir().mkpath(repo + "/dir"));
        QVERIFY(write(repo + "/dir/c.txt", "another file\n"));
        const QJsonObject folder = call("git_discard", {{"paths", QJsonArray{repo + "/dir/c.txt"}}});
        QVERIFY2(!failed(folder), qPrintable(text(folder)));
        QCOMPARE(readAll(repo + "/Dir/c.txt"), QByteArray("kept and edited\n"));
        QVERIFY(!QFileInfo::exists(repo + "/dir/c.txt"));
    }

    // Amending a commit the upstream has: Claude's refused, the window's
    // asked - it would be rewritten, and the next push refused. One not
    // pushed yet: as before.
    void amendingAPushedCommitIsAskedFirst()
    {
        const QString repo = makeRepo("amend-pushed");
        QVERIFY(!repo.isEmpty());
        const QString bare = canonical(dir.path()) + "/amend-pushed.git";
        QVERIFY(QDir().mkpath(bare));
        QVERIFY(!gitIn(bare, {"init", "-q", "--bare"}).isNull());
        QVERIFY(!gitIn(repo, {"remote", "add", "origin", bare}).isNull());
        QVERIFY(!gitIn(repo, {"push", "-q", "-u", "origin", "main"}).isNull());
        const QString head = gitIn(repo, {"rev-parse", "HEAD"});
        QJsonObject r = call("git_commit", {{"path", repo}, {"message", "first, amended"}, {"amend", true}});
        QVERIFY(failed(r));
        QVERIFY2(text(r).contains("origin/main"), qPrintable(text(r)));
        QCOMPARE(gitIn(repo, {"rev-parse", "HEAD"}), head);
        // The window's: asked; cancelled, then amended all the same.
        Commands::instance()->commit(repo);
        CommitDialog* d = nullptr;
        for (const QPointer<QDialog>& w : Commands::instance()->openWindows())
            if (auto* c = qobject_cast<CommitDialog*>(w.data()); c != nullptr && c->root() == repo) d = c;
        QVERIFY(d != nullptr);
        QSignalSpy committed(d, &CommitDialog::committed);
        d->amendBox()->setChecked(true);
        d->messageEdit()->setPlainText("first, amended");
        answerBox("gitAmendPushedQuestion", "Cancel");
        d->commitNow(false);
        QVERIFY(Commands::instance()->runningJob() == nullptr);
        QCOMPARE(gitIn(repo, {"rev-parse", "HEAD"}), head);
        answerBox("gitAmendPushedQuestion", "Amend Anyway");
        d->commitNow(false);
        QVERIFY(committed.wait(30000));
        QCOMPARE(log(repo).value(0).subject, QStringLiteral("first, amended"));
        // Not pushed - a commit on top of what the upstream has: not asked.
        QVERIFY(!gitIn(repo, {"push", "-q", "--force", "origin", "main"}).isNull());
        QVERIFY(write(repo + "/b.txt", "bee, again\n"));
        QVERIFY(commit(repo, "local", false, {repo + "/b.txt"}).ok());
        r = call("git_commit", {{"path", repo}, {"message", "local, amended"}, {"amend", true}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(log(repo).value(0).subject, QStringLiteral("local, amended"));
        d->close();
    }

    // A clone or a fetch from git's fd transport ("fd::0") read a
    // descriptor and waited out the whole limit: refused at once.
    void theFdTransportIsRefused()
    {
        QElapsedTimer clock;
        clock.start();
        QJsonObject r = call("git_clone", {{"url", "fd::0"}, {"path", canonical(dir.path()) + "/fd-clone"}, {"timeout", 60}}, 70000);
        QVERIFY(failed(r));
        QVERIFY2(text(r).contains("not allowed"), qPrintable(text(r)));
        const QString repo = makeRepo("fd-fetch");
        QVERIFY(!repo.isEmpty());
        QVERIFY(!gitIn(repo, {"remote", "add", "evil", "fd::0"}).isNull());
        r = call("git_remote", {{"path", repo}, {"action", "fetch"}, {"name", "evil"}}, 70000);
        QVERIFY(failed(r));
        QVERIFY2(text(r).contains("not allowed"), qPrintable(text(r)));
        QVERIFY2(clock.elapsed() < 20000, qPrintable(QString::number(clock.elapsed())));
    }

    // A stash's index below 0 is refused, as one past the end is - not
    // taken as stash 0, which pop and drop would act on.
    void aNegativeStashIndexIsRefused()
    {
        const QString repo = makeRepo("stash-index");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/a.txt", "changed\n"));
        QVERIFY(!failed(call("git_stash", {{"path", repo}, {"action", "push"}})));
        for (const char* action : {"drop", "pop", "apply", "show"}) {
            const QJsonObject r = call("git_stash", {{"path", repo}, {"action", action}, {"index", -1}});
            QVERIFY2(failed(r), action);
        }
        QCOMPARE(gitIn(repo, {"stash", "list"}).count('\n'), 0);
        QVERIFY(!gitIn(repo, {"stash", "list"}).isEmpty());
    }

    // Claude's long lists are cut, the rest counted: git_status's,
    // git_discard's trash and git_branch's - 30,000 untracked files gave
    // 390 KB, their discard 4.4 MB.
    void claudesLongListsAreCut()
    {
        const QString repo = makeRepo("long-lists");
        QVERIFY(!repo.isEmpty());
        for (int i = 0; i < 700; ++i) QVERIFY(write(repo + QStringLiteral("/u%1.txt").arg(i, 4, 10, QLatin1Char('0')), "u\n"));
        QByteArray refs;
        for (int i = 0; i < 700; ++i) refs += "create refs/heads/b" + QByteArray::number(i) + " HEAD\n";
        QProcess p;
        p.setWorkingDirectory(repo);
        p.start(program(), {"update-ref", "--stdin"});
        p.write(refs);
        p.closeWriteChannel();
        QVERIFY(p.waitForFinished(30000) && p.exitCode() == 0);
        QJsonObject r = json(call("git_status", {{"path", repo}}));
        QCOMPARE(r.value("untracked").toArray().size(), 300);
        QCOMPARE(r.value("untracked not listed").toInt(), 400);
        r = json(call("git_branch", {{"path", repo}, {"action", "list"}}));
        QCOMPARE(r.value("local").toArray().size(), 300);
        QCOMPARE(r.value("local not listed").toInt(), 401);
        r = json(call("git_discard", {{"path", repo}, {"all", true}}));
        QCOMPARE(r.value("to the trash").toArray().size(), 300);
        QCOMPARE(r.value("to the trash not listed").toInt(), 400);
        QCOMPARE(QDir(repo).entryList({"u*.txt"}, QDir::Files).size(), 0);
    }

    // The History closed while a commit's menu is up: the menu goes with
    // it, freed once (the menu, the History's child, shown with exec() and
    // freed after it, was freed with the History in exec()'s loop, then
    // again).
    void theHistoryClosedWithItsMenuUpTakesTheMenuWithIt()
    {
        QVERIFY(!Commands::historyDocked());
        const QString repo = makeRepo("menuup");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/notes.txt", "menu\n"));
        QVERIFY(commit(repo, "one", false, {repo + "/notes.txt"}).ok());
        HistoryView* history = Commands::instance()->showHistory(repo);
        QVERIFY(history != nullptr);
        QTRY_VERIFY(history->commits()->model()->rowCount() > 0);
        QTreeView* commits = history->commits();
        const QString wrong = menu_owner_close::closeWithMenuUp(
            history, [commits] { emit commits->customContextMenuRequested(commits->visualRect(commits->model()->index(0, 0)).center()); },
            [history] { history->close(); });
        QVERIFY2(wrong.isEmpty(), qPrintable(wrong));
    }

    // The History a panel (as Git > Settings... can have it): docked in the
    // main window below the documents, a tab beside the panels there; a
    // file's history a tab beside the repository's; asked again, the same
    // one in front; moved to the right, floated as a window of its own and
    // docked again; closed, gone with its view.
    void theHistoryDocks()
    {
        Commands::setHistoryDocked(true);
        const auto back = qScopeGuard([] { Commands::setHistoryDocked(false); });
        const QString repo = makeRepo("docked");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/notes.txt", "docked\n"));
        QVERIFY(commit(repo, "one", false, {repo + "/notes.txt"}).ok());
        HistoryView* history = Commands::instance()->showHistory(repo);
        QVERIFY(history != nullptr);
        QDockWidget* dock = history->dock();
        QVERIFY(dock != nullptr);
        QCOMPARE(dock->parentWidget(), static_cast<QWidget*>(app));
        QCOMPARE(app->dockWidgetArea(dock), Qt::BottomDockWidgetArea);
        QVERIFY(!dock->isFloating() && dock->isVisible());
        for (const auto feature : {QDockWidget::DockWidgetMovable, QDockWidget::DockWidgetFloatable, QDockWidget::DockWidgetClosable})
            QVERIFY(dock->features().testFlag(feature));
        QCOMPARE(dock->windowTitle(), QStringLiteral("History — docked"));
        QCOMPARE(history->model()->row(0).commit.subject, QStringLiteral("one"));
        // (Room for its graph: some 45 % of the window's height.)
        QTRY_VERIFY2(std::abs(dock->height() - app->height() * 45 / 100) < app->height() / 10,
                     qPrintable(QStringLiteral("%1 px of %2").arg(dock->height()).arg(app->height())));
        HistoryView* file = Commands::instance()->showHistory(repo, repo + "/notes.txt");
        QVERIFY(file != nullptr && file != history && file->dock() != nullptr);
        QCOMPARE(file->dock()->windowTitle(), QStringLiteral("History of notes.txt"));
        QVERIFY(app->tabifiedDockWidgets(file->dock()).contains(dock));
        QCOMPARE(Commands::instance()->showHistory(repo), history);
        QCOMPARE(Commands::instance()->histories().size(), 2);
        app->addDockWidget(Qt::RightDockWidgetArea, dock);
        QCOMPARE(app->dockWidgetArea(dock), Qt::RightDockWidgetArea);
        dock->setFloating(true);
        QVERIFY(dock->isFloating() && dock->isWindow());
        history->selectRow(0);
        QTRY_VERIFY_WITH_TIMEOUT(history->details()->toPlainText().contains("+docked"), 5000);
        dock->setFloating(false);
        QVERIFY(!dock->isFloating());
        QPointer<HistoryView> gone = history;
        QPointer<QDockWidget> goneDock = dock;
        dock->close();
        QTRY_VERIFY(gone.isNull() && goneDock.isNull());
        file->dock()->close();
        QTRY_COMPARE(Commands::instance()->histories().count(nullptr), Commands::instance()->histories().size());
    }

    // The graph's lanes: a line straight down, a fork into a lane of its
    // own and back, a merge out to its second parent, the changes not
    // committed dashed to HEAD; rows added a page at a time as at once;
    // the lanes' colours standing out from a light and a dark base.
    void theGraphsLanes()
    {
        GraphLayout g;
        // Straight: one lane.
        QVector<GraphRow> rows{g.next("c3", {"c2"}), g.next("c2", {"c1"}), g.next("c1", {})};
        for (const GraphRow& r : rows) {
            QCOMPARE(r.lane, 0);
            QCOMPARE(r.width, 1);
        }
        QVERIFY(rows.at(0).tip && !rows.at(1).tip);
        QCOMPARE(rows.at(0).colour, rows.at(2).colour);
        QCOMPARE(brokenLine(rows), QString());
        QCOMPARE(g.openLanes(), 0);
        // Two tips on one parent: the second in lane 1, a colour of its
        // own, ending in lane 0 at the parent.
        g.clear();
        rows = {g.next("b", {"a"}), g.next("c", {"a"}), g.next("a", {})};
        QCOMPARE(rows.at(1).lane, 1);
        QVERIFY(rows.at(1).tip);
        QVERIFY(rows.at(1).colour != rows.at(0).colour);
        QCOMPARE(rows.at(2).lane, 0);
        QCOMPARE(rows.at(2).width, 2);
        bool converges = false;
        for (const GraphLine& l : rows.at(2).above) converges = converges || (l.from == 1 && l.to == 0);
        QVERIFY(converges);
        QCOMPARE(brokenLine(rows), QString());
        // A merge: out to its second parent in a lane of its own, back at
        // their parent.
        g.clear();
        rows = {g.next("m", {"p1", "p2"}), g.next("p1", {"q"}), g.next("p2", {"q"}), g.next("q", {})};
        QVERIFY(rows.at(0).merge);
        QCOMPARE(rows.at(0).below.size(), 2);
        QCOMPARE(rows.at(0).below.at(0).to, 0);
        QCOMPARE(rows.at(0).below.at(1).to, 1);
        QCOMPARE(rows.at(2).lane, 1);
        QCOMPARE(rows.at(3).lane, 0);
        QCOMPARE(brokenLine(rows), QString());
        // A merge's second parent another lane waits for: its line ends in
        // that lane, no lane of its own.
        g.clear();
        rows = {g.next("a", {"b"}), g.next("m", {"c", "b"}), g.next("c", {"b"}), g.next("b", {})};
        QCOMPARE(rows.at(1).lane, 1);
        QCOMPARE(rows.at(1).below.size(), 2);
        QCOMPARE(rows.at(1).below.at(1).to, 0);
        QCOMPARE(rows.at(1).width, 2);
        QCOMPARE(brokenLine(rows), QString());
        // The changes not committed: dashed down to HEAD, not after it.
        g.clear();
        rows = {g.next("uncommitted", {"h"}, true), g.next("h", {"g"}), g.next("g", {})};
        QVERIFY(rows.at(0).below.first().dashed);
        QVERIFY(rows.at(1).above.first().dashed);
        QVERIFY(!rows.at(1).below.first().dashed);
        QCOMPARE(rows.at(1).colour, rows.at(0).colour);
        // A page at a time: the same rows.
        const QList<QPair<QString, QStringList>> commits{{"m", {"p1", "p2"}}, {"x", {"p2"}}, {"p1", {"q"}}, {"p2", {"q"}}, {"q", {}}};
        g.clear();
        QVector<GraphRow> once;
        for (const auto& [h, p] : commits) once << g.next(h, p);
        g.clear();
        QVector<GraphRow> paged;
        for (int i = 0; i < 2; ++i) paged << g.next(commits.at(i).first, commits.at(i).second);
        QCOMPARE(g.openLanes(), 3);   // p1; p2 twice (m's second parent, x's first: they meet at p2)
        for (int i = 2; i < commits.size(); ++i) paged << g.next(commits.at(i).first, commits.at(i).second);
        for (int i = 0; i < once.size(); ++i) {
            QCOMPARE(paged.at(i).lane, once.at(i).lane);
            QCOMPARE(paged.at(i).below.size(), once.at(i).below.size());
        }
        QCOMPARE(brokenLine(once), QString());
        // Ten colours, each 3:1 at least on white and on a dark base.
        QPalette light, dark;
        light.setColor(QPalette::Base, Qt::white);
        dark.setColor(QPalette::Base, QColor(30, 30, 30));
        QCOMPARE(laneColourCount(), 10);
        QSet<QRgb> seen;
        for (int i = 0; i < laneColourCount(); ++i) {
            QVERIFY2(qucs_s::ink::contrast(laneColour(i, light), Qt::white) >= 3.0, qPrintable(laneColour(i, light).name()));
            QVERIFY2(qucs_s::ink::contrast(laneColour(i, dark), QColor(30, 30, 30)) >= 3.0, qPrintable(laneColour(i, dark).name()));
            seen.insert(laneColour(i, light).rgb());
        }
        QCOMPARE(seen.size(), 10);
        QCOMPARE(laneColour(10, light), laneColour(0, light));
    }

    // Every branch's commits as a graph: git's order (each after its
    // children), the branches, the remotes' and the tags at each - a
    // branch "feature/x" no remote's -, which commits each scope takes.
    void everyBranchsHistory()
    {
        QHash<QString, QString> h;
        const QString repo = makeGraphRepo("graph", &h);
        QVERIFY(!repo.isEmpty());
        QList<Commit> all = history(repo, {});
        QStringList subjects;
        for (const Commit& c : all) subjects << c.subject;
        QCOMPARE(all.size(), 9);
        for (const char* s : {"first", "second", "f1", "f2", "third", "Merge branch 'feature/x'", "t1", "wip", "tagged"})
            QVERIFY2(subjects.contains(QLatin1String(s)), s);
        // Each after all of its children.
        for (int i = 0; i < all.size(); ++i)
            for (const QString& p : all.at(i).parents)
                for (int j = 0; j <= i; ++j) QVERIFY2(all.at(j).hash != p, qPrintable(all.at(i).subject));
        const auto refsAt = [&](const QString& subject) {
            for (const Commit& c : all)
                if (c.subject == subject) return c.refList;
            return QList<Ref>();
        };
        const auto has = [&](const QString& subject, Ref::Kind kind, const QString& name, bool current = false) {
            for (const Ref& r : refsAt(subject))
                if (r.kind == kind && r.name == name && r.current == current) return true;
            return false;
        };
        QVERIFY(has("Merge branch 'feature/x'", Ref::Branch, "main", true));
        QVERIFY(has("f2", Ref::Branch, "feature/x"));   // (not a remote's "feature")
        QVERIFY(has("second", Ref::Remote, "origin/main"));
        QVERIFY(has("wip", Ref::Remote, "origin/wip"));
        QVERIFY(has("third", Ref::Tag, "v1.0"));
        QVERIFY(has("f1", Ref::Tag, "light"));
        QVERIFY(has("t1", Ref::Branch, "topic"));
        // The short names, as before.
        for (const Commit& c : all)
            if (c.subject.startsWith("Merge")) QVERIFY(c.refs.contains("HEAD -> main"));
        // Which commits.
        HistoryQuery q;
        q.remotes = false;
        QCOMPARE(history(repo, q).size(), 8);   // (no wip)
        q.remotes = true;
        q.tags = false;
        QCOMPARE(history(repo, q).size(), 8);   // (no tagged)
        q = {};
        q.scope = HistoryQuery::Current;
        QCOMPARE(history(repo, q).size(), 6);
        q.firstParent = true;
        QCOMPARE(history(repo, q).size(), 4);   // merge, third, second, first
        q = {};
        q.scope = HistoryQuery::OneRef;
        q.ref = "topic";
        QCOMPARE(history(repo, q).size(), 3);
        q.ref = "--all";
        QVERIFY(history(repo, q).isEmpty());
        q = {};
        q.max = 4;
        q.skip = 4;
        QCOMPARE(history(repo, q).size(), 4);
        QCOMPARE(history(repo, q).value(0).hash, all.at(4).hash);
        // Laid out: no line broken, a few lanes.
        GraphLayout layout;
        QVector<GraphRow> rows;
        int widest = 0;
        for (const Commit& c : all) {
            rows << layout.next(c.hash, c.parents);
            widest = std::max(widest, rows.last().width);
        }
        QCOMPARE(brokenLine(rows), QString());
        QVERIFY2(widest >= 2 && widest <= 5, qPrintable(QString::number(widest)));
        // A merge's files: what it brought in (against its first parent).
        const QList<ChangedFile> merged = changedFiles(repo, h.value("Merge branch 'feature/x'"));
        QCOMPARE(merged.size(), 1);
        QCOMPARE(merged.first().path, QStringLiteral("f.txt"));
        QCOMPARE(merged.first().status, QChar('A'));
        QCOMPARE(merged.first().added, 2);
        // A first commit's: every file added; a rename's former name.
        QCOMPARE(changedFiles(repo, h.value("first")).size(), 2);
        QVERIFY(!gitIn(repo, {"mv", "b.txt", "bee.txt"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "renamed", "--", "b.txt", "bee.txt"}).isNull());
        const QList<ChangedFile> renamed = changedFiles(repo, "HEAD");
        QCOMPARE(renamed.size(), 1);
        QCOMPARE(renamed.first().status, QChar('R'));
        QCOMPARE(renamed.first().from, QStringLiteral("b.txt"));
        QCOMPARE(renamed.first().path, QStringLiteral("bee.txt"));
        QCOMPARE(renamed.first().added, 0);
        QVERIFY(commitDiff(repo, h.value("Merge branch 'feature/x'")).contains("+f2"));
        QVERIFY(!commitDiff(repo, h.value("Merge branch 'feature/x'")).contains("third"));
        QCOMPARE(commitMessage(repo, h.value("third")), QStringLiteral("third"));
        bool ok = false;
        QCOMPARE(fileAt(repo, h.value("f1"), repo + "/f.txt", &ok), QByteArray("f1\n"));
        QVERIFY(ok);
        QVERIFY(fileAt(repo, h.value("first"), "f.txt", &ok).isEmpty());
        QVERIFY(!ok);
        QVERIFY(changedFiles(repo, "--output=x").isEmpty());
    }

    // The History window: the graph of every branch, the changes not
    // committed above HEAD's commit, the commit chosen below - its
    // parents a click away, its files and their changes, a file as it was
    // opened -; which commits, Find, a commit's menu, read again as the
    // repository changes, a page at a time; painted in the lanes' colours.
    void theHistoryGraphWindow()
    {
        QHash<QString, QString> h;
        const QString repo = makeGraphRepo("graphwindow", &h);
        QVERIFY(!repo.isEmpty());
        HistoryView d(repo);
        d.resize(1300, 900);
        d.show();
        QVERIFY(QTest::qWaitForWindowExposed(&d));
        HistoryModel* m = d.model();
        QCOMPARE(d.scope(), QStringLiteral("all"));
        QCOMPARE(m->rowCount(), 10);
        QVERIFY(m->row(0).uncommitted);
        QCOMPARE(m->row(0).commit.subject, QStringLiteral("Uncommitted changes (1 file)"));
        QVERIFY(m->row(0).graph.below.first().dashed);
        const int head = m->rowOf(h.value("Merge branch 'feature/x'"));
        QVERIFY(head > 0);
        QVERIFY(m->row(head).head);
        QVERIFY(m->row(head).graph.merge);
        QCOMPARE(d.currentRow(), head);   // HEAD's chosen first
        QVector<GraphRow> rows;
        for (int i = 0; i < m->rowCount(); ++i) rows << m->row(i).graph;
        QCOMPARE(brokenLine(rows), QString());
        QVERIFY(m->lanes() >= 2);
        // The merge chosen: its parents, its file, its changes.
        QVERIFY(d.info()->toPlainText().contains("Parents"));
        QVERIFY(d.info()->toHtml().contains("commit:" + h.value("third")));
        QCOMPARE(d.files()->topLevelItemCount(), 1);
        QCOMPARE(d.files()->topLevelItem(0)->text(0), QStringLiteral("f.txt"));
        QCOMPARE(d.files()->topLevelItem(0)->text(1), QStringLiteral("+2"));
        QVERIFY(d.details()->toPlainText().contains("+f2"));
        emit d.info()->anchorClicked(QUrl("commit:" + h.value("third")));
        QCOMPARE(m->row(d.currentRow()).commit.subject, QStringLiteral("third"));
        QVERIFY(d.info()->toPlainText().contains("tag v1.0"));
        QVERIFY(d.details()->toPlainText().contains("+third"));
        // A file chosen: its changes alone.
        QVERIFY(d.select(h.value("f2")));
        QCOMPARE(d.files()->topLevelItemCount(), 1);
        d.files()->setCurrentItem(d.files()->topLevelItem(0));
        QVERIFY(d.details()->toPlainText().contains("+f2"));
        // ...a copy opened as the commit has it: "f (abc1234).txt"; again,
        // the same file.
        QSignalSpy opened(Commands::instance(), &Commands::openVersionRequested);
        QMenu* fileMenu = d.fileMenuFor(0);
        QVERIFY(fileMenu->findChild<QAction*>("gitOpenVersion") != nullptr);
        fileMenu->findChild<QAction*>("gitOpenVersion")->trigger();
        delete fileMenu;
        QCOMPARE(opened.count(), 1);
        const QString version = opened.first().first().toString();
        QCOMPARE(QFileInfo(version).fileName(), QStringLiteral("f (%1).txt").arg(h.value("f2").left(7)));
        QCOMPARE(readAll(version), QByteArray("f1\nf2\n"));
        const QDateTime written = QFileInfo(version).lastModified();
        fileMenu = d.fileMenuFor(0);
        fileMenu->findChild<QAction*>("gitOpenVersion")->trigger();
        delete fileMenu;
        QCOMPARE(opened.count(), 2);
        QCOMPARE(opened.last().first().toString(), version);
        QCOMPARE(QFileInfo(version).lastModified(), written);   // (not written again)
        // The first commit's b.txt: b.txt's lines alone.
        QVERIFY(d.select(h.value("first")));
        QCOMPARE(d.files()->topLevelItemCount(), 2);
        for (int i = 0; i < 2; ++i)
            if (d.files()->topLevelItem(i)->text(0) == "b.txt") d.files()->setCurrentItem(d.files()->topLevelItem(i));
        QVERIFY(d.details()->toPlainText().contains("+bee"));
        QVERIFY(!d.details()->toPlainText().contains("+one"));
        // The changes not committed: the whole diff, the file listed.
        d.selectRow(0);
        QVERIFY(d.details()->toPlainText().contains("+not committed"));
        QCOMPARE(d.files()->topLevelItemCount(), 1);
        QCOMPARE(d.files()->topLevelItem(0)->text(0), QStringLiteral("a.txt"));

        // Which commits: the list, a branch's, the one checked out (its
        // first parents only), every branch without the remotes'.
        QStringList scopes;
        for (int i = 0; i < d.scopeBox()->count(); ++i) scopes << d.scopeBox()->itemData(i).toString();
        for (const char* s : {"all", "current", "main", "feature/x", "topic", "origin/main", "origin/wip", "refs/tags/v1.0"})
            QVERIFY2(scopes.contains(QLatin1String(s)), s);
        QCOMPARE(d.scopeBox()->itemText(1), QStringLiteral("Current Branch (main)"));
        d.setScope("topic");
        d.reload();
        QCOMPARE(m->rowCount(), 3);   // t1, second, first: no changes row
        QCOMPARE(m->row(0).commit.subject, QStringLiteral("t1"));
        d.setScope("current");
        d.reload();
        QCOMPARE(m->rowCount(), 1 + 6);
        QMenu* view = d.viewButton()->menu();
        QAction* firstParent = view->findChild<QAction*>("gitHistoryFirstParent");
        firstParent->trigger();
        QCOMPARE(m->rowCount(), 1 + 4);
        QCOMPARE(QucsSettingsFile().value("Git/historyFirstParent").toBool(), true);
        firstParent->trigger();
        d.setScope("all");
        view->findChild<QAction*>("gitHistoryRemotes")->trigger();
        QCOMPARE(m->rowCount(), 1 + 8);
        QCOMPARE(m->rowOf(h.value("wip")), -1);
        view->findChild<QAction*>("gitHistoryRemotes")->trigger();
        QCOMPARE(m->rowCount(), 1 + 9);

        // Find: a subject, a tag, an author (the next one with Enter).
        d.findField()->setText("f2");
        QCOMPARE(m->row(d.currentRow()).commit.subject, QStringLiteral("f2"));
        QCOMPARE(d.findLabel()->text(), QStringLiteral("1 of 1"));
        QVERIFY(m->isFound(d.currentRow()));
        d.findField()->setText("v1.0");
        QCOMPARE(m->row(d.currentRow()).commit.subject, QStringLiteral("third"));
        d.selectRow(0);
        d.findField()->setText("tester");
        QCOMPARE(d.findLabel()->text(), QStringLiteral("1 of 9"));
        const int first = d.currentRow();
        QTest::keyClick(d.findField(), Qt::Key_Return);
        QVERIFY(d.currentRow() > first);
        QCOMPARE(d.findLabel()->text(), QStringLiteral("2 of 9"));
        QTest::keyClick(d.findField(), Qt::Key_Return, Qt::ShiftModifier);
        QCOMPARE(d.currentRow(), first);
        QVERIFY(d.select(h.value("f2")));
        d.findField()->setText("f");   // (f2 has it: it stays chosen)
        QCOMPARE(m->row(d.currentRow()).commit.subject, QStringLiteral("f2"));
        d.findField()->setText(h.value("t1").left(8));
        QCOMPARE(m->row(d.currentRow()).commit.subject, QStringLiteral("t1"));
        d.findField()->setText("no such thing");
        QCOMPARE(d.findLabel()->text(), QStringLiteral("none"));
        d.findField()->clear();

        // A commit's menu: the branches and tags at it.
        const auto names = [](QMenu* menu) {
            QStringList out;
            for (QAction* a : menu->findChildren<QAction*>())
                if (!a->objectName().isEmpty()) out << a->objectName() + "=" + a->text();
            return out.join(" | ");
        };
        QMenu* menu = d.menuFor(m->rowOf(h.value("f2")));
        QString said = names(menu);
        for (const char* s : {"gitCheckOutBranch=Check Out feature/x", "gitMergeHere=Merge feature/x into main…", "gitDeleteBranchHere=Delete Branch feature/x…",
                              "gitCopyHash", "gitCopySubject", "gitCompareWorkTree", "gitBranchHere", "gitTagHere", "gitRevertCommit", "gitCherryPick"})
            QVERIFY2(said.contains(QString::fromUtf8(s)), qPrintable(QString::fromUtf8(s) + " in " + said));
        menu->findChild<QAction*>("gitCopySubject")->trigger();
        QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("f2"));
        delete menu;
        menu = d.menuFor(m->rowOf(h.value("second")));
        QVERIFY(names(menu).contains("gitCheckOutRemote=Check Out origin/main as a Local Branch"));
        delete menu;
        menu = d.menuFor(head);
        QVERIFY(!names(menu).contains("gitMergeHere"));   // (HEAD itself)
        QVERIFY(!names(menu).contains("gitDeleteBranchHere"));   // (checked out)
        delete menu;
        menu = d.menuFor(0);
        QVERIFY(names(menu).contains("gitCommitChanges"));
        delete menu;
        // A tag deleted there (asked): gone, the graph read again.
        menu = d.menuFor(m->rowOf(h.value("f1")));
        QVERIFY(names(menu).contains("gitDeleteTagHere=Delete Tag light…"));
        {
            BoxCounter yes(QStringLiteral("Yes"));
            menu->findChild<QAction*>("gitDeleteTagHere")->trigger();
            QCOMPARE(yes.texts().size(), 1);
        }
        delete menu;
        QVERIFY(!tags(repo).contains("light"));
        QVERIFY(m->row(m->rowOf(h.value("f1"))).commit.refList.isEmpty());

        // Read again as the repository changes: a file saved - the changes
        // row alone; a commit - all of it, the commit chosen kept.
        QVERIFY(d.select(h.value("t1")));
        QSignalSpy resets(m, &QAbstractItemModel::modelReset);
        QVERIFY(write(repo + "/c.txt", "new\n"));
        Tracker::instance()->refresh(repo);
        QTRY_COMPARE_WITH_TIMEOUT(m->row(0).commit.subject, QStringLiteral("Uncommitted changes (2 files)"), 15000);
        QCOMPARE(m->rowCount(), 10);
        QCOMPARE(resets.count(), 0);   // (the graph not read again)
        QCOMPARE(m->row(d.currentRow()).commit.subject, QStringLiteral("t1"));
        QVERIFY(!gitIn(repo, {"add", "c.txt"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "fourth", "--", "c.txt"}).isNull());
        Tracker::instance()->refresh(repo);
        QTRY_COMPARE_WITH_TIMEOUT(m->rowCount(), 11, 15000);
        QCOMPARE(m->row(1).commit.subject, QStringLiteral("fourth"));
        QVERIFY(m->row(1).head);
        QCOMPARE(m->row(d.currentRow()).commit.subject, QStringLiteral("t1"));

        // Painted: HEAD's ring in its lane's colour, a tag's label.
        d.selectRow(0);
        QApplication::processEvents();
        const QImage shot = d.commits()->viewport()->grab().toImage();
        const qreal ratio = shot.devicePixelRatio();
        const int headRow = 1;
        const QRect r = d.commits()->visualRect(m->index(headRow, 0));
        const QPointF centre(r.left() + 6 + m->row(headRow).graph.lane * GraphDelegate::LaneWidth + GraphDelegate::LaneWidth / 2.0 - 3, r.center().y() + 0.5);
        const QColor lane = laneColour(m->row(headRow).graph.colour, d.commits()->palette());
        bool ring = false;
        for (int dy = -1; dy <= 1 && !ring; ++dy)
            for (int dx = -1; dx <= 1 && !ring; ++dx) {
                const QColor c = shot.pixelColor(QPoint(int((centre.x() + dx) * ratio), int((centre.y() + dy) * ratio)));
                ring = qAbs(c.red() - lane.red()) < 30 && qAbs(c.green() - lane.green()) < 30 && qAbs(c.blue() - lane.blue()) < 30;
            }
        QVERIFY2(ring, qPrintable(lane.name()));
        const QRect tagRow = d.commits()->visualRect(m->index(m->rowOf(h.value("third")), 0));
        const bool dark = qucs_s::ink::isDark(d.commits()->palette().color(QPalette::Base));
        const QColor tagFill = dark ? QColor(0x5c, 0x4a, 0x12) : QColor(0xfb, 0xe7, 0xa8);
        int tagPixels = 0;
        for (int y = int(tagRow.top() * ratio); y < int(tagRow.bottom() * ratio); ++y)
            for (int x = int(tagRow.left() * ratio); x < int(tagRow.right() * ratio); ++x) tagPixels += shot.pixelColor(x, y).rgb() == tagFill.rgb();
        QVERIFY2(tagPixels > 20, qPrintable(QString::number(tagPixels)));
        d.close();

        // A page at a time: Show More, the lanes going on as at once.
        HistoryView paged(repo);
        paged.setPageSize(3);
        paged.reload();
        QCOMPARE(paged.model()->rowCount(), 1 + 3);
        QVERIFY(paged.moreButton()->isEnabled());
        while (paged.moreButton()->isEnabled()) paged.loadMore();
        QCOMPARE(paged.model()->rowCount(), m->rowCount());
        for (int i = 0; i < m->rowCount(); ++i) {
            QCOMPARE(paged.model()->row(i).commit.hash, m->row(i).commit.hash);
            QCOMPARE(paged.model()->row(i).graph.lane, m->row(i).graph.lane);
        }

        // A file's history: its commits in one line (third's parent is
        // second, which did not change b.txt).
        HistoryView fileHistory(repo, repo + "/b.txt");
        QCOMPARE(fileHistory.scope(), QStringLiteral("current"));
        QCOMPARE(fileHistory.model()->rowCount(), 2);
        for (int i = 0; i < 2; ++i) {
            QCOMPARE(fileHistory.model()->row(i).graph.lane, 0);
            QCOMPARE(fileHistory.model()->row(i).graph.width, 1);
        }
        QCOMPARE(fileHistory.model()->row(0).commit.subject, QStringLiteral("third"));
        QCOMPARE(fileHistory.model()->row(1).commit.subject, QStringLiteral("first"));
    }

    // Claude's git_log: every branch ('all'), each commit's parents, git's
    // drawing of the lines ('graph'), the History window opened ('show').
    void claudeReadsTheGraph()
    {
        QHash<QString, QString> h;
        const QString repo = makeGraphRepo("graphclaude", &h);
        QVERIFY(!repo.isEmpty());
        QJsonObject r = call("git_log", {{"path", repo}, {"all", true}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QJsonObject j = json(r);
        QJsonArray commits = j.value("commits").toArray();
        QCOMPARE(commits.size(), 9);
        QStringList subjects;
        for (const QJsonValue& c : commits) subjects << c.toObject().value("subject").toString();
        QVERIFY(subjects.contains("wip") && subjects.contains("tagged") && subjects.contains("t1"));
        for (const QJsonValue& c : commits)
            if (c.toObject().value("subject").toString().startsWith("Merge")) {
                QCOMPARE(c.toObject().value("parents").toArray().size(), 2);
                QVERIFY(c.toObject().value("merge").toBool());
            }
        QCOMPARE(json(call("git_log", {{"path", repo}})).value("commits").toArray().size(), 6);
        QVERIFY(failed(call("git_log", {{"path", repo}, {"all", true}, {"ref", "topic"}})));
        r = call("git_log", {{"path", repo}, {"all", true}, {"graph", true}});
        const QJsonArray graph = json(r).value("graph").toArray();
        QStringList lines;
        for (const QJsonValue& l : graph) lines << l.toString();
        QVERIFY2(lines.join("\n").contains("Merge branch 'feature/x'") && lines.join("\n").contains("|"), qPrintable(lines.join("\n")));
        QVERIFY(lines.first().startsWith("*"));
        // Shown: the window, at the first commit listed.
        r = call("git_log", {{"path", repo}, {"ref", "topic"}, {"show", true}});
        QVERIFY2(json(r).contains("shown"), qPrintable(text(r)));
        HistoryView* shown = nullptr;
        for (const QPointer<HistoryView>& d : Commands::instance()->histories())
            if (d != nullptr && d->root() == repo) shown = d;
        QVERIFY(shown != nullptr);
        QCOMPARE(shown->scope(), QStringLiteral("topic"));
        QCOMPARE(shown->model()->row(shown->currentRow()).commit.subject, QStringLiteral("t1"));
        QVERIFY(shown->path().isEmpty());   // (the repository's folder: its whole history, not a file's)
        // Again, every branch: the same window.
        r = call("git_log", {{"path", repo}, {"all", true}, {"show", true}});
        QVERIFY(json(r).contains("shown"));
        int windows = 0;
        for (const QPointer<HistoryView>& d : Commands::instance()->histories())
            if (d != nullptr && d->root() == repo && d->isVisible()) ++windows;
        QCOMPARE(windows, 1);
        QCOMPARE(shown->scope(), QStringLiteral("all"));
        QCOMPARE(Commands::instance()->showHistory(repo), shown);
        QVERIFY(Commands::instance()->showHistory(repo, repo + "/b.txt") != shown);   // (a file's: its own)
        // (A window of its own, as Git > Settings... has it by default: said.)
        QVERIFY2(text(r).contains(QLatin1String("the History window shows it")), qPrintable(text(r)));
        for (const QPointer<HistoryView>& d : Commands::instance()->histories())
            if (d != nullptr && d->root() == repo) (d->dock() != nullptr ? static_cast<QWidget*>(d->dock()) : d.data())->close();
    }

    // A merge in conflict over a schematic open in a tab: git's file has
    // its markers, which no schematic reads - the tab keeps the version it
    // had, whole and saved as it was, asking nothing; a Save says what it
    // would write over; Claude's save is refused; once resolved, the tab
    // reads the file again. (Reloading it broke the tab: half its parts, no
    // wires or diagrams, clean - a Save would have written that over the
    // merge; and a question twice.)
    void aMergeConflictKeepsTheOpenSchematic()
    {
        const QString repo = makeRepo("conflict");
        QVERIFY(!repo.isEmpty());
        const QString example = QStringLiteral(QUCS_EXAMPLES_DIR) + "/ngspice/General Electronics/RC_filter_FFT.sch";
        QByteArray source = readAll(example);
        QVERIFY(source.contains("\"10nF\""));
        QVERIFY(write(repo + "/RC_filter_FFT.sch", source));
        QVERIFY(commit(repo, "filter", false, {repo + "/RC_filter_FFT.sch"}).ok());
        QVERIFY(createBranch(repo, "feature").ok());
        QVERIFY(write(repo + "/RC_filter_FFT.sch", QByteArray(source).replace("\"10nF\"", "\"22nF\"")));
        QVERIFY(commit(repo, "22nF", false, {repo + "/RC_filter_FFT.sch"}).ok());
        QVERIFY(switchTo(repo, "main").ok());
        QVERIFY(write(repo + "/RC_filter_FFT.sch", QByteArray(source).replace("\"10nF\"", "\"33nF\"")));
        QVERIFY(commit(repo, "33nF", false, {repo + "/RC_filter_FFT.sch"}).ok());

        QVERIFY(app->gotoPage(repo + "/RC_filter_FFT.sch"));
        auto* sch = dynamic_cast<Schematic*>(app->getDoc());
        QVERIFY(sch != nullptr);
        const auto counts = [sch] {
            return QList<qsizetype>{qsizetype(sch->a_DocComps.size()), qsizetype(sch->a_DocWires.size()), qsizetype(sch->a_DocDiags.size())};
        };
        const QList<qsizetype> whole = counts();
        QVERIFY(whole.at(0) == 8 && whole.at(1) > 4 && whole.at(2) == 2);
        QVERIFY(sch->documentText().contains("\"33nF\""));

        BoxCounter boxes(QStringLiteral("No"), {QStringLiteral("gitResolveQuestion")});
        QVERIFY(!merge(repo, "feature").ok());
        QVERIFY(readAll(repo + "/RC_filter_FFT.sch").contains("<<<<<<< HEAD"));
        QTest::qWait(3500);   // (the window's watch: its timers)
        QVERIFY2(boxes.texts().isEmpty(), qPrintable(boxes.texts().join(" | ")));
        QCOMPARE(dynamic_cast<Schematic*>(app->getDoc()), sch);
        QCOMPARE(counts(), whole);
        QVERIFY(sch->documentText().contains("\"33nF\""));
        QVERIFY(!sch->getDocChanged());
        QVERIFY(app->keptInConflict(repo + "/RC_filter_FFT.sch"));
        QVERIFY(app->statusBar()->currentMessage().contains("conflict"));
        QVERIFY(readAll(repo + "/RC_filter_FFT.sch").contains("<<<<<<< HEAD"));   // (nothing written)
        // Said once: a watch's next look at the same file asks nothing.
        QTest::qWait(2000);
        QVERIFY(boxes.texts().isEmpty());
        QCOMPARE(counts(), whole);

        // The chip says so; its menu resolves it.
        auto* chip = app->findChild<QToolButton*>("statusGit");
        Tracker::instance()->refresh(repo);
        QTRY_VERIFY_WITH_TIMEOUT(chip->toolTip().contains("version from before the merge"), 10000);
        QCOMPARE(chip->property("tone").toString(), QStringLiteral("error"));
        QMenu menu;
        Commands::instance()->fillFileMenu(&menu, repo + "/RC_filter_FFT.sch");
        QMenu* resolve = submenuNamed(&menu, "gitResolveMenu");
        QVERIFY(resolve != nullptr);
        for (const char* name : {"gitKeepMine", "gitTakeTheirs", "gitOpenBoth"})
            QVERIFY2(resolve->findChild<QAction*>(QLatin1String(name)) != nullptr, name);
        QVERIFY(!resolve->findChild<QAction*>("gitMarkResolved")->isEnabled());   // (marks in it)
        // The Git menu's too, for the document in front.
        emit app->gitMenuWidget()->aboutToShow();
        QVERIFY(app->gitMenuWidget()->findChild<QMenu*>("gitResolveFileMenu")->menuAction()->isEnabled());

        // A Save asks, saying what it writes over; no (Cancel): nothing written.
        QVERIFY(!app->saveFile(sch));
        const QStringList asked = boxes.take();
        QCOMPARE(asked.size(), 1);
        QVERIFY2(asked.first().contains("in conflict"), qPrintable(asked.first()));
        // Asked though the file's date says nothing (one kept from before).
        {
            QFile f(repo + "/RC_filter_FFT.sch");
            QVERIFY(f.open(QIODevice::ReadWrite));
            QVERIFY(f.setFileTime(sch->getLastSaved().addSecs(-60), QFileDevice::FileModificationTime));
        }
        QVERIFY(!app->saveFile(sch));
        QCOMPARE(boxes.take().size(), 1);
        QVERIFY(readAll(repo + "/RC_filter_FFT.sch").contains("<<<<<<< HEAD"));
        QVERIFY(readAll(repo + "/RC_filter_FFT.sch").contains("<<<<<<< HEAD"));
        // Claude's save: refused, unless 'replace'.
        QJsonObject r = call("save_document", {{"path", repo + "/RC_filter_FFT.sch"}});
        QVERIFY(failed(r));
        QVERIFY2(text(r).contains("in conflict") && text(r).contains("replace"), qPrintable(text(r)));
        QVERIFY(control->irreversible("save_document", {{"replace", true}}));
        QVERIFY(!control->irreversible("save_document", {}));
        // git_status names the tab kept.
        const QJsonObject state = json(call("git_status", {{"path", repo}}));
        QCOMPARE(state.value("conflicts").toArray(), QJsonArray({"RC_filter_FFT.sch"}));
        QCOMPARE(state.value("kept in their tabs").toObject().value("files").toArray().size(), 1);

        // Take Theirs, from the menu (asked): the file theirs, the tab read again.
        answerBox("gitResolveQuestion", "Take Theirs");
        resolve->findChild<QAction*>("gitTakeTheirs")->trigger();
        QVERIFY(!app->keptInConflict(repo + "/RC_filter_FFT.sch"));   // (its marks gone, before the tab is read again)
        QVERIFY(!readAll(repo + "/RC_filter_FFT.sch").contains("<<<<<<<"));
        QVERIFY(readAll(repo + "/RC_filter_FFT.sch").contains("\"22nF\""));
        QVERIFY(read(repo).conflictCount() == 0);
        QTRY_VERIFY_WITH_TIMEOUT(sch->documentText().contains("\"22nF\""), 10000);
        QCOMPARE(counts(), whole);
        QVERIFY(!app->keptInConflict(repo + "/RC_filter_FFT.sch"));
        QVERIFY(commit(repo, "merged").ok());
        // Theirs whole, the merge's tree is theirs: still in the history
        // of the repository's folder.
        QCOMPARE(log(repo, repo, 1).value(0).subject, QStringLiteral("merged"));
        QCOMPARE(log(repo, repo, 1).value(0).parents.size(), 2);
        QVERIFY(boxes.texts().isEmpty());
        sch->setDocChanged(false);
        app->closeAllFiles();
    }

    // Claude meets the conflict: the merge's answer names the tab kept;
    // git_resolve shows the sides (a schematic's, part by part), opens both
    // versions beside it, takes one; a revert in conflict the same.
    void claudeResolvesAConflict()
    {
        const QString repo = makeRepo("claude-conflict");
        QVERIFY(!repo.isEmpty());
        const QString example = QStringLiteral(QUCS_EXAMPLES_DIR) + "/ngspice/General Electronics/RC_filter_FFT.sch";
        const QByteArray source = readAll(example);
        const QString file = repo + "/RC_filter_FFT.sch";
        QVERIFY(write(file, source));
        QVERIFY(commit(repo, "filter", false, {file}).ok());
        QVERIFY(createBranch(repo, "feature").ok());
        QVERIFY(write(file, QByteArray(source).replace("\"10nF\"", "\"22nF\"")));
        QVERIFY(commit(repo, "22nF", false, {file}).ok());
        QVERIFY(switchTo(repo, "main").ok());
        QVERIFY(write(file, QByteArray(source).replace("\"10nF\"", "\"33nF\"").replace("\"100k\"", "\"47k\"")));
        QVERIFY(commit(repo, "33nF", false, {file}).ok());
        QVERIFY(app->gotoPage(file));
        auto* sch = dynamic_cast<Schematic*>(app->getDoc());
        QVERIFY(sch != nullptr);
        BoxCounter boxes;

        QJsonObject r = call("git_branch", {{"path", repo}, {"action", "merge"}, {"name", "feature"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QJsonObject o = json(r);
        QCOMPARE(o.value("conflicts").toArray(), QJsonArray({"RC_filter_FFT.sch"}));
        QVERIFY(o.value("merge").toString().contains("git_resolve"));
        QCOMPARE(o.value("kept in their tabs").toObject().value("files").toArray().size(), 1);
        QVERIFY(sch->documentText().contains("\"33nF\""));
        QCOMPARE(qsizetype(sch->a_DocComps.size()), qsizetype(8));

        // show: the sides, and what each changed by part.
        r = call("git_resolve", {{"path", file}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        o = json(r);
        QVERIFY(o.value("mine").toString().contains("\"33nF\""));
        QVERIFY(o.value("theirs").toString().contains("\"22nF\""));
        QVERIFY(o.value("base").toString().contains("\"10nF\""));
        QVERIFY(o.value("marks in the file").toBool());
        const QString changes = o.value("changes").toString();
        QVERIFY2(changes.contains("C1 (C): C \"10nF\" \u2192 \"33nF\"") && changes.contains("R1 (R): R \"100k\" \u2192 \"47k\"")
                     && changes.contains("C1 (C): C \"10nF\" \u2192 \"22nF\""),
                 qPrintable(changes));
        QVERIFY(o.value("tab").toString().contains("mine"));
        QVERIFY(!control->irreversible("git_resolve", {{"path", file}}));
        QVERIFY(control->irreversible("git_resolve", {{"path", file}, {"action", "take_ours"}}));
        QVERIFY(failed(call("git_resolve", {{"path", repo + "/a.txt"}})));   // not in conflict
        QVERIFY(failed(call("git_resolve", {{"path", file}, {"action", "merge"}})));

        // open: both versions beside it, opened as schematics (no question).
        r = call("git_resolve", {{"path", file}, {"action", "open"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const QJsonArray opened = json(r).value("opened").toArray();
        QCOMPARE(opened.size(), 2);
        QVERIFY(QFileInfo::exists(repo + "/RC_filter_FFT (mine).sch") && QFileInfo::exists(repo + "/RC_filter_FFT (theirs).sch"));
        QVERIFY(readAll(repo + "/RC_filter_FFT (theirs).sch").contains("\"22nF\""));
        QVERIFY(app->findDoc(repo + "/RC_filter_FFT (theirs).sch") != nullptr);
        QVERIFY(boxes.texts().isEmpty());
        for (const QString& v : {QStringLiteral("mine"), QStringLiteral("theirs")}) {
            const QString copy = repo + "/RC_filter_FFT (" + v + ").sch";
            QVERIFY(!failed(call("close_document", {{"path", copy}, {"unsaved", "discard"}})));
            QVERIFY(QFile::remove(copy));
        }

        // take_ours: mine, staged; the tab as it was (its file the same now).
        r = call("git_resolve", {{"path", file}, {"action", "take_ours"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(!json(r).contains("conflicts"));
        QVERIFY(readAll(file).contains("\"33nF\"") && !readAll(file).contains("<<<<<<<"));
        QVERIFY(sch->documentText().contains("\"33nF\""));
        QCOMPARE(qsizetype(sch->a_DocComps.size()), qsizetype(8));
        r = call("git_commit", {{"path", repo}, {"message", "merged, mine"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        // The repository's history, given as its folder: the merge in it.
        QJsonObject top = json(call("git_log", {{"path", repo}, {"max", 1}})).value("commits").toArray().first().toObject();
        QCOMPARE(top.value("subject").toString(), QStringLiteral("merged, mine"));
        QVERIFY(top.value("merge").toBool());
        QVERIFY(boxes.texts().isEmpty());
        sch->setDocChanged(false);
        app->closeAllFiles();
    }

    // The other kinds of document open through a merge in conflict: a
    // symbol and a data display (schematics both) are kept as they were;
    // a text and a Python script are read again, the marks in sight to be
    // edited out - and the status bar says so.
    void otherDocumentsInAConflict()
    {
        const QString repo = makeRepo("kinds");
        QVERIFY(!repo.isEmpty());
        const QString version = QStringLiteral(PACKAGE_VERSION);
        const auto symbol = [&](const char* colour) {
            return QStringLiteral("<Qucs Schematic %1>\n<Symbol>\n  <Line -20 -10 40 0 %2 2 1>\n  <.PortSym -30 0 1 0 P1>\n</Symbol>\n")
                .arg(version, QLatin1String(colour)).toUtf8();
        };
        const auto display = [&](const char* words) {
            return QStringLiteral("<Qucs Schematic %1>\n<Properties>\n  <View=0,0,800,600,1,0,0>\n</Properties>\n<Symbol>\n"
                                  "</Symbol>\n<Components>\n</Components>\n<Wires>\n</Wires>\n<Diagrams>\n</Diagrams>\n<Paintings>\n"
                                  "  <Text 100 100 12 #000000 0 \"%2\">\n  <Text 100 200 12 #000000 0 \"kept\">\n</Paintings>\n")
                .arg(version, QLatin1String(words)).toUtf8();
        };
        QVERIFY(write(repo + "/part.sym", symbol("#000080")));
        QVERIFY(write(repo + "/plot.dpl", display("first")));
        QVERIFY(write(repo + "/notes.txt", "first\n"));
        QVERIFY(write(repo + "/run.py", "x = 1\n"));
        QVERIFY(stage(repo, {}).ok() && commit(repo, "kinds").ok());
        QVERIFY(createBranch(repo, "feature").ok());
        QVERIFY(write(repo + "/part.sym", symbol("#ff0000")));
        QVERIFY(write(repo + "/plot.dpl", display("theirs")));
        QVERIFY(write(repo + "/notes.txt", "theirs\n"));
        QVERIFY(write(repo + "/run.py", "x = 2\n"));
        QVERIFY(stage(repo, {}).ok() && commit(repo, "theirs").ok());
        QVERIFY(switchTo(repo, "main").ok());
        QVERIFY(write(repo + "/part.sym", symbol("#00ff00")));
        QVERIFY(write(repo + "/plot.dpl", display("mine")));
        QVERIFY(write(repo + "/notes.txt", "mine\n"));
        QVERIFY(write(repo + "/run.py", "x = 3\n"));
        QVERIFY(stage(repo, {}).ok() && commit(repo, "mine").ok());
        for (const char* f : {"part.sym", "plot.dpl", "notes.txt", "run.py"}) QVERIFY2(app->gotoPage(repo + "/" + f), f);
        auto* sym = dynamic_cast<Schematic*>(app->findDoc(repo + "/part.sym"));
        auto* dpl = dynamic_cast<Schematic*>(app->findDoc(repo + "/plot.dpl"));
        auto* txt = dynamic_cast<TextDoc*>(app->findDoc(repo + "/notes.txt"));
        auto* py = dynamic_cast<TextDoc*>(app->findDoc(repo + "/run.py"));
        QVERIFY(sym != nullptr && dpl != nullptr && txt != nullptr && py != nullptr);
        const QString symBefore = sym->documentText(), dplBefore = dpl->documentText();
        QVERIFY(symBefore.contains("#00ff00") && dplBefore.contains("\"mine\""));

        BoxCounter boxes;
        const QJsonObject r = call("git_branch", {{"path", repo}, {"action", "merge"}, {"name", "feature"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(json(r).value("conflicts").toArray().size(), 4);
        const QJsonArray kept = json(r).value("kept in their tabs").toObject().value("files").toArray();
        QCOMPARE(kept.size(), 2);
        QCOMPARE(json(r).value("loaded again").toArray().size(), 2);
        QCOMPARE(sym->documentText(), symBefore);
        QCOMPARE(dpl->documentText(), dplBefore);
        QVERIFY(app->keptInConflict(repo + "/part.sym") && app->keptInConflict(repo + "/plot.dpl"));
        QVERIFY(txt->toPlainText().contains("<<<<<<< HEAD") && txt->toPlainText().contains(">>>>>>> feature"));
        QVERIFY(py->toPlainText().contains("<<<<<<< HEAD"));
        QVERIFY(!app->keptInConflict(repo + "/notes.txt"));
        QTest::qWait(1500);   // (the window's watch: nothing more)
        QVERIFY2(boxes.texts().isEmpty(), qPrintable(boxes.texts().join(" | ")));
        QCOMPARE(sym->documentText(), symBefore);
        // The text resolved by hand, staged: resolved.
        txt->setPlainText("mine and theirs\n");
        QVERIFY(app->saveFile(txt));
        QVERIFY(!failed(call("git_stage", {{"path", repo}, {"paths", QJsonArray{"notes.txt"}}})));
        QVERIFY(!json(call("git_status", {{"path", repo}})).value("conflicts").toArray().contains("notes.txt"));
        QVERIFY(!failed(call("git_abort", {{"path", repo}})));
        QTRY_VERIFY_WITH_TIMEOUT(txt->toPlainText() == "mine\n" && sym->documentText().contains("#00ff00"), 10000);
        QVERIFY(boxes.texts().isEmpty());
        for (QucsDoc* d : app->allDocuments()) d->setDocChanged(false);
        app->closeAllFiles();
    }

    // A merge whose conflicts were resolved as the branch had them -
    // nothing staged: the Commit window still records it (it said there
    // was nothing to commit); a stash brought back in conflict is said,
    // not an error, and kept.
    void aMergeResolvedAsMineIsCommitted()
    {
        const QString repo = makeRepo("merge-mine");
        QVERIFY(!repo.isEmpty());
        QVERIFY(createBranch(repo, "feature").ok());
        QVERIFY(write(repo + "/a.txt", "one\nfeature\nthree\n"));
        QVERIFY(commit(repo, "feature", false, {repo + "/a.txt"}).ok());
        QVERIFY(switchTo(repo, "main").ok());
        QVERIFY(write(repo + "/a.txt", "one\nmain\nthree\n"));
        QVERIFY(commit(repo, "main", false, {repo + "/a.txt"}).ok());
        QVERIFY(!merge(repo, "feature").ok());
        QVERIFY(resolve(repo, repo + "/a.txt", "ours").ok());
        QCOMPARE(read(repo).stagedCount(), 0);
        QCOMPARE(read(repo).operation, QStringLiteral("merge"));
        Commands::instance()->commit(repo);
        CommitDialog* d = nullptr;
        for (const QPointer<QDialog>& w : Commands::instance()->openWindows())
            if (auto* c = qobject_cast<CommitDialog*>(w.data()); c != nullptr && c->root() == repo) d = c;
        QVERIFY(d != nullptr);
        QVERIFY(d->headerLabel()->text().contains("merge under way"));
        QSignalSpy committed(d, &CommitDialog::committed);
        d->messageEdit()->setPlainText("Merge feature, mine kept");
        QVERIFY(d->commitButton()->isEnabled());
        d->commitNow(false);
        QVERIFY(committed.wait(30000));
        QCOMPARE(log(repo).value(0).parents.size(), 2);
        QVERIFY(read(repo).operation.isEmpty());
        d->close();

        // A stash brought back over a change of its lines: in conflict, said.
        QVERIFY(write(repo + "/a.txt", "one\nstashed\nthree\n"));
        QVERIFY(stash(repo, "aside").ok());
        QVERIFY(write(repo + "/a.txt", "one\nin the way\nthree\n"));
        QVERIFY(commit(repo, "in the way", false, {repo + "/a.txt"}).ok());
        const QJsonObject r = call("git_stash", {{"path", repo}, {"action", "pop"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(json(r).value("stash").toString().contains("in conflict"));
        QCOMPARE(json(r).value("conflicts").toArray(), QJsonArray({"a.txt"}));
        QCOMPARE(stashes(repo).size(), 1);   // (kept)
    }

    // A file that does not read, loaded again (here: answered No to its
    // unknown part): the tab gets back what it held, asked once - not a
    // document half read that looks saved.
    void aFailedReloadPutsTheDocumentBack()
    {
        const QString dir2 = canonical(dir.path()) + "/unreadable";
        QVERIFY(QDir().mkpath(dir2));
        const QString file = dir2 + "/RC_filter_FFT.sch";
        const QByteArray source = readAll(QStringLiteral(QUCS_EXAMPLES_DIR) + "/ngspice/General Electronics/RC_filter_FFT.sch");
        QVERIFY(write(file, source));
        QVERIFY(app->gotoPage(file));
        auto* sch = dynamic_cast<Schematic*>(app->getDoc());
        QVERIFY(sch != nullptr);
        const QString before = sch->documentText();
        BoxCounter boxes;   // (No to "load anyway?")
        QTest::qWait(1100);   // (a newer date than its load)
        QVERIFY(replaceFile(file, QByteArray(source).replace("<Components>\n", "<Components>\n  <Bogus X1 1 0 0 0 0 0 0 \"1\" 1>\n")));
        QTRY_VERIFY_WITH_TIMEOUT(!boxes.texts().isEmpty(), 10000);
        QTest::qWait(3500);   // (and the watch's next look: set again, the file new)
        QCOMPARE(boxes.texts().size(), 1);
        // Told of again, the file as it was (another notice of one change,
        // Claude's edit of it): not read, nor asked about, again.
        app->reloadChangedFiles({file});
        QTest::qWait(300);
        QCOMPARE(boxes.texts().size(), 1);
        QVERIFY(boxes.texts().first().contains("Unknown component"));
        QCOMPARE(dynamic_cast<Schematic*>(app->getDoc()), sch);
        QCOMPARE(qsizetype(sch->a_DocComps.size()), qsizetype(8));
        QCOMPARE(sch->documentText(), before);
        QVERIFY(!sch->getDocChanged());
        QVERIFY(app->statusBar()->currentMessage().contains("could not be read"));
        // A Save asks before writing over the file (Cancel).
        boxes.take();
        QVERIFY(!app->saveFile(sch));
        QCOMPARE(boxes.take().size(), 1);
        // Readable again: read.
        QTest::qWait(1100);
        QVERIFY(write(file, QByteArray(source).replace("\"10nF\"", "\"47nF\"")));
        QTRY_VERIFY_WITH_TIMEOUT(sch->documentText().contains("\"47nF\""), 10000);
        QVERIFY(boxes.texts().isEmpty());
        // Its symbol being edited: a file that does not read leaves it so.
        app->slotSymbolEdit();
        QVERIFY(sch->getSymbolMode());
        QVERIFY(app->saveFile(sch));   // (its symbol, drawn as it opened, saved)
        QVERIFY(!sch->getDocChanged());
        QTest::qWait(1100);
        QVERIFY(replaceFile(file, QByteArray(source).replace("<Components>\n", "<Components>\n  <Bogus X2 1 0 0 0 0 0 0 \"1\" 1>\n")));
        QTRY_VERIFY_WITH_TIMEOUT(boxes.texts().size() == 1, 10000);
        QTest::qWait(500);
        QVERIFY(sch->getSymbolMode());
        QVERIFY(sch->documentText().contains("\"47nF\""));
        QCOMPARE(qsizetype(sch->a_DocComps.size()), qsizetype(8));
        app->slotSymbolEdit();
        QVERIFY(!sch->getSymbolMode());
        sch->setDocChanged(false);
        app->closeAllFiles();
    }

    // A schematic with git's conflict marks, opened: said, with Open Both
    // Versions and Open as Text - not read as one (unknown parts asked
    // about); Claude's open_document says the same and how to go on.
    void aConflictedSchematicIsNotOpenedAsOne()
    {
        const QString repo = makeRepo("open-conflict");
        QVERIFY(!repo.isEmpty());
        const QString file = repo + "/RC_filter_FFT.sch";
        const QByteArray source = readAll(QStringLiteral(QUCS_EXAMPLES_DIR) + "/ngspice/General Electronics/RC_filter_FFT.sch");
        QVERIFY(write(file, source));
        QVERIFY(commit(repo, "filter", false, {file}).ok());
        QVERIFY(createBranch(repo, "feature").ok());
        QVERIFY(write(file, QByteArray(source).replace("\"10nF\"", "\"22nF\"")));
        QVERIFY(commit(repo, "22nF", false, {file}).ok());
        QVERIFY(switchTo(repo, "main").ok());
        QVERIFY(write(file, QByteArray(source).replace("\"10nF\"", "\"33nF\"")));
        QVERIFY(commit(repo, "33nF", false, {file}).ok());
        QVERIFY(!merge(repo, "feature").ok());
        QVERIFY(hasConflictMarkers(file));
        QVERIFY(!hasConflictMarkers(repo + "/a.txt"));

        {
            BoxCounter open(QStringLiteral("Open Both Versions"));
            QVERIFY(!app->gotoPage(file));
            QCOMPARE(open.texts().size(), 1);
            QVERIFY(open.texts().first().contains("is in conflict"));
        }
        QVERIFY(app->findDoc(file) == nullptr);
        QVERIFY(app->findDoc(repo + "/RC_filter_FFT (mine).sch") != nullptr);
        QVERIFY(app->findDoc(repo + "/RC_filter_FFT (theirs).sch") != nullptr);
        for (QucsDoc* d : app->allDocuments()) d->setDocChanged(false);
        app->closeAllFiles();
        {
            BoxCounter asText(QStringLiteral("Open as Text"));
            QVERIFY(!app->gotoPage(file));
            QCOMPARE(asText.texts().size(), 1);
        }
        QTRY_VERIFY(app->getDoc() != nullptr && dynamic_cast<TextDoc*>(app->getDoc()) != nullptr);
        QVERIFY(dynamic_cast<TextDoc*>(app->getDoc())->toPlainText().contains("<<<<<<< HEAD"));
        for (QucsDoc* d : app->allDocuments()) d->setDocChanged(false);
        app->closeAllFiles();
        const QJsonObject r = call("open_document", {{"path", file}});
        QVERIFY(failed(r));
        QVERIFY2(text(r).contains("in conflict") && text(r).contains("git_resolve"), qPrintable(text(r)));
        // A side whole; the copies were made for looking.
        QVERIFY(resolve(repo, file, "theirs").ok());
        QVERIFY(!hasConflictMarkers(file));
        QVERIFY(readAll(file).contains("\"22nF\""));
        QVERIFY(!resolve(repo, file, "theirs").ok());   // (not in conflict now)
        QVERIFY(!resolve(repo, file, "mine").ok());
    }

    // A relative path, the same for every git tool: from the open project's
    // folder, the workspace, the document's folder - the first where it is,
    // or, not made yet, the first in a repository (git_ignore looked in the
    // project alone). A file in .gitignore staged: said which and why.
    void relativePathsAreFoundAlike()
    {
        const QString ws = QucsSettings.qucsWorkspaceDir.absolutePath();
        const QString repo = ws + "/_git_smoke";
        QVERIFY(QDir().mkpath(repo));
        QVERIFY(init(repo).ok());
        QVERIFY(write(repo + "/a.txt", "a\n"));
        const QString project = ws + "/gds_demo_prj";
        QVERIFY(QDir().mkpath(project));
        const QDir was = QucsSettings.QucsWorkDir;
        QucsSettings.QucsWorkDir.setPath(project);   // (a project open elsewhere)
        for (QucsDoc* d : app->allDocuments()) d->setDocChanged(false);
        app->closeAllFiles();
        const QString elsewhere = canonical(dir.path()) + "/browsed-elsewhere";
        QVERIFY(QDir().mkpath(elsewhere));
        app->fileBrowserPanel()->setLocation(elsewhere);   // (in no repository)
        QJsonObject r = call("git_ignore", {{"path", "_git_smoke/run.dat.ngspice"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(readAll(repo + "/.gitignore").contains("/run.dat.ngspice"));
        r = call("git_status", {{"path", "_git_smoke/a.txt"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(json(r).value("path").toObject().value("path").toString(), QStringLiteral("a.txt"));
        r = call("git_stage", {{"paths", QJsonArray{"_git_smoke/a.txt"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(json(r).value("staged").toArray().size(), 1);
        r = call("git_diff", {{"path", "_git_smoke"}, {"of", "staged"}});
        QVERIFY(text(r).contains("+a"));
        // In the project too: the project's first.
        QVERIFY(QDir().mkpath(project + "/_git_smoke"));
        QVERIFY(write(project + "/_git_smoke/a.txt", "p\n"));
        r = call("git_status", {{"path", "_git_smoke/a.txt"}});
        QVERIFY(failed(r));   // (the project's folder is in no repository)
        QVERIFY(QDir(project + "/_git_smoke").removeRecursively());

        // In .gitignore: said.
        QVERIFY(write(repo + "/run.dat.ngspice", "0\n"));
        r = call("git_stage", {{"paths", QJsonArray{"_git_smoke/run.dat.ngspice"}}});
        QVERIFY(failed(r));
        QVERIFY2(text(r).contains("in .gitignore") && text(r).contains("run.dat.ngspice"), qPrintable(text(r)));
        QucsSettings.QucsWorkDir = was;
    }

    // A part changed - a property, a move, a turn, replaced, edited in
    // its dialog - stays where it was among the parts: the file keeps its
    // order (it went last: a diff of the whole line, two branches'
    // edits in conflict at the list's end).
    void partsKeepTheirPlace()
    {
        const QString file = canonical(dir.path()) + "/order/order.sch";
        QVERIFY(QDir().mkpath(QFileInfo(file).absolutePath()));
        QVERIFY(!failed(call("new_document", {{"kind", "schematic"}})));
        for (const auto& [type, x] : std::initializer_list<std::pair<const char*, int>>{{"R", 100}, {"C", 200}, {"L", 300}, {"R", 400}})
            QVERIFY(!failed(call("add_component", {{"type", type}, {"x", x}, {"y", 100}})));
        QVERIFY(!failed(call("save_document", {{"as", file}})));
        auto* sch = dynamic_cast<Schematic*>(app->getDoc());
        QVERIFY(sch != nullptr);
        const auto order = [sch] {
            QStringList names;
            for (const Component* c : sch->a_DocComps) names << c->Name;
            return names;
        };
        const QStringList start{"R1", "C1", "L1", "R2"};
        QCOMPARE(order(), start);
        QVERIFY(!failed(call("edit_component", {{"name", "R1"}, {"properties", QJsonObject{{"R", "2k"}}}})));
        QCOMPARE(order(), start);
        QVERIFY(!failed(call("edit_component", {{"name", "C1"}, {"x", 220}, {"y", 160}})));
        QCOMPARE(order(), start);
        QVERIFY(!failed(call("edit_component", {{"name", "L1"}, {"rotation", 1}})));
        QCOMPARE(order(), start);
        QVERIFY(!failed(call("replace_component", {{"name", "C1"}, {"type", "C"}})));
        QCOMPARE(order().size(), 4);
        QCOMPARE(order().at(1).left(1), QStringLiteral("C"));
        // Its properties' dialog, OK'd.
        Component* r1 = sch->getComponentByName("R1");
        QVERIFY(r1 != nullptr);
        auto* timer = new QTimer(this);
        timer->setInterval(20);
        connect(timer, &QTimer::timeout, this, [timer] {
            for (QWidget* w : QApplication::topLevelWidgets())
                if (auto* d = qobject_cast<QDialog*>(w); d != nullptr && d->isVisible() && QString(d->metaObject()->className()) == "ComponentDialog") {
                    timer->stop();
                    d->accept();
                }
        });
        timer->start();
        app->view->focusElement = r1;
        QMouseEvent click(QEvent::MouseButtonDblClick, QPointF(10, 10), QPointF(10, 10), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        app->view->editElement(sch, &click);
        timer->deleteLater();
        QCOMPARE(order().first(), QStringLiteral("R1"));
        // And as saved.
        QVERIFY(!failed(call("save_document", {})));
        QStringList saved;
        for (const QString& l : QString::fromUtf8(readAll(file)).split('\n'))
            if (l.startsWith("  <") && l.split(' ', Qt::SkipEmptyParts).size() > 8) saved << l.split(' ', Qt::SkipEmptyParts).at(1);
        QCOMPARE(saved.first(), QStringLiteral("R1"));
        QCOMPARE(saved.last(), QStringLiteral("R2"));
        sch->setDocChanged(false);
        app->closeAllFiles();
    }

    // The view (View=: scroll and zoom, which an opened schematic does not
    // use - it is fitted to the window) is written as the file had it: a
    // save after a change changes the change's lines alone.
    void theViewLineStaysAsTheFileHasIt()
    {
        const QString file = canonical(dir.path()) + "/view/RC_filter_FFT.sch";
        QVERIFY(write(file, readAll(QStringLiteral(QUCS_EXAMPLES_DIR) + "/ngspice/General Electronics/RC_filter_FFT.sch")));
        const QRegularExpression view(QStringLiteral("<View=[^>]*>"));
        const QString original = view.match(QString::fromUtf8(readAll(file))).captured(0);
        QVERIFY(!original.isEmpty());
        QVERIFY(app->gotoPage(file));
        auto* sch = dynamic_cast<Schematic*>(app->getDoc());
        QVERIFY(sch != nullptr);
        // Saved once by this version (the old file's header grows), the
        // view as it had it.
        sch->zoomBy(0.8);
        QVERIFY(!failed(call("save_document", {})));
        const QByteArray source = readAll(file);
        QCOMPARE(view.match(QString::fromUtf8(source)).captured(0), original);
        sch->zoomBy(1.7);
        QVERIFY(!failed(call("edit_component", {{"name", "C1"}, {"properties", QJsonObject{{"C", "33nF"}}}})));
        QVERIFY(!failed(call("save_document", {})));
        const QString saved = QString::fromUtf8(readAll(file));
        QCOMPARE(view.match(saved).captured(0), original);
        // The diff: the value's line alone.
        QStringList changed;
        const QStringList a = QString::fromUtf8(source).split('\n'), b = saved.split('\n');
        QCOMPARE(a.size(), b.size());
        for (qsizetype i = 0; i < a.size(); ++i)
            if (a.at(i) != b.at(i)) changed << b.at(i);
        QCOMPARE(changed.size(), 1);
        QVERIFY(changed.at(0).contains("\"33nF\""));
        sch->setDocChanged(false);
        app->closeAllFiles();
        // A new one: its view written once, then as it is.
        QVERIFY(!failed(call("new_document", {{"kind", "schematic"}})));
        QVERIFY(!failed(call("add_component", {{"type", "R"}, {"x", 100}, {"y", 100}})));
        const QString fresh = canonical(dir.path()) + "/view/fresh.sch";
        QVERIFY(!failed(call("save_document", {{"as", fresh}})));
        const QString first = view.match(QString::fromUtf8(readAll(fresh))).captured(0);
        QVERIFY(!first.isEmpty());
        dynamic_cast<Schematic*>(app->getDoc())->zoomBy(0.5);
        QVERIFY(!failed(call("add_component", {{"type", "C"}, {"x", 300}, {"y", 100}})));
        QVERIFY(!failed(call("save_document", {})));
        QCOMPARE(view.match(QString::fromUtf8(readAll(fresh))).captured(0), first);
        app->getDoc()->setDocChanged(false);
        app->closeAllFiles();
    }

    // What changed in a schematic, part by part: the parts added, removed,
    // moved, turned, their properties by name; the wires and labels, the
    // diagrams, the settings - not the view. In git_diff, git_show, the
    // Show Changes, Commit and History windows.
    void schematicChangesPartByPart()
    {
        const QString base = QString::fromUtf8(readAll(QStringLiteral(QUCS_EXAMPLES_DIR) + "/ngspice/General Electronics/RC_filter_FFT.sch"));
        QString changed = base;
        changed.replace("\"10nF\"", "\"33nF\"");
        changed.replace(QRegularExpression("<View=[^>]*>"), "<View=-1,-2,3,4,0.5,7,8>");   // (left out)
        changed.replace("<R R1 1 140 150", "<R R1 1 160 150");
        changed.replace("<Components>\n", "<Components>\n  <L L9 1 500 500 10 -26 0 1 \"1 uH\" 1 \"\" 0>\n");
        changed.replace("<Wires>\n", "<Wires>\n  <500 470 600 470 \"probe\" 560 440 0 \"\">\n");
        QStringList lines = schematicChanges(base, changed);
        QVERIFY2(lines.contains("C1 (C): C \"10nF\" \u2192 \"33nF\""), qPrintable(lines.join(" | ")));
        QVERIFY2(lines.contains("R1 (R): moved from 140,150 to 160,150"), qPrintable(lines.join(" | ")));
        QVERIFY2(lines.contains("L9 (L) added at 500,500"), qPrintable(lines.join(" | ")));
        QVERIFY2(lines.contains("wires: 1 added"), qPrintable(lines.join(" | ")));
        QVERIFY2(lines.contains("labels: probe added"), qPrintable(lines.join(" | ")));
        QVERIFY(!lines.join(' ').contains("View"));
        QVERIFY(schematicChanges(base, QString(base).replace(QRegularExpression("<View=[^>]*>"), "<View=1,2,3,4,1,0,0>")).isEmpty());
        QCOMPARE(schematicChanges(std::nullopt, base).first().left(4), QStringLiteral("new:"));
        QCOMPARE(schematicChanges(base, std::nullopt), QStringList({"deleted"}));
        // An equation's variables by name.
        const QString eqn = "<Qucs Schematic 26.1.7>\n<Components>\n  <Eqn Eqn1 1 0 0 0 0 0 0 \"a=1\" 1 \"b=2\" 1 \"yes\" 0>\n</Components>\n";
        lines = schematicChanges(eqn, QString(eqn).replace("\"a=1\" 1 \"b=2\"", "\"b=3\" 1 \"c=4\""));
        QVERIFY2(lines.size() == 1 && lines.first().contains("a removed") && lines.first().contains("b \"2\" \u2192 \"3\"")
                     && lines.first().contains("c added"),
                 qPrintable(lines.join(" | ")));

        // In a repository: Claude's git_diff and git_show, the windows.
        const QString repo = makeRepo("sch-diff");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/RC_filter_FFT.sch", base.toUtf8()));
        QVERIFY(commit(repo, "filter", false, {repo + "/RC_filter_FFT.sch"}).ok());
        QVERIFY(write(repo + "/RC_filter_FFT.sch", QString(base).replace("\"10nF\"", "\"33nF\"").toUtf8()));
        QString diffText = text(call("git_diff", {{"path", repo}}));
        QVERIFY2(diffText.startsWith("Schematic changes, part by part:\nRC_filter_FFT.sch:\n  C1 (C): C \"10nF\" \u2192 \"33nF\""), qPrintable(diffText.left(300)));
        QVERIFY(diffText.contains("-  <C C1"));   // (git's lines after)
        QVERIFY(schematicChangesOf(repo, {}, DiffOf::Staged).isEmpty());
        QVERIFY(stage(repo, {repo + "/RC_filter_FFT.sch"}).ok());
        QVERIFY(schematicChangesOf(repo, {}, DiffOf::Staged).contains("33nF"));
        QVERIFY(schematicChangesOf(repo, {}, DiffOf::Unstaged).isEmpty());
        // Changed again after it was staged: staged, the index's; not staged, the file's.
        QVERIFY(write(repo + "/RC_filter_FFT.sch", QString(base).replace("\"10nF\"", "\"68nF\"").toUtf8()));
        QVERIFY2(schematicChangesOf(repo, {}, DiffOf::Staged).contains("\"10nF\" \u2192 \"33nF\""), qPrintable(schematicChangesOf(repo, {}, DiffOf::Staged)));
        QVERIFY(!schematicChangesOf(repo, {}, DiffOf::Staged).contains("68nF"));
        QVERIFY(schematicChangesOf(repo, {}, DiffOf::Unstaged).contains("\"33nF\" \u2192 \"68nF\""));
        QVERIFY(write(repo + "/RC_filter_FFT.sch", QString(base).replace("\"10nF\"", "\"33nF\"").toUtf8()));
        QVERIFY(commit(repo, "33nF").ok());
        const QString shown = text(call("git_show", {{"path", repo}, {"commit", "HEAD"}}));
        QVERIFY2(shown.startsWith("Schematic changes, part by part:") && shown.contains("\"33nF\""), qPrintable(shown.left(300)));
        QVERIFY(text(call("git_show", {{"path", repo}, {"commit", "HEAD~1"}})).contains("new: 8 parts"));
        HistoryView history(repo);
        QVERIFY(history.select(log(repo).value(0).hash));
        QTRY_VERIFY(history.details()->toPlainText().startsWith("Schematic changes, part by part:"));
        QVERIFY(write(repo + "/RC_filter_FFT.sch", QString(base).replace("\"10nF\"", "\"47nF\"").toUtf8()));
        Commands::instance()->commit(repo);
        CommitDialog* d = nullptr;
        for (const QPointer<QDialog>& w : Commands::instance()->openWindows())
            if (auto* c = qobject_cast<CommitDialog*>(w.data()); c != nullptr && c->root() == repo) d = c;
        QVERIFY(d != nullptr);
        d->unstagedList()->setCurrentRow(0);
        emit d->unstagedList()->itemClicked(d->unstagedList()->currentItem());
        QVERIFY2(d->diffView()->toPlainText().contains("C1 (C): C \"33nF\" \u2192 \"47nF\""), qPrintable(d->diffView()->toPlainText().left(300)));
        d->close();
    }

    // Claude's tools: the state, the changes, the history, blame; stage,

    // Claude's tools: the state, the changes, the history, blame; stage,
    // unstage, discard, commit (and push), branches, the remotes, stashes,
    // tags, a commit's actions, abort, init, clone, ignore. What would
    // throw work away, or publish it, is asked about each time.
    // -----------------------------------------------------------------.

    void aCommitWithAPathOutsideCommitsNothing()
    {
        const QString repo = makeRepo("commitoutside");
        QVERIFY(!repo.isEmpty());
        const QString head = gitIn(repo, {"rev-parse", "HEAD"});
        QVERIFY(write(repo + "/a.txt", "edit a\n"));
        QVERIFY(write(repo + "/b.txt", "edit b\n"));
        QVERIFY(!gitIn(repo, {"add", "b.txt"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "b"}).isNull());
        QVERIFY(write(repo + "/b.txt", "edit b again\n"));
        const QString before = gitIn(repo, {"rev-parse", "HEAD"});
        QVERIFY(write(canonical(dir.path()) + "/outside.txt", "outside\n"));
        QJsonObject r = call("git_commit", {{"path", repo}, {"message", "only a"}, {"paths", QJsonArray{"a.txt", "../outside.txt"}}});
        QVERIFY2(failed(r), qPrintable(text(r)));
        QVERIFY2(text(r).contains("not in the repository"), qPrintable(text(r)));
        QCOMPARE(gitIn(repo, {"rev-parse", "HEAD"}), before);
        // Alike: nothing done with a list that names a file elsewhere.
        for (const char* tool : {"git_stage", "git_unstage", "git_discard"}) {
            r = call(tool, {{"path", repo}, {"paths", QJsonArray{"a.txt", "../outside.txt"}}});
            QVERIFY2(failed(r), qPrintable(QString(tool) + ": " + text(r)));
        }
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("edit a\n"));
    }

    void pullOfBranchesThatDiverged()
    {
        const QString base = canonical(dir.path()) + "/diverged";
        const QString bare = base + "/origin.git";
        QVERIFY(QDir().mkpath(base));
        QVERIFY(!gitIn(base, {"init", "-q", "--bare", bare}).isNull());
        const QString first = base + "/first", second = base + "/second";
        QVERIFY(!gitIn(base, {"clone", "-q", bare, first}).isNull());
        QVERIFY(write(first + "/a.txt", "base\n"));
        QVERIFY(write(first + "/f.txt", "base\n"));
        QVERIFY(!gitIn(first, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(first, {"commit", "-q", "-m", "base"}).isNull());
        QVERIFY(!gitIn(first, {"push", "-q", "origin", "HEAD:main"}).isNull());
        QVERIFY(!gitIn(base, {"clone", "-q", bare, second}).isNull());
        const auto diverge = [&](const char* mine, const char* theirs, const char* file) {
            QVERIFY(write(second + "/" + file, mine));
            QVERIFY(!gitIn(second, {"commit", "-q", "-a", "-m", "mine"}).isNull());
            QVERIFY(write(first + "/" + file, theirs));
            QVERIFY(!gitIn(first, {"commit", "-q", "-a", "-m", "theirs"}).isNull());
            QVERIFY(!gitIn(first, {"pull", "-q", "--no-rebase", "--no-edit"}).isNull());
            QVERIFY(!gitIn(first, {"push", "-q"}).isNull());
        };
        // No setting: merged, as the menu says.
        QVERIFY(write(second + "/m.txt", "mine\n"));
        QVERIFY(!gitIn(second, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(second, {"commit", "-q", "-m", "mine"}).isNull());
        diverge("x", "theirs\n", "f.txt");
        gitIn(second, {"reset", "-q", "--hard", "HEAD~1"});
        QJsonObject r = call("git_remote", {{"path", second}, {"action", "pull"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(log(second).first().parents.size(), qsizetype(2));
        QCOMPARE(readAll(second + "/f.txt"), QByteArray("theirs\n"));

        // In conflict: said as a merge in conflict is.
        diverge("mine again\n", "theirs again\n", "a.txt");
        r = call("git_remote", {{"path", second}, {"action", "pull"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(pathsOfConflicts(json(r)), QStringList{"a.txt"});
        QVERIFY2(json(r).value("pull").toString().contains("git_resolve"), qPrintable(text(r)));
        QVERIFY(!failed(call("git_abort", {{"path", second}})));

        // Set to rebase: a rebase. (And it stops, and goes on: below.)
        QVERIFY(!gitIn(second, {"config", "pull.rebase", "true"}).isNull());
        r = call("git_remote", {{"path", second}, {"action", "pull"}});
        QCOMPARE(json(r).value("under way").toString(), QStringLiteral("rebase"));
        QVERIFY(!failed(call("git_abort", {{"path", second}})));
        QVERIFY(!gitIn(second, {"config", "--unset", "pull.rebase"}).isNull());
    }

    void aDiscardTakesTheFileNamed()
    {
        // A name with a space at its end is that name.
        const QString repo = makeRepo("discardname");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/sp", "one\n"));
        QVERIFY(write(repo + "/sp ", "one\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "both"}).isNull());
        QVERIFY(write(repo + "/sp", "edit\n"));
        QVERIFY(write(repo + "/sp ", "edit\n"));
        QJsonObject r = call("git_discard", {{"path", repo}, {"paths", QJsonArray{"sp "}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(readAll(repo + "/sp "), QByteArray("one\n"));
        QCOMPARE(readAll(repo + "/sp"), QByteArray("edit\n"));

        // Several in one untracked folder; a name there that is no file.
        QVERIFY(write(repo + "/new/x.sch", "x\n"));
        QVERIFY(write(repo + "/new/y.sch", "y\n"));
        QVERIFY(write(repo + "/new/z.sch", "z\n"));
        r = call("git_discard", {{"path", repo}, {"paths", QJsonArray{"new/typo.sch"}}});
        QVERIFY2(failed(r), qPrintable(text(r)));
        r = call("git_discard", {{"path", repo}, {"paths", QJsonArray{"new/x.sch", "new/y.sch"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(!QFileInfo::exists(repo + "/new/x.sch"));
        QVERIFY(!QFileInfo::exists(repo + "/new/y.sch"));
        QVERIFY(QFileInfo::exists(repo + "/new/z.sch"));

        // A staged rename, by its old name: back as it was.
        QVERIFY(!gitIn(repo, {"mv", "a.txt", "moved.txt"}).isNull());
        r = call("git_discard", {{"path", repo}, {"paths", QJsonArray{"a.txt"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(QFileInfo::exists(repo + "/a.txt"));
        QVERIFY(!QFileInfo::exists(repo + "/moved.txt"));
#ifdef Q_OS_MACOS
        // Another case of the name, where the disk takes either.
        if (!QFileInfo::exists(repo + "/A.TXT")) QSKIP("a case-sensitive disk");
        QVERIFY(write(repo + "/a.txt", "edited\n"));
        r = call("git_discard", {{"path", repo}, {"paths", QJsonArray{"A.TXT"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("one\ntwo\nthree\n"));
#endif
    }

    void discardAllInAMerge()
    {
        // Deleted by us, added by both, and an edit besides.
        const QString repo = makeRepo("discardmerge");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/d.txt", "d\n"));
        QVERIFY(write(repo + "/z.txt", "z\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "base"}).isNull());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "-b", "theirs"}).isNull());
        QVERIFY(write(repo + "/d.txt", "changed\n"));
        QVERIFY(write(repo + "/new.txt", "theirs\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "theirs"}).isNull());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "main"}).isNull());
        QVERIFY(!gitIn(repo, {"rm", "-q", "d.txt"}).isNull());
        QVERIFY(write(repo + "/new.txt", "mine\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "mine"}).isNull());
        QVERIFY(!run(repo, {"merge", "--no-edit", "theirs"}).ok());
        QVERIFY(write(repo + "/z.txt", "edit\n"));
        QJsonObject r = call("git_discard", {{"path", repo}, {"all", true}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(readAll(repo + "/z.txt"), QByteArray("z\n"));
        QVERIFY(!QFileInfo::exists(repo + "/d.txt"));
        QVERIFY(json(r).value("conflicts").toArray().isEmpty());
    }

    void whatIsNotAConflictIsNotCalledOne()
    {
        const QString repo = makeRepo("alreadyapplied");
        QVERIFY(!repo.isEmpty());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "-b", "side"}).isNull());
        QVERIFY(write(repo + "/a.txt", "the change\n"));
        QVERIFY(!gitIn(repo, {"commit", "-q", "-a", "-m", "the change"}).isNull());
        const QString hash = gitIn(repo, {"rev-parse", "HEAD"});
        QVERIFY(!gitIn(repo, {"checkout", "-q", "main"}).isNull());
        QVERIFY(write(repo + "/a.txt", "the change\n"));
        QVERIFY(!gitIn(repo, {"commit", "-q", "-a", "-m", "the same change, by hand"}).isNull());
        QJsonObject r = call("git_commit_action", {{"path", repo}, {"commit", hash}, {"action", "cherry_pick"}});
        QVERIFY2(!json(r).value("cherry_pick").toString().contains("conflicts:"), qPrintable(text(r)));
        QVERIFY2(text(r).contains("git_continue"), qPrintable(text(r)));
        QCOMPARE(json(r).value("under way").toString(), QStringLiteral("cherry-pick"));
        r = call("git_continue", {{"path", repo}, {"skip", true}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(!json(r).contains("under way"));
    }

    void aRebaseStoppedGoesOn()
    {
        const QString repo = makeRepo("rebasing");
        QVERIFY(!repo.isEmpty());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "-b", "topic"}).isNull());
        QVERIFY(write(repo + "/a.txt", "topic\n"));
        QVERIFY(!gitIn(repo, {"commit", "-q", "-a", "-m", "topic 1"}).isNull());
        QVERIFY(write(repo + "/b.txt", "topic\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "topic 2"}).isNull());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "main"}).isNull());
        QVERIFY(write(repo + "/a.txt", "main\n"));
        QVERIFY(!gitIn(repo, {"commit", "-q", "-a", "-m", "main's"}).isNull());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "topic"}).isNull());
        QVERIFY(!run(repo, {"rebase", "main"}).ok());
        QJsonObject r = call("git_status", {{"path", repo}});
        QCOMPARE(json(r).value("under way").toString(), QStringLiteral("rebase"));
        // Nothing resolved yet: said, nothing lost.
        r = call("git_continue", {{"path", repo}});
        QVERIFY2(failed(r), qPrintable(text(r)));
        r = call("git_resolve", {{"path", repo + "/a.txt"}, {"action", "take_theirs"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        // A commit here would leave it unfinished, on a detached HEAD.
        r = call("git_commit", {{"path", repo}, {"message", "not this"}});
        QVERIFY2(failed(r) && text(r).contains("git_continue"), qPrintable(text(r)));
        r = call("git_continue", {{"path", repo}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY2(!json(r).contains("under way"), qPrintable(text(r)));
        QCOMPARE(json(r).value("branch").toString(), QStringLiteral("topic"));
        QCOMPARE(log(repo).first().subject, QStringLiteral("topic 2"));
        QVERIFY(failed(call("git_continue", {{"path", repo}})));   // nothing under way

        // From the menus, as Abort is: a cherry-pick in conflict, resolved.
        QVERIFY(!gitIn(repo, {"checkout", "-q", "-b", "other", "main~1"}).isNull());
        QVERIFY(write(repo + "/a.txt", "other\n"));
        QVERIFY(!gitIn(repo, {"commit", "-q", "-a", "-m", "other's"}).isNull());
        const QString other = gitIn(repo, {"rev-parse", "HEAD"});
        QVERIFY(!gitIn(repo, {"checkout", "-q", "main"}).isNull());
        QVERIFY(!cherryPick(repo, other).ok());
        QVERIFY(resolve(repo, repo + "/a.txt", "theirs").ok());
        QVERIFY(Tracker::instance()->readNow(repo) != nullptr);   // (the menu's state, up to 3 s old otherwise)
        QMenu fileMenu;
        Commands::instance()->fillFileMenu(&fileMenu, repo + "/a.txt");
        QAction* goOn = nullptr;
        for (QAction* a : fileMenu.actions())
            if (a->objectName() == QLatin1String("gitContinue")) goOn = a;
        QVERIFY(goOn != nullptr);
        goOn->trigger();
        QCOMPARE(read(repo).operation, QString());
        QCOMPARE(log(repo).first().subject, QStringLiteral("other's"));
    }

    void theSmallerFaults()
    {
        const QString repo = makeRepo("smaller");
        QVERIFY(!repo.isEmpty());
        // Said, not done in silence.
        QJsonObject r = call("git_unstage", {{"path", repo}, {"paths", QJsonArray{"typo.txt"}}});
        QVERIFY2(failed(r), qPrintable(text(r)));
        r = call("git_status", {{"path", repo + "/nowhere.txt"}});
        QVERIFY2(!json(r).value("path").toObject().value("state").toString().contains("as committed"), qPrintable(text(r)));
        r = call("git_log", {{"path", repo}, {"ref", "no-such-ref"}});
        QVERIFY2(failed(r), qPrintable(text(r)));
        r = call("git_stash", {{"path", repo}, {"action", "show"}, {"index", 5}});
        QVERIFY2(failed(r), qPrintable(text(r)));

        // A file named as a branch.
        QVERIFY(write(repo + "/main", "a file\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "a file named main"}).isNull());
        r = call("git_log", {{"path", repo}, {"ref", "main"}});
        QVERIFY2(!failed(r) && !json(r).value("commits").toArray().isEmpty(), qPrintable(text(r)));
        r = call("git_show", {{"path", repo}, {"commit", "main"}});
        QVERIFY2(!failed(r) && text(r).contains("a file named main"), qPrintable(text(r)));
        r = call("git_commit_action", {{"path", repo}, {"commit", "main"}, {"action", "reset"}, {"mode", "mixed"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));

        // A stash of new files alone shows them.
        QVERIFY(write(repo + "/only-new.txt", "stashed line\n"));
        QVERIFY(!failed(call("git_stash", {{"path", repo}, {"action", "push"}})));
        r = call("git_stash", {{"path", repo}, {"action", "show"}});
        QVERIFY2(text(r).contains("stashed line"), qPrintable(text(r)));
        QVERIFY(!failed(call("git_stash", {{"path", repo}, {"action", "drop"}})));

        // A rename, by the name the status gives it.
        QVERIFY(!gitIn(repo, {"mv", "a.txt", "renamed.txt"}).isNull());
        r = call("git_unstage", {{"path", repo}, {"paths", QJsonArray{"renamed.txt"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY2(json(r).value("staged").toArray().isEmpty(), qPrintable(text(r)));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        r = call("git_commit", {{"path", repo}, {"message", "renamed"}, {"paths", QJsonArray{"renamed.txt"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY2(json(r).value("staged").toArray().isEmpty(), qPrintable(text(r)));
        QVERIFY(gitIn(repo, {"ls-tree", "--name-only", "HEAD"}).split('\n').contains("renamed.txt"));
        QVERIFY(!gitIn(repo, {"ls-tree", "--name-only", "HEAD"}).split('\n').contains("a.txt"));

        // Blame cut: said.
        QByteArray many;
        for (int i = 0; i < 2100; ++i) many += "line\n";
        QVERIFY(write(repo + "/long.txt", many));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "long"}).isNull());
        r = call("git_blame", {{"path", repo + "/long.txt"}});
        QCOMPARE(json(r).value("lines").toArray().size(), 2000);
        QVERIFY2(json(r).contains("more"), "the cut is not said");

        // Unstage all before a first commit, with nothing staged.
        const QString fresh = canonical(dir.path()) + "/smaller-fresh";
        QVERIFY(QDir().mkpath(fresh));
        QVERIFY(init(fresh).ok());
        r = call("git_unstage", {{"path", fresh}, {"all", true}});
        QVERIFY2(!failed(r), qPrintable(text(r)));

        // A clone of a URL with a slash at its end: named for the repository.
        const QString bare = canonical(dir.path()) + "/slash.git";
        QVERIFY(!gitIn(canonical(dir.path()), {"init", "-q", "--bare", bare}).isNull());
        QVERIFY(!gitIn(repo, {"remote", "add", "up", bare}).isNull());
        QVERIFY(!gitIn(repo, {"push", "-q", "up", "HEAD:main"}).isNull());
        r = call("git_clone", {{"url", bare + "/"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY2(QFileInfo(QucsSettings.qucsWorkspaceDir.filePath("slash")).isDir(), qPrintable(text(r)));

        // A remote with a slash in its name: the local branch is the branch's.
        QVERIFY(!gitIn(repo, {"remote", "add", "my/remote", bare}).isNull());
        QVERIFY(!gitIn(repo, {"fetch", "-q", "my/remote"}).isNull());
        QVERIFY(!gitIn(repo, {"update-ref", "refs/remotes/my/remote/feature", "HEAD"}).isNull());
        r = call("git_branch", {{"path", repo}, {"action", "switch"}, {"name", "my/remote/feature"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(json(r).value("branch").toString(), QStringLiteral("feature"));
    }

    // ------------------------------------------------------------------
    // The check of those fixes.

    void aCommitTakesNoFileNobodyNamed()
    {
        // Renamed, and a new file made at the old name: that file stays out.
        const QString repo = makeRepo("renameover");
        QVERIFY(!repo.isEmpty());
        const QByteArray original = readAll(repo + "/a.txt");
        QVERIFY(!gitIn(repo, {"mv", "a.txt", "moved.txt"}).isNull());
        QVERIFY(write(repo + "/a.txt", "a new, unrelated file\n"));
        QJsonObject r = call("git_commit", {{"path", repo}, {"message", "r"}, {"paths", QJsonArray{"moved.txt"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(gitIn(repo, {"show", "HEAD:a.txt"}).toUtf8() + "\n", original);
        QVERIFY(gitIn(repo, {"ls-tree", "--name-only", "HEAD"}).split('\n').contains("moved.txt"));
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("a new, unrelated file\n"));

        // And by git::commit, as the windows' callers have it.
        const QString second = makeRepo("renameover2");
        QVERIFY(!gitIn(second, {"mv", "a.txt", "moved.txt"}).isNull());
        QVERIFY(write(second + "/a.txt", "a new, unrelated file\n"));
        QVERIFY(commit(second, "r", false, {"moved.txt"}).ok());
        QCOMPARE(gitIn(second, {"show", "HEAD:a.txt"}).toUtf8() + "\n", original);

        // A deletion staged, a new file much like it not staged yet: no rename
        // of the caller's. The file named goes alone.
        const QString third = makeRepo("unrelated");
        QVERIFY(!gitIn(third, {"rm", "-q", "--cached", "a.txt"}).isNull());
        QVERIFY(QFile::rename(third + "/a.txt", canonical(dir.path()) + "/set-aside.txt"));
        QVERIFY(write(third + "/similar.txt", original));
        r = call("git_commit", {{"path", third}, {"message", "similar"}, {"paths", QJsonArray{"similar.txt"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY2(gitIn(third, {"ls-tree", "--name-only", "HEAD"}).split('\n').contains("a.txt"), "the deletion nobody named came along");
    }

    void aRenameByItsFolderOrItsOldName()
    {
        const QString repo = makeRepo("renamefolder");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/o/x.txt", "the same text\nfor a rename\nto be seen\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "o"}).isNull());
        QVERIFY(QDir().mkpath(repo + "/n"));
        QVERIFY(!gitIn(repo, {"mv", "o/x.txt", "n/x.txt"}).isNull());
        // By its folder: unstaged whole, committed whole.
        QJsonObject r = call("git_unstage", {{"path", repo}, {"paths", QJsonArray{"n"}}});
        QVERIFY2(!failed(r) && json(r).value("staged").toArray().isEmpty(), qPrintable(text(r)));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        r = call("git_commit", {{"path", repo}, {"message", "moved"}, {"paths", QJsonArray{"n"}}});
        QVERIFY2(!failed(r) && json(r).value("staged").toArray().isEmpty(), qPrintable(text(r)));
        // By its old name: the other half comes with it.
        QVERIFY(!gitIn(repo, {"mv", "n/x.txt", "n/y.txt"}).isNull());
        r = call("git_commit", {{"path", repo}, {"message", "moved again"}, {"paths", QJsonArray{"n/x.txt"}}});
        QVERIFY2(!failed(r) && json(r).value("staged").toArray().isEmpty(), qPrintable(text(r)));
        QVERIFY(gitIn(repo, {"ls-tree", "-r", "--name-only", "HEAD"}).split('\n').contains("n/y.txt"));
    }

    void aFailedActionSaysItFailed()
    {
        // A merge under way, nothing in conflict: not "nothing to apply".
        const QString repo = makeRepo("failedaction");
        QVERIFY(!repo.isEmpty());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "-b", "side"}).isNull());
        QVERIFY(write(repo + "/s.txt", "s\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "side"}).isNull());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "main"}).isNull());
        QVERIFY(write(repo + "/m.txt", "m\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "main"}).isNull());
        gitIn(repo, {"merge", "-q", "--no-commit", "--no-ff", "side"});
        QCOMPARE(read(repo).operation, QStringLiteral("merge"));
        for (const char* action : {"cherry_pick", "revert"}) {
            QJsonObject r = call("git_commit_action", {{"path", repo}, {"commit", "nosuchcommit"}, {"action", action}});
            QVERIFY2(failed(r), qPrintable(QString(action) + ": " + text(r)));
            QVERIFY(!text(r).contains("nothing to apply"));
        }
        QVERIFY(!failed(call("git_abort", {{"path", repo}})));
        // Files in conflict from before: a bad commit is no conflict of its own.
        QVERIFY(!gitIn(repo, {"checkout", "-q", "-b", "other", "main~1"}).isNull());
        QVERIFY(write(repo + "/m.txt", "other\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "other"}).isNull());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "main"}).isNull());
        QVERIFY(!run(repo, {"merge", "--no-edit", "other"}).ok());
        QVERIFY(read(repo).conflictCount() > 0);
        for (const char* action : {"reset", "check_out"}) {
            QJsonObject r = call("git_commit_action", {{"path", repo}, {"commit", "nosuchcommit"}, {"action", action}});
            QVERIFY2(failed(r), qPrintable(QString(action) + ": " + text(r)));
        }
        QVERIFY(!failed(call("git_abort", {{"path", repo}})));
        // A cherry-pick already stopped, with nothing to apply: another's failure is that one's.
        QVERIFY(write(repo + "/s.txt", "s\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "s, by hand"}).isNull());
        QVERIFY(text(call("git_commit_action", {{"path", repo}, {"commit", "side"}, {"action", "cherry_pick"}})).contains("nothing to apply"));
        QCOMPARE(read(repo).operation, QStringLiteral("cherry-pick"));
        const QJsonObject again = call("git_commit_action", {{"path", repo}, {"commit", "nosuchcommit"}, {"action", "cherry_pick"}});
        QVERIFY2(failed(again), qPrintable(text(again)));
        QVERIFY(!text(again).contains("nothing to apply"));
    }

    void aConflictIsFoundByEitherSpelling()
    {
#ifndef Q_OS_MACOS
        QSKIP("two names on other systems' disks");
#else
        const QString repo = makeRepo("spellings");
        QVERIFY(!repo.isEmpty());
        const QString composed = QStringLiteral("café.txt"), decomposed = QStringLiteral("café.txt");
        const QString emojiComposed = QStringLiteral("café\U0001f600.txt"), emojiDecomposed = QStringLiteral("café\U0001f600.txt");
        const QStringList names{composed, emojiDecomposed, "Amp.txt"};
        for (const QString& n : names) QVERIFY(write(repo + "/" + n, "base\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "base"}).isNull());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "-b", "theirs"}).isNull());
        for (const QString& n : names) QVERIFY(write(repo + "/" + n, "theirs\n"));
        QVERIFY(!gitIn(repo, {"commit", "-q", "-a", "-m", "theirs"}).isNull());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "main"}).isNull());
        for (const QString& n : names) QVERIFY(write(repo + "/" + n, "ours\n"));
        QVERIFY(!gitIn(repo, {"commit", "-q", "-a", "-m", "ours"}).isNull());
        QVERIFY(!run(repo, {"merge", "--no-edit", "theirs"}).ok());
        QCOMPARE(read(repo).conflictCount(), 3);
        for (const QString& given : {decomposed, emojiComposed, QStringLiteral("amp.txt")}) {
            QJsonObject r = call("git_resolve", {{"path", repo + "/" + given}, {"action", "take_theirs"}});
            QVERIFY2(!failed(r), qPrintable(given + ": " + text(r)));
        }
        QCOMPARE(read(repo).conflictCount(), 0);
#endif
    }

    void aBothAddedConflictDiscardedKeepsTheBranchsFile()
    {
        const QString repo = makeRepo("bothadded");
        QVERIFY(!repo.isEmpty());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "-b", "theirs"}).isNull());
        QVERIFY(write(repo + "/new.txt", "theirs\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "theirs"}).isNull());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "main"}).isNull());
        QVERIFY(write(repo + "/new.txt", "mine\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "mine"}).isNull());
        QVERIFY(!run(repo, {"merge", "--no-edit", "theirs"}).ok());
        QJsonObject r = call("git_discard", {{"path", repo}, {"paths", QJsonArray{"new.txt"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(readAll(repo + "/new.txt"), QByteArray("mine\n"));
        QVERIFY(gitIn(repo, {"status", "--porcelain"}).isEmpty());
    }

    void skippingAsksFirst()
    {
        QVERIFY(control->irreversible("git_continue", {{"skip", true}}));
        QVERIFY(!control->irreversible("git_continue", QJsonObject{}));
        // The Git menu's: "No" leaves what was merged by hand.
        const QString repo = makeRepo("skipasks");
        QVERIFY(!repo.isEmpty());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "-b", "side"}).isNull());
        QVERIFY(write(repo + "/a.txt", "side\n"));
        QVERIFY(!gitIn(repo, {"commit", "-q", "-a", "-m", "side"}).isNull());
        const QString hash = gitIn(repo, {"rev-parse", "HEAD"});
        QVERIFY(!gitIn(repo, {"checkout", "-q", "main"}).isNull());
        QVERIFY(write(repo + "/a.txt", "main\n"));
        QVERIFY(!gitIn(repo, {"commit", "-q", "-a", "-m", "main"}).isNull());
        QVERIFY(!cherryPick(repo, hash).ok());
        QVERIFY(write(repo + "/a.txt", "by hand\n"));
        QVERIFY(!gitIn(repo, {"add", "a.txt"}).isNull());
        answerBox("gitSkipQuestion", "Cancel");
        Commands::instance()->continueOperation(repo, true);
        QCOMPARE(read(repo).operation, QStringLiteral("cherry-pick"));
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("by hand\n"));
        answerBox("gitSkipQuestion", "Skip");
        Commands::instance()->continueOperation(repo, true);
        QCOMPARE(read(repo).operation, QString());
    }

    void theCheckSmallerOnes()
    {
        // A folder and a file in it, given together: the folder whole.
        const QString repo = makeRepo("smaller3");
        QVERIFY(!repo.isEmpty());
        for (const QJsonArray& paths : {QJsonArray{"new", "new/x"}, QJsonArray{".", "new/x"}}) {
            QVERIFY(write(repo + "/new/x", "x\n"));
            QVERIFY(write(repo + "/new/y", "y\n"));
            QJsonObject r = call("git_discard", {{"path", repo}, {"paths", paths}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            QVERIFY2(!QFileInfo::exists(repo + "/new/y"), "the rest of the folder stayed");
            QVERIFY(!QFileInfo::exists(repo + "/new/x"));
        }
#ifdef Q_OS_MACOS
        // Unstaged in another case of the name, as discard and status take it.
        if (QFileInfo::exists(repo + "/A.TXT")) {
            QVERIFY(write(repo + "/a.txt", "edit\n"));
            QVERIFY(!gitIn(repo, {"add", "a.txt"}).isNull());
            QJsonObject r = call("git_unstage", {{"path", repo}, {"paths", QJsonArray{"A.TXT"}}});
            QVERIFY2(!failed(r), qPrintable(text(r)));
            QVERIFY(json(r).value("staged").toArray().isEmpty());
            QVERIFY(!gitIn(repo, {"checkout", "--", "a.txt"}).isNull());
        }
#endif
        // A name is as given however it is given: "a.txt " is no a.txt.
        QVERIFY(write(repo + "/a.txt", "edit\n"));
        QVERIFY(failed(call("git_stage", {{"path", repo}, {"paths", QJsonArray{"a.txt "}}})));
        QVERIFY(failed(call("git_stage", {{"paths", QJsonArray{repo + "/a.txt "}}})));
        QVERIFY(!gitIn(repo, {"checkout", "--", "a.txt"}).isNull());
        // Nothing to skip in a merge: said, as an error.
        QVERIFY(!gitIn(repo, {"checkout", "-q", "-b", "side"}).isNull());
        QVERIFY(write(repo + "/a.txt", "side\n"));
        QVERIFY(!gitIn(repo, {"commit", "-q", "-a", "-m", "side"}).isNull());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "main"}).isNull());
        QVERIFY(write(repo + "/a.txt", "main\n"));
        QVERIFY(!gitIn(repo, {"commit", "-q", "-a", "-m", "main"}).isNull());
        QVERIFY(!run(repo, {"merge", "--no-edit", "side"}).ok());
        QJsonObject r = call("git_continue", {{"path", repo}, {"skip", true}});
        QVERIFY2(failed(r), qPrintable(text(r)));
    }

    // New Worktree...: a second folder of the repository, on a branch of its
    // own, from the File Browser's Git menu, the file's, History's.
    void aWorktreeFromTheMenus()
    {
        const QString repo = makeRepo("trees");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/a.txt", "one\ntwo\nthree\nfour\n"));
        QVERIFY(commit(repo, "four", false, {repo + "/a.txt"}).ok());
        QVERIFY(write(repo + "/b.txt", "not committed\n"));
        Commands* commands = Commands::instance();
        QSignalSpy shown(commands, &Commands::showFolderRequested);
        const auto made = [commands] { QTRY_VERIFY_WITH_TIMEOUT(commands->runningJob() == nullptr, 120000); };
        const auto trees = [&] { return gitIn(repo, {"worktree", "list", "--porcelain"}).count("worktree "); };
        QMenu entry;
        commands->fillEntryMenu(&entry, {repo});
        QAction* a = entry.findChild<QAction*>("gitNewWorktree");
        QVERIFY(a != nullptr && a->isEnabled());
        QMenu file;
        commands->fillFileMenu(&file, repo + "/a.txt");
        QVERIFY(file.findChild<QAction*>("gitNewWorktree") != nullptr && file.findChild<QAction*>("gitNewWorktree")->isEnabled());

        // Cancel: nothing.
        answerWorktree("never", {}, true);
        a->trigger();
        QCOMPARE(trees(), 1);
        QVERIFY(gitIn(repo, {"branch", "--list", "never"}).isEmpty());

        // A new branch, beside the repository, named for it; this folder as it was.
        QCOMPARE(worktreeFolder(repo, "topic/one"), repo + "-topic-one");
        answerWorktree("topic/one");
        a->trigger();
        made();
        const QString one = repo + "-topic-one";
        QCOMPARE(read(one).branch, QStringLiteral("topic/one"));
        QCOMPARE(readAll(one + "/a.txt"), QByteArray("one\ntwo\nthree\nfour\n"));
        QCOMPARE(readAll(one + "/b.txt"), QByteArray("bee\n"));   // (as committed: the change here stays here)
        QCOMPARE(read(repo).branch, QStringLiteral("main"));
        QCOMPARE(readAll(repo + "/b.txt"), QByteArray("not committed\n"));
        QCOMPARE(trees(), 2);
        QVERIFY(!shown.isEmpty());
        QCOMPARE(canonical(shown.last().first().toString()), one);
        QCOMPARE(worktreeFolder(repo, "topic/one"), repo + "-topic-one-2");   // (taken now)

        // A branch there already, as it is, in a folder named.
        QVERIFY(!gitIn(repo, {"branch", "old", "main~1"}).isNull());
        const QString named = canonical(dir.path()) + "/elsewhere/old tree";
        answerWorktree("old", named);
        a->trigger();
        made();
        QCOMPARE(read(named).branch, QStringLiteral("old"));
        QCOMPARE(readAll(named + "/a.txt"), QByteArray("one\ntwo\nthree\n"));
        QCOMPARE(trees(), 3);

        // Refused, nothing made: the branch checked out here; a name that is no
        // branch's; a folder inside the repository; one in use by git already.
        {
            misc::ErrorCapture errors;
            answerWorktree("main");   // (the window's button is off for it)
            a->trigger();
            QVERIFY2(errors.errors().isEmpty(), qPrintable(errors.errors().join('\n')));
            QCOMPARE(trees(), 3);
            answerWorktree("no good");
            a->trigger();
            QCOMPARE(errors.errors().size(), 1);
            QVERIFY2(errors.errors().last().contains("cannot be a branch's name"), qPrintable(errors.errors().last()));
            answerWorktree("inside", repo + "/sub");
            a->trigger();
            QCOMPARE(errors.errors().size(), 2);
            QVERIFY2(errors.errors().last().contains("inside the repository"), qPrintable(errors.errors().last()));
            QVERIFY(!QFileInfo::exists(repo + "/sub"));
            answerWorktree("topic/one", repo + "-again");   // (checked out in the first)
            a->trigger();
            made();
            QCOMPARE(errors.errors().size(), 3);
            QVERIFY2(errors.errors().last().contains("already"), qPrintable(errors.errors().last()));
        }
        QCOMPARE(trees(), 3);
        QVERIFY(gitIn(repo, {"branch", "--list", "no good", "inside"}).isEmpty());

        // History's New Worktree Here...: a new branch at that commit.
        HistoryView history(repo);
        const int first = history.model()->rowOf(log(repo).value(1).hash);
        QVERIFY(first >= 0);
        QMenu* menu = history.menuFor(first);
        QVERIFY(menu != nullptr);
        QAction* here = menu->findChild<QAction*>("gitWorktreeHere");
        QVERIFY(here != nullptr);
        QString atFirst;
        onWorktreeWindow([&atFirst](QDialog* d) {
            d->findChild<QComboBox*>("gitWorktreeBranch")->setCurrentText("at-first");
            atFirst = d->findChild<QLabel*>("gitWorktreeNote")->text();
            d->accept();
        });
        here->trigger();
        made();
        delete menu;
        QCOMPARE(atFirst, QStringLiteral("A new branch at-first, at %1.").arg(log(repo).value(1).hash.left(7)));
        QCOMPARE(gitIn(repo + "-at-first", {"rev-parse", "HEAD"}), log(repo).value(1).hash);
        QCOMPARE(read(repo + "-at-first").branch, QStringLiteral("at-first"));

        // Before a first commit there is nothing to check out.
        const QString empty = canonical(dir.path()) + "/no-commit";
        QVERIFY(QDir().mkpath(empty));
        QVERIFY(!gitIn(empty, {"init", "-q"}).isNull());
        QMenu none;
        commands->fillEntryMenu(&none, {empty});
        QVERIFY(none.findChild<QAction*>("gitNewWorktree") != nullptr && !none.findChild<QAction*>("gitNewWorktree")->isEnabled());
    }

    // New Worktree...: a remote's branch followed;
    // a folder inside the repository by another spelling; '~'; the folder
    // before a branch; Claude's Git menu as it would open.
    void aWorktreeAsTheCheckFoundIt()
    {
        const QString repo = makeRepo("treecheck");
        QVERIFY(!repo.isEmpty());
        Commands* commands = Commands::instance();
        const auto made = [commands] { QTRY_VERIFY_WITH_TIMEOUT(commands->runningJob() == nullptr, 120000); };
        const auto trees = [&] { return gitIn(repo, {"worktree", "list", "--porcelain"}).count("worktree "); };
        // A branch on a remote alone, with a commit main has not; a name two remotes have.
        QVERIFY(!gitIn(repo, {"remote", "add", "origin", canonical(dir.path()) + "/nowhere.git"}).isNull());
        QVERIFY(!gitIn(repo, {"remote", "add", "other", canonical(dir.path()) + "/elsewhere.git"}).isNull());
        QVERIFY(!gitIn(repo, {"config", "branch.autoSetupMerge", "false"}).isNull());   // (followed because it was asked, not by default)
        QVERIFY(!gitIn(repo, {"checkout", "-q", "-b", "scratch"}).isNull());
        QVERIFY(write(repo + "/f.txt", "the remote's work\n"));
        QVERIFY(!gitIn(repo, {"add", "f.txt"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "remote work"}).isNull());
        const QString theirs = gitIn(repo, {"rev-parse", "HEAD"});
        QVERIFY(!gitIn(repo, {"update-ref", "refs/remotes/origin/feature", theirs}).isNull());
        QVERIFY(!gitIn(repo, {"update-ref", "refs/remotes/origin/dup", theirs}).isNull());
        QVERIFY(!gitIn(repo, {"update-ref", "refs/remotes/other/dup", "main"}).isNull());
        QVERIFY(!gitIn(repo, {"checkout", "-q", "main"}).isNull());
        QVERIFY(!gitIn(repo, {"branch", "-q", "-D", "scratch"}).isNull());
        Tracker::instance()->readNow(repo);

        // Before a branch is chosen the folder says nothing (not "<repo>-2").
        QString before = "unread";
        onWorktreeWindow([&before](QDialog* d) {
            before = d->findChild<QLineEdit*>("gitWorktreeFolder")->text();
            d->reject();
        });
        commands->newWorktree(repo);
        QCOMPARE(before, QString());

        // feature: the remote's, followed - not a new branch at main.
        QString said;
        onWorktreeWindow([&said](QDialog* d) {
            d->findChild<QComboBox*>("gitWorktreeBranch")->setCurrentText("feature");
            said = d->findChild<QLabel*>("gitWorktreeNote")->text();
            d->accept();
        });
        commands->newWorktree(repo);
        made();
        QVERIFY2(said.contains("origin/feature"), qPrintable(said));
        const QString feature = repo + "-feature";
        QCOMPARE(gitIn(feature, {"rev-parse", "HEAD"}), theirs);
        QCOMPARE(read(feature).branch, QStringLiteral("feature"));
        QCOMPARE(gitIn(repo, {"rev-parse", "--abbrev-ref", "feature@{upstream}"}), QStringLiteral("origin/feature"));
        QCOMPARE(readAll(feature + "/f.txt"), QByteArray("the remote's work\n"));
        QCOMPARE(trees(), 2);
        // A name two remotes have, or a remote's branch with a local one of its name: nothing made.
        {
            misc::ErrorCapture errors;   // (the window's button is off for both)
            answerWorktree("dup");
            commands->newWorktree(repo);
            answerWorktree("origin/feature");
            commands->newWorktree(repo);
            made();
            QVERIFY2(errors.errors().isEmpty(), qPrintable(errors.errors().join('\n')));
        }
        QCOMPARE(trees(), 2);
        QVERIFY(gitIn(repo, {"branch", "--list", "dup"}).isEmpty());
        // other/dup chosen whole: followed.
        answerWorktree("other/dup");
        commands->newWorktree(repo);
        made();
        QCOMPARE(gitIn(repo, {"rev-parse", "--abbrev-ref", "dup@{upstream}"}), QStringLiteral("other/dup"));
        QCOMPARE(trees(), 3);

        // Inside the repository by another spelling: another case of its
        // name (on a disk that ignores case), a link to it.
        {
            misc::ErrorCapture errors;
            const QString upper = QFileInfo(repo).absolutePath() + "/" + QFileInfo(repo).fileName().toUpper();
            int refusals = 0;
            if (QFileInfo::exists(upper)) {
                answerWorktree("in-case", upper + "/wt");
                commands->newWorktree(repo);
                QCOMPARE(errors.errors().size(), ++refusals);
                QVERIFY2(errors.errors().last().contains("inside the repository"), qPrintable(errors.errors().last()));
            }
#ifndef Q_OS_WIN
            const QString link = canonical(dir.path()) + "/link-to-treecheck";
            QVERIFY(QFile::link(repo, link));
            answerWorktree("in-link", link + "/deeper/wt");
            commands->newWorktree(repo);
            QCOMPARE(errors.errors().size(), ++refusals);
            QVERIFY2(errors.errors().last().contains("inside the repository"), qPrintable(errors.errors().last()));
#endif
            QCOMPARE(trees(), 3);
            QVERIFY(!QFileInfo::exists(repo + "/wt") && !QFileInfo::exists(repo + "/deeper"));
        }

#ifdef Q_OS_UNIX
        // '~': the home folder (one of this test's own).
        const QByteArray home = qgetenv("HOME");
        const QString ownHome = canonical(dir.path()) + "/home";
        QVERIFY(QDir().mkpath(ownHome));
        qputenv("HOME", QFile::encodeName(ownHome));
        answerWorktree("at-home", "~/trees/at-home");
        commands->newWorktree(repo);
        made();
        qputenv("HOME", home);
        QCOMPARE(read(ownHome + "/trees/at-home").branch, QStringLiteral("at-home"));
        QVERIFY(!QFileInfo::exists(QFileInfo(repo).absolutePath() + "/~"));
#endif

        // Claude's Git menu as the window's user would find it: from a file
        // in no repository to one in a repository, New Worktree is on;
        // then before a first commit, off - with no menu opened between.
        QMenu* git = app->gitMenuWidget();
        QVERIFY(git != nullptr);
        const QString loose = canonical(dir.path()) + "/plain/loose-tree.txt";
        QVERIFY(write(loose, "loose\n"));
        QVERIFY(app->gotoPage(loose));
        emit git->aboutToShow();
        QVERIFY(!git->findChild<QAction*>("gitNewWorktree")->isEnabled());
        QVERIFY(app->gotoPage(repo + "/a.txt"));
        answerWorktree("from-claude");
        QJsonObject r = call("trigger_action", {{"action", "Git > New Worktree..."}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        made();
        QCOMPARE(read(repo + "-from-claude").branch, QStringLiteral("from-claude"));
        const QString empty = canonical(dir.path()) + "/treeless";
        QVERIFY(QDir().mkpath(empty));
        QVERIFY(!gitIn(empty, {"init", "-q"}).isNull());
        QVERIFY(write(empty + "/n.txt", "n\n"));
        QVERIFY(app->gotoPage(empty + "/n.txt"));
        r = call("list_actions", {{"search", "New Worktree"}});
        QVERIFY2(text(r).contains("\"enabled\":false"), qPrintable(text(r)));
        QVERIFY(app->gotoPage(repo + "/a.txt"));   // (on again, unopened, for trigger_action to find off)
        r = call("list_actions", {{"search", "New Worktree"}});
        QVERIFY2(text(r).contains("\"enabled\":true"), qPrintable(text(r)));
        QVERIFY(app->gotoPage(empty + "/n.txt"));
        r = call("trigger_action", {{"action", "Git > New Worktree..."}});
        QVERIFY2(failed(r) && text(r).contains("cannot be used now"), qPrintable(text(r)));
        for (QucsDoc* doc : app->allDocuments()) doc->setDocChanged(false);
        app->closeAllFiles();
    }

    // New Worktree... again: Choose... - a name taken
    // in the folder picked, and picked before a branch; set_dialog typing
    // into the branch's list; Claude's Git menu at once for a repository
    // made elsewhere; the File Browser's Git submenu read by context_menu.
    void aWorktreeAsTheRecheckFoundIt()
    {
        const QString repo = makeRepo("recheck");
        QVERIFY(!repo.isEmpty());
        const QString name = QFileInfo(repo).fileName();
        Commands* commands = Commands::instance();
        const auto made = [commands] { QTRY_VERIFY_WITH_TIMEOUT(commands->runningJob() == nullptr, 120000); };
        const QString picked = canonical(dir.path()) + "/picked";
        QVERIFY(QDir().mkpath(picked));

        // Choose... before a branch: the folder still says nothing (not
        // "<repo>-2"), and follows the branch typed after, in the folder picked.
        QString first, after, hint;
        onWorktreeWindow([&](QDialog* d) {
            auto* folder = d->findChild<QLineEdit*>("gitWorktreeFolder");
            answerFolder(picked);
            d->findChild<QPushButton*>("gitWorktreeChoose")->click();
            first = folder->text();
            hint = folder->placeholderText();
            d->findChild<QComboBox*>("gitWorktreeBranch")->setCurrentText("late");
            after = QDir::fromNativeSeparators(folder->text());
            d->accept();
        });
        commands->newWorktree(repo);
        made();
        QCOMPARE(first, QString());
        QVERIFY2(hint.contains(QDir::toNativeSeparators(picked)), qPrintable(hint));
        QCOMPARE(after, picked + "/" + name + "-late");
        QCOMPARE(read(picked + "/" + name + "-late").branch, QStringLiteral("late"));

        // A name taken in the folder picked (not beside the repository): one not there.
        QVERIFY(write(picked + "/" + name + "-taken/file.txt", "here first\n"));
        QString chosen;
        onWorktreeWindow([&](QDialog* d) {
            d->findChild<QComboBox*>("gitWorktreeBranch")->setCurrentText("taken");
            answerFolder(picked);
            d->findChild<QPushButton*>("gitWorktreeChoose")->click();
            chosen = QDir::fromNativeSeparators(d->findChild<QLineEdit*>("gitWorktreeFolder")->text());
            d->accept();
        });
        {
            misc::ErrorCapture errors;
            commands->newWorktree(repo);
            made();
            QVERIFY2(errors.errors().isEmpty(), qPrintable(errors.errors().join('\n')));
        }
        QCOMPARE(chosen, picked + "/" + name + "-taken-2");
        QCOMPARE(read(chosen).branch, QStringLiteral("taken"));
        QCOMPARE(readAll(picked + "/" + name + "-taken/file.txt"), QByteArray("here first\n"));

        // set_dialog types into the branch's list: "dup" is not origin/dup,
        // MAIN not origin/main, upper not Upper, and nothing not the first item.
        QVERIFY(!gitIn(repo, {"remote", "add", "origin", canonical(dir.path()) + "/nowhere-recheck.git"}).isNull());
        QVERIFY(!gitIn(repo, {"update-ref", "refs/remotes/origin/dup", "main"}).isNull());
        QVERIFY(!gitIn(repo, {"update-ref", "refs/remotes/origin/main", "main"}).isNull());
        QVERIFY(!gitIn(repo, {"branch", "Upper"}).isNull());
        Tracker::instance()->readNow(repo);
        QVERIFY(app->gotoPage(repo + "/a.txt"));
        QStringList values;
        QJsonObject cancelled;
        // (Answered once the window is up - not at 800 ms -, by an answerer
        // of this function's, gone with it when it ends. The test object's timer outlived a failure below and ran
        // in the next function, into these locals: a SIGSEGV there.)
        onWorktreeWindow([&](QDialog*) {
            for (const char* typed : {"dup", "MAIN", "upper", ""}) {
                call("set_dialog", {{"set", QJsonArray{QJsonObject{{"control", "Branch"}, {"value", typed}}}}});
                for (const QJsonValue& c : json(call("get_dialog")).value("controls").toArray())
                    if (c.toObject().value("label").toString() == "Branch") values << c.toObject().value("value").toString();
            }
            cancelled = call("set_dialog", {{"press", "Cancel"}});
        });
        QJsonObject r = call("trigger_action", {{"action", "Git > New Worktree..."}}, 120000);
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QTRY_VERIFY_WITH_TIMEOUT(!cancelled.isEmpty(), 10000);
        QCOMPARE(values, (QStringList{"dup", "MAIN", "upper", ""}));

        // A repository made elsewhere a moment ago: New Worktree on at once.
        const QString elsewhere = canonical(dir.path()) + "/made-elsewhere";
        QVERIFY(write(elsewhere + "/x.txt", "x\n"));
        QVERIFY(app->gotoPage(elsewhere + "/x.txt"));
        r = call("list_actions", {{"search", "New Worktree"}});
        QVERIFY2(text(r).contains("\"enabled\":false"), qPrintable(text(r)));   // (none yet - and so remembered)
        QVERIFY(Tracker::instance()->repositoryOf(elsewhere) == nullptr);
        QVERIFY(!gitIn(elsewhere, {"init", "-q"}).isNull());
        QVERIFY(!gitIn(elsewhere, {"add", "x.txt"}).isNull());
        QVERIFY(!gitIn(elsewhere, {"commit", "-q", "-m", "x"}).isNull());
        r = call("list_actions", {{"search", "New Worktree"}});
        QVERIFY2(text(r).contains("\"enabled\":true"), qPrintable(text(r)));

        // A file chosen in a folder that is then left is not among those
        // Copy and the File Browser's menu are for: out of sight, it was
        // taken with the one right-clicked.
        const QString onFile = repo + "/a.txt";
        const QString decoy = canonical(dir.path()) + "/decoy";
        QVERIFY(write(decoy + "/a.txt", "not this one\n"));
        FileBrowser* fb = app->fileBrowserPanel();
        fb->setView(FileBrowser::View::List);
        fb->setLocation(decoy);
        QTRY_VERIFY_WITH_TIMEOUT(fb->indexOf(decoy + "/a.txt").isValid(), 10000);
        fb->currentView()->selectionModel()->select(fb->indexOf(decoy + "/a.txt"), QItemSelectionModel::Select | QItemSelectionModel::Rows);
        QVERIFY2(fb->selectedPaths().contains(decoy + "/a.txt"), qPrintable(fb->selectedPaths().join(", ")));
        fb->setLocation(repo);
        QTRY_VERIFY_WITH_TIMEOUT(fb->indexOf(onFile).isValid(), 10000);
        QVERIFY2(fb->selectedPaths().isEmpty(), qPrintable(fb->selectedPaths().join(", ")));

        // The File Browser's Git submenu, filled as it opens: context_menu
        // lists it - on that file, not the one of its name current in the
        // folder shown before (in the Columns view too).
        fb->setView(FileBrowser::View::Columns);
        fb->setLocation(decoy);
        QTRY_VERIFY_WITH_TIMEOUT((fb->selectPath(decoy + "/a.txt"), canonical(fb->pathOf(fb->currentView()->currentIndex())) == decoy + "/a.txt"), 10000);
        r = call("context_menu", {{"on", QJsonObject{{"file", onFile}}}});
        QVERIFY2(!failed(r) && text(r).contains("\"Git > New Worktree\""), qPrintable(text(r)));
        // ... and chooses New Worktree... from it.
        fb->setView(FileBrowser::View::List);
        answerWorktree("from-browser");
        r = call("context_menu", {{"on", QJsonObject{{"file", onFile}}}, {"choose", "Git > New Worktree"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(repo + "-from-browser/.git"), 120000);   // (chosen as the menu would: after the call)
        made();
        QCOMPARE(read(repo + "-from-browser").branch, QStringLiteral("from-browser"));
        for (QucsDoc* doc : app->allDocuments()) doc->setDocChanged(false);
        app->closeAllFiles();
    }

    // A job's progress window is its own (under load): a job over within 600 ms and freed, the next begun
    // before that moment, at the address the first was freed from, and
    // running past it - the first's timer took the second for itself and
    // opened a window that nothing closed, waiting for an answer.
    void aJobsProgressWindowIsItsOwn()
    {
        const QString repo = makeRepo("progress");
        QVERIFY(!repo.isEmpty());
        const QString shim = canonical(dir.path()) + "/slow-git.sh";
        QVERIFY(write(shim, "#!/bin/sh\nif [ \"$1\" = --slowly ]; then shift; sleep 1; fi\nexec '"
                                + QFile::encodeName(QStandardPaths::findExecutable("git")) + "' \"$@\"\n"));
        QVERIFY(QFile::setPermissions(shim, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        qputenv("QUCS_GIT", QFile::encodeName(shim));
        const auto unset = qScopeGuard([] { qunsetenv("QUCS_GIT"); });
        Commands* commands = Commands::instance();
        const auto progress = [] {
            QStringList titles;
            for (QWidget* w : QApplication::topLevelWidgets())
                if (w->objectName() == QLatin1String("gitProgress") && w->isVisible()) titles << w->windowTitle();
            return titles;
        };
        int tried = 0, reused = 0;
        for (int i = 0; i < 4; ++i) {
            QElapsedTimer clock;
            clock.start();
            commands->runJob(repo, {"rev-parse", "HEAD"}, "First", [](const Result&) {});
            QPointer<Job> first = commands->runningJob();
            QVERIFY(first != nullptr);
            const quintptr at = quintptr(first.data());
            QTRY_VERIFY_WITH_TIMEOUT(first.isNull(), 60000);   // (over, and freed)
            if (clock.elapsed() > 400) continue;   // (its own window's moment passed: not the case)
            ++tried;
            commands->runJob(repo, {"--slowly", "rev-parse", "HEAD"}, "Second", [](const Result&) {});
            if (quintptr(commands->runningJob()) == at) ++reused;
            // At most its own window while it runs, never the first's.
            while (commands->runningJob() != nullptr) {
                const QStringList shown = progress();
                QVERIFY2(!shown.contains("First") && shown.size() <= 1, qPrintable(shown.join(", ")));
                QTest::qWait(20);
            }
            // None once it is over, and nothing waiting for an answer.
            QVERIFY2(progress().isEmpty(), qPrintable(progress().join(", ")));
            QVERIFY(QApplication::activeModalWidget() == nullptr);
        }
        qInfo("%d of %d second jobs at the first's address", reused, tried);
    }

    // A look whose filters' guard cannot be told (git's question to it
    // unanswered, as on a busy machine): Claude is told why, and the
    // repository's filter does not run.
    void claudeIsToldALookWasNotGuarded()
    {
        const QString repo = makeRepo("unguarded");
        QVERIFY(!repo.isEmpty());
        const QString marks = canonical(dir.path()) + "/unguarded-marks";
        QVERIFY(QDir().mkpath(marks));
        const QString filter = marks + "/clean.sh";
        QVERIFY(write(filter, "#!/bin/sh\necho ran >> '" + QFile::encodeName(marks) + "/ran'\ncat\n"));
        QVERIFY(QFile::setPermissions(filter, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY(write(repo + "/.gitattributes", "*.txt filter=evil\n"));
        QVERIFY(!gitIn(repo, {"add", "-A"}).isNull());
        QVERIFY(!gitIn(repo, {"commit", "-q", "-m", "attributes"}).isNull());
        QVERIFY(!gitIn(repo, {"config", "filter.evil.clean", filter}).isNull());
        QVERIFY(write(repo + "/a.txt", "changed\n"));
        const QString shim = marks + "/git.sh";
        QVERIFY(write(shim, "#!/bin/sh\nfor a in \"$@\"; do\n  [ \"$a\" = --get-regexp ] && kill -9 $$\ndone\nexec '"
                                + QFile::encodeName(QStandardPaths::findExecutable("git")) + "' \"$@\"\n"));
        QVERIFY(QFile::setPermissions(shim, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        qputenv("QUCS_GIT", QFile::encodeName(shim));
        const QJsonObject st = call("git_status", {{"path", repo}});
        const QJsonObject df = call("git_diff", {{"path", repo}});
        qunsetenv("QUCS_GIT");
        QVERIFY2(failed(st) && text(st).contains("filters"), qPrintable(text(st)));
        QVERIFY2(text(df).contains("filters") && !text(df).contains("+changed"), qPrintable(text(df)));
        QVERIFY2(!QFileInfo::exists(marks + "/ran"), "a look ran the repository's filter");
        // Answered again (a moment after): looked at, guarded.
        QTest::qWait(3200);
        QJsonObject again = call("git_status", {{"path", repo}});
        QVERIFY2(!failed(again) && text(again).contains("a.txt"), qPrintable(text(again)));
        QVERIFY(!QFileInfo::exists(marks + "/ran"));
    }

    void claudesGitTools()
    {
        const QString repo = makeRepo("claude");
        QVERIFY(!repo.isEmpty());
        QVERIFY(write(repo + "/a.txt", "one\nTWO\nthree\n"));
        QVERIFY(write(repo + "/new.txt", "new\n"));
        const QString plain = canonical(dir.path()) + "/claude-plain";
        QVERIFY(QDir().mkpath(plain));

        // No repository: said, with what makes one.
        QJsonObject r = call("git_status", {{"path", plain}});
        QVERIFY(failed(r));
        QVERIFY2(text(r).contains("is in no git repository") && text(r).contains("git_init"), qPrintable(text(r)));

        r = call("git_status", {{"path", repo + "/a.txt"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QJsonObject s = json(r);
        QCOMPARE(s.value("branch").toString(), QStringLiteral("main"));
        QCOMPARE(canonical(s.value("repository").toString()), repo);
        QCOMPARE(pathsIn(s.value("not staged").toArray()), QStringList({"a.txt"}));
        QCOMPARE(s.value("not staged").toArray().first().toObject().value("state").toString(), QStringLiteral("modified"));
        QCOMPARE(pathsIn(s.value("untracked").toArray()), QStringList({"new.txt"}));
        QVERIFY(s.value("staged").toArray().isEmpty());
        QCOMPARE(s.value("path").toObject().value("state").toString(), QStringLiteral("Modified, not staged"));
        QVERIFY(!s.contains("clean"));

        r = call("git_diff", {{"path", repo}});
        QVERIFY(text(r).contains("+TWO") && text(r).contains("+new"));
        QVERIFY(text(call("git_diff", {{"path", repo}, {"of", "staged"}})).startsWith("No changes"));
        QVERIFY(failed(call("git_diff", {{"path", repo}, {"of", "everything"}})));

        // Stage: paths relative to the repository named.
        QVERIFY(failed(call("git_stage", {{"path", repo}})));   // which files?
        r = call("git_stage", {{"path", repo}, {"paths", QJsonArray{"a.txt"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(pathsIn(json(r).value("staged").toArray()), QStringList({"a.txt"}));
        QVERIFY(text(call("git_diff", {{"path", repo}, {"of", "staged"}})).contains("+TWO"));
        r = call("git_unstage", {{"path", repo}, {"all", true}});
        QVERIFY(json(r).value("staged").toArray().isEmpty());
        r = call("git_stage", {{"paths", QJsonArray{repo + "/a.txt", repo + "/new.txt"}}});
        QCOMPARE(json(r).value("staged").toArray().size(), 2);
        r = call("git_unstage", {{"paths", QJsonArray{repo + "/new.txt"}}});
        QCOMPARE(pathsIn(json(r).value("untracked").toArray()), QStringList({"new.txt"}));
        // A path of another folder than the repository named: refused.
        r = call("git_stage", {{"path", repo}, {"paths", QJsonArray{plain + "/x.txt"}}});
        QVERIFY(failed(r));
        QVERIFY2(text(r).contains("not in the repository"), qPrintable(text(r)));

        // Commit: nothing staged but 'paths' - those; then what is staged.
        r = call("git_commit", {{"path", repo}, {"message", "nothing"}, {"paths", QJsonArray()}});
        // (a.txt is staged: committed)
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(json(r).value("commit").toString().size(), 7);
        QCOMPARE(log(repo).value(0).subject, QStringLiteral("nothing"));
        r = call("git_commit", {{"path", repo}, {"message", "again"}});
        QVERIFY(failed(r));
        QVERIFY2(text(r).contains("Nothing is staged"), qPrintable(text(r)));
        QVERIFY(failed(call("git_commit", {{"path", repo}, {"message", "  "}})));
        r = call("git_commit", {{"path", repo}, {"message", "the new file"}, {"paths", QJsonArray{"new.txt"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(json(r).value("clean").toBool());
        r = call("git_commit", {{"path", repo}, {"message", "the new file, amended"}, {"amend", true}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(log(repo).value(0).subject, QStringLiteral("the new file, amended"));

        // The history, a commit, blame.
        r = call("git_log", {{"path", repo}});
        QJsonArray commits = json(r).value("commits").toArray();
        QCOMPARE(commits.size(), 3);
        QCOMPARE(commits.first().toObject().value("subject").toString(), QStringLiteral("the new file, amended"));
        QCOMPARE(commits.first().toObject().value("author").toString(), QStringLiteral("Tester <tester@example.com>"));
        QCOMPARE(json(call("git_log", {{"path", repo}, {"max", 1}})).value("commits").toArray().size(), 1);
        QVERIFY(json(call("git_log", {{"path", repo}, {"max", 1}})).contains("more"));
        QCOMPARE(json(call("git_log", {{"path", repo + "/new.txt"}})).value("commits").toArray().size(), 1);
        QVERIFY(failed(call("git_log", {{"path", repo}, {"ref", "--output=" + repo + "/out"}})));
        QVERIFY(!QFileInfo::exists(repo + "/out"));
        r = call("git_show", {{"path", repo}, {"commit", "HEAD~1"}});
        QVERIFY2(text(r).contains("nothing") && text(r).contains("+TWO"), qPrintable(text(r)));
        QVERIFY(failed(call("git_show", {{"path", repo}, {"commit", "no-such-commit"}})));
        QVERIFY(failed(call("git_show", {{"path", repo}, {"commit", "--output=" + repo + "/out"}})));
        QVERIFY(!QFileInfo::exists(repo + "/out"));
        r = call("git_blame", {{"path", repo + "/a.txt"}, {"from", 2}, {"to", 2}});
        QJsonArray lines = json(r).value("lines").toArray();
        QCOMPARE(lines.size(), 1);
        QCOMPARE(lines.first().toObject().value("text").toString(), QStringLiteral("TWO"));
        QCOMPARE(lines.first().toObject().value("summary").toString(), QStringLiteral("nothing"));
        QVERIFY(failed(call("git_blame", {{"path", repo + "/none.txt"}})));

        // Discard: a.txt back, an untracked file to the trash.
        QVERIFY(write(repo + "/a.txt", "thrown away\n"));
        QVERIFY(write(repo + "/scratch.txt", "scratch\n"));
        QVERIFY(failed(call("git_discard", {{"path", repo}})));
        r = call("git_discard", {{"path", repo}, {"paths", QJsonArray{"a.txt", "scratch.txt"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("one\nTWO\nthree\n"));
        QVERIFY(!QFileInfo::exists(repo + "/scratch.txt"));
        QCOMPARE(json(r).value("to the trash").toArray().size(), 1);
        QVERIFY(json(r).value("clean").toBool());

        // Branches.
        r = call("git_branch", {{"path", repo}, {"action", "create"}, {"name", "topic"}});
        QCOMPARE(json(r).value("branch").toString(), QStringLiteral("topic"));
        QVERIFY(write(repo + "/a.txt", "one\ntopic\nthree\n"));
        QVERIFY(!failed(call("git_commit", {{"path", repo}, {"message", "on topic"}, {"paths", QJsonArray{"a.txt"}}})));
        r = call("git_branch", {{"path", repo}, {"action", "switch"}, {"name", "main"}});
        QCOMPARE(json(r).value("branch").toString(), QStringLiteral("main"));
        r = call("git_branch", {{"path", repo}});
        QJsonArray local = json(r).value("local").toArray();
        QCOMPARE(local.size(), 2);
        // A switch with changes in the way: refused, then stashed first.
        QVERIFY(write(repo + "/a.txt", "one\nin the way\nthree\n"));
        r = call("git_branch", {{"path", repo}, {"action", "switch"}, {"name", "topic"}});
        QVERIFY(failed(r));
        r = call("git_branch", {{"path", repo}, {"action", "switch"}, {"name", "topic"}, {"stash", true}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(json(r).value("branch").toString(), QStringLiteral("topic"));
        QCOMPARE(json(r).value("stashes").toInt(), 1);
        QVERIFY(!failed(call("git_branch", {{"path", repo}, {"action", "switch"}, {"name", "main"}})));
        r = call("git_stash", {{"path", repo}});
        QCOMPARE(json(r).value("stashes").toArray().size(), 1);
        QVERIFY(text(call("git_stash", {{"path", repo}, {"action", "show"}})).contains("+in the way"));
        r = call("git_stash", {{"path", repo}, {"action", "pop"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("one\nin the way\nthree\n"));
        // A document open of a file git changes: loaded again before the
        // tool answers (the next tool reads it as it is).
        QVERIFY(app->gotoPage(repo + "/a.txt"));
        auto* open = dynamic_cast<TextDoc*>(app->getDoc());
        QVERIFY(open != nullptr);
        QCOMPARE(open->toPlainText(), QStringLiteral("one\nin the way\nthree\n"));
        r = call("git_stash", {{"path", repo}, {"action", "push"}, {"message", "kept"}});
        QVERIFY(json(r).value("clean").toBool());
        open = dynamic_cast<TextDoc*>(app->getDoc());
        QVERIFY(open != nullptr);
        QCOMPARE(open->toPlainText(), QString::fromUtf8(readAll(repo + "/a.txt")));
        QVERIFY(!open->toPlainText().contains("in the way"));
        open->setDocChanged(false);
        app->closeAllFiles();
        QVERIFY(!failed(call("git_stash", {{"path", repo}, {"action", "drop"}})));
        QVERIFY(json(call("git_stash", {{"path", repo}})).value("stashes").toArray().isEmpty());
        QVERIFY(failed(call("git_stash", {{"path", repo}, {"action", "stow"}})));

        // A merge in conflict: said, not an error; given up.
        QVERIFY(write(repo + "/a.txt", "one\nmain side\nthree\n"));
        QVERIFY(!failed(call("git_commit", {{"path", repo}, {"message", "on main"}, {"paths", QJsonArray{"a.txt"}}})));
        r = call("git_branch", {{"path", repo}, {"action", "merge"}, {"name", "topic"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(json(r).value("under way").toString(), QStringLiteral("merge"));
        QCOMPARE(json(r).value("conflicts").toArray(), QJsonArray({"a.txt"}));
        QVERIFY(json(r).value("merge").toString().contains("git_abort"));
        r = call("git_abort", {{"path", repo}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(!json(r).contains("under way"));
        QVERIFY(failed(call("git_abort", {{"path", repo}})));   // nothing under way
        // Delete: not merged refused, then forced; rename.
        r = call("git_branch", {{"path", repo}, {"action", "delete"}, {"name", "topic"}});
        QVERIFY(failed(r));
        QVERIFY2(text(r).contains("'force'"), qPrintable(text(r)));
        QVERIFY(!failed(call("git_branch", {{"path", repo}, {"action", "rename"}, {"name", "topic"}, {"to", "topic2"}})));
        QVERIFY(!failed(call("git_branch", {{"path", repo}, {"action", "delete"}, {"name", "topic2"}, {"force", true}})));
        QCOMPARE(json(call("git_branch", {{"path", repo}})).value("local").toArray().size(), 1);
        QVERIFY(failed(call("git_branch", {{"path", repo}, {"action", "create"}, {"name", "--orphan"}})));
        QVERIFY(failed(call("git_branch", {{"path", repo}, {"action", "fly"}, {"name", "x"}})));

        // Tags; a commit's actions.
        r = call("git_tag", {{"path", repo}, {"action", "create"}, {"name", "v1"}, {"message", "the first"}});
        QCOMPARE(json(r).value("tags").toArray(), QJsonArray({"v1"}));
        QVERIFY(!failed(call("git_tag", {{"path", repo}, {"action", "delete"}, {"name", "v1"}})));
        QVERIFY(json(call("git_tag", {{"path", repo}})).value("tags").toArray().isEmpty());
        r = call("git_commit_action", {{"path", repo}, {"commit", "HEAD"}, {"action", "revert"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(log(repo).value(0).subject.startsWith("Revert"));
        r = call("git_commit_action", {{"path", repo}, {"commit", "HEAD~1"}, {"action", "reset"}, {"mode", "hard"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(log(repo).value(0).subject, QStringLiteral("on main"));
        r = call("git_commit_action", {{"path", repo}, {"commit", "HEAD~1"}, {"action", "check_out"}});
        QVERIFY(json(r).value("detached").toBool());
        QVERIFY(json(r).value("branch").isNull());
        QVERIFY(!failed(call("git_branch", {{"path", repo}, {"action", "switch"}, {"name", "main"}})));
        QVERIFY(failed(call("git_commit_action", {{"path", repo}, {"commit", "HEAD"}, {"action", "squash"}})));
        QVERIFY(failed(call("git_commit_action", {{"path", repo}, {"commit", "--hard"}, {"action", "reset"}})));

        // Ignore (and stop following); init; the remotes; clone; push.
        r = call("git_ignore", {{"path", repo + "/new.txt"}, {"untrack", true}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(readAll(repo + "/.gitignore").contains("/new.txt"));
        QVERIFY(QFileInfo::exists(repo + "/new.txt"));
        QCOMPARE(pathsIn(json(r).value("staged").toArray()), QStringList({"new.txt"}));   // deleted, staged
        QVERIFY(!failed(call("git_stage", {{"path", repo}, {"paths", QJsonArray{".gitignore"}}})));
        r = call("git_commit", {{"path", repo}, {"message", "new.txt ignored"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(json(r).value("clean").toBool());

        const QString made = canonical(dir.path()) + "/claude-init";
        QVERIFY(QDir().mkpath(made));
        r = call("git_init", {{"path", made}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(json(r).value("branch").toString(), QStringLiteral("main"));
        QVERIFY(failed(call("git_init", {{"path", made}})));   // one already
        QVERIFY(failed(call("git_init", {{"path", made + "/none"}})));

        const QString bare = canonical(dir.path()) + "/claude-remote.git";
        QVERIFY(QDir().mkpath(bare));
        QVERIFY(!gitIn(bare, {"init", "-q", "--bare"}).isNull());
        r = call("git_remote", {{"path", repo}, {"action", "push"}});
        QVERIFY(failed(r));
        QVERIFY2(text(r).contains("no remote"), qPrintable(text(r)));
        QVERIFY(!failed(call("git_remote", {{"path", repo}, {"action", "add"}, {"name", "origin"}, {"url", bare}})));
        r = call("git_remote", {{"path", repo}});
        QCOMPARE(json(r).value("remotes").toArray().first().toObject().value("name").toString(), QStringLiteral("origin"));
        r = call("git_remote", {{"path", repo}, {"action", "push"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(json(r).value("upstream").toString(), QStringLiteral("origin/main"));
        QVERIFY(failed(call("git_remote", {{"path", repo}, {"action", "fetch"}, {"remote", "--upload-pack=touch " + repo + "/pwned"}})));
        QVERIFY(!QFileInfo::exists(repo + "/pwned"));
        QVERIFY(failed(call("git_remote", {{"path", repo}, {"action", "add"}, {"name", "evil"}, {"url", "--upload-pack=x"}})));
        QVERIFY(failed(call("git_remote", {{"path", repo}, {"action", "beam"}})));

        // A clone: into the workspace by default; a folder not empty refused.
        r = call("git_clone", {{"url", bare}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        const QString cloned = QucsSettings.qucsWorkspaceDir.filePath("claude-remote");
        QCOMPARE(canonical(json(r).value("cloned into").toString()), canonical(cloned));
        QCOMPARE(readAll(cloned + "/a.txt"), QByteArray("one\nmain side\nthree\n"));
        QVERIFY(failed(call("git_clone", {{"url", bare}})));   // there already
        QVERIFY(failed(call("git_clone", {{"url", "--upload-pack=touch " + plain + "/pwned"}, {"path", plain + "/c"}})));
        QVERIFY(!QFileInfo::exists(plain + "/pwned"));
        // Committed there and pushed in one; fetched and pulled here.
        QVERIFY(write(cloned + "/a.txt", "from the clone\n"));
        r = call("git_commit", {{"path", cloned}, {"message", "from the clone"}, {"paths", QJsonArray{"a.txt"}}, {"push", true}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(json(r).value("pushed").toBool());
        r = call("git_remote", {{"path", repo}, {"action", "fetch"}});
        QCOMPARE(json(r).value("behind").toInt(), 1);
        r = call("git_remote", {{"path", repo}, {"action", "pull"}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(readAll(repo + "/a.txt"), QByteArray("from the clone\n"));
        QVERIFY(!failed(call("git_remote", {{"path", repo}, {"action", "remove"}, {"name", "origin"}})));
        QVERIFY(json(call("git_remote", {{"path", repo}})).value("remotes").toArray().isEmpty());

        // Asked about each time: what loses work or publishes it.
        QVERIFY(control->irreversible("git_discard", {{"all", true}}));
        QVERIFY(control->irreversible("git_commit_action", {{"commit", "HEAD"}, {"action", "reset"}, {"mode", "hard"}}));
        QVERIFY(!control->irreversible("git_commit_action", {{"commit", "HEAD"}, {"action", "reset"}, {"mode", "soft"}}));
        QVERIFY(control->irreversible("git_branch", {{"action", "delete"}, {"name", "x"}, {"force", true}}));
        QVERIFY(!control->irreversible("git_branch", {{"action", "delete"}, {"name", "x"}}));
        QVERIFY(control->irreversible("git_stash", {{"action", "drop"}}));
        QVERIFY(control->irreversible("git_remote", {{"action", "push"}}));
        QVERIFY(control->irreversible("git_commit", {{"message", "m"}, {"push", true}}));
        QVERIFY(!control->irreversible("git_commit", {{"message", "m"}}));
        for (const char* ro : {"git_status", "git_diff", "git_log", "git_show", "git_blame"})
            QVERIFY2(control->readOnlyTools().contains(ro), ro);
        QVERIFY(!control->readOnlyTools().contains("git_stage"));

        // The repository's own folder as 'paths', and names git would read as
        // patterns: those files, none other (test_git_robust's on the tools).
        QVERIFY(write(repo + "/whole.txt", "whole\n"));
        r = call("git_commit", {{"path", repo}, {"message", "the whole folder"}, {"paths", QJsonArray{"."}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(log(repo).value(0).subject, QStringLiteral("the whole folder"));
        QVERIFY(write(repo + "/amp[1].txt", "one\n"));
        QVERIFY(write(repo + "/amp1.txt", "one\n"));
        QVERIFY(write(repo + "/:!x", "one\n"));
        r = call("git_commit", {{"path", repo}, {"message", "names"}, {"paths", QJsonArray{"amp[1].txt", "amp1.txt", ":!x"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(changedFiles(repo, "HEAD").size(), qsizetype(3));
        for (const char* name : {"amp[1].txt", "amp1.txt", ":!x"}) QVERIFY(write(repo + "/" + name, "edit\n"));
        r = call("git_discard", {{"path", repo}, {"paths", QJsonArray{"amp[1].txt", ":!x"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(readAll(repo + "/amp[1].txt"), QByteArray("one\n"));
        QCOMPARE(readAll(repo + "/:!x"), QByteArray("one\n"));
        QCOMPARE(readAll(repo + "/amp1.txt"), QByteArray("edit\n"));
        // (A file of that name in the workspace too: 'paths' are the repository's.)
        const QString elsewhere = QucsSettings.qucsWorkspaceDir.filePath("x") + "/../:!x";
        QVERIFY(write(QDir::cleanPath(elsewhere), "the workspace's\n"));
        QVERIFY(write(repo + "/:!x", "edit\n"));
        r = call("git_discard", {{"path", repo}, {"paths", QJsonArray{":!x"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QCOMPARE(readAll(repo + "/:!x"), QByteArray("one\n"));
        QCOMPARE(readAll(QDir::cleanPath(elsewhere)), QByteArray("the workspace's\n"));
        QVERIFY(QFile::remove(QDir::cleanPath(elsewhere)));

        // A name that is no file: said by each tool, git's words, its own path.
        for (const char* tool : {"git_stage", "git_discard"}) {
            r = call(tool, {{"path", repo}, {"paths", QJsonArray{"typo.sch"}}});
            QVERIFY2(failed(r) && text(r).contains("typo.sch"), qPrintable(tool + QStringLiteral(": ") + text(r)));
        }
        QVERIFY(failed(call("git_stage", {{"path", repo}, {"paths", QJsonArray{"*.sch"}}})));
        r = call("git_commit", {{"path", repo}, {"message", "typo"}, {"paths", QJsonArray{"typo.sch"}}});
        QVERIFY(failed(r));
        QVERIFY2(text(r).contains("typo.sch") && !text(r).contains(":(literal)"), qPrintable(text(r)));
        // A deletion committed by name; an empty commit shown by the top folder.
        QVERIFY(QFile::remove(repo + "/whole.txt"));
        r = call("git_commit", {{"path", repo}, {"message", "whole.txt gone"}, {"paths", QJsonArray{"whole.txt"}}});
        QVERIFY2(!failed(r), qPrintable(text(r)));
        QVERIFY(!gitIn(repo, {"commit", "-q", "--allow-empty", "-m", "an empty one"}).isNull());
        r = call("git_show", {{"path", repo}, {"commit", "HEAD"}});
        QVERIFY2(text(r).contains("an empty one") && text(r).contains("Tester"), qPrintable(text(r)));
    }
};

QTEST_MAIN(TestGitIntegration)
#include "test_git_integration.moc"
