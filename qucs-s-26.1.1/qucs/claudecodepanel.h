/*
 * claudecodepanel.h - the Claude Code dock: a conversation with Claude
 *                     Code, working in the workspace folder
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_CLAUDECODEPANEL_H
#define QUCS_CLAUDECODEPANEL_H

#include "claudecode.h"
#include "mathtypeset.h"

#include <QCache>
#include <QHash>
#include <QList>
#include <QPair>
#include <QPixmap>
#include <QSet>
#include <QTextFormat>
#include <QMenu>
#include <QWidget>

#include <memory>

#include <functional>
#include <optional>
#include <utility>

class ClaudeGitBar;
class QAction;
class QActionGroup;
class QFrame;
class QLabel;
class QListWidget;
class QMimeData;
class QPlainTextEdit;
class QTextBrowser;
class QTextCursor;
class QTimer;
class QToolButton;
class QUrl;

/*!
 * The Claude Code dock. At the top, the state of the session, the model,
 * a new conversation and a menu (who decides what Claude may do, the
 * model, the folder, the program, the conversation exported as a PDF,
 * Markdown or plain text); under it the folder Claude works in -
 * the workspace unless another is chosen. Then the conversation: the
 * prompts, the replies as they are written (Markdown), each tool Claude
 * uses and how it went, how each turn ended. A tool that needs permission
 * is asked about in a card above the prompt, which is written at the
 * bottom: Enter sends, Shift+Enter starts a line, and the document in
 * front can go along with it. The tools Claude uses in a row fold into a
 * line ("Ran 3 commands, read 2 files") that opens on a click, and each
 * of them opens on the whole command and what it gave; TeX math in the
 * replies is typeset (mathtypeset.h). Reply, in the menu of text selected in
 * the conversation, quotes that text in the composer.
 *
 * One panel is one conversation; ClaudeCodeTabs keeps several.
 *
 * The program is the one the settings name, else claude as installed
 * (qucs_s::claude::findProgram()); QUCS_CLAUDE in the environment names
 * it over both.
 */
class ClaudeCodePanel : public QWidget
{
    Q_OBJECT

public:
    explicit ClaudeCodePanel(QWidget* parent = nullptr);
    ~ClaudeCodePanel() override;

    qucs_s::claude::Session* session() const { return a_session; }

    /// Where Claude works unless the user chose another folder: the
    /// workspace. A panel working there moves along (a new conversation).
    void setDefaultDirectory(const QString& dir);
    QString defaultDirectory() const { return a_defaultDir; }
    /// Where Claude works now.
    QString workingDirectory() const;
    /// Works in \a dir from now on - a new conversation; empty: the
    /// default directory.
    void setWorkingDirectory(const QString& dir);
    /// The project open in Qucs-S (its folder), or empty. Claude still
    /// works in the workspace, but the git bar is about the project.
    void setProjectDirectory(const QString& dir);
    QString projectDirectory() const { return a_projectDir; }
    /// The folder the git bar is about: the one chosen for Claude, else
    /// the project's, else the workspace.
    QString gitDirectory() const;

    /// What names the document in front (its file, empty for none).
    void setDocumentProvider(std::function<QString()> provider);
    /// What the pen drew on a document (by its file): the revision of its
    /// drawing, and - when that is not \a known, the revision last told -
    /// the drawing read, a stroke a line.
    using DrawingsProvider = std::function<std::pair<quint64, QString>(const QString& file, quint64 known)>;
    /// A prompt that tells Claude of a document tells what is drawn on it
    /// too, when it changed since the last it told.
    void setDrawingsProvider(DrawingsProvider provider);
    /// The document in front changed.
    void refreshDocument();
    /// What names the open schematics a conversation can be pinned to
    /// (their files): ⋯ > Pin to a Schematic.
    void setSchematicsProvider(std::function<QStringList()> provider);
    /// What names the other open documents a conversation can be pinned
    /// to (their files: text, a script, a data file...): ⋯ > Pin to a
    /// File. Without one, only a schematic is pinned.
    void setFilesProvider(std::function<QStringList()> provider);
    /// The document the conversation is pinned to (its file), or empty:
    /// none, it follows the document in front - as at first. Pinned, its
    /// prompts name that document, not the one in front, and Qucs-S's
    /// tools act on it when Claude names no document
    /// (Session::setDocument()). Chosen by the user: the pin by the
    /// composer (the document in front), ⋯ > Pin to a Schematic, or ⋯ >
    /// Pin to a File.
    QString pinnedDocument() const { return a_pinned; }
    /// Pins the conversation to \a path; empty: unpins it.
    void pinDocument(const QString& path);
    /// Whether it is pinned to the file \a path.
    bool isPinnedTo(const QString& path) const;
    /// The document in front, when it has a file and is one the providers
    /// name (what the pin pins), or empty.
    QString pinnableDocument() const;

    /// A line in the conversation from the application (a document
    /// reloaded, say).
    void addNote(const QString& text);

    /// What the conversation is about: the name it was given, else its
    /// first prompt, shortened; "New conversation" before one.
    QString title() const;
    /// The name given to the conversation (Rename, in its tab's menu), or
    /// empty: its first prompt names it. A new conversation has none.
    QString name() const { return a_name; }
    /// Names the conversation \a name (its spaces tidied); empty: its
    /// first prompt names it again.
    void setName(const QString& name);
    /// The mark of its state, as in the header.
    QPixmap statePixmap() const;
    /// New starts a conversation in a tab of its own
    /// (newConversationRequested) rather than here.
    void setNewInTab(bool on);
    /// Claude's colour (its clay), for the palette given.
    static QColor accentColour(const QPalette& palette);

    /// The conversation as it is kept (claudehistory.h): its title and
    /// name, its folder, the schematic pinned, Claude Code's session, and
    /// what was said.
    QJsonObject conversationJson() const;
    /// Brings back one kept (conversationJson()): what was said shown as
    /// it was, its session continued from the next prompt (--resume).
    void restoreConversation(const QJsonObject& conversation);
    /// Brings back one of Claude Code's own sessions from its file: what
    /// was said, as far as it reads, and the session continued.
    bool importClaudeSession(const QString& file);
    /// Where it is kept (claudehistory.h): empty until it is, and again
    /// once it begins anew.
    QString conversationId() const { return a_conversationId; }
    void setConversationId(const QString& id) { a_conversationId = id; }

    /// A command typed as "/name arguments": the dock's own - /clear,
    /// /resume, /quit, /help, /model, /permissions, /rename, /export,
    /// /status, /pin... - or Claude Code's (its skills too), which is sent
    /// to it as typed.
    struct Command {
        QString name;          ///< without its slash
        QString arguments;     ///< what it takes, as help shows it
        QString description;
        bool local = false;    ///< run by the dock
    };
    /// Every command, the dock's first, then Claude Code's (those it
    /// said it has, kept from its last start).
    QList<Command> commands() const;
    /// Runs \a text when it is one of the dock's commands; false when it
    /// is not (Claude Code's, or no command at all).
    bool runCommand(const QString& text);

    /// What a conversation is exported as.
    enum class ExportFormat { Pdf, Markdown, Text };
    /// Whether an export holds what the boxes that fold hold - each tool's
    /// input and what it gave - or, off, a row of tools as the one line
    /// that sums it up, as the dock shows it folded: the chat alone
    /// (Export Conversation > Include Tool Details; kept in the settings,
    /// on at first).
    static bool exportsToolDetails();
    static void setExportsToolDetails(bool on);
    /// What the line that ends each turn tells of what it took, in every
    /// conversation, its exports and /status (⋯ › Show Usage; kept in the
    /// settings): the tokens of the prompt and of the conversation so far,
    /// and their cost - none of them at first.
    enum Usage { PromptTokens = 1, ConversationTokens = 2, PromptCost = 4, ConversationCost = 8 };
    static int usageShown();
    /// Each conversation shows it at once.
    static void setUsageShown(int usage);
    /// Whether each prompt's date shows in its top-right corner (Extras > Show
    /// Prompt Dates), in every conversation.
    static bool promptDatesShown();
    static void setPromptDatesShown(bool on);
    /// The dates drawn, each where it is in the transcript's viewport: for the tests.
    QList<QPair<QRectF, QString>> promptDates() const;
    /// What is done about a long conversation's prompt cache (⋯ > Conversation
    /// Cache), in every conversation. Its cache lasts an hour after a turn;
    /// after that a prompt has the whole conversation read again, a long one
    /// at some 40 times a warm turn's price. Warn: a prompt to such a one is
    /// held, and Compact First or Send Anyway offered. CompactIdle (the
    /// default): a long one is compacted 50 minutes after its last turn, its
    /// cache still warm. CompactEarly: Claude Code compacts near 200k tokens.
    enum class CacheChoice { Warn, CompactIdle, CompactEarly };
    static CacheChoice cacheChoice();
    static void setCacheChoice(CacheChoice choice);
    /// The conversation's context at its latest request, in tokens (0 not
    /// known, or compacted since), and when its last turn ended (ms since the
    /// epoch, 0 not known): kept with it. For the tests too.
    qint64 contextTokens() const { return a_contextTokens; }
    qint64 lastTurnAt() const { return a_lastTurnAt; }
    /// The note that holds a prompt to a long conversation gone cold (Warn).
    QFrame* cacheNote() const { return a_cacheNote; }
    /// When this conversation is to be compacted while idle, in ms from now;
    /// -1 not. For the tests.
    qint64 idleCompactIn() const;
    /// The whole conversation - a header (what it is about, when, the
    /// folder, the model, the session), then every prompt, reply, tool
    /// (its input and what it gave, as when it is opened, unless
    /// exportsToolDetails() is off), note, problem and how each turn ended
    /// - as Markdown (the replies as Claude wrote them), as plain text
    /// (their Markdown read, the math as TeX), or drawn as in the dock on
    /// paper, a PDF (the math typeset).
    QString conversationMarkdown() const;
    QString conversationText() const;
    bool exportConversation(const QString& path, ExportFormat format, QString* error = nullptr);
    /// Asks where to, then exports (⋯ › Export Conversation).
    void exportConversationAs(ExportFormat format);
    bool hasConversation() const { return !a_entries.isEmpty(); }
    /// The settings were imported: the program, attaching the document,
    /// and - for a conversation not begun - the model and the permissions.
    void reloadSettings();

    /// Sends \a text to Claude as a prompt, as if typed - but leaves the
    /// composer as it is, and names no document. False when it was not
    /// sent (Claude busy, no program).
    bool sendPrompt(const QString& text);

    /// Edits the prompt that is the \a index th line of the conversation
    /// (its Edit, beside it): a turn under way stops, the prompt and all
    /// after it are set aside, and the prompt is put in the composer, a bar
    /// above saying so. Sent, the conversation goes back to where it stood
    /// before that prompt (Session::rewind(): Claude Code's session up to
    /// that point, as a new session - the old one kept) and goes on from
    /// the edited one; what was set aside is dropped. Cancelled (the bar's
    /// Cancel, Esc), it is all as it was. The files Claude changed after
    /// that point stay as they are. False when that prompt cannot be
    /// edited (where it stood is not known).
    bool editPrompt(qsizetype index);
    void cancelEdit();
    /// A prompt is being edited.
    bool isEditing() const { return a_editing >= 0; }
    /// Whether the \a index th line is a prompt that can be edited.
    bool canEdit(qsizetype index) const;

    /// Images for the next prompt (dropped on the composer or the
    /// conversation, pasted): image files, or an image's data (kept in the
    /// cache's claude-images as a PNG). Sent, Claude is shown them with the
    /// text - and told their files -, and they stay in the prompt's line.
    /// Whether any was taken (20 at most a prompt).
    bool attachImages(const QMimeData* data);
    bool attachImageFiles(const QStringList& files);
    QStringList attachedImages() const { return a_images; }
    void removeAttachedImage(qsizetype index);

    // For the tests.
    ClaudeGitBar* gitBar() const { return a_gitBar; }
    QPlainTextEdit* composer() const { return a_input; }
    /// The images attached, as small pictures above the composer.
    QWidget* imageStrip() const { return a_imageStrip; }
    QTextBrowser* transcript() const { return a_view; }
    QToolButton* sendButton() const { return a_send; }
    QToolButton* attachButton() const { return a_attach; }
    QToolButton* pinButton() const { return a_pin; }
    /// The commands matching what is typed, as the composer offers them.
    QListWidget* commandList() const { return a_commandList; }
    QMenu* pinMenu() const { return a_pinMenu; }
    QMenu* pinFileMenu() const { return a_pinFileMenu; }
    QFrame* permissionCard() const { return a_card; }
    /// Where an MCP server's question for the user is shown (elicitation).
    QFrame* askCard() const { return a_askCard; }
    QToolButton* allowButton() const { return a_allow; }
    QToolButton* allowEditsButton() const { return a_allowEdits; }
    QToolButton* allowToolsButton() const { return a_allowTools; }
    QToolButton* denyButton() const { return a_deny; }
    QToolButton* newButton() const { return a_newButton; }
    QLabel* stateLabel() const { return a_stateText; }
    /// The bar above the composer while a prompt is edited.
    QFrame* editBar() const { return a_editBar; }
    QLabel* modelLabel() const { return a_modelLabel; }
    QList<QAction*> modelActions() const;
    QList<QAction*> permissionActions() const;
    qucs_s::claude::ModelQuery* modelQuery() const { return a_modelQuery; }
    /// Formulas typeset so far (not found typeset already): for tests.
    int typesetCount() const { return a_typesetCount; }
    QString transcriptText() const;
    /// The conversation drawn now rather than a moment later: from the
    /// first part of it that has changed (\a whole: all of it, as at first).
    void renderNow(bool whole = false);
    /// The part of the conversation (an entry, a row of tools) the last
    /// render drew from: 0 all of it, the number of parts when nothing had
    /// changed, -1 the welcome. For tests.
    qsizetype renderedFrom() const { return a_renderedFrom; }
    /// How long after a change the next render waits, in ms: 40, or after a
    /// slow render twice what it took (at most 200). For tests.
    int renderInterval() const;
    /// Where in the transcript the last render drew from (its end: nothing
    /// drawn); whether the view follows the conversation's end. For tests.
    int renderedAt() const { return a_renderedAt; }
    bool followsTheEnd() const { return a_following; }
    /// Opens or folds a line of tools ("group:<first tool's id>") or a
    /// tool ("tool:<id>"), as a click on it does.
    void toggle(const QString& key);
    bool isExpanded(const QString& key) const { return a_expanded.contains(key); }

public slots:
    void focusComposer();
    /// Sends what the composer holds.
    void sendComposer();
    /// Stops the turn under way.
    void stopTurn();
    /// Sends what Claude waits on - a command, an agent, a Qucs-S tool -
    /// to the background: it goes on by itself, and Claude without it (the
    /// Stop button's menu; Session::sendToBackground()).
    void sendToBackground();
    void newConversation();

    /// The file of the picture at \a at in the conversation (viewport
    /// coordinates), for the menu's "Open in Viewer"; empty where there is
    /// none there, or its file is gone.
    QString imageAt(const QPoint& at) const;
    /// The conversation's own menu for \a at: the usual entries, with
    /// "Open in Viewer" above them where a picture is there and "Reply" where
    /// text is selected: quoted in the composer, nothing sent. Shown by the
    /// view's context menu; built here so that a test can read it.
    std::unique_ptr<QMenu> transcriptMenu(const QPoint& at);

signals:
    /// Claude changed these files in a turn.
    void filesChanged(const QStringList& files);
    /// A file named in the conversation was clicked.
    void openFileRequested(const QString& path);
    /// New was pressed, and new conversations open in tabs.
    void newConversationRequested();
    /// The title changed (the first prompt was sent, the conversation was
    /// named, or it began again).
    void titleChanged();
    /// The conversation was pinned to a document, or unpinned.
    void pinChanged();
    /// What it holds changed: to be kept again.
    void conversationChanged();
    /// It is about to begin anew, or to take another one's place: kept
    /// now, as it is.
    void conversationEnding();
    /// /quit, /exit: its tab to close.
    void closeRequested();
    /// /resume (\a query: what was typed after it), ⋯ > Resume a
    /// Conversation.
    void resumeRequested(const QString& query);

protected:
    void changeEvent(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    // The prompt cache (cacheChoice()).
    void applyCacheChoice();
    void armIdleCompact();
    void compactWhileWarm();
    bool holdsColdSend(const QString& text, bool withDocument, const QStringList& images);
    void releaseHeldSend(bool compactFirst);
    qint64 a_contextTokens = 0;
    qint64 a_lastTurnAt = 0;
    QString a_lastModel;   // the model of its last turn, for the price
    QTimer* a_idleCompact = nullptr;
    QFrame* a_cacheNote = nullptr;
    QLabel* a_cacheNoteText = nullptr;
    bool a_coldSendAllowed = false;
    // A prompt held, and one to send once the conversation is compacted.
    struct HeldSend {
        QString text;
        bool withDocument = true;
        QStringList images;
    };
    std::optional<HeldSend> a_held, a_afterCompact;
    struct Entry {
        enum Kind { You, Claude, Tool, Note, Problem, Summary } kind;
        QString text;          // the prompt, the reply (Markdown), the note
        QString extra;         // the document sent along; a tool's subject; a failure
        QString id;            // a tool use's
        QString output = QString();   // why a tool failed
        enum ToolState { Running, Succeeded, Failed, Denied } tool = Running;
        bool streaming = false;
        QString detail = QString();   // a tool's input: the command, the edit
        QString result = QString();   // what it gave (the first lines); after a turn's usage, the rest of its line
        // How a turn ended (Summary: text "Done in 4 s", result "3 steps"):
        // what it took, and the conversation so far, shown as usageShown()
        // says. A cost below 0 is not known.
        qucs_s::claude::TokenUsage tokens = {}, allTokens = {};
        double cost = -1.0, allCost = -1.0;
        // A prompt's place in Claude Code's conversation, to go back to
        // when it is edited: the session, and the message before it (its
        // uuid; empty for the first prompt of a conversation). Known:
        // rewindable.
        QString session = QString(), at = QString();
        bool rewindable = false;
        QStringList images = QStringList();   // a prompt's: the image files it showed Claude
        qint64 when = 0;   // a prompt's: when it was sent, in ms since the epoch (UTC); 0 not known
    };
    /// A turn's line, as usageShown() has it: each part, with its tooltip.
    static QList<QPair<QString, QString>> summaryParts(const Entry& e);
    static QString summaryText(const Entry& e);

    void buildHeader();
    void buildComposer();
    void buildPermissionCard();
    void buildMenu();
    /// The guards chosen in the Extras menu (settings), given to the
    /// session - and so to the host, for every conversation.
    void applyGuards();
    void fillPinMenu();
    void fillPinFileMenu();
    /// \a menu: \a open, each to pin, the one pinned checked - and the
    /// one pinned when it is of the menu's kind (\a schematics or not) and
    /// open nowhere -, then Unpin; \a none when there is nothing to list.
    void fillPinMenu(QMenu* menu, const QStringList& open, bool schematics, const QString& none);
    /// Every document a conversation can be pinned to.
    QStringList pinnableFiles() const;
    /// The commands matching what the composer holds, offered above it.
    void updateCommandList();
    /// The command chosen in the list put in the composer; \a send: and
    /// sent, when it needs no arguments.
    void completeCommand(bool send);
    void restyle();
    void scheduleRender();
    void render(bool whole = false);
    /// All a part of the conversation - entries \a from to \a to, an entry
    /// or a row of tools, after a caption or not - is drawn from; and all
    /// of the drawing they share (the colours, the fonts).
    QByteArray partKey(qsizetype from, qsizetype to, bool captioned) const;
    /// A piece of a reply being written, its text [\a from, \a to): what it
    /// is drawn from (replyPieces()).
    QByteArray pieceKey(qsizetype index, qsizetype from, qsizetype to, bool captioned) const;
    QByteArray lookKey() const;
    /// Each image of a reply no wider than the transcript (as the Markdown
    /// preview's).
    void fitImages();
    /// The entries, from the first prompt on.
    void renderConversation(QTextCursor& c);
    /// What the conversation is, for an export: [label, value] pairs.
    QList<QPair<QString, QString>> exportFacts() const;
    /// Its title at length, for an export (the first prompt, not cut short
    /// as for a tab).
    QString exportTitle() const;
    /// The dock's palette - or paper's, while exporting.
    QPalette drawingPalette() const;
    /// Whether a line of tools or a tool is open (all are, exported).
    bool isOpen(const QString& key) const;
    void renderWelcome(QTextCursor& c);
    /// \a index: its place in a_entries (a prompt's Edit names it).
    void renderEntry(QTextCursor& c, const Entry& e, bool& captioned, qsizetype index = -1);
    void renderCaption(QTextCursor& c, bool& captioned);
    /// A reply, or its text [\a from, \a to) - to its end, \a to < 0, the
    /// mark of a reply being written after it.
    void renderReply(QTextCursor& c, const Entry& e, bool& captioned, qsizetype from = 0, qsizetype to = -1);
    /// The tools a_entries[from, to) used in a row: one line that opens.
    void renderTools(QTextCursor& c, qsizetype from, qsizetype to, bool& captioned);
    void renderTool(QTextCursor& c, const Entry& e, qreal indent);
    QString toolSummary(qsizetype from, qsizetype to) const;
    /// How a row of tools a_entries[from, to) stands as one: running while
    /// one runs, else failed, not allowed, or done (an Entry::ToolState).
    int rowOutcome(qsizetype from, qsizetype to) const;
    /// What went wrong in a row of tools ("1 failed, 2 not allowed"), or
    /// empty.
    QString rowTrouble(qsizetype from, qsizetype to) const;
    /// A reply's Markdown, its math typeset. \a own: its first block with
    /// its own format, as it would have further on in the reply (a piece of
    /// one after the first, replyPieces()).
    void renderMarkdown(QTextCursor& c, const QString& text, bool own = false);
    /// The reader's selection chosen again after a render: \a anchor to
    /// \a position when \a text is still there, else where it is nearest.
    void chooseAgain(int anchor, int position, const QString& text);
    /// Reply, above \a menu's entries, where \a selected (as it reads) is
    /// not empty.
    void offerReply(QMenu* menu, const QString& selected);
    /// \a text quoted at the end of what the composer holds: the cursor on a
    /// line under it, ready to write. Nothing sent.
    void quoteInComposer(const QString& text);
    qucs_s::math::Typeset typesetMath(const QString& tex, const QFont& font, bool display);
    /// \a spans' math typeset where their \a marks are, after \a from.
    void placeMath(QTextCursor& c, const QList<qucs_s::math::Span>& spans, const qucs_s::math::MathMarks& marks, int from);
    void append(const Entry& e);
    /// A prompt's line, with where the conversation stands before it -
    /// and, when a prompt was being edited, the conversation taken back to
    /// where that one stood (Session::rewind()).
    Entry promptEntry(const QString& text, const QString& extra);
    /// The prompts of a conversation continued from Claude Code's session
    /// \a sessionId that do not know where they stood: from its file
    /// (history::sessionPoints()), as its last message.
    void placePrompts(const QString& sessionId);
    /// A turn stopped under the entries \a list: nothing in it runs or is
    /// written any more, and it ends "Stopped".
    void endStoppedTurn(QList<Entry>& list) const;
    /// Nothing edited, nothing set aside (a new conversation, another one).
    void forgetEdit();
    /// Runs \a text as a command or sends it as a prompt (with the note of
    /// the document in front when \a withDocument); true when it is done
    /// with - what the composer held can go.
    bool sendText(const QString& text, bool withDocument, const QStringList& images = {});
    /// The image files a drop or a paste holds, and whether it holds an
    /// image's data instead.
    static QStringList imageFilesIn(const QMimeData* data);
    /// What a drop on the composer puts in that is not an image: files' paths,
    /// links, text.
    static QString droppedText(const QMimeData* data);
    void updateImageStrip();
    void updateState();
    void updateDirectory();
    void updateComposer();
    void showNextRequest();
    void answer(bool allow, bool allowEdits, bool allowTools = false);
    void handleLink(const QUrl& url);
    QString programSetting() const;
    void findProgram();
    /// Asks the program which models it offers (once for each program).
    void listModels();
    void rebuildModelMenu();
    /// The choice that \a model is, or null.
    const qucs_s::claude::ModelChoice* choiceFor(const QString& model) const;
    void setPermissionMode(const QString& mode);
    void setModel(const QString& model);

    // Session events.
    void onReplyStreamed(const QString& text);
    void onReplyFinished(const QString& text);
    void onToolStarted(const QString& id, const QString& tool, const QString& subject, const QString& detail);
    void onToolFinished(const QString& id, bool failed, const QString& output);
    void onPermissionRequested(const qucs_s::claude::PermissionRequest& request);
    // A question from an MCP server (elicitation), one at a time.
    struct Ask {
        QString id;
        QString message;
        QJsonObject schema;
    };
    QList<Ask> a_asks;
    QFrame* a_askCard = nullptr;
    void buildAskCard();
    void showNextAsk();
    void answerAsk(const QString& action, const QJsonObject& content = {});
    void onPermissionWithdrawn(const QString& id);
    void onTurnFinished(const qucs_s::claude::TurnResult& result);

    qucs_s::claude::Session* a_session;
    QString a_defaultDir;
    QString a_chosenDir;       // empty: the default
    QString a_projectDir;      // the project open in Qucs-S, or empty
    std::function<QString()> a_document;
    DrawingsProvider a_drawings;
    QHash<QString, quint64> a_drawingsTold;   // the revision of each document's drawing last read to Claude, this conversation
    std::function<QStringList()> a_schematics;
    std::function<QStringList()> a_files;   // the other documents open
    QString a_pinned;          // the document pinned (its file), or empty
    QString a_conversationId;  // where it is kept

    qucs_s::claude::ModelQuery* a_modelQuery;
    QJsonArray a_listedModels; // what the program offers (kept in the settings)
    QList<qucs_s::claude::ModelChoice> a_choices;

    QList<Entry> a_entries;
    // A prompt edited (editPrompt()): its index, the entries from it on set
    // aside, what the composer held, whether a turn under way was stopped
    // for it. Sent, the entries set aside are kept until the program starts
    // on the conversation taken back (a_rewinding), then dropped - or put
    // back when it cannot go back there.
    qsizetype a_editing = -1;
    QList<Entry> a_setAside;
    QString a_draft;
    QStringList a_draftImages;   // the composer's images while a prompt is edited
    QStringList a_images;        // attached to the next prompt
    QWidget* a_imageStrip = nullptr;   // a scroll area of a_imageRow
    QWidget* a_imageRow = nullptr;     // the attached images' pictures, side by side
    bool a_editStopped = false;
    bool a_rewinding = false;
    qsizetype a_rewindIndex = -1;
    QSet<QString> a_expanded;  // the tool lines opened
    // Typeset math, by TeX, size and colour; its images' bytes the cost, in
    // KB. (Cleared past 400 formulas: a conversation of more typeset most of
    // them again at each render.)
    QCache<QString, qucs_s::math::Typeset> a_math{64 * 1024};
    int a_typesetCount = 0;
    bool a_newInTab = false;
    QString a_name;            // given by the user; empty: the first prompt
    bool a_exporting = false;  // drawing for paper: no links
    bool a_exportDetails = true;   // and, exporting, every tool open
    QList<qucs_s::claude::PermissionRequest> a_requests;
    QTimer* a_renderTimer;
    QTimer* a_clock;           // the seconds of a turn under way

    // The header.
    QWidget* a_header;
    QLabel* a_title;
    QLabel* a_stateDot;
    QLabel* a_stateText;
    QLabel* a_modelLabel;
    QToolButton* a_newButton;
    QToolButton* a_menuButton;
    QMenu* a_menu;
    QActionGroup* a_modes;
    QMenu* a_modelMenu;
    QActionGroup* a_models;
    // The folder.
    QWidget* a_dirRow;
    QLabel* a_dirIcon;
    QLabel* a_dirLabel;
    QToolButton* a_dirButton;
    QToolButton* a_dirReset;
    // The conversation.
    QTextBrowser* a_view = nullptr;
    bool a_fitting = false;
    // Whether the transcript follows the conversation's end: the reader's
    // scrolling alone says (up: not; to the end again: so). (a_scrolling:
    // the panel's own scrolling, not the reader's.)
    bool a_following = true;
    bool a_scrolling = false;
    // What the transcript shows: each part drawn - its key, where it starts,
    // the block it starts in as that was before it -, the look they were
    // drawn in, and each local image shown as its file was then.
    struct Drawn {
        QByteArray key;
        int start = 0;
        QTextBlockFormat blockFormat;
        QTextCharFormat blockCharFormat;
    };
    QList<Drawn> a_drawn;
    QByteArray a_drawnLook;
    QHash<QString, QByteArray> a_drawnImages;
    qsizetype a_renderedFrom = -1;
    int a_renderedAt = 0;
    int a_replyMark = -1;      // where the mark of a reply being written is
    // The permission card.
    QFrame* a_card;
    QLabel* a_cardTitle;
    QLabel* a_cardSubject;
    QPlainTextEdit* a_cardDetail;
    QLabel* a_cardCount;
    QToolButton* a_allow;
    QToolButton* a_allowEdits;
    QToolButton* a_allowTools;
    QToolButton* a_deny;
    // The git repository, above the composer.
    ClaudeGitBar* a_gitBar = nullptr;
    // Editing a prompt: the bar above the composer.
    QFrame* a_editBar = nullptr;
    QLabel* a_editText = nullptr;
    QToolButton* a_editCancel = nullptr;
    // The composer.
    QFrame* a_composer;
    QPlainTextEdit* a_input;
    QToolButton* a_attach;
    QToolButton* a_pin;        // pins the document in front; pinned, names it
    QMenu* a_pinMenu;          // ⋯ > Pin to a Schematic
    QMenu* a_pinFileMenu;      // ⋯ > Pin to a File
    QListWidget* a_commandList = nullptr;   // the commands matching what is typed
    QLabel* a_hint;
    QToolButton* a_send;
};

#endif // QUCS_CLAUDECODEPANEL_H
