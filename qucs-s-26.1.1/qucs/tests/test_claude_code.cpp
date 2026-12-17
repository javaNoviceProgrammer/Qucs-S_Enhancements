/*
 * The Claude Code dock: the session that drives the claude program over
 * stream-json (claudecode.h), a conversation (claudecodepanel.h) - its
 * tools folded into lines, its math typeset (mathtypeset.h) - the
 * conversations in tabs (claudecodetabs.h), and what the application
 * does with them - the dock works in the workspace folder, the status bar
 * follows the sessions, files Claude changed are loaded again. The
 * program is a shell script here that answers as claude does.
 */
#include <QtTest>
#include <QScrollBar>
#include <QFrame>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QListWidget>
#include <QPushButton>
#include <QHeaderView>
#include <QProxyStyle>
#include <QStyleOptionViewItem>
#include <QTreeWidget>
#include <QApplication>
#include <QDockWidget>
#include <QElapsedTimer>
#include "thread_clock.h"
#include <QAction>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QMap>
#include <QBuffer>
#include <QImageReader>
#include <QPainter>
#include <QPdfWriter>
#include <QDropEvent>
#include <QRandomGenerator>
#include <QClipboard>
#include <QMimeData>
#include <QMessageBox>
#include <QTableView>
#include <QLabel>
#include <QLineEdit>
#include <QHelpEvent>
#include <QLocale>
#include <QMenu>
#include <QPlainTextEdit>
#include <QRegularExpression>
#include <QToolTip>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QAbstractTextDocumentLayout>
#include <QTextBlock>
#include <QTextBrowser>
#include <QTextDocument>
#include <QTextEdit>
#include <QTextFormat>
#include <QTextLayout>
#include <QToolButton>

#include <algorithm>
#include <cmath>
#include <memory>
#include <random>

#include "claudecode.h"
#include "claudecodepanel.h"
#include "claudecodetabs.h"
#include "claudehistory.h"
#include "markdowndoc.h"
#include "mathtypeset.h"
#include <functional>
#include <QTextFrame>
#include <QTextList>
#include <QTextTable>
#include "config.h"
#include "isolated_settings.h"
#include "main.h"
#include "messagedock.h"
#include "misc.h"
#include "module.h"
#include "qucs.h"
#include "schematic.h"
#include "settings.h"
#include "sheetdoc.h"
#include "components/component.h"
#include "extsimkernels/spicecompat.h"

using qucs_s::claude::ModelChoice;
using qucs_s::claude::ModelQuery;
using qucs_s::claude::PermissionRequest;
using qucs_s::claude::Session;
using qucs_s::claude::State;
using qucs_s::claude::TurnResult;

namespace {

struct MainGuard {
    explicit MainGuard(QucsApp* app) { QucsMain = app; }
    ~MainGuard() { QucsMain = nullptr; }
};

// What claude says in a turn that writes a file: the tool, a permission
// request for it, and - once answered - the result, a reply and the end.
const char* const kWriter = R"SH(#!/bin/sh
printf '%s\n' "$@" > "$QUCS_FAKE_DIR/args"
dir=$(pwd)
while IFS= read -r line; do
  case "$line" in
    *'"type":"user"'*)
      printf '%s\n' "$line" >> "$QUCS_FAKE_DIR/prompts"
      echo '{"type":"system","subtype":"init","session_id":"s-1","model":"claude-test-1","claude_code_version":"9.9"}'
      echo '{"type":"stream_event","event":{"type":"content_block_start","content_block":{"type":"text","text":""}}}'
      echo '{"type":"stream_event","event":{"type":"content_block_delta","delta":{"type":"text_delta","text":"I will write "}}}'
      echo '{"type":"stream_event","event":{"type":"content_block_delta","delta":{"type":"text_delta","text":"the file."}}}'
      echo '{"type":"assistant","message":{"content":[{"type":"text","text":"I will write the file."}]}}'
      echo '{"type":"assistant","message":{"content":[{"type":"tool_use","id":"t1","name":"Write","input":{"file_path":"'"$dir"'/out.txt","content":"hi"}}]}}'
      echo '{"type":"control_request","request_id":"r1","request":{"subtype":"can_use_tool","tool_name":"Write","input":{"file_path":"'"$dir"'/out.txt","content":"hi"},"permission_suggestions":[{"type":"setMode","mode":"acceptEdits","destination":"session"}]}}'
      ;;
    *'"type":"control_response"'*)
      printf '%s\n' "$line" >> "$QUCS_FAKE_DIR/answers"
      case "$line" in
        *'"allow"'*)
          echo '{"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"t1","content":"written","is_error":false}]}}'
          echo '{"type":"assistant","message":{"content":[{"type":"text","text":"Done: wrote **out.txt**."}]}}'
          echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":1200,"num_turns":2,"result":"Done","total_cost_usd":0.0123,"modelUsage":{"claude-opus-5-5":{"inputTokens":1200,"outputTokens":340,"cacheReadInputTokens":10500,"cacheCreationInputTokens":800,"costUSD":0.0123}},"permission_denials":[],"session_id":"s-1"}'
          ;;
        *)
          echo '{"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"t1","content":"The user did not allow this.","is_error":true}]}}'
          echo '{"type":"assistant","message":{"content":[{"type":"text","text":"Understood, I left it."}]}}'
          echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":900,"num_turns":2,"result":"x","total_cost_usd":0.004,"modelUsage":{"claude-opus-5-5":{"inputTokens":300,"outputTokens":50,"cacheReadInputTokens":0,"cacheCreationInputTokens":0,"costUSD":0.004}},"permission_denials":[{"tool_name":"Write"}],"session_id":"s-1"}'
          ;;
      esac
      ;;
  esac
done
)SH";

// A turn that goes on until it is interrupted.
const char* const kSlow = R"SH(#!/bin/sh
while IFS= read -r line; do
  case "$line" in
    *'"type":"user"'*)
      echo '{"type":"system","subtype":"init","session_id":"s-2","model":"claude-test-1"}'
      echo '{"type":"assistant","message":{"content":[{"type":"tool_use","id":"t1","name":"Bash","input":{"command":"sleep 100"}}]}}'
      ;;
    *'"subtype":"interrupt"'*)
      echo '{"type":"result","subtype":"error_during_execution","is_error":true,"duration_ms":300,"num_turns":1,"result":"","total_cost_usd":0.001,"permission_denials":[]}'
      ;;
  esac
done
)SH";

// claude whose command can go to the background (background_tasks, as
// its terminal's Ctrl+B): asked before the command is a task, it says not
// - and then that it is one; asked again, it is sent, the turn ends, and a
// moment later the command ends and claude goes on with a turn of its own.
// A prompt saying "Refuse" has a command that will not go; one saying
// "Think" only writes, until it is stopped. What it reads goes to bg-in.
const char* const kBackgrounder = R"SH(#!/bin/sh
echo start >> "$QUCS_FAKE_DIR/bg-starts"
n=0
refuse=
while IFS= read -r line; do
  printf '%s\n' "$line" >> "$QUCS_FAKE_DIR/bg-in"
  id=$(printf '%s' "$line" | sed -n 's/.*"request_id":"\([^"]*\)".*/\1/p')
  case "$line" in
    *'"type":"user"'*)
      echo '{"type":"system","subtype":"init","session_id":"bg-1","model":"claude-test-1"}'
      case "$line" in
        *Think*)
          echo '{"type":"stream_event","event":{"type":"content_block_start","content_block":{"type":"text","text":""}}}'
          ;;
        *Refuse*)
          refuse=1
          echo '{"type":"assistant","message":{"content":[{"type":"tool_use","id":"b2","name":"Bash","input":{"command":"make test"}}]}}'
          echo '{"type":"system","subtype":"task_started","task_id":"k2","tool_use_id":"b2","description":"make test","is_backgrounded":false,"task_type":"local_bash"}'
          ;;
        *)
          echo '{"type":"assistant","message":{"content":[{"type":"tool_use","id":"b1","name":"Bash","input":{"command":"make all"}}]}}'
          ;;
      esac
      ;;
    *'"subtype":"interrupt"'*)
      echo '{"type":"result","subtype":"error_during_execution","is_error":true,"duration_ms":300,"num_turns":1,"result":"","total_cost_usd":0.001,"permission_denials":[]}'
      ;;
    *'"subtype":"background_tasks"'*)
      n=$((n+1))
      if [ -n "$refuse" ]; then
        echo '{"type":"control_response","response":{"subtype":"success","request_id":"'"$id"'","response":{"backgrounded":false}}}'
        echo '{"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"b2","content":"tested","is_error":false}]}}'
        echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.001,"session_id":"bg-1"}'
      elif [ $n = 1 ]; then
        echo '{"type":"control_response","response":{"subtype":"success","request_id":"'"$id"'","response":{"backgrounded":false}}}'
        echo '{"type":"system","subtype":"task_started","task_id":"k1","tool_use_id":"b1","description":"make all","is_backgrounded":false,"task_type":"local_bash"}'
      else
        echo '{"type":"control_response","response":{"subtype":"success","request_id":"'"$id"'","response":{"backgrounded":true}}}'
        echo '{"type":"system","subtype":"task_updated","task_id":"k1","patch":{"is_backgrounded":true}}'
        echo '{"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"b1","content":"Command was manually backgrounded by user with ID: k1.","is_error":false}]}}'
        echo '{"type":"assistant","message":{"content":[{"type":"text","text":"It builds in the background."}]}}'
        echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.001,"session_id":"bg-1"}'
        sleep 1
        echo '{"type":"system","subtype":"task_notification","task_id":"k1","tool_use_id":"b1","status":"completed"}'
        echo '{"type":"stream_event","event":{"type":"content_block_start","content_block":{"type":"text","text":""}}}'
        echo '{"type":"assistant","message":{"content":[{"type":"text","text":"The build has finished."}]}}'
        echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.002,"session_id":"bg-1"}'
      fi
      ;;
  esac
done
)SH";

// claude that calls the host's tool "change" (Claude Code says the tool
// use a call answers: "claudecode/toolUseId") and waits for it; answered,
// the turn ends. The result of a call sent to the background, when it
// comes as a message, has a turn of its own. What it reads goes to hw-in.
const char* const kHostWaiter = R"SH(#!/bin/sh
while IFS= read -r line; do
  printf '%s\n' "$line" >> "$QUCS_FAKE_DIR/hw-in"
  case "$line" in
    *'"subtype":"initialize"'*)
      echo '{"type":"control_request","request_id":"m1","request":{"subtype":"mcp_message","server_name":"fake","message":{"method":"initialize","params":{"protocolVersion":"2025-11-25"},"jsonrpc":"2.0","id":0}}}'
      echo '{"type":"control_request","request_id":"m3","request":{"subtype":"mcp_message","server_name":"fake","message":{"method":"tools/list","jsonrpc":"2.0","id":1}}}'
      ;;
    *'which the user sent to the background'*)
      echo '{"type":"assistant","message":{"content":[{"type":"text","text":"Thanks: it is changed."}]}}'
      echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.001,"session_id":"hw-1"}'
      ;;
    *'"type":"user"'*)
      echo '{"type":"system","subtype":"init","session_id":"hw-1","model":"claude-test-1"}'
      echo '{"type":"assistant","message":{"content":[{"type":"tool_use","id":"u1","name":"mcp__fake__change","input":{"what":"slowly"}}]}}'
      echo '{"type":"control_request","request_id":"m4","request":{"subtype":"mcp_message","server_name":"fake","message":{"method":"tools/call","params":{"name":"change","arguments":{"what":"slowly"},"_meta":{"claudecode/toolUseId":"u1"}},"jsonrpc":"2.0","id":2}}}'
      ;;
    *'"request_id":"m4"'*)
      echo '{"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"u1","content":"(answered)","is_error":false}]}}'
      echo '{"type":"assistant","message":{"content":[{"type":"text","text":"It goes on in the background."}]}}'
      echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.001,"session_id":"hw-1"}'
      ;;
  esac
done
)SH";

// claude that writes its arguments (one a line) to auto-args, a line to
// auto-starts at each start, and what it reads to auto-in; a prompt ends
// its turn at once, but one that says "Hold", which the test ends.
const char* const kAutoProgram = R"SH(#!/bin/sh
printf '%s\n' "$@" > "$QUCS_FAKE_DIR/auto-args"
echo start >> "$QUCS_FAKE_DIR/auto-starts"
while IFS= read -r line; do
  printf '%s\n' "$line" >> "$QUCS_FAKE_DIR/auto-in"
  case "$line" in
    *'"type":"user"'*)
      echo '{"type":"system","subtype":"init","session_id":"auto-1","model":"claude-test-1"}'
      case "$line" in
        *Hold*) ;;
        *) echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.001,"session_id":"auto-1"}' ;;
      esac
      ;;
  esac
done
)SH";

// claude whose command becomes a task between the asking and the answer:
// the first background_tasks refused (not a task when asked) after its
// task_started; asked again, sent. What it reads goes to race-in.
const char* const kTaskBetween = R"SH(#!/bin/sh
n=0
while IFS= read -r line; do
  printf '%s\n' "$line" >> "$QUCS_FAKE_DIR/race-in"
  id=$(printf '%s' "$line" | sed -n 's/.*"request_id":"\([^"]*\)".*/\1/p')
  case "$line" in
    *'"type":"user"'*)
      echo '{"type":"system","subtype":"init","session_id":"race-1","model":"claude-test-1"}'
      echo '{"type":"assistant","message":{"content":[{"type":"tool_use","id":"r1","name":"Bash","input":{"command":"make all"}}]}}'
      ;;
    *'"subtype":"background_tasks"'*)
      n=$((n+1))
      if [ $n = 1 ]; then
        echo '{"type":"system","subtype":"task_started","task_id":"k9","tool_use_id":"r1","description":"make all","is_backgrounded":false,"task_type":"local_bash"}'
        echo '{"type":"control_response","response":{"subtype":"success","request_id":"'"$id"'","response":{"backgrounded":false}}}'
      else
        echo '{"type":"control_response","response":{"subtype":"success","request_id":"'"$id"'","response":{"backgrounded":true}}}'
        echo '{"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"r1","content":"Command was manually backgrounded by user with ID: k9.","is_error":false}]}}'
        echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.001,"session_id":"race-1"}'
      fi
      ;;
  esac
done
)SH";

// claude that changes its model and mode as it runs, when told: a turn
// says which it works with; "claude-refused" it will not change to - and
// a turn under way then ends at the refusal. Each start is a line in
// switcher-starts, what it reads goes to switcher-in.
const char* const kSwitcher = R"SH(#!/bin/sh
printf '%s\n' "$@" > "$QUCS_FAKE_DIR/switcher-args"
echo start >> "$QUCS_FAKE_DIR/switcher-starts"
model=claude-default-1
mode=default
while [ $# -gt 0 ]; do
  case "$1" in
    --model) model=$2 ;;
    --permission-mode) mode=$2 ;;
  esac
  shift
done
busy=
while IFS= read -r line; do
  printf '%s\n' "$line" >> "$QUCS_FAKE_DIR/switcher-in"
  id=$(printf '%s' "$line" | sed -n 's/.*"request_id":"\([^"]*\)".*/\1/p')
  case "$line" in
    *'"type":"user"'*)
      echo '{"type":"system","subtype":"init","session_id":"sw-1","model":"'"$model"'","permissionMode":"'"$mode"'"}'
      case "$line" in
        *'Take long'*) busy=1 ;;
        *) echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.001,"session_id":"sw-1"}' ;;
      esac
      ;;
    *'"subtype":"set_model"'*)
      wanted=$(printf '%s' "$line" | sed -n 's/.*"model":"\([^"]*\)".*/\1/p')
      if [ "$wanted" = claude-refused ]; then
        echo '{"type":"control_response","response":{"subtype":"error","request_id":"'"$id"'","error":"not that one"}}'
      else
        [ "$wanted" = default ] && wanted=claude-default-1
        model=$wanted
        echo '{"type":"control_response","response":{"subtype":"success","request_id":"'"$id"'"}}'
      fi
      if [ -n "$busy" ]; then
        busy=
        echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.001,"session_id":"sw-1"}'
      fi
      ;;
    *'"subtype":"set_permission_mode"'*)
      mode=$(printf '%s' "$line" | sed -n 's/.*"mode":"\([^"]*\)".*/\1/p')
      echo '{"type":"control_response","response":{"subtype":"success","request_id":"'"$id"'","response":{"mode":"'"$mode"'"}}}'
      ;;
    *'"subtype":"apply_flag_settings"'*)
      echo '{"type":"control_response","response":{"subtype":"success","request_id":"'"$id"'"}}'
      ;;
  esac
done
)SH";

// What claude answers when it is asked which models it offers: its
// default, an alias, a model by its full name - and then it ends, its
// input closed.
const char* const kLister = R"SH(#!/bin/sh
printf '%s\n' "$@" > "$QUCS_FAKE_DIR/lister-args"
while IFS= read -r line; do
  case "$line" in
    *'"subtype":"initialize"'*)
      printf '%s\n' "$line" > "$QUCS_FAKE_DIR/lister-request"
      printf '%s\n' '{"type":"control_response","response":{"subtype":"success","request_id":"qucs-models","response":{"models":[{"value":"default","resolvedModel":"claude-opus-5[1m]","displayName":"Default","description":"Opus 5 with 1M context \u00b7 Best for everyday tasks","supportsAutoMode":true},{"value":"claude-fable-5-1[1m]","resolvedModel":"claude-fable-5-1","displayName":"Fable","description":"Fable 5.1 \u00b7 Most capable","supportsAutoMode":true},{"value":"haiku","resolvedModel":"claude-haiku-4-5-20251001","displayName":"Haiku","description":"Haiku 4.5 \u00b7 Fastest"}]}}}'
      ;;
  esac
done
)SH";

// claude with a host's tool server: at the host's initialize, the MCP
// handshake and tools/list; at the prompt, a permission request for a
// tool that only looks and one for a tool that changes; once that is
// allowed (with all the host's tools), a call of it, then another request
// that needs no asking, then the end. What the session writes back goes
// to mcp-in.
const char* const kToolUser = R"SH(#!/bin/sh
printf '%s\n' "$@" > "$QUCS_FAKE_DIR/mcp-args"
while IFS= read -r line; do
  printf '%s\n' "$line" >> "$QUCS_FAKE_DIR/mcp-in"
  case "$line" in
    *'"subtype":"initialize"'*)
      echo '{"type":"control_request","request_id":"m1","request":{"subtype":"mcp_message","server_name":"fake","message":{"method":"initialize","params":{"protocolVersion":"2025-11-25"},"jsonrpc":"2.0","id":0}}}'
      echo '{"type":"control_request","request_id":"m2","request":{"subtype":"mcp_message","server_name":"fake","message":{"jsonrpc":"2.0","method":"notifications/initialized"}}}'
      echo '{"type":"control_request","request_id":"m3","request":{"subtype":"mcp_message","server_name":"fake","message":{"method":"tools/list","jsonrpc":"2.0","id":1}}}'
      ;;
    *'"type":"user"'*)
      echo '{"type":"system","subtype":"init","session_id":"mcp-1","model":"claude-test-1"}'
      echo '{"type":"assistant","message":{"content":[{"type":"tool_use","id":"u1","name":"mcp__fake__change","input":{"what":"x"}}]}}'
      echo '{"type":"control_request","request_id":"p1","request":{"subtype":"can_use_tool","tool_name":"mcp__fake__look","display_name":"Look","input":{},"permission_suggestions":[]}}'
      echo '{"type":"control_request","request_id":"p2","request":{"subtype":"can_use_tool","tool_name":"mcp__fake__change","display_name":"Change","input":{"what":"x"},"permission_suggestions":[]}}'
      ;;
    *'"request_id":"p2"'*'"allow"'*)
      echo '{"type":"control_request","request_id":"m4","request":{"subtype":"mcp_message","server_name":"fake","message":{"method":"tools/call","params":{"name":"change","arguments":{"what":"x"}},"jsonrpc":"2.0","id":2}}}'
      ;;
    *'"request_id":"m4"'*)
      echo '{"type":"control_request","request_id":"p3","request":{"subtype":"can_use_tool","tool_name":"mcp__fake__change","display_name":"Change","input":{"what":"y"},"permission_suggestions":[]}}'
      ;;
    *'"request_id":"p3"'*'"allow"'*)
      echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.001,"session_id":"mcp-1"}'
      ;;
  esac
done
)SH";

// A program whose server asks the user three questions (elicitation): yes
// or no, one of two, a small form; then asks to use the host's tool on
// something that cannot be undone, and on something that can. What the
// session writes back goes to ask-in.
const char* const kAsker = R"SH(#!/bin/sh
while IFS= read -r line; do
  printf '%s\n' "$line" >> "$QUCS_FAKE_DIR/ask-in"
  case "$line" in
    *'"type":"user"'*)
      echo '{"type":"system","subtype":"init","session_id":"ask-1","model":"claude-test-1"}'
      echo '{"type":"control_request","request_id":"e1","request":{"subtype":"elicitation","mcp_server_name":"fake","message":"Write over taken.sch?","requested_schema":{"type":"object","properties":{"confirm":{"type":"boolean"}},"required":["confirm"]}}}'
      echo '{"type":"control_request","request_id":"e2","request":{"subtype":"elicitation","mcp_server_name":"fake","message":"amp.sch has unsaved changes.","requested_schema":{"type":"object","properties":{"choice":{"type":"string","enum":["Save","Discard","Keep it open"]}}}}}'
      echo '{"type":"control_request","request_id":"e3","request":{"subtype":"elicitation","mcp_server_name":"fake","message":"Name the copy","requested_schema":{"type":"object","properties":{"name":{"type":"string","title":"Name"},"count":{"type":"integer"},"open":{"type":"boolean","default":true}}}}}'
      echo '{"type":"control_request","request_id":"e4","request":{"subtype":"elicitation","mcp_server_name":"fake","message":"Never mind","requested_schema":{"type":"object","properties":{"confirm":{"type":"boolean"}}}}}'
      ;;
    *'"request_id":"e4"'*)
      echo '{"type":"control_request","request_id":"p1","request":{"subtype":"can_use_tool","tool_name":"mcp__fake__change","display_name":"Change","input":{"what":"x"},"permission_suggestions":[]}}'
      ;;
    *'"request_id":"p1"'*'"allow"'*)
      echo '{"type":"control_request","request_id":"p2","request":{"subtype":"can_use_tool","tool_name":"mcp__fake__change","display_name":"Change","input":{"what":"wipe"},"permission_suggestions":[]}}'
      ;;
    *'"request_id":"p2"'*)
      echo '{"type":"control_request","request_id":"p3","request":{"subtype":"can_use_tool","tool_name":"mcp__fake__change","display_name":"Change","input":{"what":"y"},"permission_suggestions":[]}}'
      ;;
    *'"request_id":"p3"'*)
      echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.001,"session_id":"ask-1"}'
      ;;
  esac
done
)SH";

// The host of tools the fake program is told of.
class FakeHost : public qucs_s::claude::ToolHost
{
public:
    QString serverName() const override { return QStringLiteral("fake"); }
    QJsonArray tools() const override
    {
        return {QJsonObject{{"name", "look"}, {"description", "Looks"}, {"inputSchema", QJsonObject{{"type", "object"}}}},
                QJsonObject{{"name", "change"}, {"description", "Changes"}, {"inputSchema", QJsonObject{{"type", "object"}}}}};
    }
    QStringList readOnlyTools() const override { return {QStringLiteral("look")}; }
    QString actionOf(const QString&) const override { return QStringLiteral("change something in the fake"); }
    QString subjectOf(const QString&, const QJsonObject& a) const override
    {
        return QStringLiteral("what: ") + a.value("what").toString()
               + (a.contains("document") ? QStringLiteral(" in ") + a.value("document").toString() : QString());
    }
    QString instructions() const override { return QStringLiteral("Fake instructions."); }
    void callTool(const QString& tool, const QJsonObject& a, std::function<void(const QJsonObject&)> done) override
    {
        calls << tool;
        arguments << a;
        done(QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", "changed " + a.value("what").toString()}}}},
                         {"isError", false}});
    }
    // A conversation pinned: "change" is given the document.
    QJsonObject forDocument(const QString& tool, const QJsonObject& a, const QString& document) const override
    {
        if (tool != QLatin1String("change")) return a;
        QJsonObject with = a;
        with.insert("document", document);
        return with;
    }
    // What the session told it of the guards and of its mode.
    void setGuards(const qucs_s::claude::Guards& g) override { guards = g; }
    void setAsking(quint64 caller, bool on) override { asking.insert(caller, on); }
    // The calls the program cancelled.
    void cancelCall(quint64, const QString& tool) override { cancelled << tool; }
    QStringList cancelled;
    QStringList calls;
    QList<QJsonObject> arguments;
    qucs_s::claude::Guards guards{false, false};
    QHash<quint64, bool> asking;
};

// ... whose "change" takes its time: answered when the test says.
class SlowHost : public FakeHost
{
public:
    void callTool(const QString& tool, const QJsonObject& a, std::function<void(const QJsonObject&)> done) override
    {
        calls << tool;
        arguments << a;
        waiting = std::move(done);
    }
    std::function<void(const QJsonObject&)> waiting;
};

// ... whose "change" cannot be undone when it wipes.
class LastingHost : public FakeHost
{
public:
    bool irreversible(const QString& tool, const QJsonObject& a) const override
    {
        return tool == QLatin1String("change") && a.value("what").toString() == QLatin1String("wipe");
    }
};

// ... whose "change" types a command when it types: asked about every
// time, also where Claude acts on its own.
class TypingHost : public LastingHost
{
public:
    QString askedEachTime(const QString& tool, const QJsonObject& a) const override
    {
        return tool == QLatin1String("change") && a.value("what").toString() == QLatin1String("type")
                   ? QStringLiteral("What is typed runs with your rights.")
                   : QString();
    }
};

// ... whose "change" may be used without Claude Code's own check in auto
// mode, and whose "look" writes over a file when it overwrites.
class AutoHost : public TypingHost
{
public:
    QStringList autonomousTools() const override { return {QStringLiteral("change")}; }
    bool irreversible(const QString& tool, const QJsonObject& a) const override
    {
        return TypingHost::irreversible(tool, a) || (tool == QLatin1String("look") && a.value("what").toString() == QLatin1String("overwrite"));
    }
};

// ... with more to say than Claude Code keeps unless told: \a instructions
// characters of them, and a tool of \a description characters.
class WordyHost : public FakeHost
{
public:
    WordyHost(int instructions, int description) : a_instructions(instructions), a_description(description) {}
    QString instructions() const override { return QString(a_instructions, QLatin1Char('i')); }
    QJsonArray tools() const override
    {
        QJsonArray list = FakeHost::tools();
        list.append(QJsonObject{{"name", "explain"}, {"description", QString(a_description, QLatin1Char('d'))}, {"inputSchema", QJsonObject{{"type", "object"}}}});
        return list;
    }

private:
    int a_instructions;
    int a_description;
};

// A program that says how much of a server's instructions it keeps.
const char* const kCapper = "#!/bin/sh\nIFS= read -r line\nprintf '%s' \"${CLAUDE_CODE_MAX_MCP_DESCRIPTION_LENGTH-unset}\" > \"$QUCS_FAKE_DIR/cap\"\nexit 3\n";

// A program that has no conversation to continue (--resume): it says so as
// Claude Code does, and ends; without, it answers, with its commands.
// Logs its arguments (cacher-args) and each prompt (cacher-prompts). A prompt of
// /compact is answered as Claude Code compacts; any other with a reply that
// read 305 010 tokens of context.
const char* const kCacher = R"SH(#!/bin/sh
printf '%s\n' "$@" >> "$QUCS_FAKE_DIR/cacher-args"
while IFS= read -r line; do
  case "$line" in
    *'"type":"user"'*)
      printf '%s\n' "$line" >> "$QUCS_FAKE_DIR/cacher-prompts"
      echo '{"type":"system","subtype":"init","session_id":"cache-1","model":"claude-opus-5-5","slash_commands":["compact"]}'
      case "$line" in
        *[[:punct:]]/compact[[:punct:]]*)
          echo '{"type":"system","subtype":"compact_boundary","compact_metadata":{"trigger":"manual","pre_tokens":305010}}'
          echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"","total_cost_usd":0.001,"session_id":"cache-1"}'
          ;;
        *)
          echo '{"type":"assistant","message":{"model":"claude-opus-5-5","content":[{"type":"text","text":"Read it."}],"usage":{"input_tokens":10,"cache_read_input_tokens":300000,"cache_creation_input_tokens":5000,"output_tokens":20}}}'
          echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"Read it.","total_cost_usd":0.001,"session_id":"cache-1"}'
          ;;
      esac
      ;;
  esac
done
)SH";

const char* const kResumer = R"SH(#!/bin/sh
printf '%s\n' "$@" >> "$QUCS_FAKE_DIR/resumer-args"
case " $* " in
  *" --resume gone-1 "*)
    read -r line
    echo '{"type":"result","subtype":"error_during_execution","is_error":true,"num_turns":0,"session_id":"gone-1","total_cost_usd":0}'
    echo 'No conversation found with session ID: gone-1' >&2
    exit 1
    ;;
esac
while IFS= read -r line; do
  case "$line" in
    *'"type":"user"'*)
      printf '%s\n' "$line" >> "$QUCS_FAKE_DIR/resumer-prompts"
      echo '{"type":"system","subtype":"init","session_id":"fresh-1","model":"claude-test-1","slash_commands":["compact","context","doctor","my-skill"],"terminal_slash_commands":["doctor"]}'
      echo '{"type":"assistant","message":{"content":[{"type":"text","text":"Fresh."}]}}'
      echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"Fresh.","total_cost_usd":0.001,"session_id":"fresh-1"}'
      ;;
  esac
done
)SH";

// Each start a line of its arguments (rewinder-starts), each prompt a line
// (rewinder-prompts) and a reply whose message has a uuid, m<k> for the
// k-th prompt of all. Taken back to "bad-point" (--resume-session-at), it
// says it has no such message, as Claude Code does, and ends; forked, its
// session is forked-<starts>. A prompt with "slow" in it does not end.
const char* const kRewinder = R"SH(#!/bin/sh
echo "$*" >> "$QUCS_FAKE_DIR/rewinder-starts"
sid=s-1
case " $* " in
  *" --resume-session-at bad-point "*)
    read -r line
    echo '{"type":"result","subtype":"error_during_execution","is_error":true,"num_turns":0,"session_id":"x","total_cost_usd":0}'
    echo 'No message found with message.uuid of: bad-point' >&2
    exit 1
    ;;
  *" --fork-session "*) sid=forked-$(wc -l < "$QUCS_FAKE_DIR/rewinder-starts" | tr -d ' ') ;;
  *" --resume "*) sid=$(echo " $* " | sed 's/.* --resume \([^ ]*\) .*/\1/') ;;
esac
while IFS= read -r line; do
  case "$line" in
    *'"type":"user"'*)
      printf '%s\n' "$line" >> "$QUCS_FAKE_DIR/rewinder-prompts"
      k=$(wc -l < "$QUCS_FAKE_DIR/rewinder-prompts" | tr -d ' ')
      echo '{"type":"system","subtype":"init","session_id":"'"$sid"'","model":"claude-test-1"}'
      case "$line" in
        *slow*)
          echo '{"type":"assistant","uuid":"m'"$k"'","message":{"content":[{"type":"tool_use","id":"t'"$k"'","name":"Bash","input":{"command":"sleep 100"}}]}}'
          ;;
        *)
          echo '{"type":"assistant","uuid":"m'"$k"'","message":{"content":[{"type":"text","text":"Reply '"$k"'."}]}}'
          echo '{"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.001,"session_id":"'"$sid"'"}'
          ;;
      esac
      ;;
  esac
done
)SH";

// A program that fails at once.
const char* const kBroken = "#!/bin/sh\necho 'Invalid API key' >&2\nexit 3\n";

// The tooltip of the text \a text in the document, where it is drawn.
QString toolTipOf(const QTextDocument* doc, const QString& text)
{
    for (QTextBlock b = doc->begin(); b.isValid(); b = b.next())
        for (auto it = b.begin(); !it.atEnd(); ++it)
            if (it.fragment().text() == text) return it.fragment().charFormat().toolTip();
    return QString();
}

// A time is judged in Release alone (aLongReplyIsReadInLinearTime says why).
#if defined(__SANITIZE_ADDRESS__)
constexpr bool kTimesJudged = false;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
constexpr bool kTimesJudged = false;
#else
constexpr bool kTimesJudged = true;
#endif
#else
constexpr bool kTimesJudged = true;
#endif

} // namespace

class TestClaudeCode : public QObject
{
    Q_OBJECT

    QTemporaryDir dir;

    QString script(const QString& name, const char* text)
    {
        QFile f(dir.filePath(name));
        if (!f.open(QIODevice::WriteOnly)) return {};
        f.write(text);
        f.close();
        f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        return f.fileName();
    }

    QString fresh(const QString& name)
    {
        const QString path = dir.filePath(name);
        QDir(path).removeRecursively();
        QDir().mkpath(path);
        return QFileInfo(path).canonicalFilePath();
    }

    // The math typeset in a transcript: each image's TeX (its tool tip).
    static QStringList mathIn(QTextDocument* doc)
    {
        QStringList tex;
        for (QTextBlock b = doc->begin(); b.isValid(); b = b.next())
            for (auto it = b.begin(); !it.atEnd(); ++it) {
                const QTextCharFormat f = it.fragment().charFormat();
                if (f.objectType() == qucs_s::math::MathObject::Type) tex << f.toolTip();
            }
        return tex;
    }

    static QString read(const QString& path)
    {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    }

    void skipWithoutShell()
    {
#ifdef Q_OS_WIN
        QSKIP("the fake claude is a shell script");
#endif
    }

    // ------------------------------------------------------------------
    // Reply: the menu reached as a user reaches it.

    // A finished reply of Claude's, drawn.
    static void feedReply(ClaudeCodePanel& panel, const QString& markdown)
    {
        const QJsonObject text{{"type", "text"}, {"text", markdown}};
        const QJsonObject message{{"content", QJsonArray{text}}};
        panel.session()->handleLine(QJsonDocument(QJsonObject{{"type", "assistant"}, {"message", message}}).toJson(QJsonDocument::Compact));
        panel.renderNow();
    }

    // More of a reply being written (begun: the first piece of it), drawn.
    static void feedPiece(ClaudeCodePanel& panel, const QString& text, bool begin = false)
    {
        if (begin) {
            const QJsonObject block{{"type", "text"}, {"text", ""}};
            const QJsonObject event{{"type", "content_block_start"}, {"content_block", block}};
            panel.session()->handleLine(QJsonDocument(QJsonObject{{"type", "stream_event"}, {"event", event}}).toJson(QJsonDocument::Compact));
        }
        const QJsonObject delta{{"type", "text_delta"}, {"text", text}};
        const QJsonObject event{{"type", "content_block_delta"}, {"delta", delta}};
        panel.session()->handleLine(QJsonDocument(QJsonObject{{"type", "stream_event"}, {"event", event}}).toJson(QJsonDocument::Compact));
        panel.renderNow();
    }

    // From the start of the first \a from to the end of the first \a to after
    // it chosen in \a view; false where either is not there.
    static bool choose(QTextEdit* view, const QString& from, const QString& to)
    {
        QTextDocument* doc = view->document();
        const QTextCursor first = doc->find(from, 0, QTextDocument::FindCaseSensitively);
        if (first.isNull()) return false;
        const QTextCursor last = doc->find(to, first.selectionStart(), QTextDocument::FindCaseSensitively);
        if (last.isNull()) return false;
        QTextCursor c(doc);
        c.setPosition(first.selectionStart());
        c.setPosition(last.selectionEnd(), QTextCursor::KeepAnchor);
        view->setTextCursor(c);
        return true;
    }

    // Where the selection starts in \a view's viewport, a right click on it:
    // out of sight (it is long), the middle of the view.
    static QPoint onSelection(QTextEdit* view)
    {
        QTextCursor c = view->textCursor();
        c.setPosition(c.selectionStart());
        const QPoint at = view->cursorRect(c).center();
        return view->viewport()->rect().contains(at) ? at : view->viewport()->rect().center();
    }

    // A right click on \a where at \a at, as a mouse's comes through the
    // window; \a act has the menu it shows once that is up, to close or to
    // choose from. False: none came.
    static bool rightClickThen(QWidget* where, const QPoint& at, const std::function<void(QMenu*)>& act)
    {
        bool seen = false;
        // (Looked for until it is up: a timer of some milliseconds, on a busy
        // machine, went off before the click was dealt with - no menu to see,
        // and then one up that nothing closed.)
        QTimer look;
        look.setInterval(5);
        QObject::connect(&look, &QTimer::timeout, where, [&look, &seen, &act] {
            auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
            if (menu == nullptr) return;
            look.stop();
            seen = true;
            act(menu);
        });
        look.start();
        QWidget* window = where->window();
        // (The pointer away and back: a second press where the last one was
        // would be a double click, which opens no menu.)
        const QPoint point = where->mapTo(window, at);
        QTest::mouseMove(window->windowHandle(), point + QPoint(point.x() > 40 ? -20 : 20, 0));
        QTest::mouseClick(window->windowHandle(), Qt::RightButton, Qt::NoModifier, point);
        for (int i = 0; i < 200 && !seen; ++i) QTest::qWait(10);
        return seen;
    }

    // That right click: the items of its menu ("(off)": not enabled), and -
    // \a chosen named - a click on that item, else the menu closed.
    // \a whileOpen runs with it up.
    static QStringList rightClick(QWidget* where, const QPoint& at, const QString& chosen = {}, const std::function<void()>& whileOpen = {})
    {
        QStringList items;
        rightClickThen(where, at, [&items, chosen, whileOpen](QMenu* menu) {
            if (whileOpen) whileOpen();
            QAction* item = nullptr;
            for (QAction* a : menu->actions()) {
                if (a->isSeparator()) continue;
                const QString text = a->text().remove(QLatin1Char('&')).section(QLatin1Char('\t'), 0, 0);
                items << text + (a->isEnabled() ? QString() : QStringLiteral(" (off)"));
                if (text == chosen) item = a;
            }
            // (An item there but off: a click on it leaves the menu up, for the
            // watchdog to close a minute later. Closed now, as the click would
            // have done nothing; the test's check after it fails at once.)
            if (item == nullptr || !item->isEnabled()) menu->close();
            else QTest::mouseClick(menu, Qt::LeftButton, Qt::NoModifier, menu->actionGeometry(item).center());
        });
        return items;
    }

    // What a Reply to the first \a from through the first \a to after it puts
    // in an empty composer.
    static QString quoteOf(ClaudeCodePanel& panel, const QString& from, const QString& to)
    {
        panel.composer()->clear();
        if (!choose(panel.transcript(), from, to)) return QStringLiteral("(not found: %1 ... %2)").arg(from, to);
        rightClick(panel.transcript()->viewport(), onSelection(panel.transcript()), QStringLiteral("Reply"));
        return panel.composer()->toPlainText();
    }

    // A panel on the fake that logs what it is sent, shown.
    void showForReply(ClaudeCodePanel& panel, const QString& name)
    {
        panel.setDefaultDirectory(fresh(name));
        panel.session()->setProgram(script("resumer", kResumer));
        panel.resize(640, 800);
        panel.show();
    }

private slots:
    void initTestCase()
    {
        QVERIFY(dir.isValid());
        useIsolatedSettings(dir.filePath("settings"));
        qputenv("QUCS_FAKE_DIR", dir.path().toUtf8());
        qputenv("QUCS_CLAUDE", "/nonexistent/claude");   // never the real one
    }

    // -p with stream-json both ways, partial messages and the permission
    // prompts to us; the mode only when it is not "ask", the model, the
    // session to continue.
    void theCommandLineCarriesTheOptions()
    {
        const QStringList plain = qucs_s::claude::arguments({});
        QVERIFY(plain.contains("-p"));
        QCOMPARE(plain.at(plain.indexOf("--input-format") + 1), QStringLiteral("stream-json"));
        QCOMPARE(plain.at(plain.indexOf("--output-format") + 1), QStringLiteral("stream-json"));
        QVERIFY(plain.contains("--verbose"));
        QVERIFY(plain.contains("--include-partial-messages"));
        QCOMPARE(plain.at(plain.indexOf("--permission-prompt-tool") + 1), QStringLiteral("stdio"));
        QVERIFY(!plain.contains("--permission-mode"));
        QVERIFY(!plain.contains("--resume"));
        QVERIFY(!plain.contains("--model"));
        // Auto-compact told always, on by default (over the user's own settings).
        QCOMPARE(plain.at(plain.indexOf("--settings") + 1), QStringLiteral(R"({"autoCompactEnabled":true})"));
        qucs_s::claude::Options off;
        off.autoCompact = false;
        const QStringList noCompact = qucs_s::claude::arguments(off);
        QCOMPARE(noCompact.at(noCompact.indexOf("--settings") + 1), QStringLiteral(R"({"autoCompactEnabled":false})"));

        qucs_s::claude::Options options;
        options.permissionMode = "acceptEdits";
        options.model = "opus";
        options.resume = "s-9";
        options.appendSystemPrompt = "Be brief.";
        options.mcpConfig = "{}";
        options.allowedTools = {"mcp__a__b", "mcp__a__c"};
        const QStringList all = qucs_s::claude::arguments(options);
        QCOMPARE(all.at(all.indexOf("--mcp-config") + 1), QStringLiteral("{}"));
        QCOMPARE(all.at(all.indexOf("--allowedTools") + 1), QStringLiteral("mcp__a__b,mcp__a__c"));
        QCOMPARE(all.at(all.indexOf("--permission-mode") + 1), QStringLiteral("acceptEdits"));
        QCOMPARE(all.at(all.indexOf("--model") + 1), QStringLiteral("opus"));
        QCOMPARE(all.at(all.indexOf("--resume") + 1), QStringLiteral("s-9"));
        QCOMPARE(all.at(all.indexOf("--append-system-prompt") + 1), QStringLiteral("Be brief."));
    }

    // Auto-compact on in every conversation unless set off under ⋯: its
    // item checked at first; off, kept in the settings and told to the
    // program at once - another tab's as its menu shows, a new one's at
    // its start.
    void autoCompactIsOnUnlessSetOff()
    {
        QucsSettingsFile().remove("ClaudeCode/autoCompact");
        ClaudeCodePanel panel, other;
        QVERIFY(panel.session()->autoCompact() && other.session()->autoCompact());
        auto* item = panel.findChild<QAction*>(QStringLiteral("claudeAutoCompact"));
        QVERIFY(item != nullptr);
        auto* menu = qobject_cast<QMenu*>(item->parent());
        QVERIFY(menu != nullptr);
        emit menu->aboutToShow();
        QVERIFY(item->isCheckable() && item->isChecked());
        item->trigger();
        QVERIFY(!item->isChecked());
        QVERIFY(!panel.session()->autoCompact());
        QCOMPARE(QucsSettingsFile().value("ClaudeCode/autoCompact").toBool(), false);
        auto* otherItem = other.findChild<QAction*>(QStringLiteral("claudeAutoCompact"));
        emit qobject_cast<QMenu*>(otherItem->parent())->aboutToShow();
        QVERIFY(!otherItem->isChecked() && !other.session()->autoCompact());
        ClaudeCodePanel third;
        QVERIFY(!third.session()->autoCompact());
        QucsSettingsFile().setValue("ClaudeCode/autoCompact", true);
        third.reloadSettings();
        QVERIFY(third.session()->autoCompact());
        QucsSettingsFile().remove("ClaudeCode/autoCompact");
#ifndef Q_OS_WIN
        // Off before it starts: started with it off.
        QFile::remove(dir.filePath("switcher-args"));
        Session s;
        s.setProgram(script("switcher", kSwitcher));
        s.setWorkingDirectory(fresh("compactwork"));
        s.setAutoCompact(false);
        QSignalSpy turns(&s, &Session::turnFinished);
        QVERIFY(s.send("Hello"));
        QVERIFY(turns.wait(10000));
        const QStringList args = read(dir.filePath("switcher-args")).split('\n');
        QCOMPARE(args.value(args.indexOf("--settings") + 1), QStringLiteral(R"({"autoCompactEnabled":false})"));
        s.stop();
#endif
    }

    // The guards under ⋯ > Permissions - a schematic's commands, files
    // outside the workspace - on unless set off: each item checked at
    // first; off, kept in the settings and given to the host at once (for
    // every conversation), another tab's item as its menu shows, a new
    // tab's at its start. The host is told whether the conversation's mode
    // asks: not in Bypass Permissions.
    void guardsAreChosenUnderExtras()
    {
        QucsSettingsFile().remove("ClaudeCode/askBeforeCommands");
        QucsSettingsFile().remove("ClaudeCode/askOutsideWorkspace");
        ClaudeCodePanel panel, other;
        FakeHost host;
        panel.session()->setToolHost(&host);
        QVERIFY(host.guards.commands && host.guards.outside);
        QCOMPARE(host.asking.size(), 1);
        QVERIFY(host.asking.begin().value());
        auto* commands = panel.findChild<QAction*>(QStringLiteral("claudeAskCommands"));
        auto* outside = panel.findChild<QAction*>(QStringLiteral("claudeAskOutside"));
        QVERIFY(commands != nullptr && outside != nullptr);
        // Their own menu, Extras, right under Model and not among the
        // modes, the two extra permission settings in it.
        auto* menu = qobject_cast<QMenu*>(commands->parent());
        QVERIFY(menu != nullptr && menu == outside->parent() && menu->title() == ClaudeCodePanel::tr("Extras"));
        auto* top = panel.findChild<QMenu*>(QString(), Qt::FindDirectChildrenOnly);
        QVERIFY(top != nullptr);
        QStringList titles;
        QMenu* permissions = nullptr;
        for (QAction* a : top->actions())
            if (QMenu* sub = a->menu(); sub != nullptr) {
                titles << sub->title();
                if (sub->title() == ClaudeCodePanel::tr("Permissions")) permissions = sub;
            }
        // Extras right under Model, and the menus below it where they were.
        QCOMPARE(titles.mid(0, 3), (QStringList{ClaudeCodePanel::tr("Permissions"), ClaudeCodePanel::tr("Model"),
                                                ClaudeCodePanel::tr("Extras")}));
        // The Permissions menu holds the modes alone now.
        QVERIFY(permissions != nullptr);
        for (QAction* a : permissions->actions()) {
            QVERIFY2(a->objectName() != QLatin1String("claudeAskCommands")
                         && a->objectName() != QLatin1String("claudeAskOutside"), qPrintable(a->text()));
            QVERIFY2(a->isSeparator() || a->actionGroup() != nullptr, qPrintable(a->text()));
        }
        emit menu->aboutToShow();
        QVERIFY(commands->isCheckable() && commands->isChecked() && outside->isCheckable() && outside->isChecked());
        QVERIFY(commands->actionGroup() == nullptr);   // (not one of the modes)
        commands->trigger();
        QVERIFY(!commands->isChecked() && outside->isChecked());
        QVERIFY(!panel.session()->guards().commands && panel.session()->guards().outside);
        QVERIFY(!host.guards.commands && host.guards.outside);
        QCOMPARE(QucsSettingsFile().value("ClaudeCode/askBeforeCommands").toBool(), false);
        outside->trigger();
        QVERIFY(!host.guards.outside);
        auto* otherCommands = other.findChild<QAction*>(QStringLiteral("claudeAskCommands"));
        emit qobject_cast<QMenu*>(otherCommands->parent())->aboutToShow();
        QVERIFY(!otherCommands->isChecked() && !other.session()->guards().commands && !other.session()->guards().outside);
        ClaudeCodePanel third;
        QVERIFY(!third.session()->guards().commands && !third.session()->guards().outside);
        QucsSettingsFile().setValue("ClaudeCode/askBeforeCommands", true);
        third.reloadSettings();
        QVERIFY(third.session()->guards().commands && !third.session()->guards().outside);
        // The mode: asking but where nothing is asked.
        Session* s = panel.session();
        s->setPermissionMode("bypassPermissions");
        QVERIFY(!host.asking.begin().value());
        s->setPermissionMode("auto");
        QVERIFY(host.asking.begin().value());
        s->setPermissionMode("acceptEdits");
        QVERIFY(host.asking.begin().value());
        // A session given the host in bypass: told so at once.
        FakeHost second;   // (outlives the session)
        Session bypassing;
        bypassing.setPermissionMode("bypassPermissions");
        bypassing.setToolHost(&second);
        QCOMPARE(second.asking.size(), 1);
        QVERIFY(!second.asking.begin().value());
        panel.session()->setToolHost(nullptr);
        QucsSettingsFile().remove("ClaudeCode/askBeforeCommands");
        QucsSettingsFile().remove("ClaudeCode/askOutsideWorkspace");
    }

    // The program the settings name, else claude on PATH, else where its
    // installers put it (a desktop start has no PATH of the shell's).
    void theProgramIsFoundWhereItsInstallersPutIt()
    {
        skipWithoutShell();
        const QString home = fresh("home");
        QDir().mkpath(home + "/.local/bin");
        QFile f(home + "/.local/bin/claude");
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("#!/bin/sh\n");
        f.close();
        f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

        const QByteArray path = qgetenv("PATH");
        qputenv("PATH", fresh("emptypath").toUtf8());
        QCOMPARE(qucs_s::claude::findProgram(QString(), home), f.fileName());
        QCOMPARE(qucs_s::claude::findProgram(f.fileName(), home), f.fileName());
        QCOMPARE(qucs_s::claude::findProgram(home + "/no/such/claude", home), QString());
        QCOMPARE(qucs_s::claude::findProgram(QString(), fresh("nobody")).isEmpty()
                     || !qucs_s::claude::findProgram(QString(), fresh("nobody")).startsWith(dir.path()),
                 true);
        qputenv("PATH", path);
    }

    // What a tool is about, in one line: a file inside the folder
    // relative to it, a command, a pattern.
    void aToolIsSummedUpInALine()
    {
        const QString work = "/work/proj";
        QCOMPARE(qucs_s::claude::toolSubject("Read", {{"file_path", "/work/proj/a/b.sch"}}, work), QStringLiteral("a/b.sch"));
        QCOMPARE(qucs_s::claude::toolSubject("Edit", {{"file_path", "/elsewhere/c.sch"}}, work), QStringLiteral("/elsewhere/c.sch"));
        QCOMPARE(qucs_s::claude::toolSubject("Bash", {{"command", "ngspice -b x.cir"}}, work), QStringLiteral("ngspice -b x.cir"));
        QVERIFY(qucs_s::claude::toolSubject("Bash", {{"command", "a\nb"}}, work).startsWith("a "));
        QCOMPARE(qucs_s::claude::toolSubject("Grep", {{"pattern", "<R"}, {"path", "/work/proj/sub"}}, work),
                 QStringLiteral("<R  in sub"));
        QCOMPARE(qucs_s::claude::toolSubject("WebFetch", {{"url", "https://x.org"}}, work), QStringLiteral("https://x.org"));
    }

    // The stream, line by line, becomes the session's signals and states.
    void theStreamBecomesSignals()
    {
        Session s;
        s.setProgram("claude");
        s.setWorkingDirectory("/work");
        QSignalSpy started(&s, &Session::sessionStarted);
        QSignalSpy streamed(&s, &Session::replyStreamed);
        QSignalSpy finished(&s, &Session::replyFinished);
        QSignalSpy tools(&s, &Session::toolStarted);
        QSignalSpy toolEnds(&s, &Session::toolFinished);
        QSignalSpy asks(&s, &Session::permissionRequested);
        QSignalSpy notices(&s, &Session::notice);
        QSignalSpy turns(&s, &Session::turnFinished);

        s.handleLine(R"({"type":"system","subtype":"init","session_id":"abc","model":"claude-opus-5-5","claude_code_version":"2.1"})");
        QCOMPARE(started.count(), 1);
        QCOMPARE(s.sessionId(), QStringLiteral("abc"));
        QCOMPARE(s.modelInUse(), QStringLiteral("claude-opus-5-5"));

        s.handleLine(R"({"type":"stream_event","event":{"type":"content_block_start","content_block":{"type":"text","text":""}}})");
        s.handleLine(R"({"type":"stream_event","event":{"type":"content_block_delta","delta":{"type":"text_delta","text":"Hel"}}})");
        s.handleLine(R"({"type":"stream_event","event":{"type":"content_block_delta","delta":{"type":"text_delta","text":"lo"}}})");
        QCOMPARE(streamed.count(), 2);
        QCOMPARE(streamed.last().at(0).toString(), QStringLiteral("Hello"));
        s.handleLine(R"({"type":"assistant","message":{"content":[{"type":"text","text":"Hello"}]}})");
        QCOMPARE(finished.count(), 1);

        // A subagent's text is not the reply.
        s.handleLine(R"({"type":"assistant","parent_tool_use_id":"x","message":{"content":[{"type":"text","text":"inner"}]}})");
        QCOMPARE(finished.count(), 1);

        s.handleLine(R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"t1","name":"Edit","input":{"file_path":"/work/a.sch","old_string":"1k","new_string":"2k"}}]}})");
        QCOMPARE(tools.count(), 1);
        QCOMPARE(tools.last().at(1).toString(), QStringLiteral("Edit"));
        QCOMPARE(tools.last().at(2).toString(), QStringLiteral("a.sch"));

        s.handleLine(R"({"type":"control_request","request_id":"r1","request":{"subtype":"can_use_tool","tool_name":"Edit","input":{"file_path":"/work/a.sch","old_string":"1k","new_string":"2k"},"permission_suggestions":[{"type":"setMode","mode":"acceptEdits","destination":"session"}]}})");
        QCOMPARE(asks.count(), 1);
        const auto request = asks.last().at(0).value<PermissionRequest>();
        QCOMPARE(request.id, QStringLiteral("r1"));
        QCOMPARE(request.tool, QStringLiteral("Edit"));
        QCOMPARE(request.subject, QStringLiteral("a.sch"));
        QVERIFY(request.detail.contains("- 1k"));
        QVERIFY(request.detail.contains("+ 2k"));
        QVERIFY(request.canAllowEdits);
        QCOMPARE(s.state(), State::Waiting);

        s.handleLine(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"t1","content":[{"type":"text","text":"ok"}],"is_error":false}]}})");
        QCOMPARE(toolEnds.count(), 1);
        QCOMPARE(toolEnds.last().at(1).toBool(), false);
        QCOMPARE(toolEnds.last().at(2).toString(), QStringLiteral("ok"));

        s.handleLine(R"({"type":"system","subtype":"permission_denied","tool_name":"Bash","message":"Bash was denied"})");
        s.handleLine("a warning that is not JSON");
        QCOMPARE(notices.count(), 2);

        s.handleLine(R"({"type":"result","subtype":"success","is_error":false,"duration_ms":4200,"num_turns":3,"result":"Hello","total_cost_usd":0.25,"modelUsage":{"claude-opus-5-5":{"inputTokens":10,"outputTokens":200,"cacheReadInputTokens":3000,"cacheCreationInputTokens":400,"costUSD":0.24},"claude-haiku-4-5":{"inputTokens":5,"outputTokens":15,"cacheReadInputTokens":0,"cacheCreationInputTokens":0,"costUSD":0.01}},"usage":{"input_tokens":10,"output_tokens":200},"permission_denials":[{"tool_name":"Bash"}]})");
        QCOMPARE(turns.count(), 1);
        const auto result = turns.last().at(0).value<TurnResult>();
        QVERIFY(result.ok);
        QCOMPARE(result.durationMs, qint64(4200));
        QCOMPARE(result.turns, 3);
        QCOMPARE(result.denials, 1);
        QCOMPARE(result.costUsd, 0.25);
        // Its tokens: every model's (the main loop's "usage" leaves the
        // others out).
        QCOMPARE(result.tokens.input, qint64(15));
        QCOMPARE(result.tokens.output, qint64(215));
        QCOMPARE(result.tokens.cacheRead, qint64(3000));
        QCOMPARE(result.tokens.cacheWrite, qint64(400));
        QCOMPARE(result.tokens.total(), qint64(3630));
        QCOMPARE(result.conversationTokens, result.tokens);
        QCOMPARE(result.changedFiles, QStringList{"/work/a.sch"});
        QCOMPARE(s.state(), State::Ready);

        // The program counts its cost from its start: a turn's is what it added.
        // Its tokens likewise.
        s.handleLine(R"({"type":"result","subtype":"success","is_error":false,"duration_ms":10,"num_turns":1,"result":"x","total_cost_usd":0.30,"modelUsage":{"claude-opus-5-5":{"inputTokens":20,"outputTokens":260,"cacheReadInputTokens":7000,"cacheCreationInputTokens":500},"claude-haiku-4-5":{"inputTokens":5,"outputTokens":15,"cacheReadInputTokens":0,"cacheCreationInputTokens":0}}})");
        QVERIFY(qAbs(turns.last().at(0).value<TurnResult>().costUsd - 0.05) < 1e-9);
        QVERIFY(qAbs(turns.last().at(0).value<TurnResult>().conversationCostUsd - 0.30) < 1e-9);
        const auto second = turns.last().at(0).value<TurnResult>();
        QCOMPARE(second.tokens.input, qint64(10));
        QCOMPARE(second.tokens.output, qint64(60));
        QCOMPARE(second.tokens.cacheRead, qint64(4000));
        QCOMPARE(second.tokens.cacheWrite, qint64(100));
        QCOMPARE(second.conversationTokens.total(), qint64(3630 + 4170));
        QCOMPARE(s.conversationTokens(), second.conversationTokens);

        s.handleLine(R"({"type":"result","subtype":"error_max_turns","is_error":true,"duration_ms":1,"num_turns":9,"result":""})");
        QCOMPARE(s.state(), State::Failed);
        QVERIFY(s.detail().contains("too many steps"));
        // A sign-in that failed: how to sign in again, which /login in the
        // dock cannot do.
        s.handleLine(R"({"type":"result","subtype":"success","is_error":true,"duration_ms":1,"num_turns":1,"result":"Failed to authenticate. API Error: 401"})");
        QCOMPARE(s.state(), State::Failed);
        QVERIFY2(s.detail().contains("run claude in a terminal"), qPrintable(s.detail()));
        // (A result with no tokens takes none away.)
        QVERIFY(turns.last().at(0).value<TurnResult>().tokens.isEmpty());
        QCOMPARE(s.conversationTokens().total(), qint64(3630 + 4170));
    }

    // The tokens of a result: its "modelUsage" is the program's running
    // total, each turn what it added (a zeroed one, as a crash's, takes
    // nothing away); without one, its "usage" is the turn's own.
    void aTurnsTokensAreCounted()
    {
        using qucs_s::claude::TokenUsage;
        const auto result = [](const char* usage) {
            return QByteArray(R"({"type":"result","subtype":"success","is_error":false,"num_turns":1,"result":"x",)") + usage + "}";
        };
        {
            Session s;
            QSignalSpy turns(&s, &Session::turnFinished);
            s.handleLine(result(R"("modelUsage":{"m":{"inputTokens":100,"outputTokens":10,"cacheReadInputTokens":1000,"cacheCreationInputTokens":50}})"));
            s.handleLine(result(R"("modelUsage":{"m":{"inputTokens":0,"outputTokens":0,"cacheReadInputTokens":0,"cacheCreationInputTokens":0}})"));
            QVERIFY(turns.last().at(0).value<TurnResult>().tokens.isEmpty());
            s.handleLine(result(R"("modelUsage":{"m":{"inputTokens":130,"outputTokens":30,"cacheReadInputTokens":2500,"cacheCreationInputTokens":50}})"));
            const auto r = turns.last().at(0).value<TurnResult>();
            QCOMPARE(r.tokens.total(), qint64(30 + 20 + 1500));
            QCOMPARE(r.conversationTokens.total(), qint64(2710));
        }
        {
            Session s;
            QSignalSpy turns(&s, &Session::turnFinished);
            const QByteArray turn = result(R"("usage":{"input_tokens":7,"output_tokens":9,"cache_read_input_tokens":100,"cache_creation_input_tokens":20})");
            s.handleLine(turn);
            s.handleLine(turn);
            const auto r = turns.last().at(0).value<TurnResult>();
            QCOMPARE(r.tokens.total(), qint64(136));
            QCOMPARE(r.conversationTokens.total(), qint64(272));
            // Continued from a conversation kept, and forgotten with it.
            s.setConversationTotals(TokenUsage{1000, 2000, 3000, 4000}, 1.5);
            s.handleLine(turn);
            QCOMPARE(turns.last().at(0).value<TurnResult>().conversationTokens.total(), qint64(10136));
            QVERIFY(qAbs(s.conversationCost() - 1.5) < 1e-9);
            s.reset();
            QVERIFY(s.conversationTokens().isEmpty());
            QCOMPARE(s.conversationCost(), 0.0);
        }
    }

    void numbersPastAnyRangeAreBounded()
    {
        // The fuzzing of 22 October: a garbled result's 1e308 tokens were
        // converted past qint64's range, and two of them summed wrapped
        // round (undefined both; CI's sanitizers stop at the first) - so too
        // a rate limit's reset time and a turn's duration.
        using qucs_s::claude::TokenUsage;
        QCOMPARE(qucs_s::claude::tokenCount(QJsonValue(1e308)), qint64(1e15));
        QCOMPARE(qucs_s::claude::tokenCount(QJsonValue(-5.0)), qint64(0));
        QCOMPARE(qucs_s::claude::tokenCount(QJsonValue(QStringLiteral("12"))), qint64(0));
        QCOMPARE(qucs_s::claude::tokenCount(QJsonValue(42.7)), qint64(42));
        TokenUsage sum{std::numeric_limits<qint64>::max(), 0, 0, 0};
        sum += TokenUsage{std::numeric_limits<qint64>::max(), 1, 1, 1};
        QCOMPARE(sum.input, qint64(1'000'000'000'000'000'000));
        QVERIFY(sum.total() > 0);
        Session s;
        QSignalSpy turns(&s, &Session::turnFinished);
        QSignalSpy notices(&s, &Session::notice);
        const QByteArray huge = R"({"type":"result","subtype":"success","is_error":false,"num_turns":1,"result":"x","duration_ms":1e308,"total_cost_usd":1e308,)"
                                R"("modelUsage":{"a":{"inputTokens":1e308,"outputTokens":1e308},"b":{"inputTokens":1e308,"outputTokens":1e308}}})";
        for (int i = 0; i < 3; ++i) s.handleLine(huge);
        QCOMPARE(turns.count(), 3);
        const auto r = turns.last().at(0).value<TurnResult>();
        QVERIFY(r.conversationTokens.total() > 0);
        QVERIFY(r.durationMs > 0);
        QVERIFY(r.conversationCostUsd >= 0 && r.conversationCostUsd < 1e9);
        s.handleLine(R"({"type":"rate_limit_event","rate_limit_info":{"status":"rejected","resetsAt":1e308}})");
        QCOMPARE(notices.count(), 1);
    }

    // A whole turn with the program: the prompt goes in, the permission
    // request comes out and its answer goes back (edits allowed for the
    // session), the turn ends with the file it wrote. Stopped, the program
    // is started again for the next prompt, continuing the conversation.
    void aTurnWithTheProgram()
    {
        skipWithoutShell();
        QFile::remove(dir.filePath("answers"));
        QFile::remove(dir.filePath("prompts"));
        const QString work = fresh("work");
        Session s;
        s.setProgram(script("writer", kWriter));
        s.setWorkingDirectory(work);
        QSignalSpy asks(&s, &Session::permissionRequested);
        QSignalSpy turns(&s, &Session::turnFinished);
        QSignalSpy mode(&s, &Session::permissionModeChanged);

        QVERIFY(s.send("Write hi to out.txt"));
        QVERIFY(s.isBusy());
        QVERIFY(asks.wait(10000));
        QCOMPARE(s.state(), State::Waiting);
        const auto request = asks.last().at(0).value<PermissionRequest>();
        QCOMPARE(request.subject, QStringLiteral("out.txt"));
        s.answer(request.id, true, true);
        QVERIFY(turns.count() == 1 || turns.wait(10000));
        const auto result = turns.last().at(0).value<TurnResult>();
        QVERIFY(result.ok);
        QCOMPARE(result.changedFiles, QStringList{work + "/out.txt"});
        QCOMPARE(result.tokens.total(), qint64(12840));
        QCOMPARE(s.state(), State::Ready);
        QVERIFY(!s.isBusy());
        QCOMPARE(s.sessionId(), QStringLiteral("s-1"));
        QCOMPARE(mode.count(), 1);
        QCOMPARE(s.permissionMode(), QStringLiteral("acceptEdits"));

        const QString answers = read(dir.filePath("answers"));
        QVERIFY(answers.contains("\"behavior\":\"allow\""));
        QVERIFY(answers.contains("\"request_id\":\"r1\""));
        QVERIFY(answers.contains("\"mode\":\"acceptEdits\""));
        QVERIFY(read(dir.filePath("prompts")).contains("Write hi to out.txt"));
        const QStringList args = read(dir.filePath("args")).split('\n');
        QCOMPARE(args.at(args.indexOf("--permission-prompt-tool") + 1), QStringLiteral("stdio"));
        QVERIFY(args.contains("--append-system-prompt"));
        QVERIFY(!args.contains("--resume"));

        // The program stays for the next prompt.
        QVERIFY(s.isRunning());
        s.stop();
        QVERIFY(!s.isRunning());
        QVERIFY(s.send("And again"));
        QVERIFY(asks.wait(10000));
        const QStringList again = read(dir.filePath("args")).split('\n');
        QCOMPARE(again.at(again.indexOf("--resume") + 1), QStringLiteral("s-1"));
        QCOMPARE(again.at(again.indexOf("--permission-mode") + 1), QStringLiteral("acceptEdits"));
        s.answer(asks.last().at(0).value<PermissionRequest>().id, false);
        QVERIFY(turns.wait(10000));
        QCOMPARE(turns.last().at(0).value<TurnResult>().denials, 1);
        // A new program counts from nothing again; the conversation goes on.
        QVERIFY(qAbs(turns.last().at(0).value<TurnResult>().costUsd - 0.004) < 1e-9);
        QVERIFY(qAbs(turns.last().at(0).value<TurnResult>().conversationCostUsd - 0.0163) < 1e-9);
        QCOMPARE(turns.last().at(0).value<TurnResult>().tokens.total(), qint64(350));
        QCOMPARE(turns.last().at(0).value<TurnResult>().conversationTokens.total(), qint64(13190));
        QVERIFY(read(dir.filePath("answers")).contains("\"behavior\":\"deny\""));
        s.stop();
    }

    // Another model or mode, chosen in a conversation: the program takes
    // it as it runs, for the next turn - not ended and started again. One
    // it will not take, it is started with, once the turn is over.
    void theModelAndModeChangeAsTheProgramRuns()
    {
        skipWithoutShell();
        for (const char* f : {"switcher-starts", "switcher-in"}) QFile::remove(dir.filePath(f));
        const auto starts = [this] { return int(read(dir.filePath("switcher-starts")).count("start")); };
        const auto readIn = [this] { return read(dir.filePath("switcher-in")); };
        Session s;
        s.setProgram(script("switcher", kSwitcher));
        s.setWorkingDirectory(fresh("switchwork"));
        s.setModel("claude-opus-5-5");
        QSignalSpy turns(&s, &Session::turnFinished);
        QSignalSpy modes(&s, &Session::modeInUseChanged);
        QVERIFY(s.send("Hello"));
        QVERIFY(turns.wait(10000));
        QCOMPARE(s.modelInUse(), QStringLiteral("claude-opus-5-5"));
        const QStringList args = read(dir.filePath("switcher-args")).split('\n');
        QCOMPARE(args.value(args.indexOf("--model") + 1), QStringLiteral("claude-opus-5-5"));
        QCOMPARE(args.value(args.indexOf("--settings") + 1), QStringLiteral(R"({"autoCompactEnabled":true})"));

        // Auto-compact off and on again: told at once (a flag setting), not
        // started again.
        QVERIFY(s.autoCompact());
        s.setAutoCompact(false);
        QTRY_VERIFY_WITH_TIMEOUT(readIn().contains(R"("request":{"settings":{"autoCompactEnabled":false},"subtype":"apply_flag_settings"})"), 10000);
        s.setAutoCompact(true);
        QTRY_VERIFY_WITH_TIMEOUT(readIn().contains(R"("request":{"settings":{"autoCompactEnabled":true},"subtype":"apply_flag_settings"})"), 10000);
        QVERIFY(s.isRunning());
        QCOMPARE(starts(), 1);

        // The model: asked for at once, which one is in use no longer known
        // - and the next turn says.
        s.setModel("claude-fable-5-1");
        QVERIFY(s.isRunning());
        QVERIFY(s.modelInUse().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(readIn().contains(R"("request":{"model":"claude-fable-5-1","subtype":"set_model"})"), 10000);
        QVERIFY(s.send("Again"));
        QVERIFY(turns.wait(10000));
        QCOMPARE(s.modelInUse(), QStringLiteral("claude-fable-5-1"));
        // The default by its name to the program.
        s.setModel(QString());
        QTRY_VERIFY_WITH_TIMEOUT(readIn().contains(R"("model":"default","subtype":"set_model")"), 10000);

        // The mode: the program says the one it works in.
        s.setPermissionMode("acceptEdits");
        QVERIFY(s.permissionModeInUse().isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(s.permissionModeInUse(), QStringLiteral("acceptEdits"), 10000);
        QCOMPARE(modes.count(), 1);
        s.setPermissionMode(QString());   // asking: "default" to every version
        QTRY_VERIFY_WITH_TIMEOUT(readIn().contains(R"("mode":"default","subtype":"set_permission_mode")"), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(s.permissionModeInUse(), QStringLiteral("default"), 10000);
        QVERIFY(s.isRunning());
        QCOMPARE(starts(), 1);
        // Bypassing, only from its start: not asked, ended.
        s.setPermissionMode("bypassPermissions");
        QTRY_VERIFY_WITH_TIMEOUT(!s.isRunning(), 10000);
        QVERIFY(!readIn().contains("bypassPermissions"));
        s.setPermissionMode(QString());
        QVERIFY(s.send("Hello again"));
        QVERIFY(turns.wait(10000));
        QCOMPARE(starts(), 2);

        // Refused, when no turn is under way: said, ended, and the next
        // prompt starts it with that model, continuing the conversation.
        QSignalSpy notices(&s, &Session::notice);
        s.setModel("claude-refused");
        QTRY_VERIFY_WITH_TIMEOUT(!s.isRunning(), 10000);
        QCOMPARE(notices.count(), 1);
        QCOMPARE(notices.last().at(0).toString(), QStringLiteral("not that one"));
        QVERIFY(s.send("Once more"));
        QVERIFY(turns.wait(10000));
        QCOMPARE(starts(), 3);
        const QStringList again = read(dir.filePath("switcher-args")).split('\n');
        QCOMPARE(again.value(again.indexOf("--model") + 1), QStringLiteral("claude-refused"));
        QCOMPARE(again.value(again.indexOf("--resume") + 1), QStringLiteral("sw-1"));
        QCOMPARE(s.modelInUse(), QStringLiteral("claude-refused"));

        // Refused during a turn: it ends once the turn is over, not before.
        s.setModel("claude-opus-5-5");
        QVERIFY(s.send("Take long"));
        QTRY_COMPARE_WITH_TIMEOUT(s.modelInUse(), QStringLiteral("claude-opus-5-5"), 10000);   // (taken meanwhile)
        s.setModel("claude-refused");
        QVERIFY(turns.wait(10000));
        QTRY_VERIFY_WITH_TIMEOUT(!s.isRunning(), 10000);
        QCOMPARE(starts(), 3);

        // In the dock: the header names the model chosen at once, in the
        // middle of a conversation.
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("switchdock"));
        panel.session()->setProgram(script("switcher", kSwitcher));
        QSignalSpy docked(panel.session(), &Session::turnFinished);
        panel.composer()->setPlainText("Hello");
        panel.sendComposer();
        QVERIFY(docked.wait(10000));
        QVERIFY(panel.modelLabel()->text().startsWith("Default 1"));
        QAction* fable = nullptr;
        for (QAction* a : panel.modelActions())
            if (a->text() == "Fable 5.1") fable = a;
        QVERIFY(fable != nullptr);
        fable->trigger();
        QVERIFY2(panel.modelLabel()->text().startsWith("Fable 5.1"), qPrintable(panel.modelLabel()->text()));
        QVERIFY(panel.session()->isRunning());
        panel.renderNow();
        QCOMPARE(panel.transcriptText().count("Fable 5.1 from the next prompt on."), 1);
        panel.composer()->setPlainText("/model Fable 5.1");   // (the same: said once more, not twice)
        panel.sendComposer();
        panel.renderNow();
        QCOMPARE(panel.transcriptText().count("from the next prompt on."), 2);
        QCOMPARE(panel.transcriptText().count("The model: Fable 5.1, from the next prompt on."), 1);
        // As it was, for the tests after.
        for (QAction* a : panel.modelActions())
            if (a->data().toString().isEmpty()) a->trigger();
        QVERIFY(!panel.modelLabel()->text().contains("Fable"));
        panel.session()->stop();
    }

    // Stop in the middle of a turn: an interrupt request, and the turn
    // ends as stopped, not failed.
    void aTurnIsStopped()
    {
        skipWithoutShell();
        Session s;
        s.setProgram(script("slow", kSlow));
        s.setWorkingDirectory(fresh("slowwork"));
        QSignalSpy tools(&s, &Session::toolStarted);
        QSignalSpy turns(&s, &Session::turnFinished);
        QVERIFY(s.send("Take your time"));
        QVERIFY(tools.wait(10000));
        QCOMPARE(s.state(), State::Working);
        QCOMPARE(s.detail(), QStringLiteral("Bash"));
        s.interrupt();
        QVERIFY(turns.wait(10000));
        QVERIFY(turns.last().at(0).value<TurnResult>().stopped);
        QCOMPARE(s.state(), State::Ready);
        s.stop();
    }

    // A command Claude waits on, sent to the background: the program is
    // asked to (background_tasks, with the tool use) - again once the
    // command is its task, when asked before -, the turn ends, and when the
    // command ends the program's own turn is a turn as busy as the user's.
    // One the program will not send is said, and the program goes on.
    void aCommandGoesToTheBackground()
    {
        skipWithoutShell();
        QFile::remove(dir.filePath("bg-in"));
        QFile::remove(dir.filePath("bg-starts"));
        Session s;
        s.setProgram(script("backgrounder", kBackgrounder));
        s.setWorkingDirectory(fresh("bgwork"));
        QSignalSpy tools(&s, &Session::toolStarted);
        QSignalSpy turns(&s, &Session::turnFinished);
        QSignalSpy notices(&s, &Session::notice);
        QVERIFY(!s.canSendToBackground());
        QCOMPARE(s.sendToBackground(), 0);
        QVERIFY(s.send("Build it"));
        QVERIFY(tools.wait(10000));
        QVERIFY(s.canSendToBackground());
        QStringList busyAt;   // each state and whether a turn was under way
        connect(&s, &Session::stateChanged, this, [&](State state) { busyAt << QString::number(int(state)) + (s.isBusy() ? "b" : ""); });
        QCOMPARE(s.sendToBackground(), 1);
        QVERIFY(!s.canSendToBackground());   // (asked once)
        QVERIFY(turns.wait(10000));
        QVERIFY(turns.last().at(0).value<TurnResult>().ok);
        QVERIFY(!s.isBusy());
        // The command's end: said, and the program's own turn.
        QTRY_COMPARE_WITH_TIMEOUT(turns.count(), 2, 10000);
        QVERIFY(turns.last().at(0).value<TurnResult>().ok);
        QVERIFY(!s.isBusy());
        QVERIFY2(busyAt.mid(busyAt.size() - 3) == QStringList({QString::number(int(State::Ready)), QString::number(int(State::Thinking)) + "b",
                                                                QString::number(int(State::Ready))}),
                 qPrintable(busyAt.join(' ')));
        QStringList said;
        for (const QList<QVariant>& n : std::as_const(notices)) said << n.at(0).toString();
        QCOMPARE(said, QStringList{QString::fromUtf8("“make all”, sent to the background, has finished.")});
        int asked = 0;
        for (const QString& line : read(dir.filePath("bg-in")).split('\n', Qt::SkipEmptyParts)) {
            const QJsonObject request = QJsonDocument::fromJson(line.toUtf8()).object().value("request").toObject();
            if (request.value("subtype").toString() != "background_tasks") continue;
            ++asked;
            QCOMPARE(request.value("tool_use_id").toString(), QStringLiteral("b1"));
        }
        QCOMPARE(asked, 2);

        // One it will not send: said; the program goes on as it was.
        QVERIFY(s.send("Refuse to go"));
        QTRY_VERIFY_WITH_TIMEOUT(s.canSendToBackground(), 10000);
        QCOMPARE(s.sendToBackground(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(turns.count(), 3, 10000);
        QVERIFY(turns.last().at(0).value<TurnResult>().ok);
        QCOMPARE(notices.last().at(0).toString(), QStringLiteral("Bash could not be sent to the background."));
        QVERIFY(s.isRunning());
        QCOMPARE(read(dir.filePath("bg-starts")).count("start"), 1);
        s.stop();
    }

    // A tool of the host's Claude waits on, sent to the background: the
    // call is answered at once that it goes on, the turn ends; the tool's
    // own answer, when it comes, is a message to Claude - a turn - and is
    // not written as a second answer to the call. A call not sent there is
    // answered as ever.
    void aHostsToolGoesToTheBackground()
    {
        skipWithoutShell();
        QFile::remove(dir.filePath("hw-in"));
        SlowHost host;
        Session s;
        s.setProgram(script("hostwaiter", kHostWaiter));
        s.setWorkingDirectory(fresh("hwwork"));
        s.setToolHost(&host);
        QSignalSpy turns(&s, &Session::turnFinished);
        QSignalSpy finished(&s, &Session::backgroundFinished);
        QVERIFY(s.send("Change it slowly"));
        QTRY_VERIFY_WITH_TIMEOUT(host.waiting != nullptr, 10000);
        QVERIFY(s.isBusy());
        QVERIFY(s.canSendToBackground());
        QCOMPARE(s.sendToBackground(), 1);
        QVERIFY(!s.canSendToBackground());
        QVERIFY(turns.wait(10000));
        QVERIFY(!s.isBusy());
        QCOMPARE(host.calls, QStringList{"change"});

        // Its answer comes: a message, a turn.
        host.waiting(QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", "changed slowly: 42"}}}}, {"isError", false}});
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.last().at(0).toString(), QStringLiteral("change"));
        QCOMPARE(finished.last().at(1).toBool(), false);
        QCOMPARE(finished.last().at(2).toString(), QStringLiteral("changed slowly: 42"));
        QCOMPARE(finished.last().at(3).toBool(), true);
        QVERIFY(s.isBusy());
        QTRY_COMPARE_WITH_TIMEOUT(turns.count(), 2, 10000);
        QVERIFY(turns.last().at(0).value<TurnResult>().ok);

        int answers = 0;
        QString answered, told;
        for (const QString& line : read(dir.filePath("hw-in")).split('\n', Qt::SkipEmptyParts)) {
            const QJsonObject m = QJsonDocument::fromJson(line.toUtf8()).object();
            const QJsonObject r = m.value("response").toObject();
            if (m.value("type").toString() == "control_response" && r.value("request_id").toString() == "m4") {
                ++answers;
                answered = r.value("response").toObject().value("mcp_response").toObject().value("result").toObject()
                               .value("content").toArray().at(0).toObject().value("text").toString();
            }
            if (m.value("type").toString() == "user")
                told = m.value("message").toObject().value("content").toArray().at(0).toObject().value("text").toString();
        }
        QCOMPARE(answers, 1);
        QVERIFY2(answered.startsWith("The user sent this call to the background"), qPrintable(answered));
        QVERIFY2(told.startsWith("(Qucs-S: change, which the user sent to the background, has finished. Its result:)"), qPrintable(told));
        QVERIFY(told.endsWith("changed slowly: 42"));

        // Not sent to the background: answered as ever, and nothing more.
        host.waiting = nullptr;
        QVERIFY(s.send("Change it slowly"));
        QTRY_VERIFY_WITH_TIMEOUT(host.waiting != nullptr, 10000);
        host.waiting(QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", "changed: 7"}}}}, {"isError", false}});
        QTRY_COMPARE_WITH_TIMEOUT(turns.count(), 3, 10000);
        QCOMPARE(finished.count(), 1);
        s.stop();
    }

    // The Stop button's menu (a right click while Claude works): Send to
    // Background - on only while Claude waits on what can go - and Stop.
    void stopsMenuSendsToTheBackground()
    {
        skipWithoutShell();
        QFile::remove(dir.filePath("bg-in"));
        QFile::remove(dir.filePath("bg-starts"));
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("stopmenu"));
        panel.session()->setProgram(script("backgrounder", kBackgrounder));
        panel.resize(440, 700);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        auto* button = panel.findChild<QToolButton*>("claudeSend");
        QVERIFY(button != nullptr);
        // (The menu's items, and the one named triggered; none shown, none.)
        const auto rightClick = [&panel, button](const QString& trigger) {
            QStringList items;
            bool looked = false;
            QTimer::singleShot(50, &panel, [&items, &looked, trigger] {
                looked = true;
                auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                if (menu == nullptr) return;
                for (QAction* a : menu->actions())
                    if (!a->isSeparator()) items << a->text() + (a->isEnabled() ? QString() : QStringLiteral(" (off)"));
                if (!trigger.isEmpty()) menu->findChild<QAction*>(trigger)->trigger();
                menu->close();
            });
            const QPoint at = button->rect().center();
            QContextMenuEvent right(QContextMenuEvent::Mouse, at, button->mapToGlobal(at));
            QApplication::sendEvent(button, &right);
            for (int i = 0; i < 200 && !looked; ++i) QTest::qWait(10);
            return items;
        };
        panel.composer()->setPlainText("Build it");
        QVERIFY(button->isEnabled());
        QCOMPARE(rightClick(QString()), QStringList());   // (Send: none)
        panel.sendComposer();
        QTRY_VERIFY_WITH_TIMEOUT(panel.session()->canSendToBackground(), 10000);
        QCOMPARE(button->text(), QStringLiteral("Stop"));
        QVERIFY(button->toolTip().contains("right-click"));
        QCOMPARE(rightClick("claudeSendToBackground"), QStringList({"Send to Background", "Stop"}));
        // Sent: the turn ends, the composer is free; the command's end is
        // said, and Claude's turn after it.
        QTRY_VERIFY_WITH_TIMEOUT(!panel.session()->isBusy() && button->text() == QStringLiteral("Send"), 10000);
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains("Sent to the background: it goes on by itself"));
        QTRY_VERIFY_WITH_TIMEOUT(panel.transcriptText().contains("The build has finished."), 10000);
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains(QString::fromUtf8("“make all”, sent to the background, has finished.")));
        QTRY_VERIFY_WITH_TIMEOUT(!panel.session()->isBusy(), 10000);

        // Claude writing, waiting on nothing: the item off; Stop stops.
        panel.composer()->setPlainText("Think it over");
        panel.sendComposer();
        QTRY_VERIFY_WITH_TIMEOUT(panel.session()->state() == State::Thinking, 10000);
        QCOMPARE(rightClick("claudeStopTurn"), QStringList({"Send to Background (off)", "Stop"}));
        QTRY_VERIFY_WITH_TIMEOUT(!panel.session()->isBusy(), 10000);
        panel.session()->stop();
    }

    // A refusal of a request made before the command was a task, the task
    // said between the asking and the answer: asked again, sent - not taken
    // for final ("could not be sent", and not asked again).
    void aRefusalBeforeTheTaskIsAskedAgain()
    {
        skipWithoutShell();
        QFile::remove(dir.filePath("race-in"));
        Session s;
        s.setProgram(script("taskbetween", kTaskBetween));
        s.setWorkingDirectory(fresh("taskbetweenwork"));
        QSignalSpy tools(&s, &Session::toolStarted);
        QSignalSpy notices(&s, &Session::notice);
        QSignalSpy turns(&s, &Session::turnFinished);
        QVERIFY(s.send("Build it"));
        QVERIFY(tools.wait(10000));
        QCOMPARE(s.sendToBackground(), 1);
        QVERIFY(turns.wait(10000));
        QVERIFY(turns.last().at(0).value<TurnResult>().ok);
        QCOMPARE(notices.count(), 0);
        QCOMPARE(read(dir.filePath("race-in")).count("background_tasks"), 2);
        s.stop();
    }

    // A reply of many formulas rendered at once: one edit laid out once, its
    // marks found in one pass (laid out at each formula, each searched for
    // from the reply's start: 1000 formulas 9.5 s a render, 2000 34 s, at
    // every event); and the formulas typeset
    // kept, more than 400 of them (the cache was cleared past 400: a long
    // conversation typeset most of its math again at each render, 40 ms
    // apart while a reply was written - B7).
    // The conversation followed to its end as it grows - a reply streamed, a
    // tool's line, a note - while the view is at its end, whatever the
    // layout does after a render (a long transcript laid out in steps, an
    // image's size known once read); not while the reader has scrolled up;
    // a prompt sent takes it to the end again.
    void followsTheConversationsEnd()
    {
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("follow"));
        panel.session()->setProgram("claude");   // (not run)
        panel.resize(440, 700);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        auto reply = [&panel](const QString& text) {
            const QJsonObject m{{"type", "assistant"}, {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", text}}}}}}};
            panel.session()->handleLine(QJsonDocument(m).toJson(QJsonDocument::Compact));
        };
        QImage picture(600, 900, QImage::Format_RGB32);
        picture.fill(Qt::darkBlue);
        const QString png = fresh("follow") + QStringLiteral("/plot.png");
        QVERIFY(picture.save(png));
        QString text;
        for (int i = 0; i < 400; ++i) text += QStringLiteral("Paragraph %1 of a long reply, some words to wrap across the panel's width.\n\n").arg(i);
        reply(text);
        panel.renderNow();
        QTest::qWait(100);
        QScrollBar* bar = panel.transcript()->verticalScrollBar();
        QVERIFY(bar->maximum() > 1000);
        bar->setValue(bar->maximum());
        auto atEnd = [bar] { return bar->value() >= bar->maximum() - 2; };
        for (int k = 0; k < 12; ++k) {
            if (k % 3 == 1) reply(QStringLiteral("A plot:\n\n![plot](%1)\n\nand after it %2.").arg(QUrl::fromLocalFile(png).toString()).arg(k));
            else panel.addNote(QStringLiteral("note %1, after a long one: %2").arg(k).arg(QString(200, QLatin1Char('x'))));
            panel.renderNow();
            QTest::qWait(60);
            QVERIFY2(atEnd(), qPrintable(QStringLiteral("step %1: at %2 of %3").arg(k).arg(bar->value()).arg(bar->maximum())));
        }
        // Scrolled up: left where it is.
        bar->setValue(bar->maximum() / 2);
        const int kept = bar->value();
        panel.addNote(QStringLiteral("while reading above"));
        panel.renderNow();
        QTest::qWait(60);
        QCOMPARE(bar->value(), kept);
        // Back at the end, a prompt sent: the end still followed. (Sent from
        // above, the view stays there: aReaderScrolledUpStaysPut.)
        bar->setValue(bar->maximum());
        panel.session()->setProgram(script("follow-broken", kBroken));
        panel.composer()->setPlainText(QStringLiteral("Where were we?"));
        panel.sendComposer();
        panel.renderNow();
        QTest::qWait(60);
        QVERIFY2(atEnd(), qPrintable(QStringLiteral("at %1 of %2").arg(bar->value()).arg(bar->maximum())));
    }

    void aReaderScrolledUpStaysPut_data()
    {
        QTest::addColumn<bool>("over");
        QTest::newRow("scroll bars beside the text") << false;
        QTest::newRow("scroll bars over the text (macOS)") << true;
    }

    void aReaderScrolledUpStaysPut()
    {
        // (Scroll bars over the text, as macOS has them: one shown or hidden
        // makes the view no narrower, nothing laid out again for it.)
        QFETCH(bool, over);
        const QString style = QApplication::style()->name();
        struct Over : QProxyStyle {
            using QProxyStyle::QProxyStyle;
            int styleHint(StyleHint hint, const QStyleOption* option, const QWidget* widget, QStyleHintReturn* data) const override
            {
                return hint == SH_ScrollBar_Transient ? 1 : QProxyStyle::styleHint(hint, option, widget, data);
            }
        };
        if (over) QApplication::setStyle(new Over(QStringLiteral("Fusion")));
        const auto restore = qScopeGuard([&style, over] { if (over) QApplication::setStyle(style); });
        // Two faults: scrolled up, a reply coming
        // in moved the scroll bar down and back up; a prompt sent took the
        // view to the end. What the reader sees - the bar's place and range,
        // the paragraph at the view's top - looked at each pass of the event
        // loop while replies, an image, notes and a prompt come in.
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("stayput"));
        panel.session()->setProgram("claude");   // (not run)
        panel.resize(440, 700);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        auto reply = [&panel](const QString& text) {
            const QJsonObject m{{"type", "assistant"}, {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", text}}}}}}};
            panel.session()->handleLine(QJsonDocument(m).toJson(QJsonDocument::Compact));
        };
        QImage picture(600, 900, QImage::Format_RGB32);
        picture.fill(Qt::darkBlue);
        const QString png = fresh("stayput") + QStringLiteral("/plot.png");
        QVERIFY(picture.save(png));
        for (int r = 0; r < 6; ++r) {
            QString text;
            for (int i = 0; i < 150; ++i) text += QStringLiteral("Reply %1 paragraph %2, some words to wrap across the panel's width.\n\n").arg(r).arg(i);
            reply(text);
        }
        panel.renderNow();
        QTest::qWait(300);
        QTextBrowser* view = panel.transcript();
        QScrollBar* bar = view->verticalScrollBar();
        QVERIFY(bar->maximum() > 5000);
        bar->setValue(bar->maximum() / 3);
        QTest::qWait(50);
        const int kept = bar->value();
        const int range = bar->maximum();
        auto top = [view] { return view->cursorForPosition(QPoint(20, 20)).block().text(); };
        const QString reading = top();
        QVERIFY(reading.startsWith(QLatin1String("Reply")));
        QStringList seen;
        QTimer look;
        look.setInterval(0);
        int lastRange = range;
        connect(&look, &QTimer::timeout, this, [&bar, &kept, &reading, &lastRange, &seen, &top] {
            if (bar->value() != kept || top() != reading || bar->maximum() < lastRange)
                if (seen.size() < 8) seen << QStringLiteral("at %1 of %2 (was %3 of %4), top \"%5\"").arg(bar->value()).arg(bar->maximum()).arg(kept).arg(lastRange).arg(top().left(40));
            lastRange = bar->maximum();
        });
        look.start();
        for (int k = 0; k < 6; ++k) {
            if (k % 2 == 0) reply(QStringLiteral("A plot:\n\n![plot](%1)\n\nand after it %2.").arg(QUrl::fromLocalFile(png).toString()).arg(k));
            else {
                QString text;
                for (int i = 0; i < 80; ++i) text += QStringLiteral("Later %1 paragraph %2, words.\n\n").arg(k).arg(i);
                reply(text);
            }
            panel.addNote(QStringLiteral("note %1").arg(k));
            QTest::qWait(150);
        }
        // A prompt sent while reading above: left where it is too.
        panel.session()->setProgram(script("stayput-broken", kBroken));
        panel.composer()->setPlainText(QStringLiteral("Where were we?"));
        panel.sendComposer();
        QTest::qWait(400);
        // The plot written again (Claude made it anew): all of it drawn
        // afresh, the view where it was. (Laid out by Qt in steps after it,
        // the bar's range was first a guess - 40072 for 33107 -, its handle
        // moving as it came right.)
        QImage again(600, 900, QImage::Format_RGB32);
        again.fill(Qt::darkRed);
        QTest::qWait(20);
        QVERIFY(again.save(png));
        panel.addNote(QStringLiteral("the plot made again"));
        panel.renderNow();
        QCOMPARE(panel.renderedFrom(), qsizetype(0));
        QTest::qWait(300);
        look.stop();
        QVERIFY2(seen.isEmpty(), qPrintable(seen.join(QLatin1String("; "))));
        QCOMPARE(bar->value(), kept);
        QVERIFY(bar->maximum() > range);
        // Back at the end: followed again.
        bar->setValue(bar->maximum());
        reply(QStringLiteral("At the end again."));
        QTest::qWait(150);
        QVERIFY2(bar->value() >= bar->maximum() - 2, qPrintable(QStringLiteral("at %1 of %2").arg(bar->value()).arg(bar->maximum())));
    }

    // The transcript as drawn: each block - its frame, list, formats,
    // fragments. (Not the document's numbers for its lists and frames, which
    // go on counting as some are taken out.)
    static QString drawn(QTextDocument* doc)
    {
        const auto props = [](const QTextFormat& f) {
            QMap<int, QVariant> p = f.properties();
            p.remove(QTextFormat::ObjectIndex);
            return p;
        };
        QString out;
        QDebug d(&out);
        for (QTextBlock b = doc->begin(); b.isValid(); b = b.next()) {
            QTextFrame* frame = QTextCursor(b).currentFrame();
            int depth = 0;
            for (QTextFrame* f = frame; f != nullptr; f = f->parentFrame()) ++depth;
            d << "\nblock" << depth << props(frame->frameFormat()) << props(b.blockFormat()) << props(b.charFormat());
            if (QTextList* list = b.textList()) d << "list" << props(list->format()) << list->itemNumber(b) << list->count();
            for (QTextBlock::iterator it = b.begin(); !it.atEnd(); ++it) d << "\n  " << it.fragment().text() << props(it.fragment().charFormat());
        }
        return out;
    }

    void aRenderDrawsWhatChangedAlone()
    {
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("parts"));
        panel.session()->setProgram("claude");   // (not run)
        panel.resize(440, 700);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        QTextDocument* doc = panel.transcript()->document();
        auto feed = [&panel](const QJsonObject& m) { panel.session()->handleLine(QJsonDocument(m).toJson(QJsonDocument::Compact)); };
        auto reply = [&feed](const QString& text) {
            feed({{"type", "assistant"}, {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", text}}}}}}});
        };
        auto delta = [&feed](const QString& text) {
            feed({{"type", "stream_event"},
                  {"event", QJsonObject{{"type", "content_block_delta"}, {"delta", QJsonObject{{"type", "text_delta"}, {"text", text}}}}}});
        };
        auto begin = [&feed] {
            feed({{"type", "stream_event"},
                  {"event", QJsonObject{{"type", "content_block_start"}, {"content_block", QJsonObject{{"type", "text"}, {"text", ""}}}}}});
        };
        auto tool = [&feed](const QString& id, const QString& name, const QJsonObject& input) {
            feed({{"type", "assistant"},
                  {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "tool_use"}, {"id", id}, {"name", name}, {"input", input}}}}}}});
        };
        auto result = [&feed](const QString& id, const QString& text) {
            feed({{"type", "user"},
                  {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "tool_result"}, {"tool_use_id", id}, {"content", text}}}}}}});
        };
        QImage red(120, 80, QImage::Format_RGB32);
        red.fill(Qt::red);
        const QString png = fresh("parts") + QStringLiteral("/plot.png");
        QVERIFY(red.save(png));
        // Each change drawn in part and drawn whole: the same transcript.
        int checks = 0;
        auto same = [&panel, &doc, &checks](const char* what, qsizetype from) {
            panel.renderNow();
            const QString part = drawn(doc);
            const qsizetype drewFrom = panel.renderedFrom();
            panel.renderNow(true);
            const QString whole = drawn(doc);
            if (part != whole) {
                const QStringList a = part.split(QLatin1Char('\n')), b = whole.split(QLatin1Char('\n'));
                qsizetype i = 0;
                while (i < a.size() && i < b.size() && a.at(i) == b.at(i)) ++i;
                qWarning("%s: line %lld\n  in part: %s\n  whole:   %s", what, qint64(i), qPrintable(a.value(i).left(400)), qPrintable(b.value(i).left(400)));
            }
            QVERIFY2(part == whole, what);
            if (from >= 0) QVERIFY2(drewFrom == from, qPrintable(QStringLiteral("%1: drawn from part %2, not %3").arg(what).arg(drewFrom).arg(from)));
            ++checks;
        };
        panel.addNote(QStringLiteral("a note first"));
        same("a note", -1);
        reply(QStringLiteral("# A reply\n\n- one\n- two with $x^2$\n\n| a | b |\n|---|---|\n| 1 | 2 |\n\n```cpp\nint x;\n```\n\n![plot](%1)\n\n$$\\int_0^1 f\\,dx$$").arg(QUrl::fromLocalFile(png).toString()));
        same("a reply after it", 1);
        tool(QStringLiteral("t1"), QStringLiteral("Bash"), QJsonObject{{"command", "ls"}});
        same("a tool", 2);
        tool(QStringLiteral("t2"), QStringLiteral("Read"), QJsonObject{{"file_path", "/x/a.sch"}});
        same("a second tool: one row", 2);
        result(QStringLiteral("t1"), QStringLiteral("a.sch\nb.sch"));
        result(QStringLiteral("t2"), QStringLiteral("<Qucs Schematic>"));
        same("their results", 2);
        // (A click draws at once.)
        panel.toggle(QStringLiteral("group:t1"));
        QCOMPARE(panel.renderedFrom(), 2);
        same("the row opened", -1);
        panel.toggle(QStringLiteral("tool:t1"));
        QCOMPARE(panel.renderedFrom(), 2);
        same("a tool opened", -1);
        begin();
        delta(QStringLiteral("Streaming "));
        same("a reply begun", 3);
        QVERIFY(panel.transcriptText().contains(QLatin1String("Streaming")));
        for (int i = 0; i < 6; ++i) {
            delta(QStringLiteral("piece %1 of it with **bold** and $y_%1$. ").arg(i));
            same("a piece of it", 3);
        }
        QVERIFY(panel.transcriptText().contains(QLatin1String("piece 5 of it")));
        feed({{"type", "result"}, {"subtype", "success"}, {"is_error", false}, {"result", "done"}, {"duration_ms", 4000}, {"num_turns", 3},
              {"total_cost_usd", 0.01}, {"usage", QJsonObject{{"input_tokens", 100}, {"output_tokens", 50}}}});
        same("the turn's end", 3);
        panel.addNote(QStringLiteral("a note after"));
        same("a note after", -1);
        // An earlier row folded again: drawn from it.
        panel.toggle(QStringLiteral("group:t1"));
        QCOMPARE(panel.renderedFrom(), 2);
        same("an earlier row folded", -1);
        // Nothing changed: nothing drawn.
        panel.renderNow();
        const qsizetype nothing = panel.renderedFrom();
        panel.renderNow();
        QCOMPARE(panel.renderedFrom(), nothing);
        QVERIFY(nothing >= 5);
        // The plot written again: read again, all drawn afresh.
        QImage blue(60, 240, QImage::Format_RGB32);
        blue.fill(Qt::blue);
        QTest::qWait(20);
        QVERIFY(blue.save(png));
        panel.addNote(QStringLiteral("the plot made again"));
        same("an image written again", 0);
        const QVariant shown = doc->resource(QTextDocument::ImageResource, QUrl::fromLocalFile(png));
        const QSize size = shown.typeId() == QMetaType::QImage ? shown.value<QImage>().size() : shown.value<QPixmap>().size();
        QCOMPARE(size, QSize(60, 240));
        // Another theme: all drawn again.
        QPalette dark = panel.palette();
        dark.setColor(QPalette::Base, QColor(20, 20, 20));
        dark.setColor(QPalette::Text, QColor(230, 230, 230));
        panel.setPalette(dark);
        same("another theme", 0);
        // A reply ending in an image (fitted once drawn), one streamed after
        // it: the block that starts it not of the image's format, fitted or
        // not (the fuzzing: a block's own format the image's, as it was).
        panel.renderNow();
        const qsizetype before = panel.renderedFrom();   // (nothing to draw: the parts there are)
        reply(QStringLiteral("The plot:\n\n![plot](%1)").arg(QUrl::fromLocalFile(png).toString()));
        same("a reply ending in an image", before);
        begin();
        delta(QStringLiteral("And after it."));
        same("a reply after the image", before + 1);
        delta(QStringLiteral(" More."));
        same("more of it", before + 1);
        // A prompt (a frame, the block after it the next part's first), a
        // reply streamed after it drawn again and again.
        panel.session()->setProgram(script("parts-broken", kBroken));
        panel.composer()->setPlainText(QStringLiteral("A question"));
        panel.sendComposer();
        QTRY_VERIFY(panel.transcriptText().contains(QLatin1String("Invalid API key")));
        same("a prompt", -1);
        panel.renderNow();
        const qsizetype prompt = panel.renderedFrom();
        begin();
        delta(QStringLiteral("Answer"));
        same("an answer begun", prompt);
        delta(QStringLiteral(" more."));
        same("an answer after a prompt", prompt);
        // (Drawn in part again and again: nothing kept to undo.)
        QCOMPARE(doc->availableUndoSteps(), 0);

        // A prompt edited and sent again: while the conversation goes back,
        // no prompt before it can be edited - their Edit links drawn again,
        // gone and back.
        const auto you = [](const QString& text, const QString& at) {
            return QJsonObject{{"kind", 0}, {"text", text}, {"session", "s-1"}, {"at", at}};
        };
        const auto said = [](const QString& text) { return QJsonObject{{"kind", 1}, {"text", text}}; };
        panel.restoreConversation(QJsonObject{{"entries", QJsonArray{you("First", ""), said("One."), you("Second", "u-1"), said("Two.")}}});
        same("a conversation kept", 0);
        QVERIFY(panel.transcriptText().contains(QLatin1String("Edit")));
        QVERIFY(panel.editPrompt(2));
        same("a prompt being edited", -1);
        panel.composer()->setPlainText(QStringLiteral("Second, changed"));
        panel.sendComposer();
        same("sent again: no prompt to edit while it goes back", 0);
        QVERIFY(!panel.transcriptText().contains(QLatin1String("Edit")));
        QTRY_VERIFY(panel.transcriptText().contains(QLatin1String("Invalid API key")));
        same("its program failed", -1);

        // A turn's line drawn right after a prompt (in the block after its
        // frame), then all it tells hidden: that block as it was before.
        const int usage = ClaudeCodePanel::usageShown();
        ClaudeCodePanel::setUsageShown(ClaudeCodePanel::PromptTokens);
        panel.restoreConversation(QJsonObject{{"entries", QJsonArray{you("Third", ""),
                                                                     QJsonObject{{"kind", 5}, {"text", ""},
                                                                                 {"tokens", QJsonObject{{"input", 5}, {"output", 7}}},
                                                                                 {"allTokens", QJsonObject{{"input", 5}, {"output", 7}}}}}}});
        same("a prompt and its turn's line", 0);
        QVERIFY(panel.transcriptText().contains(QLatin1String("12 tokens")));
        ClaudeCodePanel::setUsageShown(0);
        same("its turn's line hidden", 1);
        QVERIFY(!panel.transcriptText().contains(QLatin1String("tokens")));
        ClaudeCodePanel::setUsageShown(usage);
        QVERIFY(checks > 25);

        // A long conversation: a streamed piece drawn in a moment.
        panel.newConversation();
        for (int r = 0; r < 120; ++r) {
            QString text;
            for (int i = 0; i < 30; ++i) text += QStringLiteral("Reply %1 paragraph %2 with **bold** words and `code` to wrap across the panel's width.\n\n").arg(r).arg(i);
            reply(text);
        }
        panel.renderNow();
        begin();
        QElapsedTimer t;
        qint64 slowest = 0;
        for (int i = 0; i < 10; ++i) {
            delta(QStringLiteral("more %1 ").arg(i));
            t.start();
            panel.renderNow();
            slowest = std::max(slowest, t.elapsed());
            QCOMPARE(panel.renderedFrom(), 120);
        }
        QVERIFY(panel.transcriptText().contains(QLatin1String("more 9")));
        qInfo("a streamed piece after 120 replies: %lld ms at most", slowest);
#ifdef NDEBUG
        QVERIFY2(slowest < 60, qPrintable(QString::number(slowest)));
#endif
    }

    // A tool that failed is "not allowed" only where it was refused: Claude
    // Code's words or the dock's, or listed among the turn's refusals at
    // its end - not a shell's "Permission denied" (it was marked refused,
    // as if the user had said no).
    void onlyARefusedToolIsNotAllowed()
    {
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("refused"));
        panel.session()->setProgram("claude");   // (not run)
        const auto feed = [&panel](const QJsonObject& m) { panel.session()->handleLine(QJsonDocument(m).toJson(QJsonDocument::Compact)); };
        const auto tool = [&feed](const QString& id, const QString& name) {
            feed({{"type", "assistant"},
                  {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "tool_use"}, {"id", id}, {"name", name},
                                                                             {"input", QJsonObject{{"command", "ls /root"}}}}}}}}});
        };
        const auto failed = [&feed](const QString& id, const QString& text) {
            feed({{"type", "user"},
                  {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "tool_result"}, {"tool_use_id", id},
                                                                             {"content", text}, {"is_error", true}}}}}}});
        };
        const auto state = [&panel](const QString& id) {
            for (const QJsonValue& v : panel.conversationJson().value("entries").toArray())
                if (v.toObject().value("id").toString() == id) return v.toObject().value("tool").toInt(-1);
            return -1;
        };
        const int runningState = 0, succeededState = 1, failedState = 2, deniedState = 3;   // (Entry::ToolState, as kept)
        // Refused in so many words: at once. Failed, saying "permission",
        // "did not allow", "haven't granted", "Permission to use " in
        // passing: failed.
        const QList<std::tuple<const char*, const char*, int>> said{
            {"t1", "ls: /root: Permission denied", failedState},
            {"t2", "Permission to use Bash with command rm -rf build has been denied.", deniedState},
            {"t3", "Refused by a rule.", failedState},
            {"t4", "The user did not allow this.", deniedState},
            {"t5", "curl: (22) the server did not allow the method", failedState},
            {"t6", "Claude requested permissions to use Bash, but you haven't granted it yet.", deniedState},
            {"t7", "<tool_use_error>\nThe user did not allow this.\n</tool_use_error>", deniedState},
            {"t8", "make: You haven't granted Terminal access to the folder.\nPermission to use the port was refused", failedState},
            {"t9", "The test log says: The user did not allow this.", failedState}};
        for (const auto& [id, text, expected] : said) {
            tool(id, "Bash");
            failed(id, text);
            QVERIFY2(state(id) == expected, id);
        }
        // One that went well, one still running at the end, one running and
        // refused.
        tool("t10", "Read");
        feed({{"type", "user"},
              {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "tool_result"}, {"tool_use_id", "t10"}, {"content", "fine"}}}}}}});
        QCOMPARE(state("t10"), succeededState);
        tool("t11", "Bash");
        tool("t12", "Bash");
        QCOMPARE(state("t11"), runningState);
        // The turn's end: those it lists refused, but one that went well; each
        // counted once, an entry that is none not at all, one with no id
        // counted, an id of no tool not.
        feed({{"type", "result"}, {"subtype", "success"}, {"is_error", false}, {"num_turns", 4}, {"result", "x"}, {"session_id", "s-r"},
              {"permission_denials", QJsonArray{QJsonObject{{"tool_name", "Write"}, {"tool_use_id", "t3"}, {"tool_input", QJsonObject()}},
                                                QJsonObject{{"tool_name", "Bash"}, {"tool_use_id", "t2"}, {"tool_input", QJsonObject()}},
                                                QJsonObject{{"tool_name", "Bash"}, {"tool_use_id", "t2"}, {"tool_input", QJsonObject()}},
                                                QJsonObject{{"tool_name", "Read"}, {"tool_use_id", "t10"}, {"tool_input", QJsonObject()}},
                                                QJsonObject{{"tool_name", "Bash"}, {"tool_use_id", "t12"}, {"tool_input", QJsonObject()}},
                                                QJsonObject{{"tool_name", "Bash"}, {"tool_use_id", "no-such-tool"}},
                                                QJsonObject{{"tool_name", "Edit"}},
                                                "t5", 7}}});
        QCOMPARE(state("t1"), failedState);
        QCOMPARE(state("t3"), deniedState);
        QCOMPARE(state("t5"), failedState);
        QCOMPARE(state("t10"), succeededState);
        QCOMPARE(state("t11"), failedState);
        QCOMPARE(state("t12"), deniedState);
        panel.renderNow();
        // (t1, t5, t8, t9, t11 failed; t2, t3, t4, t6, t7, t12 not allowed; of
        // the list: t2, t3, t12 and the one with no id.)
        QVERIFY2(panel.transcriptText().contains(QStringLiteral("5 failed, 6 not allowed")), qPrintable(panel.transcriptText()));
        QVERIFY2(panel.transcriptText().contains(QStringLiteral("4 actions not allowed")), qPrintable(panel.transcriptText()));
    }

    // A long reply being written: drawn in pieces - each before a paragraph
    // of plain words, out of code, lists and formulas -, only the last drawn
    // again as more comes, and all of it the same as the reply drawn whole
    // (but for the mark of one being written).
    void aLongReplyIsDrawnInPieces()
    {
        ClaudeCodePanel panel, whole;
        for (ClaudeCodePanel* p : {&panel, &whole}) {
            p->setDefaultDirectory(fresh("pieces"));
            p->session()->setProgram("claude");   // (not run)
            p->resize(440, 700);
            p->show();
            QVERIFY(QTest::qWaitForWindowExposed(p));
        }
        const auto feed = [](ClaudeCodePanel& p, const QJsonObject& m) { p.session()->handleLine(QJsonDocument(m).toJson(QJsonDocument::Compact)); };
        // Paragraphs, and places no piece may begin at - an empty line in a
        // fence, a formula, a list; a table's first row -, each after a
        // paragraph long enough that it would be the next place a piece
        // began. (Also: a fence closed only by its own character, as long or
        // longer, nothing after; the paragraph after a rule, a setext
        // heading; a paragraph's second line, or a list or quote breaking in
        // on it; a heading's second line that only looks as if it broke in;
        // HTML - after it, no piece. And at the start a $$ and a \[ in
        // code: no formula, the pieces go on.)
        QString text = QStringLiteral("```sh\necho $$ \\[\n```\n\n"), along;
        while (along.size() < 2100) along += QStringLiteral("A paragraph long enough to end a piece, its words on one line. ");
        const QString inCode = QStringLiteral("\n\nWords in the code\n\nMore words in the code\n");
        const QStringList traps{QStringLiteral("```\nfirst line\n\nWords in the code\n```"),
                                QStringLiteral("\\begin{align}\na &= b\n\nc &= d\n\\end{align}"),
                                QStringLiteral("$$\na = b\n\nc = d\n$$"),
                                QStringLiteral("Name | Value\n--- | ---\nR1 | 1k"),
                                QStringLiteral("- an item\n\n- another\n\n  More of it"),
                                QStringLiteral("````\n```") + inCode + QStringLiteral("````"),
                                QStringLiteral("```\n```python") + inCode + QStringLiteral("```"),
                                QStringLiteral("```\n~~~") + inCode + QStringLiteral("```"),
                                QStringLiteral("***\n\nWords after a rule"),
                                QStringLiteral("A setext heading\n===\n\nWords after it"),
                                QStringLiteral("A setext heading\nits second line\n===\n\nWords after it"),
                                QStringLiteral("A setext heading\nits second line\nand its third\n---\n\nWords after it"),
                                QStringLiteral("A setext heading\n2024 was its year\n===\n\nWords after it"),
                                QStringLiteral("A setext heading\n-5 dB at its edge\n---\n\nWords after it"),
                                QStringLiteral("A setext heading\n#3 on the list\n===\n\nWords after it"),
                                QStringLiteral("A setext heading\n+1 on the count\n===\n\nWords after it"),
                                QStringLiteral("\n1. an item\n\nWords after it"),
                                QStringLiteral("\n> quoted\n\nWords after it"),
                                QStringLiteral("Words over a rule\n***\n\nWords after the rule"),
                                QStringLiteral("\f"),   // (a formula opened at a long paragraph's end: below)
                                QStringLiteral("\b")};   // (a paragraph's second line: below)
        const auto paragraphs = [&along, &traps](int from, int n) {
            QString t;
            for (int i = from; i < from + n; ++i) {
                t += QStringLiteral("Paragraph %1 of a long reply, with **bold** words, `code` and $x^%1$ in it to wrap across the width.\n\n").arg(i);
                if (i % 2 == 1) {
                    const QString trap = traps.at(i / 2 % traps.size());
                    t += trap == QStringLiteral("\b")   ? along + QStringLiteral("\nIts second line, the same paragraph\n\n")
                         : trap == QStringLiteral("\f") ? along + QStringLiteral(" \\[\na = b\n\nc = d\n\\]\n\n")
                         : trap.startsWith(QLatin1Char('\n')) ? along + trap + QStringLiteral("\n\n")   // (a list, a quote breaking in)
                                                     : along + QStringLiteral("\n\n") + trap + QStringLiteral("\n\n");
                }
            }
            return t;
        };
        text += paragraphs(0, 2 * int(traps.size()) + 2);
        text += along + QStringLiteral("\n\n<pre>") + inCode + QStringLiteral("</pre>\n\n") + along + QStringLiteral("\n\nThe end.\n");
        // A task list: its tick on the paragraphs after it, drawn whole -
        // after it, no piece.
        const QString tasks = paragraphs(0, 6) + along + QStringLiteral("\n\n- [x] done\n- [ ] not yet\n\nWords after the list\n\n") + paragraphs(6, 6);
        const auto strip = [](QString dump) {
            const qsizetype at = dump.lastIndexOf(QLatin1String("\n  "));
            if (at >= 0 && dump.indexOf(QStringLiteral("▍"), at) >= 0) dump.truncate(at);
            return dump;
        };
        for (const QString& reply : {text, tasks}) {
            panel.newConversation();
            feed(panel, {{"type", "stream_event"},
                         {"event", QJsonObject{{"type", "content_block_start"}, {"content_block", QJsonObject{{"type", "text"}, {"text", ""}}}}}});
            qsizetype sent = 0, checks = 0, latest = 0;
            while (sent < reply.size()) {
                const qsizetype n = std::min<qsizetype>(137, reply.size() - sent);
                feed(panel, {{"type", "stream_event"},
                             {"event", QJsonObject{{"type", "content_block_delta"},
                                                   {"delta", QJsonObject{{"type", "text_delta"}, {"text", reply.mid(sent, n)}}}}}});
                sent += n;
                if ((sent / 137) % 3 != 0 && sent < reply.size()) continue;
                panel.renderNow();
                latest = panel.renderedFrom();
                whole.newConversation();
                feed(whole, {{"type", "assistant"}, {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", reply.left(sent)}}}}}}});
                whole.renderNow();
                const QString part = strip(drawn(panel.transcript()->document())), all = drawn(whole.transcript()->document());
                if (part != all) {
                    const QStringList a = part.split(QLatin1Char('\n')), b = all.split(QLatin1Char('\n'));
                    qsizetype i = 0;
                    while (i < a.size() && i < b.size() && a.at(i) == b.at(i)) ++i;
                    qWarning("at %lld: line %lld\n  in pieces: %s\n  whole:     %s", qint64(sent), qint64(i), qPrintable(a.value(i).left(300)), qPrintable(b.value(i).left(300)));
                }
                QVERIFY2(part == all, qPrintable(QString::number(sent)));
                ++checks;
            }
            QVERIFY(checks > 10);
            // (Drawn from a piece well on: those before it stayed; pieces of
            // 2000 characters or more.)
            QVERIFY2(latest >= (reply == text ? 6 : 2) && latest <= reply.size() / 2000, qPrintable(QString::number(latest)));
            // Ended: one reply, drawn whole - from its start - as the other.
            feed(panel, {{"type", "assistant"}, {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", reply}}}}}}});
            panel.renderNow();
            QCOMPARE(panel.renderedFrom(), 0);
            whole.newConversation();
            feed(whole, {{"type", "assistant"}, {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", reply}}}}}}});
            whole.renderNow();
            QCOMPARE(drawn(panel.transcript()->document()), drawn(whole.transcript()->document()));
        }
    }

    // A slow render: the next one waits twice as long as it took, at most
    // 0.2 s; after a quick one, 40 ms again.
    void aSlowRenderPacesTheNext()
    {
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("paced"));
        panel.session()->setProgram("claude");   // (not run)
        panel.resize(440, 700);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        const auto reply = [&panel](const QString& text) {
            const QJsonObject m{{"type", "assistant"}, {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", text}}}}}}};
            panel.session()->handleLine(QJsonDocument(m).toJson(QJsonDocument::Compact));
        };
        reply(QStringLiteral("Short."));
        panel.renderNow();
        QCOMPARE(panel.renderInterval(), 40);
        QString code = QStringLiteral("```\n");
        for (int i = 0; i < 40000; ++i) code += QStringLiteral("line %1 of a long block of code, every one of them laid out\n").arg(i);
        reply(code + QStringLiteral("```"));
        QElapsedTimer clock;
        clock.start();
        panel.renderNow();
        const qint64 spent = clock.elapsed();
        QVERIFY2(spent > 100, qPrintable(QString::number(spent)));
        QCOMPARE(panel.renderInterval(), 200);
        panel.newConversation();
        reply(QStringLiteral("Short again."));
        panel.renderNow();
        QCOMPARE(panel.renderInterval(), 40);
    }

    void longRepliesMathRendersAtOnce()
    {
        const auto reply = [](ClaudeCodePanel& panel, int from, int n) {
            QString text = QStringLiteral("Here:");
            // (A derivation: a paragraph each - a search from the reply's
            // start for each goes over them all, block by block.)
            for (int i = from; i < from + n; ++i) text += QStringLiteral("\n\nThen $x_{%1}^2$ follows.").arg(i);
            const QJsonObject m{{"type", "assistant"}, {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", text}}}}}}};
            panel.session()->handleLine(QJsonDocument(m).toJson(QJsonDocument::Compact));
        };
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("longmath"));
        panel.session()->setProgram("claude");   // (not run)
        panel.resize(440, 700);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        reply(panel, 0, 1000);
        QTextDocument* transcript = panel.transcript()->document();
        int changes = 0;
        connect(transcript, &QTextDocument::contentsChange, this, [&changes] { ++changes; });
        panel.renderNow();
        disconnect(transcript, nullptr, this, nullptr);
        QVERIFY2(changes < 20, qPrintable(QString::number(changes)));
        QCOMPARE(panel.transcriptText().count(QChar::ObjectReplacementCharacter), 1000);
        // Typeset once: drawn again, none typeset again.
        const int typeset = panel.typesetCount();
        QVERIFY(typeset >= 1000);
        panel.addNote(QStringLiteral("a note"));
        panel.renderNow();
        QCOMPARE(panel.typesetCount(), typeset);
        // Four times the formulas, some four times the time (searched from
        // the reply's start, ten times and more): typeset first, then drawn
        // whole and timed, each size's best of five in turn. (Timed without
        // "whole", a render with nothing changed returns at once: since
        // 87e3d9e these were some 10 µs of no formula, 0.087 ms against
        // 0.009 on the macOS CI of c6c7eb2's tag, and no search could fail
        // them.) Judged in Release alone, as aLongReplyIsReadInLinearTime
        // says, and the 1000 above have been through the sanitizers.
        if (!kTimesJudged) return;
        ClaudeCodePanel shorter, longer;
        for (auto* p : {&shorter, &longer}) {
            p->setDefaultDirectory(fresh(p == &shorter ? "mathshort" : "mathlong"));
            p->session()->setProgram("claude");
            p->resize(440, 700);
            p->show();
            QVERIFY(QTest::qWaitForWindowExposed(p));
        }
        reply(shorter, 0, 500);
        reply(longer, 0, 2000);
        shorter.renderNow();
        longer.renderNow();
        const int typesetShorter = shorter.typesetCount(), typesetLonger = longer.typesetCount();
        qint64 quarter = std::numeric_limits<qint64>::max(), whole = quarter;
        for (int k = 0; k < 5; ++k) {
            qucs_test::ThreadClock clock;
            clock.start();
            shorter.renderNow(true);
            quarter = std::min(quarter, clock.nsecsElapsed());
            clock.start();
            longer.renderNow(true);
            whole = std::min(whole, clock.nsecsElapsed());
        }
        QCOMPARE(longer.transcriptText().count(QChar::ObjectReplacementCharacter), 2000);
        QCOMPARE(shorter.typesetCount(), typesetShorter);
        QCOMPARE(longer.typesetCount(), typesetLonger);
        qInfo("2000 formulas: %g ms, 500: %g ms", whole / 1e6, quarter / 1e6);
        QVERIFY2(whole < 8 * quarter, qPrintable(QStringLiteral("%1 ms, a quarter of it %2 ms").arg(whole / 1e6).arg(quarter / 1e6)));
    }

    // A program that fails says why: its exit code and what it wrote.
    void aFailingProgramIsReported()
    {
        skipWithoutShell();
        Session s;
        s.setProgram(script("broken", kBroken));
        s.setWorkingDirectory(fresh("brokenwork"));
        QSignalSpy failed(&s, &Session::failed);
        QVERIFY(s.send("Hello"));
        QVERIFY(failed.wait(10000));
        QVERIFY(failed.last().at(0).toString().contains("exit code 3"));
        QVERIFY(failed.last().at(0).toString().contains("Invalid API key"));
        QCOMPARE(s.state(), State::Failed);
        QVERIFY(!s.isBusy());

        Session none;
        none.setProgram(QString());
        QCOMPARE(none.state(), State::NotFound);
        QVERIFY(!none.send("Hello"));
    }

    // Claude Code keeps 2,048 characters of a server's instructions and of
    // each tool's description unless CLAUDE_CODE_MAX_MCP_DESCRIPTION_LENGTH
    // says more: the program is started with what the host's need, when
    // they need more - and with what the user set, when they set it.
    void theHostsInstructionsAreNotCut()
    {
        using qucs_s::claude::claudeEnvironment;
        const QString name = QStringLiteral("CLAUDE_CODE_MAX_MCP_DESCRIPTION_LENGTH");
        QProcessEnvironment base;
        base.insert("PATH", "/bin");
        QCOMPARE(claudeEnvironment(base, nullptr), base);
        FakeHost brief;
        QCOMPARE(claudeEnvironment(base, &brief), base);
        WordyHost atTheCap(qucs_s::claude::kDescriptionCap, 10);
        QCOMPARE(claudeEnvironment(base, &atTheCap), base);
        WordyHost wordy(5000, 300);
        QCOMPARE(qucs_s::claude::longestDescription(wordy), 5000);
        QCOMPARE(claudeEnvironment(base, &wordy).value(name), QStringLiteral("5000"));
        QCOMPARE(claudeEnvironment(base, &wordy).value("PATH"), QStringLiteral("/bin"));
        WordyHost described(100, 3000);
        QCOMPARE(claudeEnvironment(base, &described).value(name), QStringLiteral("3000"));
        QProcessEnvironment set = base;
        set.insert(name, "1000");
        QCOMPARE(claudeEnvironment(set, &wordy).value(name), QStringLiteral("1000"));

        // The program is started so; without a host, as it was.
        skipWithoutShell();
        const QByteArray was = qgetenv(name.toLatin1());
        const bool wasSet = qEnvironmentVariableIsSet(name.toLatin1());
        qunsetenv(name.toLatin1());
        const auto started = [&](qucs_s::claude::ToolHost* host) {
            QFile::remove(dir.filePath("cap"));
            Session s;
            s.setProgram(script("capper", kCapper));
            s.setWorkingDirectory(fresh("capwork"));
            if (host != nullptr) s.setToolHost(host);
            QSignalSpy failed(&s, &Session::failed);
            if (!s.send("Hello") || !failed.wait(10000)) return QStringLiteral("(not started)");
            return read(dir.filePath("cap"));
        };
        QCOMPARE(started(&wordy), QStringLiteral("5000"));
        QCOMPARE(started(&brief), QStringLiteral("unset"));
        QCOMPARE(started(nullptr), QStringLiteral("unset"));
        qputenv(name.toLatin1(), "1000");
        QCOMPARE(started(&wordy), QStringLiteral("1000"));
        if (wasSet) qputenv(name.toLatin1(), was);
        else qunsetenv(name.toLatin1());
    }

    // The host's tools (an "sdk" MCP server) over the program's own
    // stream: the program is told of the server and which tools need no
    // asking; the handshake, tools/list and tools/call are answered from
    // the host; a tool that looks is used without a question, one that
    // changes asks - and once the host's tools are allowed, no more.
    void theHostsToolsAreServedOverTheStream()
    {
        skipWithoutShell();
        QFile::remove(dir.filePath("mcp-in"));
        FakeHost host;
        Session s;
        s.setProgram(script("tooluser", kToolUser));
        s.setWorkingDirectory(fresh("toolwork"));
        s.setToolHost(&host);
        QSignalSpy asks(&s, &Session::permissionRequested);
        QSignalSpy tools(&s, &Session::toolStarted);
        QSignalSpy turns(&s, &Session::turnFinished);
        QVERIFY(s.send("Change x"));
        QVERIFY(asks.wait(10000));
        QCOMPARE(asks.count(), 1);   // not for the tool that looks
        const auto request = asks.last().at(0).value<PermissionRequest>();
        QCOMPARE(request.tool, QStringLiteral("mcp__fake__change"));
        QCOMPARE(request.action, QStringLiteral("change something in the fake"));
        QCOMPARE(request.subject, QStringLiteral("what: x"));
        QVERIFY(request.canAllowTools);
        QCOMPARE(tools.count(), 1);
        QCOMPARE(tools.last().at(2).toString(), QStringLiteral("what: x"));   // the host says what a use is about
        s.answer(request.id, true, false, true);
        QVERIFY(turns.count() == 1 || turns.wait(10000));
        QVERIFY(turns.last().at(0).value<TurnResult>().ok);
        QCOMPARE(asks.count(), 1);   // the second use of it was not asked about
        QVERIFY(s.toolsAllowed());
        QCOMPARE(host.calls, QStringList{"change"});

        const QStringList args = read(dir.filePath("mcp-args")).split('\n');
        const QString config = args.value(args.indexOf("--mcp-config") + 1);
        QVERIFY(config.contains("\"type\":\"sdk\""));
        QVERIFY(config.contains("\"fake\""));
        // (Not the server as a whole in every turn: its tools say which are,
        // "anthropic/alwaysLoad" - test_mcp_server.)
        QVERIFY(!config.contains("\"alwaysLoad\""));
        QCOMPARE(args.value(args.indexOf("--allowedTools") + 1), QStringLiteral("mcp__fake__look"));
        // What the session wrote: the host's initialize, then the answers.
        QMap<QString, QJsonObject> answers;
        bool hostInit = false;
        for (const QString& line : read(dir.filePath("mcp-in")).split('\n', Qt::SkipEmptyParts)) {
            const QJsonObject m = QJsonDocument::fromJson(line.toUtf8()).object();
            if (m.value("type").toString() == "control_request"
                && m.value("request").toObject().value("sdkMcpServers").toArray().contains(QJsonValue("fake")))
                hostInit = true;
            if (m.value("type").toString() == "control_response") {
                const QJsonObject r = m.value("response").toObject();
                answers.insert(r.value("request_id").toString(), r.value("response").toObject());
            }
        }
        QVERIFY(hostInit);
        const QJsonObject init = answers.value("m1").value("mcp_response").toObject();
        QCOMPARE(init.value("id").toInt(-1), 0);
        QCOMPARE(init.value("result").toObject().value("serverInfo").toObject().value("name").toString(), QStringLiteral("fake"));
        QCOMPARE(init.value("result").toObject().value("instructions").toString(), QStringLiteral("Fake instructions."));
        QCOMPARE(init.value("result").toObject().value("protocolVersion").toString(), QStringLiteral("2025-11-25"));
        QVERIFY(answers.contains("m2"));
        const QJsonArray listed = answers.value("m3").value("mcp_response").toObject().value("result").toObject().value("tools").toArray();
        QCOMPARE(listed.size(), 2);
        QCOMPARE(answers.value("p1").value("behavior").toString(), QStringLiteral("allow"));
        QCOMPARE(answers.value("p2").value("behavior").toString(), QStringLiteral("allow"));
        const QJsonObject called = answers.value("m4").value("mcp_response").toObject();
        QCOMPARE(called.value("id").toInt(), 2);
        QCOMPARE(called.value("result").toObject().value("content").toArray().at(0).toObject().value("text").toString(),
                 QStringLiteral("changed x"));
        QCOMPARE(answers.value("p3").value("behavior").toString(), QStringLiteral("allow"));
        s.stop();

        // A new conversation asks again.
        s.reset();
        QVERIFY(!s.toolsAllowed());
    }

    // Where Claude acts on its own (auto), a use that cannot be undone goes
    // unasked - but one asked about every time (a line typed into a
    // console: ToolHost::askedEachTime()) is asked, with its reason and no
    // "allow all"; only where nothing is asked (bypassPermissions) not.
    void aConsoleLineIsAskedAboutEvenInAutoMode()
    {
        TypingHost host;
        Session s;
        s.setProgram("claude");
        s.setToolHost(&host);
        s.setPermissionMode("auto");
        QSignalSpy asks(&s, &Session::permissionRequested);
        const auto request = [&s](const QString& id, const QString& what) {
            s.handleLine(QStringLiteral(R"({"type":"control_request","request_id":"%1","request":{"subtype":"can_use_tool","tool_name":"mcp__fake__change","input":{"what":"%2"}}})")
                             .arg(id, what).toUtf8());
        };
        request("r1", "wipe");
        QCOMPARE(asks.count(), 0);
        request("r2", "type");
        QCOMPARE(asks.count(), 1);
        const auto asked = asks.last().at(0).value<PermissionRequest>();
        QCOMPARE(asked.subject, QStringLiteral("what: type"));
        QCOMPARE(asked.detail, QStringLiteral("What is typed runs with your rights."));
        QVERIFY(!asked.canAllowTools);
        s.answer(asked.id, true);
        s.setPermissionMode("bypassPermissions");
        request("r3", "type");
        QCOMPARE(asks.count(), 1);
    }

    // Auto mode: the host's undoable tools allowed from the program's start
    // (ToolHost::autonomousTools(): Claude Code's own check spared, 0.64 s
    // an editing call); a use the dock would ask about - one that cannot be
    // undone, one asked about each time, a tool that only looks writing over
    // a file - asked by the dock itself, made once allowed, answered as not
    // allowed else. Out of auto mode they go: the program started again
    // without them, and meanwhile asked as the new mode says.
    // A call of the host's tools the program cancels (notifications/
    // cancelled, as Claude Code 2.1.309 sends it when its turn is stopped):
    // one under way told to the host, its answer not written when it comes;
    // one waiting on the dock's own question taken away, the question with
    // it (its card stayed, asking about a call no one waited for), never
    // made.
    void aCancelledCallIsNeitherAnsweredNorAsked()
    {
        skipWithoutShell();
        QFile::remove(dir.filePath("cancel-in"));
        SlowHost slow;
        Session s;
        s.setProgram(script("cancelling", "#!/bin/sh\nexec cat > \"$QUCS_FAKE_DIR/cancel-in\"\n"));
        s.setWorkingDirectory(fresh("cancelwork"));
        s.setToolHost(&slow);
        QSignalSpy asks(&s, &Session::permissionRequested);
        QSignalSpy withdrawn(&s, &Session::permissionWithdrawn);
        QVERIFY(s.send("Go on"));
        QTRY_VERIFY(read(dir.filePath("cancel-in")).contains("Go on"));
        const auto mcp = [&s](const QString& request, const QString& message) {
            s.handleLine(QStringLiteral(R"({"type":"control_request","request_id":"%1","request":{"subtype":"mcp_message","server_name":"fake","message":%2}})")
                             .arg(request, message).toUtf8());
        };
        // Under way: the host told; its answer, when it comes, not written.
        mcp("k1", R"({"jsonrpc":"2.0","id":31,"method":"tools/call","params":{"name":"look","arguments":{"what":"x"},"_meta":{"claudecode/toolUseId":"tu31"}}})");
        QTRY_COMPARE(slow.calls, QStringList{"look"});
        mcp("k2", R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":31,"reason":"AbortError"}})");
        QCOMPARE(slow.cancelled, QStringList{"look"});
        slow.waiting(QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", "looked"}}}}});
        QTest::qWait(200);
        QVERIFY2(!read(dir.filePath("cancel-in")).contains("\"k1\""), qPrintable(read(dir.filePath("cancel-in"))));
        QVERIFY(read(dir.filePath("cancel-in")).contains("\"k2\""));   // (the notification's, as every message's)
        QCOMPARE(s.canSendToBackground(), false);   // (nothing of the host's left under way)
        // One with no tool use's id (an older Claude Code's): not written either.
        mcp("k5", R"({"jsonrpc":"2.0","id":33,"method":"tools/call","params":{"name":"look","arguments":{"what":"y"}}})");
        QTRY_COMPARE(slow.calls.size(), 2);
        mcp("k6", R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":33}})");
        slow.waiting(QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", "looked"}}}}});
        QTest::qWait(200);
        QVERIFY2(!read(dir.filePath("cancel-in")).contains("\"k5\""), qPrintable(read(dir.filePath("cancel-in"))));
        // Waiting on the dock's question (a file written over): the question
        // taken away, the call never made.
        AutoHost asking;
        s.setToolHost(&asking);
        mcp("k3", R"({"jsonrpc":"2.0","id":32,"method":"tools/call","params":{"name":"look","arguments":{"what":"overwrite"}}})");
        QCOMPARE(asks.count(), 1);
        const QString held = asks.last().at(0).value<PermissionRequest>().id;
        QCOMPARE(s.state(), State::Waiting);
        mcp("k4", R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":32}})");
        QCOMPARE(withdrawn.count(), 1);
        QCOMPARE(withdrawn.last().at(0).toString(), held);
        QVERIFY(s.state() != State::Waiting);
        s.answer(held, true);   // (too late: nothing to make)
        QTest::qWait(100);
        QVERIFY(asking.calls.isEmpty());
        QVERIFY(!read(dir.filePath("cancel-in")).contains("\"k3\""));
        s.setToolHost(nullptr);
        s.stop();
    }

    void autoModeAllowsTheUndoableTools()
    {
        skipWithoutShell();
        for (const char* f : {"auto-args", "auto-starts", "auto-in"}) QFile::remove(dir.filePath(f));
        AutoHost host;
        Session s;
        s.setProgram(script("auto", kAutoProgram));
        s.setWorkingDirectory(fresh("autowork"));
        s.setToolHost(&host);
        s.setPermissionMode("auto");
        QSignalSpy asks(&s, &Session::permissionRequested);
        QSignalSpy turns(&s, &Session::turnFinished);
        const auto allowed = [this] {
            const QStringList args = read(dir.filePath("auto-args")).split('\n');
            return args.value(args.indexOf("--allowedTools") + 1);
        };
        const auto starts = [this] { return int(read(dir.filePath("auto-starts")).count(QLatin1String("start"))); };
        int rpc = 0;
        const auto call = [&s, &rpc](const QString& tool, const QString& what) {
            ++rpc;
            s.handleLine(QStringLiteral(R"({"type":"control_request","request_id":"c%1","request":{"subtype":"mcp_message","server_name":"fake","message":{"jsonrpc":"2.0","id":%1,"method":"tools/call","params":{"name":"%2","arguments":{"what":"%3"}}}}})")
                             .arg(rpc)
                             .arg(tool, what)
                             .toUtf8());
            return QStringLiteral("c%1").arg(rpc);
        };
        // The answer the program was given to a request of the dock's server.
        const auto answered = [this](const QString& id) {
            for (const QString& line : read(dir.filePath("auto-in")).split('\n', Qt::SkipEmptyParts)) {
                const QJsonObject r = QJsonDocument::fromJson(line.toUtf8()).object().value("response").toObject();
                if (r.value("request_id").toString() == id) return r.value("response").toObject().value("mcp_response").toObject().value("result").toObject();
            }
            return QJsonObject();
        };
        const auto text = [](const QJsonObject& result) { return result.value("content").toArray().at(0).toObject().value("text").toString(); };

        QVERIFY(s.send("Hold on"));
        QTRY_VERIFY(read(dir.filePath("auto-in")).contains("Hold on"));
        QCOMPARE(allowed(), QStringLiteral("mcp__fake__look,mcp__fake__change"));
        // Undoable: made at once.
        QString id = call("change", "x");
        QTRY_VERIFY(!answered(id).isEmpty());
        QCOMPARE(text(answered(id)), QStringLiteral("changed x"));
        QCOMPARE(asks.count(), 0);
        // Not undoable: the dock asks, without "allow all"; allowed, made.
        id = call("change", "wipe");
        QCOMPARE(asks.count(), 1);
        auto asked = asks.last().at(0).value<PermissionRequest>();
        QCOMPARE(asked.tool, QStringLiteral("mcp__fake__change"));
        QCOMPARE(asked.subject, QStringLiteral("what: wipe"));
        QVERIFY(asked.detail.contains("cannot be undone") && !asked.canAllowTools);
        QCOMPARE(s.state(), State::Waiting);
        QCOMPARE(host.calls, QStringList{"change"});
        s.answer(asked.id, true);
        QTRY_COMPARE(host.calls, (QStringList{"change", "change"}));
        QTRY_COMPARE(text(answered(id)), QStringLiteral("changed wipe"));
        // Not allowed: answered so, not made.
        id = call("change", "wipe");
        QCOMPARE(asks.count(), 2);
        s.answer(asks.last().at(0).value<PermissionRequest>().id, false);
        QTRY_VERIFY(!answered(id).isEmpty());
        QVERIFY(answered(id).value("isError").toBool() && text(answered(id)).contains("did not allow"));
        QTest::qWait(50);
        QCOMPARE(host.calls.size(), 2);
        // Asked about each time: with its reason.
        call("change", "type");
        QCOMPARE(asks.count(), 3);
        QCOMPARE(asks.last().at(0).value<PermissionRequest>().detail, QStringLiteral("What is typed runs with your rights."));
        s.answer(asks.last().at(0).value<PermissionRequest>().id, false);
        // A tool that only looks, writing over a file: asked too.
        call("look", "overwrite");
        QCOMPARE(asks.count(), 4);
        s.answer(asks.last().at(0).value<PermissionRequest>().id, false);
        call("look", "around");
        QCOMPARE(asks.count(), 4);

        // Asking now, during the turn: the tools allowed with auto mode asked
        // as asking says - and all of them allowed at once; the program
        // started again after the turn, without them.
        s.setPermissionMode("default");
        QVERIFY(s.isRunning());
        id = call("change", "y");
        const QString second = call("change", "y2");
        QCOMPARE(asks.count(), 6);
        asked = asks.at(4).at(0).value<PermissionRequest>();
        QVERIFY(asked.canAllowTools);
        s.answer(asked.id, true, false, true);
        QTRY_COMPARE(text(answered(id)), QStringLiteral("changed y"));
        QTRY_COMPARE(text(answered(second)), QStringLiteral("changed y2"));
        call("change", "z");
        QCOMPARE(asks.count(), 6);
        s.handleLine(R"({"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.001,"session_id":"auto-1"})");
        QTRY_VERIFY(!s.isRunning());
        QCOMPARE(starts(), 1);
        QVERIFY(s.send("Again"));
        QVERIFY(turns.wait(10000));
        QCOMPARE(starts(), 2);
        QCOMPARE(allowed(), QStringLiteral("mcp__fake__look"));
        // Back to auto, between turns: started again with them at once.
        s.setPermissionMode("auto");
        QTRY_VERIFY(!s.isRunning());
        QVERIFY(s.send("Once more"));
        QVERIFY(turns.wait(10000));
        QCOMPARE(starts(), 3);
        QCOMPARE(allowed(), QStringLiteral("mcp__fake__look,mcp__fake__change"));
        // A call asked about when the turn ends: answered, not made.
        QVERIFY(s.send("Hold three"));
        QTRY_VERIFY(read(dir.filePath("auto-in")).contains("Hold three"));
        const int made = int(host.calls.size());
        id = call("change", "wipe");
        QVERIFY(s.state() == State::Waiting);
        s.handleLine(R"({"type":"result","subtype":"success","is_error":false,"duration_ms":5,"num_turns":1,"result":"ok","total_cost_usd":0.001,"session_id":"auto-1"})");
        QTRY_VERIFY(!answered(id).isEmpty());
        QVERIFY(answered(id).value("isError").toBool() && text(answered(id)).contains("stopped"));
        QCOMPARE(host.calls.size(), made);
        // Where nothing is asked: not by the dock either.
        s.stop();
        s.setPermissionMode("bypassPermissions");
        QVERIFY(s.send("Hold it"));
        QTRY_VERIFY(read(dir.filePath("auto-in")).contains("Hold it"));
        const int before = int(asks.count());
        call("change", "wipe");
        call("look", "overwrite");
        QCOMPARE(asks.count(), before);
        s.stop();
    }

    // A question the server asks (elicitation) is a card in the dock: yes
    // or no, a button for each choice, a small form - one at a time, each
    // answer written back as Claude Code wants it, Cancel too. A tool on
    // what cannot be undone (ToolHost::irreversible()) is asked about even
    // when the conversation may use the tools, and its question offers no
    // "allow all".
    void theServerAsksAndWhatCannotBeUndoneIsAskedAbout()
    {
        skipWithoutShell();
        QFile::remove(dir.filePath("ask-in"));
        QucsSettingsFile().remove("ClaudeCode/permissionMode");   // asking
        LastingHost host;
        ClaudeCodePanel panel;
        panel.resize(500, 700);
        panel.show();
        panel.setDefaultDirectory(fresh("askwork"));
        Session* s = panel.session();
        s->setProgram(script("asker", kAsker));
        s->setToolHost(&host);
        QSignalSpy asks(s, &Session::elicitationRequested);
        QSignalSpy permissions(s, &Session::permissionRequested);
        QSignalSpy turns(s, &Session::turnFinished);
        QVERIFY(s->send("Copy it"));
        QTRY_COMPARE_WITH_TIMEOUT(asks.count(), 4, 10000);
        QCOMPARE(asks.first().at(1).toString(), QStringLiteral("fake"));
        QFrame* card = panel.askCard();
        const auto visible = [&](const QString& name) -> QToolButton* {
            for (QToolButton* b : card->findChildren<QToolButton*>(name))
                if (b->isVisibleTo(&panel)) return b;
            return nullptr;
        };
        // Yes or no - the first, the others waiting.
        QTRY_VERIFY(card->isVisibleTo(&panel) && visible("claudeAskYes") != nullptr);
        QVERIFY(card->findChild<QLabel*>("claudeCardTitle")->text().contains("taken.sch"));
        QVERIFY(visible("claudeAskNo") != nullptr && visible("claudeAskCancel") != nullptr);
        visible("claudeAskYes")->click();
        // One of three.
        QTRY_VERIFY(visible("claudeAskOption") != nullptr);
        QStringList options;
        QToolButton* discard = nullptr;
        for (QToolButton* b : card->findChildren<QToolButton*>("claudeAskOption"))
            if (b->isVisibleTo(&panel)) {
                options << b->property("option").toString();
                if (b->text() == "Discard") discard = b;
            }
        QCOMPARE(options, (QStringList{"Save", "Discard", "Keep it open"}));
        discard->click();
        // A form.
        QTRY_VERIFY(visible("claudeAskSubmit") != nullptr);
        auto* name = card->findChild<QLineEdit*>("claudeAskField_name");
        auto* count = card->findChild<QLineEdit*>("claudeAskField_count");
        QVERIFY(name != nullptr && count != nullptr && card->findChild<QCheckBox*>("claudeAskField_open")->isChecked());
        name->setText("amp copy");
        count->setText("3");
        visible("claudeAskSubmit")->click();
        // Cancelled.
        QTRY_VERIFY(visible("claudeAskYes") != nullptr && card->findChild<QLabel*>("claudeCardTitle") != nullptr);
        visible("claudeAskCancel")->click();
        QTRY_VERIFY(!card->isVisibleTo(&panel));

        // The tool on what can be undone: asked, and all the host's tools allowed.
        QTRY_COMPARE_WITH_TIMEOUT(permissions.count(), 1, 10000);
        auto request = permissions.last().at(0).value<PermissionRequest>();
        QVERIFY(request.canAllowTools);
        s->answer(request.id, true, false, true);
        QVERIFY(s->toolsAllowed());
        // On what cannot: asked all the same, without "allow all".
        QTRY_COMPARE_WITH_TIMEOUT(permissions.count(), 2, 10000);
        request = permissions.last().at(0).value<PermissionRequest>();
        QCOMPARE(request.subject, QStringLiteral("what: wipe"));
        QVERIFY(!request.canAllowTools);
        QVERIFY(request.detail.contains("cannot be undone"));
        s->answer(request.id, false);
        // And again what can: not asked (the tools are allowed).
        QVERIFY(turns.count() == 1 || turns.wait(10000));
        QCOMPARE(permissions.count(), 2);

        QMap<QString, QJsonObject> answers;
        for (const QString& line : read(dir.filePath("ask-in")).split('\n', Qt::SkipEmptyParts)) {
            const QJsonObject m = QJsonDocument::fromJson(line.toUtf8()).object();
            if (m.value("type").toString() != "control_response") continue;
            const QJsonObject r = m.value("response").toObject();
            answers.insert(r.value("request_id").toString(), r.value("response").toObject());
        }
        QCOMPARE(answers.value("e1"), (QJsonObject{{"action", "accept"}, {"content", QJsonObject{{"confirm", true}}}}));
        QCOMPARE(answers.value("e2"), (QJsonObject{{"action", "accept"}, {"content", QJsonObject{{"choice", "Discard"}}}}));
        const QJsonObject form = answers.value("e3").value("content").toObject();
        QCOMPARE(form.value("name").toString(), QStringLiteral("amp copy"));
        QCOMPARE(form.value("count").toInt(), 3);
        QVERIFY(form.value("open").toBool());
        QCOMPARE(answers.value("e4"), (QJsonObject{{"action", "cancel"}}));
        QCOMPARE(answers.value("p1").value("behavior").toString(), QStringLiteral("allow"));
        QCOMPARE(answers.value("p2").value("behavior").toString(), QStringLiteral("deny"));
        QCOMPARE(answers.value("p3").value("behavior").toString(), QStringLiteral("allow"));
        s->stop();
    }

    // A conversation pinned to a document: the host is asked what its
    // tools are given for it (ToolHost::forDocument()) - in the question
    // put to the user, the tool's line and the call. Not pinned, the
    // arguments are Claude's.
    void aPinnedConversationsToolsAreGivenItsDocument()
    {
        skipWithoutShell();
        FakeHost host;
        Session s;
        s.setProgram(script("tooluser", kToolUser));
        s.setWorkingDirectory(fresh("pinwork"));
        s.setToolHost(&host);
        QCOMPARE(s.document(), QString());
        s.setDocument("/w/amp.sch");
        QSignalSpy asks(&s, &Session::permissionRequested);
        QSignalSpy tools(&s, &Session::toolStarted);
        QSignalSpy turns(&s, &Session::turnFinished);
        QVERIFY(s.send("Change x"));
        QVERIFY(asks.wait(10000));
        const auto request = asks.last().at(0).value<PermissionRequest>();
        QCOMPARE(request.subject, QStringLiteral("what: x in /w/amp.sch"));
        QCOMPARE(tools.last().at(2).toString(), QStringLiteral("what: x in /w/amp.sch"));
        s.answer(request.id, true, false, true);
        QVERIFY(turns.count() == 1 || turns.wait(10000));
        QCOMPARE(host.calls, QStringList{"change"});
        QCOMPARE(host.arguments.last().value("document").toString(), QStringLiteral("/w/amp.sch"));
        QCOMPARE(host.arguments.last().value("what").toString(), QStringLiteral("x"));
        s.stop();

        // Unpinned: as Claude gave them.
        s.reset();
        s.setDocument(QString());
        host.calls.clear();
        host.arguments.clear();
        QVERIFY(s.send("Change x"));
        QVERIFY(asks.wait(10000));
        QCOMPARE(asks.last().at(0).value<PermissionRequest>().subject, QStringLiteral("what: x"));
        s.answer(asks.last().at(0).value<PermissionRequest>().id, true, false, true);
        QVERIFY(turns.wait(10000));
        QCOMPARE(host.arguments.size(), 1);
        QVERIFY(!host.arguments.last().contains("document"));
        s.stop();
    }

    // The models to choose: what the program offers, named by what they
    // are (its descriptions: "Fable 5.1"), the default first; then the
    // newest of each family it does not offer, by their full names.
    void theModelsAreTheProgramsAndTheNewest()
    {
        const auto model = [](const char* value, const char* resolved, const QString& description, bool autoMode) {
            QJsonObject o{{"value", value}, {"resolvedModel", resolved}, {"displayName", "x"}, {"description", description}};
            if (autoMode) o.insert("supportsAutoMode", true);
            return o;
        };
        const QString dot = QString::fromUtf8(" \u00b7 ");
        const QJsonArray listed{model("default", "claude-opus-5[1m]", "Opus 5 with 1M context" + dot + "Best for everyday tasks", true),
                                model("claude-fable-5-1[1m]", "claude-fable-5-1", "Fable 5.1" + dot + "Most capable", true),
                                model("sonnet", "claude-sonnet-5", "Sonnet 5" + dot + "Efficient", true),
                                model("haiku", "claude-haiku-4-5-20251001", "Haiku 4.5" + dot + "Fastest", false),
                                model("opus", "claude-opus-5", "Opus 5" + dot + "Best for everyday tasks", true)};
        const QList<ModelChoice> choices = qucs_s::claude::modelChoices(listed);
        const auto find = [&choices](const QString& value) -> const ModelChoice* {
            for (const ModelChoice& c : choices)
                if (c.value == value) return &c;
            return nullptr;
        };
        QCOMPARE(choices.first().value, QString());   // the default: no --model
        QCOMPARE(choices.first().name, QStringLiteral("Default (Opus 5 with 1M context)"));
        QVERIFY(choices.first().listed);
        QCOMPARE(find("claude-fable-5-1[1m]")->name, QStringLiteral("Fable 5.1"));
        QCOMPARE(find("claude-fable-5-1[1m]")->description, QStringLiteral("Most capable"));
        QCOMPARE(find("opus")->name, QStringLiteral("Opus 5"));
        QVERIFY(find("sonnet")->autoMode);
        QVERIFY(!find("haiku")->autoMode);
        // The newest it does not offer: Opus 5.5, by its full name; not
        // Fable 5.1, Sonnet 5 or Haiku 4.5 again.
        QVERIFY(find("claude-opus-5-5") != nullptr);
        QCOMPARE(find("claude-opus-5-5")->name, QStringLiteral("Opus 5.5"));
        QVERIFY(!find("claude-opus-5-5")->listed);
        QVERIFY(find("claude-opus-5-5")->autoMode);
        QCOMPARE(choices.size(), listed.size() + 1);

        // A model the program was told of, which it calls a custom model.
        const QList<ModelChoice> custom = qucs_s::claude::modelChoices(
            {model("claude-opus-5-5", "claude-opus-5-5", "Custom model", true)});
        QCOMPARE(custom.at(1).name, QStringLiteral("Opus 5.5"));
        QCOMPARE(std::count_if(custom.cbegin(), custom.cend(), [](const ModelChoice& c) { return c.value == "claude-opus-5-5"; }), 1);

        // Nothing heard from the program: its default, and the newest.
        const QList<ModelChoice> none = qucs_s::claude::modelChoices({});
        QStringList names;
        for (const ModelChoice& c : none) names << c.name;
        QCOMPARE(names, (QStringList{"Default", "Opus 5.5", "Fable 5.1", "Sonnet 5", "Haiku 4.5"}));
        QCOMPARE(qucs_s::claude::modelName("claude-opus-5[1m]"), QStringLiteral("Opus 5"));
    }

    // The program is asked which models it offers - nothing goes to a
    // model - and it ends; the dock's menu is what it said, kept for the
    // next start. A program that does not answer changes nothing.
    void theProgramIsAskedForItsModels()
    {
        skipWithoutShell();
        QFile::remove(dir.filePath("lister-request"));
        ModelQuery query;
        QSignalSpy listed(&query, &ModelQuery::finished);
        query.start(script("lister", kLister), fresh("listwork"));
        QVERIFY(query.isRunning());
        QVERIFY(listed.wait(10000));
        QVERIFY(!query.isRunning());
        QCOMPARE(listed.last().at(0).toJsonArray().size(), 3);
        QVERIFY(read(dir.filePath("lister-request")).contains("\"subtype\":\"initialize\""));
        const QStringList args = read(dir.filePath("lister-args")).split('\n');
        QVERIFY(!args.contains("--model"));
        QVERIFY(!args.contains("--resume"));

        query.start(script("broken", kBroken), QString());
        QVERIFY(listed.wait(10000));
        QVERIFY(listed.last().at(0).toJsonArray().isEmpty());

        {
            ClaudeCodePanel panel;
            panel.setDefaultDirectory(fresh("listdock"));
            panel.session()->setProgram(script("lister", kLister));
            panel.show();
            QSignalSpy asked(panel.modelQuery(), &ModelQuery::finished);
            QVERIFY(asked.wait(10000));
            QStringList names;
            for (QAction* a : panel.modelActions()) names << a->text();
            QCOMPARE(names, (QStringList{"Default (Opus 5 with 1M context)", "Fable 5.1", "Haiku 4.5", "Opus 5.5",
                                         "Sonnet 5", "Other…"}));
        }
        // The next dock has the list at once.
        ClaudeCodePanel next;
        QVERIFY(std::any_of(next.modelActions().cbegin(), next.modelActions().cend(),
                            [](QAction* a) { return a->text() == "Fable 5.1"; }));
    }

    // Allow All Edits on a card is that conversation's alone, as its note
    // says: the saved permissions - what every new conversation starts
    // with, after a restart too - stay as the Extras menu set them.
    // They became every conversation's.
    void allowAllEditsIsOneConversationsAlone()
    {
        QucsSettingsFile().remove("ClaudeCode/permissionMode");   // asking, the default
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("allowall"));
        panel.session()->setProgram("claude");   // (not run)
        panel.session()->handleLine(R"({"type":"control_request","request_id":"r1","request":{"subtype":"can_use_tool","tool_name":"Edit","input":{"file_path":"/work/a.sch","old_string":"1k","new_string":"2k"},"permission_suggestions":[{"type":"setMode","mode":"acceptEdits","destination":"session"}]}})");
        auto* allowEdits = panel.findChild<QToolButton*>("claudeAllowEdits");
        QVERIFY(allowEdits != nullptr && allowEdits->isVisibleTo(&panel));
        allowEdits->click();
        QCOMPARE(panel.session()->permissionMode(), QStringLiteral("acceptEdits"));
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains("rest of this conversation"));
        const auto checked = [](ClaudeCodePanel& p) {
            for (QAction* a : p.permissionActions())
                if (a->isChecked()) return a->data().toString();
            return QStringLiteral("?");
        };
        QCOMPARE(checked(panel), QStringLiteral("acceptEdits"));   // the menu says what this one may do
        QVERIFY(QucsSettingsFile().value("ClaudeCode/permissionMode").toString().isEmpty());

        ClaudeCodePanel another;   // a new tab, or after a restart
        QVERIFY(qucs_s::claude::isAskMode(another.session()->permissionMode()));
        panel.newConversation();   // a new conversation in the same tab
        QVERIFY(qucs_s::claude::isAskMode(panel.session()->permissionMode()));

        // Chosen in the menu: saved, the new conversations' too.
        for (QAction* a : panel.permissionActions())
            if (a->data().toString() == "acceptEdits") a->trigger();
        QCOMPARE(QucsSettingsFile().value("ClaudeCode/permissionMode").toString(), QStringLiteral("acceptEdits"));
        ClaudeCodePanel third;
        QCOMPARE(third.session()->permissionMode(), QStringLiteral("acceptEdits"));
        QucsSettingsFile().remove("ClaudeCode/permissionMode");
    }

    // Auto mode: Claude acts without asking and a safety check stops risky
    // actions. Not every model has it - the menu says so - and a program
    // that falls back to asking is reported.
    void autoModeIsOfferedWhereTheModelHasIt()
    {
        qucs_s::claude::Options options;
        options.permissionMode = "auto";
        const QStringList args = qucs_s::claude::arguments(options);
        QCOMPARE(args.at(args.indexOf("--permission-mode") + 1), QStringLiteral("auto"));

        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("autodock"));
        panel.session()->setProgram("claude");   // (not run)
        const auto action = [](const QList<QAction*>& actions, const QString& data) -> QAction* {
            for (QAction* a : actions)
                if (a->data().toString() == data) return a;
            return nullptr;
        };
        QAction* autoMode = action(panel.permissionActions(), "auto");
        QVERIFY(autoMode != nullptr);
        QCOMPARE(autoMode->text(), QStringLiteral("Auto"));
        autoMode->trigger();
        QVERIFY(autoMode->isChecked());
        QCOMPARE(panel.session()->permissionMode(), QStringLiteral("auto"));
        QVERIFY(panel.modelLabel()->text().endsWith("auto"));
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains("safety check"));

        // Haiku has no auto mode (the alias the program offers, or the
        // full name when it has not been asked).
        QAction* haiku = nullptr;
        for (QAction* a : panel.modelActions())
            if (a->text() == "Haiku 4.5") haiku = a;
        QVERIFY(haiku != nullptr);
        haiku->trigger();
        QVERIFY(panel.session()->model().contains("haiku"));
        QVERIFY(!autoMode->isEnabled());
        QVERIFY(autoMode->toolTip().contains("Haiku 4.5"));
        QVERIFY(!panel.modelLabel()->text().contains("auto"));   // it will ask
        action(panel.modelActions(), "claude-opus-5-5")->trigger();
        QVERIFY(autoMode->isEnabled());
        QVERIFY(panel.modelLabel()->text().startsWith("Opus 5.5"));

        // The program says in which mode it works: asking, with a model
        // without auto mode - once, not at each turn.
        Session s;
        s.setProgram("claude");
        s.setPermissionMode("auto");
        QSignalSpy notices(&s, &Session::notice);
        s.handleLine(R"({"type":"system","subtype":"init","session_id":"a","model":"claude-haiku-4-5-20251001","permissionMode":"default"})");
        QCOMPARE(notices.count(), 1);
        QVERIFY(notices.last().at(0).toString().contains("Auto mode is not available with Haiku 4.5"));
        QCOMPARE(s.permissionModeInUse(), QStringLiteral("default"));
        s.handleLine(R"({"type":"system","subtype":"init","session_id":"a","model":"claude-haiku-4-5-20251001","permissionMode":"default"})");
        QCOMPARE(notices.count(), 1);
        Session fine;
        fine.setProgram("claude");
        fine.setPermissionMode("auto");
        QSignalSpy quiet(&fine, &Session::notice);
        fine.handleLine(R"({"type":"system","subtype":"init","session_id":"b","model":"claude-opus-5-5","permissionMode":"auto"})");
        QCOMPARE(quiet.count(), 0);

        // As it was, for the tests after.
        action(panel.permissionActions(), "")->trigger();
        action(panel.modelActions(), "")->trigger();
        QCOMPARE(panel.session()->model(), QString());
        QVERIFY(!panel.modelLabel()->text().contains("auto"));
    }

    // The tools Claude uses in a row are one line, folded: what they did
    // in words ("Ran 2 commands, read amp.sch"). Opened, a line each;
    // each opens on the whole command and what it gave. One tool alone
    // is its own line, folded the same way.
    void toolsFoldIntoALine()
    {
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("toolwork"));
        panel.resize(420, 700);
        Session* s = panel.session();
        s->setProgram("claude");
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"text","text":"Looking."}]}})");
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"t1","name":"Bash","input":{"command":"ls -la","description":"List the files"}}]}})");
        s->handleLine(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"t1","content":"amp.sch\nfilter.sch","is_error":false}]}})");
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"t2","name":"Bash","input":{"command":"grep -c R amp.sch"}}]}})");
        s->handleLine(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"t2","content":"7","is_error":false}]}})");
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"t3","name":"Read","input":{"file_path":"/w/amp.sch"}}]}})");
        s->handleLine(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"t3","content":"<Qucs Schematic>","is_error":false}]}})");
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"text","text":"Found them."}]}})");
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"t4","name":"Bash","input":{"command":"ngspice -b amp.cir"}}]}})");
        s->handleLine(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"t4","content":"no such file","is_error":true}]}})");
        panel.renderNow();
        QString text = panel.transcriptText();
        QVERIFY(text.contains("Ran 2 commands, read amp.sch"));
        QVERIFY(!text.contains("ls -la"));
        QVERIFY(!text.contains("grep -c"));
        // One alone: its line, and why it failed; not its output.
        QVERIFY(text.contains("ngspice -b amp.cir"));
        QVERIFY(text.contains("no such file"));
        QVERIFY(text.indexOf("Found them.") < text.indexOf("ngspice"));

        // Opened with a click: a line each, folded.
        emit panel.transcript()->anchorClicked(QUrl("toggle:group:t1"));
        QVERIFY(panel.isExpanded("group:t1"));
        text = panel.transcriptText();
        QVERIFY(text.contains("ls -la"));
        QVERIFY(text.contains("grep -c R amp.sch"));
        QVERIFY(!text.contains("filter.sch"));
        QVERIFY(!text.contains("List the files"));
        // A command opened: the whole of it, its description, what it gave.
        panel.toggle("tool:t1");
        text = panel.transcriptText();
        QVERIFY(text.contains("# List the files"));
        QVERIFY(text.contains("filter.sch"));
        panel.toggle("tool:t1");
        panel.toggle("group:t1");
        QVERIFY(!panel.transcriptText().contains("ls -la"));
        // Folded lines are links that say so.
        bool linked = false;
        QTextDocument* doc = panel.transcript()->document();
        for (QTextBlock b = doc->begin(); b.isValid(); b = b.next())
            for (auto it = b.begin(); !it.atEnd(); ++it)
                if (it.fragment().charFormat().anchorHref() == "toggle:group:t1") linked = true;
        QVERIFY(linked);
    }

    // A conversation exported whole - as Markdown (the replies as Claude
    // wrote them, each tool with its input and what it gave), as plain text
    // (the Markdown read, the math as TeX) and as a PDF (drawn as in the
    // dock, on pages) - from ⋯ › Export Conversation, which is there once
    // there is something to export. The dock is as it was after.
    void aConversationIsExported()
    {
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("exportwork"));
        panel.resize(420, 700);
        Session* s = panel.session();
        QMenu* exports = panel.findChild<QMenu*>("claudeExport");
        QVERIFY(exports != nullptr);
        auto* menu = qobject_cast<QMenu*>(exports->parent());
        QVERIFY(menu != nullptr);
        emit menu->aboutToShow();
        QVERIFY(!exports->menuAction()->isEnabled());
        QCOMPARE(exports->actions().size(), 5);   // PDF, Markdown, text; Include Tool Details
        QVERIFY(ClaudeCodePanel::exportsToolDetails());   // (at first)

        s->setProgram(dir.filePath("no-claude-here"));   // (the prompt is there; the turn fails)
        panel.composer()->setPlainText("What is the cut-off frequency\nof R1 and C1?");
        panel.sendComposer();
        s->setProgram("claude");
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"t1","name":"Bash","input":{"command":"ls -la","description":"List the files"}}]}})");
        s->handleLine(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"t1","content":"amp.sch\nfilter.sch","is_error":false}]}})");
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"t2","name":"Bash","input":{"command":"ngspice -b amp.cir"}}]}})");
        s->handleLine(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"t2","content":"no such file","is_error":true}]}})");
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"text","text":"The **cut-off** is $f_c = \\frac{1}{2\\pi RC}$:\n\n- R1 = 1 k\n- C1 = 1 u\n\n| R | C |\n|---|---|\n| 1k | 1u |\n\n```\n.ac dec 10 1 1meg\n```"}]}})");
        panel.addNote("A note from Qucs-S.");
        panel.renderNow();
        const QString before = panel.transcriptText();
        emit menu->aboutToShow();
        QVERIFY(exports->menuAction()->isEnabled());

        const QString md = panel.conversationMarkdown();
        QVERIFY2(md.startsWith("# What is the cut-off frequency"), qPrintable(md.left(80)));
        QVERIFY(md.contains("- **Folder:** "));
        QVERIFY(md.contains("### You\n\n> What is the cut-off frequency\n> of R1 and C1?"));
        QVERIFY(md.contains("### Claude"));
        QVERIFY(md.contains("- ✓ **Bash** `ls -la`"));
        QVERIFY(md.contains("  ```\n  ls -la\n  # List the files\n  ```") || md.contains("  ```\n  # List the files\n  ls -la\n  ```"));
        QVERIFY(md.contains("  amp.sch\n  filter.sch"));
        QVERIFY(md.contains("- ✕ **Bash** `ngspice -b amp.cir`"));
        QVERIFY(md.contains("Failed: no such file"));
        QVERIFY(md.contains("The **cut-off** is $f_c = \\frac{1}{2\\pi RC}$"));
        QVERIFY(md.contains("| 1k | 1u |"));
        QVERIFY(md.contains("*A note from Qucs-S.*"));
        QVERIFY(md.indexOf("ls -la") < md.indexOf("The **cut-off**"));

        const QString text = panel.conversationText();
        QVERIFY(text.startsWith("What is the cut-off frequency"));
        QVERIFY(text.contains("You:\nWhat is the cut-off frequency\nof R1 and C1?"));
        QVERIFY(text.contains("Claude:"));
        QVERIFY2(text.contains("The cut-off is $f_c = \\frac{1}{2\\pi RC}$:"), qPrintable(text));
        QVERIFY(!text.contains("**"));
        QVERIFY2(text.contains("• R1 = 1 k\n• C1 = 1 u"), qPrintable(text));
        QVERIFY(text.contains("1k | 1u"));
        QVERIFY(text.contains("    .ac dec 10 1 1meg"));
        QVERIFY(text.contains("  ✓ Bash   ls -la"));
        QVERIFY(text.contains("      │ amp.sch"));
        QVERIFY(text.contains("Failed: no such file"));
        QVERIFY(text.contains("(A note from Qucs-S.)"));

        QString error;
        const QString mdFile = dir.filePath("exported.md");
        QVERIFY(panel.exportConversation(mdFile, ClaudeCodePanel::ExportFormat::Markdown, &error));
        QCOMPARE(read(mdFile), md);
        const QString txtFile = dir.filePath("exported.txt");
        QVERIFY(panel.exportConversation(txtFile, ClaudeCodePanel::ExportFormat::Text, &error));
        QCOMPARE(read(txtFile), text);
        const QString pdfFile = dir.filePath("exported.pdf");
        QVERIFY2(panel.exportConversation(pdfFile, ClaudeCodePanel::ExportFormat::Pdf, &error), qPrintable(error));
        QFile pdf(pdfFile);
        QVERIFY(pdf.open(QIODevice::ReadOnly));
        const QByteArray bytes = pdf.readAll();
        QVERIFY(bytes.startsWith("%PDF-"));
        QVERIFY(bytes.size() > 4000);
        QCOMPARE(bytes.count("/Type /Page\n") + bytes.count("/Type /Page "), qsizetype(1));
        QVERIFY(!panel.exportConversation(dir.filePath("no/such/folder/x.md"), ClaudeCodePanel::ExportFormat::Markdown, &error));
        QVERIFY(!error.isEmpty());
        // The dock draws what it drew: its tools folded, its links there.
        panel.renderNow();
        QCOMPARE(panel.transcriptText(), before);
        QVERIFY(!panel.isExpanded("group:t1"));

        // A long one: pages enough for it.
        for (int i = 0; i < 12; ++i)
            s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"text","text":"A paragraph that goes on for a while, so that there is enough of it to fill more than one page of paper when it is written out a good many times over, with $x^2$ in it.\n\nAnd another one after it, just as long, to take up the room that a page has on it."}]}})");
        QVERIFY(panel.exportConversation(pdfFile, ClaudeCodePanel::ExportFormat::Pdf, &error));
        QVERIFY(pdf.seek(0));
        const QByteArray longer = pdf.readAll();
        QVERIFY2(longer.count("/Type /Page\n") + longer.count("/Type /Page ") > 1, "one page only");
    }

    // Export Conversation > Include Tool Details, off: what the boxes that
    // fold hold is left out - each tool's input and what it gave - and a
    // row of tools is the one line that sums it up, as the dock shows it
    // folded; a tool alone keeps its line (and why it failed). The chat is
    // all there. The choice is kept, and every conversation's menu shows it.
    void anExportLeavesTheToolDetailsOutWhenAsked()
    {
        const auto restore = qScopeGuard([] { ClaudeCodePanel::setExportsToolDetails(true); });
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("exportbrief"));
        panel.resize(420, 700);
        Session* s = panel.session();
        s->setProgram(dir.filePath("no-claude-here"));
        panel.composer()->setPlainText("Check the filter");
        panel.sendComposer();
        s->setProgram("claude");
        // A row of three tools, one failing; a reply; a tool alone, failing; a reply.
        QString output;
        for (int i = 0; i < 300; ++i) output += QStringLiteral("line %1 of what the netlist said\\n").arg(i);
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"r1","name":"Bash","input":{"command":"ls -la"}}]}})");
        s->handleLine(QStringLiteral(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"r1","content":"%1","is_error":false}]}})").arg(output).toUtf8());
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"r2","name":"Read","input":{"file_path":"/w/filter.sch"}}]}})");
        s->handleLine(QStringLiteral(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"r2","content":"%1","is_error":false}]}})").arg(output).toUtf8());
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"r3","name":"Bash","input":{"command":"ngspice -b filter.cir"}}]}})");
        s->handleLine(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"r3","content":"no such file","is_error":true}]}})");
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"text","text":"The filter is a **second-order** low-pass."}]}})");
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"tool_use","id":"a1","name":"Bash","input":{"command":"cat filter.cir"}}]}})");
        s->handleLine(R"({"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"a1","content":"cannot open","is_error":true}]}})");
        s->handleLine(R"({"type":"assistant","message":{"content":[{"type":"text","text":"Its cut-off is 1 kHz."}]}})");
        panel.renderNow();
        const QString dock = panel.transcriptText();

        // The details, as before.
        const QString fullMd = panel.conversationMarkdown();
        QVERIFY(fullMd.contains("line 29 of what the netlist said"));   // (the dock keeps 30)
        QVERIFY(fullMd.contains("- ✓ **Bash** `ls -la`"));
        QString error;
        const QString fullPdf = dir.filePath("full.pdf");
        QVERIFY2(panel.exportConversation(fullPdf, ClaudeCodePanel::ExportFormat::Pdf, &error), qPrintable(error));

        // Off, from the menu.
        QMenu* exports = panel.findChild<QMenu*>("claudeExport");
        QAction* details = nullptr;
        for (QAction* a : exports->actions())
            if (a->objectName() == QLatin1String("claudeExportToolDetails")) details = a;
        QVERIFY(details != nullptr);
        QVERIFY(details->isCheckable());
        QVERIFY(details->isChecked());
        details->trigger();
        QVERIFY(!details->isChecked());
        QVERIFY(!ClaudeCodePanel::exportsToolDetails());

        const QString md = panel.conversationMarkdown();
        QVERIFY2(md.contains("\n- ✕ **Ran 2 commands, read filter.sch** · 1 failed\n"), qPrintable(md));
        QVERIFY(!md.contains("**Read**"));
        QVERIFY(!md.contains("line 0 of what"));
        QVERIFY(!md.contains("```"));
        QVERIFY(!md.contains("no such file"));
        QVERIFY(md.contains("- ✕ **Bash** `cat filter.cir`"));   // alone: its line
        QVERIFY(md.contains("Failed: cannot open"));
        QVERIFY(md.contains("### You\n\n> Check the filter"));
        QVERIFY(md.contains("The filter is a **second-order** low-pass."));
        QVERIFY(md.contains("Its cut-off is 1 kHz."));
        QVERIFY(md.indexOf("Ran 2 commands") < md.indexOf("second-order"));
        QVERIFY(md.indexOf("second-order") < md.indexOf("cat filter.cir"));
        QVERIFY(md.indexOf("cat filter.cir") < md.indexOf("1 kHz"));

        const QString text = panel.conversationText();
        QVERIFY2(text.contains("\n  ✕ Ran 2 commands, read filter.sch  ·  1 failed\n"), qPrintable(text));
        QVERIFY(!text.contains("│"));
        QVERIFY(!text.contains("line 0 of what"));
        QVERIFY(!text.contains("no such file"));
        QVERIFY(text.contains("  ✕ Bash   cat filter.cir\n      Failed: cannot open"));
        QVERIFY(text.contains("The filter is a second-order low-pass."));
        QVERIFY(text.contains("Its cut-off is 1 kHz."));

        // The files are what these say; the PDF is the shorter by the
        // output left out (60 lines of it: a page and more).
        const QString mdFile = dir.filePath("brief.md");
        QVERIFY(panel.exportConversation(mdFile, ClaudeCodePanel::ExportFormat::Markdown, &error));
        QCOMPARE(read(mdFile), md);
        const QString txtFile = dir.filePath("brief.txt");
        QVERIFY(panel.exportConversation(txtFile, ClaudeCodePanel::ExportFormat::Text, &error));
        QCOMPARE(read(txtFile), text);
        const QString briefPdf = dir.filePath("brief.pdf");
        QVERIFY2(panel.exportConversation(briefPdf, ClaudeCodePanel::ExportFormat::Pdf, &error), qPrintable(error));
        const auto pages = [](const QString& path) {
            QFile f(path);
            const QByteArray bytes = f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
            return bytes.count("/Type /Page\n") + bytes.count("/Type /Page ");
        };
        QCOMPARE(pages(briefPdf), qsizetype(1));
        QVERIFY2(pages(fullPdf) > 1, qPrintable(QString::number(pages(fullPdf))));

        // The dock is as it was: its tools as the user left them.
        panel.renderNow();
        QCOMPARE(panel.transcriptText(), dock);
        panel.toggle("group:r1");
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains("ls -la"));

        // Kept, and shown in another conversation's menu.
        ClaudeCodePanel other;
        QMenu* otherExports = other.findChild<QMenu*>("claudeExport");
        QAction* otherDetails = nullptr;
        for (QAction* a : otherExports->actions())
            if (a->objectName() == QLatin1String("claudeExportToolDetails")) otherDetails = a;
        QVERIFY(otherDetails != nullptr);
        QVERIFY(!otherDetails->isChecked());
        details->trigger();   // on again, in the first
        QVERIFY(ClaudeCodePanel::exportsToolDetails());
        emit qobject_cast<QMenu*>(otherExports->parent())->aboutToShow();
        QVERIFY(otherDetails->isChecked());
        QVERIFY(panel.conversationMarkdown().contains("line 29 of what the netlist said"));
    }

    // TeX math: found in Markdown (not in code, not money), typeset (a
    // fraction in display style is taller than in text), and set in the
    // conversation as images with the TeX in their tool tip.
    void mathIsTypeset()
    {
        using qucs_s::math::findMath;
        auto spans = findMath("The cutoff is $f_c = \\frac{1}{2\\pi RC}$, and\n$$H(s) = \\frac{1}{1+sRC}$$\nwhere.");
        QCOMPARE(spans.size(), 2);
        QCOMPARE(spans.at(0).tex, QStringLiteral("f_c = \\frac{1}{2\\pi RC}"));
        QVERIFY(!spans.at(0).display);
        QVERIFY(spans.at(1).display);
        QCOMPARE(findMath("It costs $5 and $10 a piece.").size(), 0);
        QCOMPARE(findMath("A dollar: \\$x$ is not math").size(), 0);
        QCOMPARE(findMath("Code `$x$` and\n```\n$$y$$\n```\nbut $z$").size(), 1);
        QCOMPARE(findMath("Inline \\(a^2\\) and display \\[b^2\\]").size(), 2);
        QCOMPARE(findMath("$ x $").size(), 0);

        QFont font = QApplication::font();
        const auto text = qucs_s::math::typeset("\\frac{a}{b}", font, Qt::black, false, 1.0);
        const auto display = qucs_s::math::typeset("\\frac{a}{b}", font, Qt::black, true, 1.0);
        QVERIFY(text.ok && display.ok);
        QVERIFY(!text.image.isNull());
        QVERIFY(display.ascent + display.descent > text.ascent + text.descent);
        QVERIFY(qucs_s::math::typeset("\\sum_{n=0}^{\\infty} x^n \\begin{pmatrix} 1 & 2 \\\\ 3 & 4 \\end{pmatrix}", font, Qt::black, true).ok);
        QVERIFY(!qucs_s::math::typeset("\\nosuchcommand x", font, Qt::black, false).ok);   // shown as written
        QVERIFY(!qucs_s::math::typeset("\\frac{a}{", font, Qt::black, false).image.isNull());
        // On the baseline: room below the math down to its font's descent,
        // a larger font for math reaching deeper.
        qreal height = 0.0;
        QFont place = font;
        const QImage placed = qucs_s::math::onBaseline(display, &place, &height);
        QVERIFY(height >= display.ascent + display.descent);
        QVERIFY(!placed.isNull());
        QVERIFY(QFontMetricsF(place).descent() >= display.descent);

        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("mathwork"));
        panel.resize(420, 700);
        panel.session()->setProgram("claude");
        panel.session()->handleLine(QJsonDocument(QJsonObject{
            {"type", "assistant"},
            {"message", QJsonObject{{"content", QJsonArray{QJsonObject{
                {"type", "text"},
                {"text", "The cutoff is $f_c = \\frac{1}{2\\pi RC}$.\n\n$$Z = \\sqrt{\\frac{L}{C}}$$\n\n- in a list: $\\omega_0$\n\n`$not$ math`\n\n"
                         "```math\nY = 1/Z\n```\n"}}}}}}}).toJson(QJsonDocument::Compact));
        panel.renderNow();
        const QStringList typeset = mathIn(panel.transcript()->document());
        QCOMPARE(typeset, (QStringList{"f_c = \\frac{1}{2\\pi RC}", "Z = \\sqrt{\\frac{L}{C}}", "\\omega_0", "Y = 1/Z"}));
        QVERIFY(!panel.transcriptText().contains("```"));
        // (Its images drawn smoothly, its math on whole pixels: markdowndoc.h, mathtypeset.h.)
        QVERIFY(dynamic_cast<qucs_s::markdown::SmoothImages*>(
                    panel.transcript()->document()->documentLayout()->handlerForObject(QTextFormat::ImageObject)) != nullptr);
        const QString shown = panel.transcriptText();
        QVERIFY(!shown.contains("\\frac"));
        QVERIFY(shown.contains("The cutoff is"));
        QVERIFY(shown.contains("$not$ math"));
        // Display math on its own lines is centred.
        bool centredBlock = false;
        QTextDocument* doc = panel.transcript()->document();
        for (QTextBlock b = doc->begin(); b.isValid(); b = b.next())
            if (b.text().trimmed() == QString(QChar::ObjectReplacementCharacter) && b.blockFormat().alignment() & Qt::AlignHCenter)
                centredBlock = true;
        QVERIFY(centredBlock);
    }

    // The user's prompt's math typeset too, as a reply's ("$\Delta x$" stayed as typed): inline and display; not in
    // code, not money; the rest as typed - and the prompt kept as typed, its
    // TeX in the Markdown export and the tool tips.
    void aPromptsMathIsTypeset()
    {
        ClaudeCodePanel panel;
        const QString work = fresh("promptmath");
        panel.setDefaultDirectory(work);
        panel.resize(420, 700);
        const QString typed = "What is $\\Delta x$ here, with\n$$E = mc^2$$\nnot `$code$`, and it costs $5 or $10?";
        panel.restoreConversation({{"sessionId", "s-math"}, {"folder", work}, {"entries", QJsonArray{
            QJsonObject{{"kind", 0}, {"text", typed}, {"session", ""}, {"at", ""}},
            QJsonObject{{"kind", 1}, {"text", "A reply with $\\omega$."}}}}});
        panel.renderNow();
        QCOMPARE(mathIn(panel.transcript()->document()), (QStringList{"\\Delta x", "E = mc^2", "\\omega"}));
        const QString shown = panel.transcriptText();
        QVERIFY(!shown.contains("\\Delta"));
        QVERIFY(!shown.contains("mc^2"));
        QVERIFY(shown.contains("What is"));
        QVERIFY(shown.contains("`$code$`"));
        QVERIFY(shown.contains("costs $5 or $10?"));
        // (The display math on its line, centred in the bubble.)
        bool centred = false;
        QTextDocument* doc = panel.transcript()->document();
        for (QTextBlock b = doc->begin(); b.isValid(); b = b.next())
            if (b.text().trimmed() == QString(QChar::ObjectReplacementCharacter) && b.blockFormat().alignment() & Qt::AlignHCenter) centred = true;
        QVERIFY(centred);
        QVERIFY(panel.conversationMarkdown().contains("> What is $\\Delta x$ here, with"));
    }

    // Characters of the private use area - an icon font's glyphs - in a
    // reply or a prompt stay where they are, written or as a numeric
    // reference, and the math is typeset where it is: math stood in for by
    // those characters while the Markdown was read, and an icon was taken for
    // a formula's mark (the formula typeset in its place, the icon in the
    // formula's), in the conversation and in its text copied.
    void iconCharactersAreNotMath()
    {
        ClaudeCodePanel panel;
        const QString work = fresh("iconmath");
        panel.setDefaultDirectory(work);
        panel.resize(420, 700);
        const QString icon(QChar(0xE000)), other(QChar(0xE001));
        const QString typed = QStringLiteral("Icon %1 then $x^2$ and %2 here.").arg(icon, other);
        const QString reply = QStringLiteral("Icon %1 then $y^2$, %2 and &#xE002; and $z$.").arg(icon, other);
        panel.restoreConversation({{"sessionId", "s-icon"}, {"folder", work}, {"entries", QJsonArray{
            QJsonObject{{"kind", 0}, {"text", typed}, {"session", ""}, {"at", ""}},
            QJsonObject{{"kind", 1}, {"text", reply}}}}});
        panel.renderNow();
        QCOMPARE(mathIn(panel.transcript()->document()), (QStringList{"x^2", "y^2", "z"}));
        const QString shown = panel.transcriptText();
        QVERIFY2(shown.contains(QStringLiteral("Icon %1 then ").arg(icon)), qPrintable(shown));
        QVERIFY2(shown.contains(QStringLiteral(" and %1 here.").arg(other)), qPrintable(shown));
        QVERIFY2(shown.contains(QStringLiteral(", %1 and %2 and ").arg(other, QChar(0xE002))), qPrintable(shown));
        // (Each formula where it was: the icons not drawn as math.)
        const QString text = panel.conversationText();
        QVERIFY2(text.contains(QStringLiteral("Icon %1 then $y^2$, %2 and %3 and $z$.").arg(icon, other, QChar(0xE002))), qPrintable(text));
        // Live too: a reply as it comes.
        feedReply(panel, QStringLiteral("Glyph %1 before $w$.").arg(icon));
        QCOMPARE(mathIn(panel.transcript()->document()).value(3), QStringLiteral("w"));
        QVERIFY(panel.transcriptText().contains(QStringLiteral("Glyph %1 before ").arg(icon)));
        // A text with all of the area but one: the one formula typeset, the
        // other as it was written (no mark left for it), the rest as it was.
        QString all;
        for (char16_t c = 0xE000; c < 0xF900; ++c)
            if (c != 0xE123) all += QChar(c);
        feedReply(panel, all + QStringLiteral(" $v$ and $u$."));
        QCOMPARE(mathIn(panel.transcript()->document()), (QStringList{"x^2", "y^2", "z", "w", "v"}));
        const QString last = panel.transcriptText().remove(QChar(0x200B));
        QVERIFY(last.contains(all));
        QVERIFY2(last.contains(QStringLiteral(" and $u$.")), qPrintable(last.right(40)));
    }

    // A reply's block quote has its bar, as in the viewer (the update check
    // of 7451b1c): Qt's Markdown sets a quote in by its margin alone.
    void quotesHaveTheirBar()
    {
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("quotework"));
        panel.resize(420, 700);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        panel.session()->setProgram("claude");
        panel.session()->handleLine(QJsonDocument(QJsonObject{
            {"type", "assistant"},
            {"message", QJsonObject{{"content", QJsonArray{QJsonObject{
                {"type", "text"}, {"text", "As the manual says:\n\n> Quoted.\n\nAfter."}}}}}}}).toJson(QJsonDocument::Compact));
        panel.renderNow();
        const QList<QRectF> bars = qucs_s::markdown::QuoteBars::bars(panel.transcript());
        QCOMPARE(int(bars.size()), 1);
        const QImage shot = panel.transcript()->viewport()->grab().toImage();
        const QColor background = shot.pixelColor(QPoint(int(bars[0].center().x() + 8), int(bars[0].center().y())) * shot.devicePixelRatio());
        const QColor bar = shot.pixelColor((bars[0].center() * shot.devicePixelRatio()).toPoint());
        QVERIFY2(qAbs(qGray(bar.rgb()) - qGray(background.rgb())) > 20, qPrintable(QStringLiteral("%1 %2").arg(qGray(bar.rgb())).arg(qGray(background.rgb()))));
        // (The quote's text drawn beside it: the view's painting sent on.)
        bool text = false;
        const qreal r = shot.devicePixelRatio();
        for (int y = int(bars[0].top() * r); y < int(bars[0].bottom() * r) && !text; ++y)
            for (int x = int((bars[0].right() + 4) * r); x < shot.width() && !text; ++x)
                text = qAbs(qGray(shot.pixel(x, y)) - qGray(background.rgb())) > 100;
        QVERIFY(text);
    }

    // Dollars in code are code: an indented code block (after a blank line,
    // not in a list, whose items go on indented) and HTML <code> and <pre>,
    // as GitHub reads them ("$HOME/bin:$" was set
    // as a formula in a shell command).
    void codeIsNotMath()
    {
        using qucs_s::math::findMath;
        const auto texts = [](const QString& md) {
            QStringList t;
            for (const auto& s : findMath(md)) t << s.tex;
            return t;
        };
        QCOMPARE(texts("Run it:\n\n    export PATH=$HOME/bin:$PATH\n    cp $SRC/a.sch $DST/\n\nand <code>$A-$B</code>\n"), QStringList());
        QCOMPARE(texts("\tx = $a$ + $b$\n"), QStringList());                                 // a tab, at the start
        QCOMPARE(texts("<pre>\n$HOME/x$\n</pre> then $y$"), QStringList{"y"});
        QCOMPARE(texts("<CODE class=\"sh\">$A$</CODE> $z$"), QStringList{"z"});
        QCOMPARE(texts("<codex>$w$</codex>"), QStringList{"w"});                              // not <code>
        // Indented, not code: in a paragraph (no blank line before), in a list.
        QCOMPARE(texts("The gain\n    is $A_v$ here."), QStringList{"A_v"});
        QCOMPARE(texts("- first\n\n    with $x^2$ in it\n- 1. nested\n\n        $y$\n"), (QStringList{"x^2", "y"}));
        QCOMPARE(texts("1. step\n\n    $\\omega$\n\nAfter.\n\n    $code$\n"), QStringList{"\\omega"});   // the list ended
        // After a code block, math again.
        QCOMPARE(texts("\n    $a$\n\nThen $b$."), QStringList{"b"});
        QCOMPARE(texts("```\n    $a$\n```\n$c$"), QStringList{"c"});
    }

    // A reply's HTML is read whole.
    // A table right under a line of text - "**Label:**" then its header row,
    // no blank line between - is a table, as GitHub has it:
    // Qt's reader (md4c) starts one only where its header row
    // is a paragraph's only line, and showed the label, the rows and their
    // pipes as one paragraph. A blank line is put before such a header row
    // (tablesApart): in a quote its '>', in a list item none needed (the
    // table indented stays in it). Not in a fence, an HTML block or a
    // table's body; nor where the next row is not a delimiter row of as many
    // cells (GitHub's count: a pipe splits a cell unless escaped).
    void aTableRightAfterTextIsATable()
    {
        const QString t = QStringLiteral("| a | b |\n|---|---|\n| 1 | 2 |\n");
        const auto tables = [](const QString& md) {
            QTextDocument doc;
            qucs_s::markdown::setMarkdown(&doc, md);
            int n = 0;
            std::function<void(QTextFrame*)> walk = [&n, &walk](QTextFrame* f) {
                for (QTextFrame* c : f->childFrames()) {
                    if (qobject_cast<QTextTable*>(c)) ++n;
                    walk(c);
                }
            };
            walk(doc.rootFrame());
            return std::make_pair(n, doc.toPlainText());
        };
        struct Case {
            const char* name;
            QString md;
            int tables;
        };
        const Case cases[] = {
            {"A: a blank line between", QStringLiteral("**Head:**\n\n") + t, 1},
            {"B: a bold line right above", QStringLiteral("**Head:**\n") + t, 1},
            {"C: two lines of text above", QStringLiteral("one\ntwo\n") + t, 1},
            {"D: a heading above", QStringLiteral("## Head\n") + t, 1},
            {"E: a list item above", QStringLiteral("- item\n") + t, 1},
            {"F: a list item, a blank line", QStringLiteral("- item\n\n") + t, 1},
            {"G: the table alone", t, 1},
            {"a quote's text above", QStringLiteral("> Said:\n> | a | b |\n> |---|---|\n> | 1 | 2 |\n"), 1},
            {"a list item's, the table in it", QStringLiteral("- item\n  | a | b |\n  |---|---|\n  | 1 | 2 |\n"), 1},
            {"two tables, labels above each", QStringLiteral("**One:**\n") + t + QStringLiteral("\n**Two:**\n") + t, 2},
            {"in a fence", QStringLiteral("```\ntext\n| a | b |\n|---|---|\n```\n"), 0},
            {"in a tilde fence in a list", QStringLiteral("- ~~~\n  text\n  | a | b |\n  |---|---|\n  ~~~\n"), 0},
            {"a delimiter of fewer cells", QStringLiteral("text\n| a | b |\n|---|\n"), 0},
            {"a code span's pipe a cell's end", QStringLiteral("text\n`a|b` | c\n|---|---|\n"), 0},
            {"an escaped pipe", QStringLiteral("text\na \\| b | c\n|---|---|\n"), 1},
            {"a setext heading", QStringLiteral("text | more\n---\n"), 0},
            {"in an HTML block", QStringLiteral("<div>\n| a | b |\n|---|---|\n</div>\n"), 0},
        };
        for (const Case& c : cases) {
            const auto [n, text] = tables(c.md);
            QVERIFY2(n == c.tables, qPrintable(QStringLiteral("%1: %2 tables, %3 wanted: %4").arg(c.name).arg(n).arg(c.tables).arg(text)));
        }
        // What is put in: a blank line - in a quote its marks -, nothing
        // else; a table's body left as it is (a delimiter-like row in it is a
        // row, GitHub's too).
        using qucs_s::markdown::tablesApart;
        QCOMPARE(tablesApart(QStringLiteral("**Head:**\n") + t), QStringLiteral("**Head:**\n\n") + t);
        QCOMPARE(tablesApart(QStringLiteral("> Said:\n> | a | b |\n> |---|---|\n")), QStringLiteral("> Said:\n>\n> | a | b |\n> |---|---|\n"));
        QCOMPARE(tablesApart(QStringLiteral("> > Said:\n> > | a | b |\n> > |---|---|\n")), QStringLiteral("> > Said:\n> >\n> > | a | b |\n> > |---|---|\n"));
        for (const QString same : {t, QStringLiteral("**Head:**\n\n") + t, QStringLiteral("| a | b |\n|---|---|\n| 1 | 2 |\n|---|---|\n| 3 | 4 |\n"),
                                   QStringLiteral("```\ntext\n| a | b |\n|---|---|\n```\n"), QStringLiteral("text\n| a | b |\n|---|\n"),
                                   QStringLiteral("no pipes here\nat all\n"), QStringLiteral("## Head\n") + t, QString()})
            QCOMPARE(tablesApart(same), same);
        // The label kept apart from the table: its paragraph, the table's
        // cells their own.
        const auto [n, text] = tables(QStringLiteral("**Archived:**\n| File | Why |\n|---|---|\n| a.md | done |\n"));
        QCOMPARE(n, 1);
        QVERIFY2(text.startsWith(QStringLiteral("Archived:\n")) && !text.contains(QLatin1Char('|')), qPrintable(text));
        // One pass: a long reply of many such tables in a time its length's
        // (a reply is drawn again every 40 ms as it streams) - four times as
        // many, under eight times as long. Each size's best of five, the two
        // timed in turn so that a slow stretch of a loaded machine slows both:
        // each size's best of three, one size after the other, was 4.62 then
        // 37.34 ms on CI's macOS (at d8b5942), 8.08 times, and 4.0 and 16.2
        // here. Judged in Release alone, as aLongReplyIsReadInLinearTime says.
        const auto tablesOf = [&t](int count) {
            QString many;
            for (int i = 0; i < count; ++i) many += QStringLiteral("**Label %1:**\n").arg(i) + t + QLatin1Char('\n');
            return many;
        };
        const QString fewer = tablesOf(2000), more = tablesOf(8000);
        QString fewerApart, moreApart;
        qint64 a = std::numeric_limits<qint64>::max(), b = a;
        for (int k = 0; k < 5; ++k) {
            qucs_test::ThreadClock clock;
            clock.start();
            fewerApart = tablesApart(fewer);
            a = std::min(a, clock.nsecsElapsed());
            clock.start();
            moreApart = tablesApart(more);
            b = std::min(b, clock.nsecsElapsed());
        }
        QCOMPARE(fewerApart.count(QStringLiteral(":**\n\n|")), 2000);
        QCOMPARE(moreApart.count(QStringLiteral(":**\n\n|")), 8000);
        qInfo("tables apart: 2,000 in %.2f ms, 8,000 in %.2f ms", a / 1e6, b / 1e6);
        if (kTimesJudged) QVERIFY2(b < 8 * a, qPrintable(QString("%1 ms, then %2 ms").arg(a / 1e6).arg(b / 1e6)));
    }

    // Qt's Markdown importer dropped all the text after a tag it saw opened
    // and never closed, or after a closing tag with nothing open, but the
    // inline code: a <br> in a table's cell blanked the table's other rows
    // and every bullet and paragraph after it; so did a placeholder such
    // as <name>.dat or QList<Span>, a lone <b>, a stray </b>. A void element
    // is closed; a tag of no element, an element not closed in its
    // paragraph, a closing tag that closes nothing, are text - outside code.
    // The cell shows two lines; an <hr> in a paragraph comes between its
    // parts; the reply's text copy loses nothing.
    void aRepliesHtmlIsReadWhole()
    {
        using qucs_s::markdown::htmlBalanced;
        QCOMPARE(htmlBalanced("a<br>b"), QString("a<br/>b"));
        QCOMPARE(htmlBalanced("a<BR>b <Hr> <wbr>"), QString("a<BR/>b <Hr/> <wbr/>"));
        QCOMPARE(htmlBalanced("<img src=\"x.png\" alt=\"x\">"), QString("<img src=\"x.png\" alt=\"x\"/>"));
        QCOMPARE(htmlBalanced("<hr class=a >x"), QString("<hr class=a />x"));
        // Text: no element; an element not closed (in its paragraph); a
        // closing tag with nothing open; one left open inside another.
        const QList<std::pair<QString, QString>> text{
            {"a<p>b", "a&lt;p>b"}, {"a<li>item", "a&lt;li>item"}, {"a<span>x", "a&lt;span>x"}, {"a<u>x", "a&lt;u>x"},
            {"a<b>unclosed bold", "a&lt;b>unclosed bold"}, {"vector<int> x", "vector&lt;int> x"}, {"a <T> b", "a &lt;T> b"},
            {"a<x>b", "a&lt;x>b"}, {"The dataset is <name>.dat.ngspice", "The dataset is &lt;name>.dat.ngspice"},
            {"QList<Span> x", "QList&lt;Span> x"}, {"a <T> b </T> c", "a &lt;T> b &lt;/T> c"}, {"a</b>b", "a&lt;/b>b"},
            {"a<b>x</i>y", "a&lt;b>x&lt;/i>y"}, {"a<b><i>x</b>", "a<b>&lt;i>x</b>"},
            {"a</br>b", "a&lt;/br>b"}, {"<brx> <break>", "&lt;brx> &lt;break>"}, {"a<name/>b", "a&lt;name/>b"},
            {"`<br>` then <br> and <sch>", "`<br>` then <br/> and &lt;sch>"}, {"- item <br>\n\n    <name>\n", "- item <br/>\n\n    &lt;name>\n"}};
        for (const auto& [in, out] : text) QCOMPARE(htmlBalanced(in), out);
        // An element closed in another block - a paragraph, a list's item, a
        // cell beside it, <details> over blank lines - is taken out with its
        // closing tag (Qt moved the text between them); a comment, whatever is
        // in it, is taken out (a tag in it lost the rest), one not closed in
        // its paragraph is text, as Qt shows it.
        const QList<std::pair<QString, QString>> outs{
            {"<b>x\n\ny</b>", "x\n\ny"}, {"- item one <b>opened\n- item two</b> closed", "- item one opened\n- item two closed"},
            {"| col <b>x | y</b> col |", "| col x | y col |"}, {"# A <b>title\nthen</b> text", "# A title\nthen text"},
            {"> quoted <i>a\n> b</i>", "> quoted a\n> b"},
            {"<details>\n<summary>S</summary>\n\nbody\n\n</details>", "\n<summary>S</summary>\n\nbody\n\n"},
            {"<!-- a comment with <b> inside -->\nNext", "\nNext"}, {"text <!-- note <name> here --> more", "text  more"},
            {"a<!--\nmulti <img src=x>\n\nline\n-->b", "a&lt;!--\nmulti <img src=x/>\n\nline\n-->b"}, {"a<!-- c -->b", "ab"},
            {"a<!-- c unclosed <b>x", "a&lt;!-- c unclosed &lt;b>x"}, {"a<!-- c unclosed", "a&lt;!-- c unclosed"},
            // (In <code> and <pre> the tags are HTML still, to Qt.)
            {"<code>a<br>b</code>", "<code>a<br/>b</code>"}, {"<pre>\n<hr> <x>\n</pre>", "<pre>\n<hr/> &lt;x>\n</pre>"}, {"`<!-- <b> -->` stays", "`<!-- <b> -->` stays"},
            {"\n# <b>x\ny</b>\n", "\n# x\ny\n"}, {"a <b>\n<div>x</b></div>", "a \n<div>x</div>"}};
        for (const auto& [in, out] : outs) QCOMPARE(htmlBalanced(in), out);
        // What Qt counts as a tag besides: a "/>" in an HTML block that ends
        // no tag (each is a tag closed to it), and a '<' or '>' in a tag's value
        // in quotes - written &gt; and &lt;. A closing tag written self-closed
        // is text. A comment's like - <?x?>, <![CDATA[x]]>, <!DOCTYPE x> - is
        // taken out (Qt draws none; a tag in one lost the rest). A <pre> is
        // one block to its closing tag, blank lines and '|' in it.
        const QList<std::pair<QString, QString>> counted{
            {"<div>a</div>/>", "<div>a</div>/&gt;"}, {"<div>\na/>b\n</div>", "<div>\na/&gt;b\n</div>"}, {"<hr>x/>", "<hr/>x/&gt;"},
            {"<hr>/>", "<hr/>/&gt;"}, {"<div/>/>", "<div/>/&gt;"}, {"<div>\n<name/>\n</div>", "<div>\n&lt;name/&gt;\n</div>"},
            {"<div>\n</br/>\n</div>", "<div>\n&lt;/br/&gt;\n</div>"}, {"a <img src=\"a>b\"> b", "a <img src=\"a&gt;b\"/> b"},
            {"a <a title=\"x/>y\">t</a> b", "a <a title=\"x/&gt;y\">t</a> b"}, {"a <a title=\"<b>\">t</a> b", "a <a title=\"&lt;b&gt;\">t</a> b"},
            {"a <b class='q>'>t</b>", "a <b class='q&gt;'>t</b>"}, {"a <?x?> b", "a  b"}, {"<![CDATA[\nx <b>\n]]>\nNext", "\nNext"},
            {"<!DOCTYPE html>\n<p>x</p>", "\n<p>x</p>"}, {"a <!DOCTYPE html> b", "a  b"}, {"a <!-- b\n\nc --> d", "a &lt;!-- b\n\nc --> d"},
            {"a <?x b\n\nc ?> d", "a &lt;?x b\n\nc ?> d"}, {"<!-- b\n\nc --> d", " d"},
            {"<pre>\na | b\n\n  c <x>\n</pre>", "<pre>\na | b\n\n  c &lt;x>\n</pre>"}, {"<pre>\n<!-- c <b>\n\n-->\n</pre>", "<pre>\n\n</pre>"},
            // (As md4c reads them: after a table's dashes each line is a row,
            // an HTML tag's too; in a paragraph, a line that starts an HTML
            // block - <?x?> too - ends it, indented however far.)
            {"| a | b |\n|---|---|\n<p>x | y</p>", "| a | b |\n|---|---|\nx | y"},
            {"x```\n    </details><span>```", "x```\n    &lt;/details>&lt;span>```"}, {"`\n<?x?><img src=\"a\">`", "`\n<img src=\"a\"/>`"},
            {"para\n    <div>a/>b</div>", "para\n    <div>a/&gt;b</div>"}, {"<?x\n\n<b>\n\n?>\nNext", "\nNext"},
            // (A table only from a paragraph's first line - after no
            // paragraph's, a list's new item, a quote begun - with its dashes in
            // the same quote: else its lines are a paragraph's, and an HTML
            // block's after. A tag over lines within its paragraph or block.)
            {"r\n|\n-|\n<hr></", "r\n|\n-|\n<hr/>&lt;/"}, {">|\n|-\n<summary></summary><t", ">|\n|-\n<summary></summary>&lt;t"},
            {"- x\n- | a | b |\n  |---|---|\n  <p>x | y</p>", "- x\n- | a | b |\n  |---|---|\n  x | y"},
            {"x\n> | a | b |\n> |---|---|\n> <p>x | y</p>", "x\n> | a | b |\n> |---|---|\n> x | y"}, {"<b\n\n>x</b>", "<b\n\n>x&lt;/b>"},
            // (A tag as md4c reads one: <b "x"> is text, </d/> a tag Qt counts
            // twice. In a table's row, code ends with the row.)
            {"a <b \"x\">y</b> c", "a <b \"x\">y&lt;/b> c"}, {"a </d/> b", "a &lt;/d/> b"},
            {"| a | b |\n|---|---|\n| `x | <d> |\n| y` | z |", "| a | b |\n|---|---|\n| `x | &lt;d> |\n| y` | z |"},
            {"| a <!-- b |\n|---|\n| c --> d |", "| a &lt;!-- b |\n|---|\n| c --> d |"}};
        for (const auto& [in, out] : counted) QCOMPARE(htmlBalanced(in), out);
        // (Code: a fence to one as long or longer with nothing after it;
        // indented code after a table, a heading, a fence, a rule, an empty
        // quote line.)
        for (const char* same : {"a/> b", "a <b title=\"x>y", "`<div>`/>", "````x\n```\n<b>\n````\n", "```\n```x <b>\n```\n",
                                 "```\n```x\n<b>\n```\n", "````x\n<b>\n`````\n", "| a |\n|---|\n    <b>x\n", "# H\n    <div>x\n",
                                 "```\nx\n```\n    <div>y\n", "***\n      <div>x\n", "> q\n>\n    <div>x\n",
                                 "r\n| a | b |\n|---|---|\n<p>x | y</p>", "a <b x=1 data-y='2'>z</b> c",
                                 "| key | does |\n|---|---|\n| the ` key | opens the console |\n| `<name>` | the file |",
                                 "- item\n\n  <div>x</div>\n- two `<b>`"})
            QCOMPARE(htmlBalanced(same), QString(same));
        // As written: closed elements (across a line, a cell, a list's items),
        // void ones closed already, autolinks, comments, code, escapes, '<' as
        // text.
        for (const char* same : {"a<br/>b", "a<br />b", "<b>bold</b> <sup>2</sup> <kbd>F9</kbd>", "x < y and y > z", "a <3 b",
                                 "<details>x</details>", "<details>\n<summary>S</summary>\nbody\n</details>", "<b>x\ny</b>", "a<b/>b",
                                 "a<b><i>x</i></b>z", "a<B>x</b>y", "a<b class=\"x\">y</b>z", "<https://example.com> <me@x.org>",
                                 "`<br>` and ``a <name> b``", "```\n<br> <name>\n```\n",
                                 "~~~\n<img src=x> QList<Span>\n~~~", "Code:\n\n    <br> <T>\n", "&lt;br> is written so",
                                 })
            QCOMPARE(htmlBalanced(same), QString(same));
        // Each of the re-check's cases, then a paragraph: kept.
        for (const char* md : {"a<br>b", "a<BR>b", "a<hr>b", "a<wbr>b", "a<img src=\"x.png\">b", "a<p>b", "a<li>item", "a<span>x", "a<u>x",
                               "a<b>unclosed bold", "vector<int> x", "a <T> b", "a<x>b", "a</b>b", "1. The dataset is <name>.dat.ngspice beside the schematic.\n2. still here?",
                               "| A | B |\n|---|---|\n| QList<Span> | y |", "| A | B |\n|---|---|\n| one<br>two | `x` |\n| row2 | y |",
                               "<!-- a comment with <b> inside -->", "<!-- note <name> here -->", "text <!-- c <b> --> more",
                               "<!--\nmulti <img src=x>\nline\n-->", "a<!-- c unclosed <b>x", "<code>a<br>b</code>", "<pre>\n<hr> <x>\n</pre>",
                               "<div>a</div>/>", "<div>\na/>b\n</div>", "<hr>x/>", "<hr>/>", "<div/>/>", "<div>\n</br/>\n</div>",
                               "a <img src=\"a>b\"> b", "a <a title=\"x/>y\">t</a> b", "a <a title=\"<b>\">t</a> b", "<![CDATA[\nx <b>\n]]>"}) {
            QTextDocument doc;
            qucs_s::markdown::setMarkdown(&doc, QString::fromUtf8(md) + "\n\nNEXT paragraph **bold**\n");
            QVERIFY2(doc.toPlainText().contains("NEXT paragraph bold"), qPrintable(QString(md) + " -> " + doc.toPlainText()));
        }

        // Each found so by the random replies below, before it held: an HTML
        // block (a line that starts with a block tag) - where a backslash is
        // no escape and each '<' counts -, in a quote or a list's item, ended
        // by the quote's or the item's end; tags in <code> and <pre>; inline
        // code no further than its paragraph, a heading's line, or a run of
        // backticks as long; a backtick fence's line with no other backtick;
        // a comment past an HTML block's end; a backslash at a line's end.
        for (const char* md : {"<hr><sup>", "<hr></details>", "`<T>\n\n`", "`</span>```", "<pre><code></pre>", "<pre></pre><details>",
                               "<!--<pre>", "<code><name></code>", "```<details>`", "```x```<p>", "<hr>\\<hr>", "> <hr>\\<details>",
                               "<p><pre>\\</pre>", "<p><code>`</code>`", "- <pre></pre>\\<br>", "> ```\n</details>```", "> <i>\n`</i>`",
                               "- ```\n</span>", "1. ```\n</b>", "- ~~~\n\n</x>", "`\n<p>`", "`\n<pre>`", "`\n<!--`\\<hr>", "<hr><x",
                               "<hr><!--\n\n<!---->", "\\\n<hr>\\</x>", "# `\n<name>`", "# ```<p>\n*```", "x```\n```</span>```",
                               "<pre></pre>\n    <b>\n</b>", "*\n    ```\n<br>", "<img src=\"a\">\n~~~<name>", "`\n<?x\n` a/>b",
                               ">     <i>\n</div></i>", "# \n<br>\n</div><details>\\</details>", "r\n|\n-|\n<hr></", "c\n|\n-|\n\t<e>",
                               "**\n|\n|-\n\t<d>", ">|\n|-\n<summary></summary><t", "<b\n\n>x</b>", "| a | b |\n|---|---|\n| `x | <d> |\n| y` | z |",
                               "| a |\n|---|\n`<d> \n`", "|\n-|\n`<d>\n`", "| `a\n|---|\n| b` <d> |", "<details/p></details>", ".<p \"\"></p>",
                               ">d\n|\n-|\n|\n<hr><p", "<!---->\n|\n-|\n1. <p>/></p>", "|\n-|\nt\n><hr>/>", "</d/>", "| a |\n|---|\n***\n<hr>/>",
                               "| a |\n|---|\n| <b\nx=1>y</b> |"}) {
            QTextDocument doc;
            qucs_s::markdown::setMarkdown(&doc, QString::fromUtf8(md) + "\n\nEND OF IT\n");
            QVERIFY2(doc.toPlainText().contains("END OF IT"), qPrintable(QString(md) + " -> " + htmlBalanced(QString::fromUtf8(md))));
        }
        // (A comment not closed in its HTML block is text, and nothing of what
        // follows it is taken out: once, through the next "-->", it took
        // paragraphs with it.)
        QCOMPARE(htmlBalanced("<hr><!--\n\n<!---->\n\nAfter."), QString("<hr/>&lt;!--\n\n\n\nAfter."));
        QCOMPARE(htmlBalanced("<hr><!--\n\nA paragraph.\n\n-->After."), QString("<hr/>&lt;!--\n\nA paragraph.\n\n-->After."));
        // (A fence ends the paragraph inline code is looked for in: what is in
        // the fence is code, left as it is.)
        QCOMPARE(htmlBalanced("`a\n~~~\n`<b>\n~~~\n"), QString("`a\n~~~\n`<b>\n~~~\n"));

        // Whatever a reply holds of these, a paragraph after it is read.
        {
            const char* const tokens[] = {"<b>", "</b>", "<i>", "</i>", "<br>", "<name>", "</x>", "<!--", "-->", "|", "\n", "\n\n",
                                          "- ", "# ", "> ", "`", "```", "\\", "x", " ", "<", ">", "<details>", "</details>", "<hr>",
                                          "*", "1. ", "<img src=\"a\">", "<p>", "<code>", "</code>", "<pre>", "</pre>", "<T>", "</br>",
                                          "<span>", "</span>", "$", "<sup>", "<br/>", "<b/>", "~~~", "    ", "/>", "<img src=\"a>b\">",
                                          "<?x?>", "<![CDATA[", "]]>", "<!DOCTYPE html>", "<div>\n", "\n</div>",
                                          // (The final check of 206201e: links, openers, tabs, underlines.)
                                          "](<", "[", "]: <v>\n", "<script", "~~~\n", "\t", "<!1", "-\n", "***\n"};
            std::mt19937 rng(20261005);
            int lost = 0;
            QString first;
            for (int round = 0; round < 3000; ++round) {
                QString md;
                const int count = 1 + int(rng() % 24);
                for (int k = 0; k < count; ++k) md += QString::fromUtf8(tokens[rng() % std::size(tokens)]);
                QTextDocument doc;
                qucs_s::markdown::setMarkdown(&doc, md + "\n\nEND OF IT\n");
                if (!doc.toPlainText().contains("END OF IT") || doc.toPlainText().contains(QChar(0xFDD2))) {
                    if (first.isEmpty()) first = md;
                    ++lost;
                }
            }
            QVERIFY2(lost == 0, qPrintable(QString::number(lost) + " lost; the first: " + first));
        }

        // Across a list's items and a table's cells: each keeps its own text.
        {
            QTextDocument doc;
            doc.setMarkdown(htmlBalanced("- item one <b>opened\n- item two</b> closed\n\n| col <b>x | y</b> col |\n|---|---|\n"),
                            QTextDocument::MarkdownDialectGitHub);
            const QStringList blocks = [&] {
                QStringList b;
                for (QTextBlock it = doc.begin(); it.isValid(); it = it.next()) b << it.text();
                return b;
            }();
            QVERIFY2(blocks.contains("item one opened") && blocks.contains("item two closed") && blocks.contains("col x")
                         && blocks.contains("y col"),
                     qPrintable(blocks.join(" | ")));
        }

        ClaudeCodePanel panel;
        const QString work = fresh("brwork");
        panel.setDefaultDirectory(work);
        panel.resize(520, 800);
        panel.session()->setProgram("claude");
        const QString reply =
            "The Properties dialog now applies values on all three parts.\n\n"
            "| Part | What I changed | Netlist after OK |\n|---|---|---|\n"
            "| Transistor Q1 | Six values in one OK:<br>Bf 250<br>Vaf 75 | pnp<br>Bf=250 Vaf=75 Re=1.5<br>AREA=2 |\n"
            "| Op-amp U7 | its library<BR>and part | XU7 OpAmps_ua741 |\n"
            "| Subcircuit SUB1 | Rs and Cs, a QList<Span> | XSUB1 Rs=2K<br/>Cs=100N |\n\n"
            "After the table:\n\n- **Q1** kept its 51 property rows\n- `rc_sub.sch` reloaded, its pins as before\n"
            "- the dataset is <name>.dat.ngspice in Scratch/<sch>/\n- a path: `~/Desktop/check.md`\n- an item<hr>ruled off\n\n"
            "A rule<hr>then text, a picture <img src=\"x.png\"> here, a <wbr>break.\n\n"
            "Last paragraph, with `<br>` as code and a lone <b> tag.\n";
        panel.session()->handleLine(QJsonDocument(QJsonObject{
            {"type", "assistant"},
            {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", reply}}}}}}}).toJson(QJsonDocument::Compact));
        panel.renderNow();
        const QString shown = panel.transcriptText();
        for (const char* kept : {"Transistor Q1", "Six values in one OK:", "Vaf=75", "Op-amp U7", "and part", "Subcircuit SUB1", "a QList<Span>",
                                 "Cs=100N", "After the table:", "kept its 51 property rows", "reloaded, its pins as before",
                                 "the dataset is <name>.dat.ngspice in Scratch/<sch>/", "a path:", "ruled off", "then text, a picture", "here, a",
                                 "Last paragraph, with", "<br> as code and a lone <b> tag."})
            QVERIFY2(shown.contains(QString::fromUtf8(kept)), qPrintable(QString(kept) + "\n---\n" + shown));
        // The cell: two lines in its block. The rule: its own block, empty,
        // between the paragraph's parts.
        bool twoLines = false, ruleBetween = false;
        QTextDocument* doc = panel.transcript()->document();
        for (QTextBlock b = doc->begin(); b.isValid(); b = b.next()) {
            if (b.text().startsWith("pnp") && b.text().contains(QChar::LineSeparator) && QTextCursor(b).currentTable() != nullptr) twoLines = true;
            if (b.blockFormat().hasProperty(QTextFormat::BlockTrailingHorizontalRulerWidth))
                ruleBetween = b.text().isEmpty() && b.previous().text() == "A rule" && b.next().text().startsWith("then text");
        }
        QVERIFY(twoLines);
        QVERIFY(ruleBetween);
        // Copied as text: every row on its line, nothing lost.
        QString error;
        const QString txt = QDir(work).filePath("br.txt");
        QVERIFY(panel.exportConversation(txt, ClaudeCodePanel::ExportFormat::Text, &error));
        QFile f(txt);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QString copied = QString::fromUtf8(f.readAll());
        QVERIFY2(copied.contains("Transistor Q1 | Six values in one OK: Bf 250 Vaf 75 | pnp Bf=250 Vaf=75 Re=1.5 AREA=2"), qPrintable(copied));
        QVERIFY2(copied.contains("Op-amp U7 | its library and part | XU7 OpAmps_ua741"), qPrintable(copied));
        for (const char* kept : {"• Q1 kept its 51 property rows", "• rc_sub.sch reloaded", "• the dataset is <name>.dat.ngspice in Scratch/<sch>/",
                                 "ruled off", "A rule\n\n----\n\nthen text, a picture", "Last paragraph, with <br> as code and a lone <b> tag."})
            QVERIFY2(copied.contains(QString::fromUtf8(kept)), qPrintable(QString(kept) + "\n---\n" + copied));
        QVERIFY(!copied.contains(QChar::LineSeparator));
    }

    // An HTML block is a block of its own (the re-check of ccc1dd9). Qt's
    // importer put it into the paragraph, heading or list item before it:
    // "para" then <div>x</div> read "parax", a <details>' summary joined the
    // paragraph before it, a README's centred badges joined its title. After
    // a quote, code or a table, and at the start, it was a block already, and
    // stays as it was; so does what holds no HTML block. No mark is left, and
    // Qt warns of nothing.
    void anHtmlBlockIsABlockOfItsOwn()
    {
        QTest::failOnWarning(QRegularExpression(QStringLiteral("^(?!Populating font family aliases)")));   // (but the fonts' first look)
        const auto blocks = [](QTextDocument& doc) {
            QStringList out;
            for (QTextBlock b = doc.begin(); b.isValid(); b = b.next())
                out << (b.textList() ? QString("- ") : b.blockFormat().headingLevel() ? QString(b.blockFormat().headingLevel(), '#') + ' ' : QString())
                           + b.text();
            return out.join(" | ");
        };
        const auto read = [&](const QString& md) {
            QTextDocument doc;
            qucs_s::markdown::setMarkdown(&doc, md);
            return blocks(doc);
        };
        const QList<std::pair<QString, QString>> apart{
            {"AFTER-A\n\n<details>\n<summary>Sum line</summary>\n\nbody\n\n</details>\n\nNEXT", "AFTER-A | Sum line | body | NEXT"},
            {"para\n\n<div>x</div>\n\nNEXT", "para | x | NEXT"}, {"para\n<div>x</div>", "para | x"}, {"para\n    <div>x</div>", "para | x"},
            {"para\n\n<div>x</div>\n\n<div>y</div>", "para | x | y"}, {"# H\n\n<h2>T</h2>\n\nNEXT", "# H | ## T | NEXT"},
            {"# H\n\n<img src=\"n.png\">\n\nNEXT", "# H | ￼ | NEXT"}, {"- item\n\n<div>x</div>\n\nNEXT", "- item | x | NEXT"},
            {"- item\n\n  <div>x</div>\n- two", "- item | x | - two"}, {"> q\n>\n> <div>x</div>\n\nNEXT", "q | x | NEXT"},
            {"- item\n\n  <img src=\"n.png\">\n\nNEXT", "- item | \uFFFC | NEXT"}, {"- item\n\n  <div>x</div>", "- item | x"},
            // (A line after one that ends a block's element - </div>, </p>,
            // </summary> -: a block of its own, as a browser draws it.)
            {"para\n<div>x</div>\nnext line", "para | x | next line"}, {"para\n\n<div>x</div>\n<div>y</div>", "para | x | y"},
            {"<details>\n<summary>S</summary>\nbody\n</details>\n\nEND", "S  | body  | END"}, {"<div>x</div>\n- two", "x | - two"},
            {"> <div>x</div>\n> > text", "x | > text"}, {"x\n\n<details>\n<summary>S</summary>\n</details>", "x  | S "},
            // (A <pre>'s first line too.)
            {"para\n\n<pre>\na\n\n  b\n</pre>\n\nNEXT", "para | a |  |   b | NEXT"}};
        for (const auto& [md, out] : apart) QCOMPARE(read(md), out);
        // As Qt had it: a list item's first (it stays in the item), indented
        // code (no mark shows in it), a table's row.
        for (const char* md : {"<div>x</div>\n\nNEXT", "> q\n\n<div>x</div>", "```\ncode\n```\n\n<div>x</div>", "| a |\n|---|\n| b |\n\n<div>x</div>",
                               "para\n\n<script>a</script>\n\nNEXT", "- item\n- <div>x</div>\n- three", "# H\n    <div>x</div>",
                               "```\nx\n```\n    <div>y</div>", "| a | b |\n|---|---|\n<div>x</div>", "```\ncode\n```\n\n<script>a</script>",
                               "<ul>\n<li>a</li>\n<li>b</li>\n</ul>", "x <div>y</div>\nz",
                               "A *list*:\n\n1. one\n2. two `<x>`\n\n> quote\n\n```\ncode\n```\n\n| a | b |\n|---|---|\n| c | d |\n\n# End"}) {
            QTextDocument raw;
            raw.setMarkdown(QString::fromUtf8(md), QTextDocument::MarkdownDialectGitHub);
            QCOMPARE(read(QString::fromUtf8(md)), blocks(raw));
        }
        // At the start: as Qt had it, centred still.
        {
            QTextDocument doc;
            qucs_s::markdown::setMarkdown(&doc, "<p align=\"center\">\n<img src=\"a.png\"/>\n</p>\n\nText");
            QVERIFY(doc.begin().text().startsWith(QChar::ObjectReplacementCharacter));
            QVERIFY(doc.begin().blockFormat().alignment() & Qt::AlignHCenter);
        }
        // No mark shows where md4c reads code the walk did not, nor where an
        // HTML block's last line ends in a tag: a list item's text five
        // spaces on, a line indented four after a heading, a fence, an empty
        // item, a table, a quote.
        for (const char* md : {"-       <hr>x", "# H\n    <div>x</div>", "```\nx\n```\n    <div>y</div>", "- \n    <div></div>",
                               "| a |\n|---|\n    <div>x</div>", "<div>\n>      <hr>", "-\n  <div\n>~~~</div\n>",
                               "1.\n   <div \"\"></div \"\"\"\"\n>\\", " <script><pre></pre>\n    <div></script>", ">\t> \n    <div>\n</div>",
                               "- # \n    <div>\n    <div></div>---\n</div>"}) {
            QTextDocument doc;
            qucs_s::markdown::setMarkdown(&doc, QString::fromUtf8(md));
            QVERIFY2(!doc.toPlainText().contains("<p>") && !doc.toPlainText().contains("</p>"), qPrintable(doc.toPlainText()));
        }
        // In a list's item, set in under its bullet as the item's paragraphs
        // are (the re-check of dbcf2df: it was at the margin); in a quote, in
        // the quote; what follows them, as it was.
        {
            const auto format = [](const QString& md, const QString& text) {
                QTextDocument doc;
                qucs_s::markdown::setMarkdown(&doc, md);
                for (QTextBlock b = doc.begin(); b.isValid(); b = b.next())
                    if (b.text() == text) return b.blockFormat();
                return QTextBlockFormat();
            };
            const QString item = "- item\n\n  <div>x</div>\n\n  para\n\nTop", quote = "> q\n>\n> <div>x</div>\n\nTop";
            QCOMPARE(format(item, "x").indent(), format(item, "para").indent());
            QCOMPARE(format(item, "x").indent(), 1);
            QCOMPARE(format(item, "Top").indent(), 0);
            QCOMPARE(format("- item\n\n  <pre>\n  a\n  b\n  </pre>\n\nTop", "b").indent(), 1);
            QCOMPARE(format(quote, "x").intProperty(QTextFormat::BlockQuoteLevel), 1);
            QCOMPARE(format(quote, "x").leftMargin(), format(quote, "q").leftMargin());
            QCOMPARE(format(quote, "Top").intProperty(QTextFormat::BlockQuoteLevel), 0);
            QCOMPARE(format("> - item\n>\n>   <div>x</div>", "x").indent(), 1);
            QCOMPARE(format("> - item\n>\n>   <div>x</div>", "x").intProperty(QTextFormat::BlockQuoteLevel), 1);
            // (The lines after it in the block too.)
            const QString after = "> q\n>\n> <div>quoted div</div>\n> after the div\n\n1. item\n\n   <div>numbered div</div>\n   more item text";
            QCOMPARE(format(after, "after the div").intProperty(QTextFormat::BlockQuoteLevel), 1);
            QCOMPARE(format(after, "more item text").indent(), 1);
            // (A line md4c reads as no tag is a quote's paragraph, in it.)
            QCOMPARE(format("> <b \"x\">", "<b \"x\">").intProperty(QTextFormat::BlockQuoteLevel), 1);
        }
        // A mark's character in the text (a noncharacter): taken out, nothing
        // else changed.
        for (const char16_t mark : {u'\xFDD2', u'\xFDD3', u'\xFDD4'}) {
            QTextDocument doc;
            qucs_s::markdown::setMarkdown(&doc, QString("para") + QChar(mark) + " x\n\nnext");
            QCOMPARE(blocks(doc), QString("para x | next"));
        }
        // A README's centred badges after its title: apart, still centred.
        {
            QTextDocument doc;
            qucs_s::markdown::setMarkdown(&doc, "# Title\n\n<p align=\"center\">\n<img src=\"a.png\"/>\n<img src=\"b.png\"/>\n</p>\n\nText");
            QCOMPARE(doc.begin().text(), QString("Title"));
            QVERIFY(doc.begin().next().text().startsWith(QChar::ObjectReplacementCharacter));
            QVERIFY(doc.begin().next().blockFormat().alignment() & Qt::AlignHCenter);
            QVERIFY(!doc.toPlainText().contains(QChar(0xFDD2)));
        }

        // In a reply: the summary a line of its own.
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("detailswork"));
        panel.resize(520, 800);
        panel.session()->setProgram("claude");
        const QString reply = "Checked it.\n\n<details>\n<summary>What was run</summary>\n\nThe AC sweep, 201 points.\n\n</details>\n\n"
                              "Done.\n";
        panel.session()->handleLine(QJsonDocument(QJsonObject{
            {"type", "assistant"},
            {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", reply}}}}}}}).toJson(QJsonDocument::Compact));
        panel.renderNow();
        QTextDocument* doc = panel.transcript()->document();
        bool alone = false;
        for (QTextBlock b = doc->begin(); b.isValid(); b = b.next())
            if (b.text() == "What was run") alone = b.previous().text() == "Checked it." && b.next().text() == "The AC sweep, 201 points.";
        QVERIFY2(alone, qPrintable(panel.transcriptText()));
        QVERIFY(!panel.transcriptText().contains(QChar(0xFDD2)));
    }

    // A reply is read in time linear in its length (the re-check of
    // ccc1dd9): each match of the walk checked the whole text again - 130,000
    // characters took 1.6 s -, and a long paragraph's inline code, a table's,
    // was looked for to its end from each backtick, each comment. Four times
    // the text now takes about four times as long, not sixteen. (Times on the
    // same machine, the best of five, the two lengths timed in turn so
    // that a slow stretch of a loaded machine slows both.) Under the
    // sanitizers the times are said, not judged: each access touches their
    // shadow too, and four times the text may outgrow a cache - CI's
    // sanitized Linux read the unclosed comments 8.05 and 7.9 times as long
    // (346 then 2783 ms), linear here to 400,000 characters, 4.0 a step;
    // sanitized here, each comment searched to the end again read them 9.9
    // times as long, Release 14.6: no bound tells them apart there. (The
    // Release builds - CI's macOS - judge.) A lone surrogate in the text is
    // no UTF-16, and read as U+FFFD.
    void aLongReplyIsReadInLinearTime()
    {
        using qucs_s::markdown::htmlBalanced;
        // (Each of two texts' best of five, in turn, by the thread's processor
        // time - thread_clock.h says why: ns.)
        const auto inTurn = [](const auto& read, const QString& small, const QString& large) {
            qint64 a = std::numeric_limits<qint64>::max(), b = a;
            for (int k = 0; k < 5; ++k)
                for (qint64* t : {&a, &b}) {
                    qucs_test::ThreadClock clock;
                    clock.start();
                    read(t == &a ? small : large);
                    *t = std::min(*t, clock.nsecsElapsed());
                }
            return std::pair{a, b};
        };
        const auto bothRead = [](const QString& md) {
            (void)htmlBalanced(md);
            (void)qucs_s::math::findMath(md);
        };
        const QString mixed = "Line with <name> and QList<Span> and <b>bold</b> `code <x>` text, $x^2$.\n\n"
                              "- item with `code` and **bold** <!-- a comment --> <br>\n- <kbd>F9</kbd> and a/b\n\n"
                              "> a quote <i>x</i>\n\n<div>\nblock <b>x</b>\n</div>\n\n";
        const QString lines = "a line of `code` and <b>x</b>, <!-- a comment --> and a <? in one long paragraph\n";
        const QString tags = "a <T> b QList<Span> <br> c ";   // (an edit at each)
        // (The re-check of 72afb34: each unclosed comment, <pre>, looked for
        // its closer to the text's end; PCRE a tag's '>' - none, or one at
        // the end -, a <code>'s, a link's <destination>'s.)
        const QString comments = "<!-- x\n", pres = "<pre>\n", quoted = "<b title=\"x ", alone = "<b title=\"x\n\n";
        const QList<std::pair<QString, QString>> units{{mixed, ""},    {lines, ""},    {tags, ""},          {comments, ""},
                                                       {pres, ""},     {quoted, ""},   {quoted, ">"},       {alone, ""},
                                                       {"<code x ", ""}, {"[l](<a ", ""}};
        for (const auto& [unit, tail] : units) {
            const QString small = unit.repeated(int(25000 / unit.size())) + tail, large = unit.repeated(4 * int(25000 / unit.size())) + tail;
            const auto [a, b] = inTurn(bothRead, small, large);
            qInfo("%lld, then %lld characters: %.2f ms, %.2f ms", qlonglong(small.size()), qlonglong(large.size()), a / 1e6, b / 1e6);
            if (kTimesJudged) QVERIFY2(b < 8 * a, qPrintable(QString("%1 ms, then %2 ms").arg(a / 1e6).arg(b / 1e6)));
        }
        // (findMath alone, on tags with one '>' at the end: a <code>'s, a
        // <pre>'s tag looked for no further than it.)
        {
            const auto [a, b] = inTurn([](const QString& md) { (void)qucs_s::math::findMath(md); }, quoted.repeated(2000) + ">", quoted.repeated(8000) + ">");
            qInfo("findMath, one '>' at the end: %.2f ms, then %.2f ms", a / 1e6, b / 1e6);
            if (kTimesJudged) QVERIFY2(b < 8 * a, qPrintable(QString("%1 ms, then %2 ms").arg(a / 1e6).arg(b / 1e6)));
        }
        // (An HTML block's tags, for its marks: looked over to a '>' - none.)
        {
            const auto marked = [](const QString& md) {
                QTextDocument doc;
                qucs_s::markdown::setMarkdown(&doc, md);
            };
            const auto [a, b] = inTurn(marked, "<div>\n" + quoted.repeated(2000), "<div>\n" + quoted.repeated(8000));
            qInfo("an HTML block: %.2f ms, then %.2f ms", a / 1e6, b / 1e6);
            if (kTimesJudged) QVERIFY2(b < 8 * a, qPrintable(QString("%1 ms, then %2 ms").arg(a / 1e6).arg(b / 1e6)));
        }
        const QString lone = QString("a <name> b ") + QChar(0xD800) + " c $x" + QChar(0xDC00) + "$\n\nEND";
        const QChar fffd(QChar::ReplacementCharacter);
        QCOMPARE(htmlBalanced(lone), QString("a &lt;name> b ") + fffd + " c $x" + fffd + "$\n\nEND");
        const QList<qucs_s::math::Span> spans = qucs_s::math::findMath(lone);
        QCOMPARE(spans.size(), 1);
        QCOMPARE(spans.first().tex, QString("x") + fffd);
    }

    // Code in a quote or a list's item is read as md4c reads it (the re-check
    // of 72afb34). A fence its quote or item ended: md4c looks at the next
    // line as at the fence's closing, and reads what follows the run of
    // backticks as a line - "```<n>" an HTML block, "`<p" one too. Indented
    // code: four columns past the quote's or the item's content, or an
    // item's first line five past its marker; an item begun empty ends at a
    // blank line. A '<' that is text within an element Qt reads as HTML with
    // it (<b>a < b</b> showed "a"); a link's <destination> is no tag.
    void codeInAQuoteOrAListIsReadAsMd4cReadsIt()
    {
        using qucs_s::markdown::htmlBalanced;
        // The re-check's four, then what the fuzzers found on the way: each
        // keeps the end.
        for (const char* md : {"1. ```\n```<n>", ">```\n```<r>", ">```\n`<p", "1.     e\n<b><br>\n#<b</b>", "1. > \n\n    <name>",
                               "1.\n\n    e\n<br><details>\n>/</details>>", "- >```\n><b>", "1.\n>\n    e\n<br><details>\nv\n>/</details>>",
                               "1. 1. \n\n    <span>", "- 1. \n\n    </i>", "> - ```\n> ```<n>", ">> ```\n> <b>", ">```\n``\n<b>"}) {
            QTextDocument doc;
            qucs_s::markdown::setMarkdown(&doc, QString::fromUtf8(md) + "\n\nEND OF IT\n");
            QVERIFY2(doc.toPlainText().contains("END OF IT"), qPrintable(QString(md) + " -> " + htmlBalanced(QString::fromUtf8(md))));
        }
        const QList<std::pair<QString, QString>> read{
            // (After a fence its container ended: the rest of the line.)
            {"1. ```\n```<n>", "1. ```\n```&lt;n>"}, {">```\n`<p", ">```\n`&lt;p"}, {">```\n``\n<b>", ">```\n``\n&lt;b>"},
            {"> - ```\n> ```<n>", "> - ```\n> ```&lt;n>"}, {"- >```\n><b>", "- >```\n>&lt;b>"},
            // (#x is no heading: the paragraph goes on.)
            {"1.     e\n<b><br>\n#<b</b>", "1.     e\n<b><br/>\n#&lt;b</b>"}, {"a <b>\n#x</b>", "a <b>\n#x</b>"},
            // (Indented past an item's content less than four: a paragraph.)
            {"- a\n  - b\n\n      c <b>", "- a\n  - b\n\n      c &lt;b>"}, {"1.  a\n    - b\n\n        c <b>", "1.  a\n    - b\n\n        c &lt;b>"},
            {"1. 1. \n\n    <span>", "1. 1. \n\n    &lt;span>"},
            // (Text within an element; inline code, an autolink are not.)
            {"<b>a < b</b> c", "<b>a &lt; b</b> c"}, {"<b>a \\< b</b> c", "<b>a \\&lt; b</b> c"}, {"<b>x<3</b>", "<b>x&lt;3</b>"},
            // (A short run and nothing after it: a blank line - no code to
            // the next line's backticks.)
            {">```\n``\nx <b>``", ">```\n``\nx &lt;b>``"}};
        for (const auto& [in, out] : read) QCOMPARE(htmlBalanced(in), out);
        for (const char* same : {"> ```\n> ```\n```<n>", "- >```\n  ><b>", "-     x <name>", "1.     <b>", "- a\n\n      code <b>",
                                 ">     code <b>", "> a\n>\n>     code <b>", "- a\n\n  b\n\n      c <b>", "1.\n\n    e <b>",
                                 "<b>`x<y`</b>", "<b>a <https://a.b/c> <me@a.bc></b>", "x < y <b>z</b> <", "see [l](<a b>) x",
                                 "see [l]( <a b> \"t\") x", "[l]: <a b>\n\n[l]", "<b>[l](<a b>) x</b>", "#x <b>\ny</b>",
                                 "1. > - x\n\n       code <b>", "x\n\n<a\nhref=\"x\">\n`<b>` y</a>", "- ---\n    <b>", "* * *\n    <b>", "> ***\n>     <b>",
                                 ">```\n``~~~\nx <b>\n\ny"})
            QCOMPARE(htmlBalanced(same), QString(same));
        // Shown: code as code, text within an element, links as links.
        const auto shown = [](const QString& md) {
            QTextDocument doc;
            qucs_s::markdown::setMarkdown(&doc, md);
            return doc.toPlainText();
        };
        QCOMPARE(shown("-     x <name>"), QString("x <name>"));
        QCOMPARE(shown("> a\n>\n>     code <b>"), QString("a\ncode <b>"));
        QCOMPARE(shown("<b>a < b</b> c"), QString("a < b c"));
        QCOMPARE(shown("<b>a \\< b</b> c"), QString("a < b c"));
        QCOMPARE(shown("see [l](<a b>) x"), QString("see l x"));
        QCOMPARE(shown("[l]: <a b>\n\n[l]"), QString("l"));
        // An HTML block's marks lose nothing: an empty block in a table's cell
        // taken out with the next cell took both cells' text; an end mark in
        // a <script> left open hid what followed it.
        for (const char* md : {" <pre><script></script>\n</div>| a | b |\n|---|---|\n</pre><hr>",
                               "\n  <div><script>| a | b |\n|---|---|\n\n    <div>---\n</script></a></div>"}) {
            const QString in = QString::fromUtf8(md) + "\n\nEND OF IT\n";
            QTextDocument marked, plain;
            qucs_s::markdown::setMarkdown(&marked, in);
            plain.setMarkdown(htmlBalanced(in), QTextDocument::MarkdownDialectGitHub);
            static const QRegularExpression space(QStringLiteral("[\\s\\x{2028}\\x{2029}\\x{FFFC}]"));
            QCOMPARE(marked.toPlainText().remove(space), plain.toPlainText().remove(space));
        }
    }

    // Links, their definitions and the lines that start HTML blocks are read
    // as md4c reads them (the final check of 206201e). A <destination> is a
    // link's only in a link: its text's '[' before it, a ')' after it - else
    // it is a tag to md4c ([]: <v>, x](<b>). A definition's label is not
    // empty, and the definition starts its paragraph; none of it is HTML. A
    // line that starts with <script, <pre, <style, <textarea or <! is an HTML
    // block to its closing - one with none is text. A fence ends with its
    // list's item; a table's rows are blocks of their own; - under a
    // paragraph is its underline, 2. no item there; a paragraph goes on in
    // its quote's lines, and ends at a rule or a nested item.
    void linksAndBlockStartsAreReadAsMd4cReadsThem()
    {
        using qucs_s::markdown::htmlBalanced;
        // The final check's losses, shrunk, then the fuzzers' with its
        // fragments: each keeps the end.
        for (const char* md : {"[]: <v>", "[]:<d>\n</e>", "x](<b>", "</r>](<d>", "[](<n>\n<!----><hr>\n~~~", "</d>[](<d>", "[](<r>(",
                               "[[]()](<e>)", "[<e>]:)", "[\\]:<t>", "[]:\n[f]:<t>", "[<b>]:e\n</b><s>", "1.\n    [f]:<a>\n</a>",
                               "x\n<script", "<script</v>", "</b>\n\n<script", "-\n    - <script", "</a></s>\n<!<l<t", "-\n  ~~~\n<a>",
                               "<s>\n1.\t~~~\n\n~~~<l>", "<d>\n~~~\n>~~~\n\n~~~\n<e>", "|\n-|\na|<b>\n</b>", "]\n><br>\n|\n-|\n~~~</a>",
                               "_\n    -|\n~~~<r>", "|\n|-\n-\n    <e>", "<!--\n-\n\t<code>\n</code>", "1. <v>\n</v>\n\n    <hr><p",
                               "y\n1. \n    <e>", "- -\n<img>\n<t", ">-\n<img>\n</", "`\n***\n<b>`", "- `\n    - <s>`", ">e<script\n></script>",
                               "<t\n\t>", "t\n\t- --\n[f]:<d>", "  1. r<b>\n\t```</t></b><t>", "<script/><pre></pre>\n<t",
                               "  1. <\n\t<!----><hr>\n~~~<b"}) {
            QTextDocument doc;
            qucs_s::markdown::setMarkdown(&doc, QString::fromUtf8(md) + "\n\nEND OF IT\n");
            QVERIFY2(doc.toPlainText().contains("END OF IT"), qPrintable(QString(md) + " -> " + htmlBalanced(QString::fromUtf8(md))));
        }
        const QList<std::pair<QString, QString>> read{
            // (No link: a tag.)
            {"[]: <v>", "[]: &lt;v>"}, {"x](<b>", "x](&lt;b>"}, {"[](<r>(", "[](&lt;r>("}, {"[[]()](<e>)", "[[]()](&lt;e>)"},
            {"[<e>]:)", "[&lt;e>]:)"}, {"[\\]:<t>", "[\\]:&lt;t>"}, {"x\n[l]: <a b>", "x\n[l]: &lt;a b>"}, {"[]:\n[f]:<t>", "[]:\n[f]:&lt;t>"},
            // (A definition: none of it HTML.)
            {"[<b>]:e\n</b><s>", "[<b>]:e\n&lt;/b>&lt;s>"},
            // (HTML blocks with nothing to close them; one closed by any closer.)
            {"x\n<script", "x\n&lt;script"}, {"<script</v>", "&lt;script&lt;/v>"}, {"-\n    - <script", "-\n    - &lt;script"},
            {"</a></s>\n<!<l<t", "&lt;/a>&lt;/s>\n&lt;!<l<t"}, {"<pre>\nx</script>\n<b>", "&lt;pre>\nx&lt;/script>\n&lt;b>"},
            // (A fence ends with its item; its closing in its own containers.)
            {"-\n  ~~~\n<a>", "-\n  ~~~\n&lt;a>"}, {"1.\t~~~\n\n~~~<l>", "1.\t~~~\n\n~~~&lt;l>"},
            {"<d>\n~~~\n>~~~\n\n~~~\n<e>", "&lt;d>\n~~~\n>~~~\n\n~~~\n&lt;e>"},
            // (Tables: a row a block; an underline indented; an item ends one.)
            {"|\n-|\na|<b>\n</b>", "|\n-|\na|\n"}, {"_\n    -|\n~~~<r>", "_\n    -|\n~~~&lt;r>"}, {"|\n|-\n-\n    <e>", "|\n|-\n-\n    &lt;e>"},
            // (Under a paragraph: 2. and 1. alone are its text; 1. and a space
            // an item.)
            {"p\n2. <b>", "p\n2. &lt;b>"}, {"p\n1.\n    <e>", "p\n1.\n    &lt;e>"}, {"y\n1. \n    <e>", "y\n1. \n    &lt;e>"},
            {"- -\n<img>\n<t", "- -\n<img/>\n&lt;t"}, {">-\n<img>\n</", ">-\n<img/>\n&lt;/"},
            // (Where a paragraph ends: a rule, a nested item; not its quote's
            // next line. A tag over lines not across a quote's mark.)
            {"`\n***\n<b>`", "`\n***\n&lt;b>`"}, {"`\n- </span>`", "`\n- &lt;/span>`"}, {"- `\n    - <s>`", "- `\n    - &lt;s>`"},
            {" `\n    - `<r>`", " `\n    - `&lt;r>`"}, {">e<script\n></script>", ">e<script\n>&lt;/script>"}, {"<t\n\t>", "&lt;t\n\t>"},
            // (No link after an escaped ']'; a lazy line's quote goes on, so
            // no definition; a lone - after a quote's paragraph an item; a
            // line begun with <! an HTML block to its '>' - no escape, no
            // code in it - and one that breaks into a paragraph.)
            {"[a\\](<b>)", "[a\\](&lt;b>)"}, {">p\nq\n>[f]: <a b>", ">p\nq\n>[f]: &lt;a b>"}, {">p\n-\n    <b>", ">p\n-\n    &lt;b>"},
            {"[f]: <a>\n|-|", "[f]: &lt;a>\n|-|"}, {"<!1\n\\<b>\n>", "&lt;!1\n\\&lt;b>\n>"}, {"a `x\n<!1>\n<b>`", "a `x\n&lt;!1>\n&lt;b>`"},
            // (A lazy line, indented four: text, no item, no rule, no fence.)
            {"t\n\t- --\n[f]:<d>", "t\n\t- --\n[f]:&lt;d>"}, {"  1. r<b>\n\t```</t></b><t>", "  1. r<b>\n\t```&lt;/t></b>&lt;t>"},
            // (A quote in a list's item, indented past it; an item in the
            // deepest item a line is indented to; a lazy line's own indent; a
            // paragraph's container from its first line; 2. and a space under
            // a paragraph its text.)
            {"1. a\n\n    > q <b>", "1. a\n\n    > q &lt;b>"}, {"1. 1.\n    - <hr><m", "1. 1.\n    - <hr/>&lt;m"},
            {"><b>`</b>\n    - `", ">&lt;b>`</b>\n    - `"}, {"- s\n)```<r>\n    ```", "- s\n)```&lt;r>\n    ```"},
            {"p\n2. \n    <b>", "p\n2. \n    &lt;b>"}};
        for (const auto& [in, out] : read) QCOMPARE(htmlBalanced(in), out);
        // As written: links, definitions, a heading's underline before code,
        // code spans over a quote's lines, a fence in an item.
        for (const char* same : {"[docs](<my file.md>)", "[ref]: <a b.md>\n\n[ref]", "[x](<name>)", "[](<b>)", "[a](<b c> \"t\")",
                                 "[a](<b c>\n\"t\")", "[l]: <a b> \"t\"\n\n[l]", "[a]: x\n[l]: <a b>\n\n[l]", "# H\n[l]: <a b>\n\n[l]",
                                 "- [l]: <a b>\n\n[l]", "[a]: (x)\n\n[a]", "| a |\n|---|\n| [l](<a b>) |", "| [a | b ](<c>) |\n|---|---|",
                                 "p\n2.  a\n\n      <b>", "|\n|-\n- `a\nb <b>`", "1. a\n\n    >     <b>", "p\n    - a\n\n        <b>",
                                 "  1. a\n    <div>x</div>\n\n     <b>", "p\n-\n    <b>",
                                 "p\n- \n    <b>", "> `\n> <x>`", "- a\n\n    ~~~\n    <b>\n    ~~~", "<script/><pre></pre>\n<t"})
            QCOMPARE(htmlBalanced(same), QString(same));
        // Shown: the links as links; a definition not at all.
        const auto shown = [](const QString& md) {
            QTextDocument doc;
            qucs_s::markdown::setMarkdown(&doc, md);
            return doc.toPlainText();
        };
        QCOMPARE(shown("[docs](<my file.md>) and [ref]\n\n[ref]: <a b.md>"), QString("docs and ref"));
        QCOMPARE(shown("[]: <v> stays"), QString("[]: <v> stays"));
        QCOMPARE(shown("x\n<script"), QString("x <script"));
    }

    // Whatever Claude writes between dollars - TeX cut short, braces out of
    // balance, environments not closed, commands nested deep - is set as
    // far as it goes, and nothing breaks.
    void mathSurvivesAnything()
    {
        const char* const tokens[] = {
            "\\frac", "{", "}", "^", "_", "\\left(", "\\right)", "\\left.", "\\right|", "\\begin{pmatrix}",
            "\\end{pmatrix}", "\\begin{aligned}", "\\end{aligned}", "\\begin{cases}", "&", "\\\\", "\\sqrt",
            "[", "]", "x", "1", "\\alpha", "\\sum", "\\int", "\\text{", "\\over", "'", "\\not", "\\hat",
            "\\color{red}", "\\displaystyle", "\\big(", "\\middle|", "\\operatorname*{", "\\SI{", "\\mathbb{",
            "\\", "%", "~", "\\,", "\\tag{", "\\xrightarrow[", "\\underbrace", "\\overset", "\\binom",
            "\\begin{array}{", "\\hspace{", "\\limits", "\\nosuch", "=", "-", "+", "(", ")", "|", "\\{", "\\}",
            " ", "\\substack{", "\\phantom", "\\boxed", "\\mathrm{", "\\end{cases}", "\\right.", "\\;",
        };
        const QFont font = QApplication::font();
        std::mt19937 rng(20260925);
        for (int round = 0; round < 1500; ++round) {
            QString tex;
            const int n = 1 + int(rng() % 40);
            for (int k = 0; k < n; ++k) tex += QString::fromUtf8(tokens[rng() % std::size(tokens)]);
            const auto t = qucs_s::math::typeset(tex, font, Qt::black, round % 2 == 0, 2.0);
            QVERIFY2(!t.image.isNull(), qPrintable(tex));
            QVERIFY2(std::isfinite(t.width) && std::isfinite(t.ascent) && std::isfinite(t.descent), qPrintable(tex));
            qreal height = 0.0;
            QFont place = font;
            QVERIFY(!qucs_s::math::onBaseline(t, &place, &height).isNull());
        }
        // Deep: nested beyond reason, stopped, not overflowing the stack.
        QVERIFY(!qucs_s::math::typeset(QString("\\not").repeated(5000) + "=", font, Qt::black, false).ok);
        QVERIFY(!qucs_s::math::typeset(QString("{").repeated(5000), font, Qt::black, false).ok);
        QVERIFY(!qucs_s::math::typeset(QString("\\frac{").repeated(3000), font, Qt::black, true).ok);
        // And ordinary things are ordinary: 1.59 is a number, not 1. 59.
        const auto number = qucs_s::math::typeset("1.59", font, Qt::black, false);
        const auto spaced = qucs_s::math::typeset("1,59", font, Qt::black, false);
        QVERIFY(number.width < spaced.width);
    }

    // Conversations in tabs: New opens one beside the first, which keeps
    // its own; the tab says what it is about and how it stands; one that
    // waits for permission behind another marks its tab and is the one
    // the status bar leads to; closing a tab ends its conversation, and
    // the last one leaves a new one.
    void conversationsHaveTabsOfTheirOwn()
    {
        ClaudeCodeTabs tabs;
        const QString work = fresh("tabwork");
        tabs.setDefaultDirectory(work);
        tabs.resize(440, 700);
        tabs.show();
        QCOMPARE(tabs.count(), 1);
        ClaudeCodePanel* first = tabs.current();
        QCOMPARE(first->workingDirectory(), work);
        QCOMPARE(tabs.tabWidget()->tabText(0), QStringLiteral("New conversation"));
        // (Another folder is a new conversation: chosen first.)
        const QString elsewhere = fresh("tabwork2");
        first->setWorkingDirectory(elsewhere);
        first->session()->setProgram(dir.filePath("no-such-claude"));   // (it fails to start: the prompt stays)
        first->composer()->setPlainText("Explain the amplifier");
        first->sendComposer();
        QCOMPARE(tabs.tabWidget()->tabText(0), QStringLiteral("Explain the amplifier"));

        // New, in the header: a second tab, in front, in the same folder
        // as the first when it was chosen there.
        first->newButton()->click();
        QCOMPARE(tabs.count(), 2);
        ClaudeCodePanel* second = tabs.current();
        QVERIFY(second != first);
        QCOMPARE(second->workingDirectory(), elsewhere);
        QVERIFY(second->session() != first->session());
        first->renderNow();
        QVERIFY(first->transcriptText().contains("Explain the amplifier"));
        tabs.newTabButton()->click();
        QCOMPARE(tabs.count(), 3);
        tabs.closeConversation(tabs.current(), false);
        QCOMPARE(tabs.count(), 2);

        // A question behind the tab in front: the tab is marked, the one in
        // front stays; the status bar's choice is the one waiting.
        tabs.showConversation(first);
        second->session()->setProgram("claude");
        second->session()->handleLine(R"({"type":"control_request","request_id":"r1","request":{"subtype":"can_use_tool","tool_name":"Bash","input":{"command":"ls"}}})");
        QCOMPARE(tabs.current(), first);
        QCOMPARE(tabs.needingAttention(), second);
        QCOMPARE(tabs.mostUrgent(), second);
        QVERIFY(tabs.tabWidget()->tabToolTip(1).contains("needs you"));
        // In front, it asks at once.
        second->session()->reset();
        QCOMPARE(tabs.needingAttention(), nullptr);
        tabs.showConversation(second);
        second->session()->handleLine(R"({"type":"control_request","request_id":"r2","request":{"subtype":"can_use_tool","tool_name":"Bash","input":{"command":"ls"}}})");
        QVERIFY(second->permissionCard()->isVisibleTo(second));
        second->session()->reset();

        // A note about files goes to the conversation that changed them.
        connect(&tabs, &ClaudeCodeTabs::filesChanged, &tabs, [&tabs] { tabs.addNote("reloaded here"); });
        tabs.showConversation(second);
        emit first->filesChanged({work + "/a.sch"});
        first->renderNow();
        second->renderNow();
        QVERIFY(first->transcriptText().contains("reloaded here"));
        QVERIFY(!second->transcriptText().contains("reloaded here"));

        // Closed: the last one leaves a new one.
        QVERIFY(tabs.closeConversation(first, false));
        QCOMPARE(tabs.count(), 1);
        QVERIFY(tabs.closeConversation(tabs.current(), false));
        QCOMPARE(tabs.count(), 1);
        QCOMPARE(tabs.tabWidget()->tabText(0), QStringLiteral("New conversation"));
        QCOMPARE(tabs.current()->workingDirectory(), work);
    }

    // A tab renamed: Rename in its menu (a right click) or a double click
    // puts an editor over it; Enter keeps the name, Esc leaves it, a click
    // elsewhere keeps it, empty gives the first prompt back. The name is
    // the conversation's everywhere (its tab, an export) until New.
    void aConversationIsRenamedInItsTab()
    {
        ClaudeCodeTabs tabs;
        tabs.setDefaultDirectory(fresh("renamework"));
        tabs.resize(440, 700);
        tabs.show();
        tabs.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&tabs));
        QTabBar* bar = tabs.tabWidget()->tabBar();
        ClaudeCodePanel* first = tabs.current();
        first->session()->setProgram(dir.filePath("no-such-claude"));
        first->composer()->setPlainText("Explain the amplifier");
        first->sendComposer();
        QCOMPARE(tabs.tabWidget()->tabText(0), QStringLiteral("Explain the amplifier"));

        // The menu of a right click on the tab.
        QStringList items;
        QTimer::singleShot(50, &tabs, [&items] {
            auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
            if (menu == nullptr) return;
            for (QAction* a : menu->actions())
                if (!a->isSeparator()) items << a->text() + (a->isEnabled() ? QString() : QStringLiteral(" (off)"));
            menu->findChild<QAction*>(QStringLiteral("claudeRenameTab"))->trigger();
            menu->close();
        });
        const QPoint at = bar->tabRect(0).center();
        QContextMenuEvent right(QContextMenuEvent::Mouse, at, bar->mapToGlobal(at));
        QApplication::sendEvent(bar, &right);
        QCOMPARE(items, QStringList({"Rename…", "Reset Name (off)", "Close Conversation"}));
        QTRY_VERIFY(tabs.renameEditor() != nullptr);
        QLineEdit* editor = tabs.renameEditor();
        QVERIFY(editor->isVisible());
        QCOMPARE(editor->text(), QStringLiteral("Explain the amplifier"));
        QCOMPARE(editor->selectedText(), editor->text());
        QVERIFY(bar->tabRect(0).intersects(editor->geometry()));
        QVERIFY(bar->rect().contains(editor->geometry()));
        // (Offscreen, the menu leaves no window active; a desktop's stays.)
        tabs.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&tabs));
        QTRY_VERIFY(editor->hasFocus());

        // Enter keeps it; an & is an &, not a shortcut.
        QSignalSpy changes(&tabs, &ClaudeCodeTabs::stateChanged);
        QTest::keyClicks(editor, "  Amplifier   & bias  ");
        QTest::keyClick(editor, Qt::Key_Return);
        QCOMPARE(tabs.renameEditor(), nullptr);
        QCOMPARE(first->name(), QStringLiteral("Amplifier & bias"));
        QCOMPARE(first->title(), QStringLiteral("Amplifier & bias"));
        QCOMPARE(tabs.tabWidget()->tabText(0), QStringLiteral("Amplifier && bias"));
        QVERIFY(tabs.tabWidget()->tabToolTip(0).startsWith("Amplifier & bias"));
        QVERIFY(first->conversationMarkdown().startsWith("# Amplifier & bias"));
        QVERIFY(changes.count() > 0);
        QTRY_VERIFY(first->composer()->hasFocus());
        // Another prompt does not rename it.
        first->composer()->setPlainText("And the gain?");
        first->sendComposer();
        QCOMPARE(first->title(), QStringLiteral("Amplifier & bias"));

        // Esc leaves it as it was.
        tabs.renameConversation(first);
        QCOMPARE(tabs.renameEditor()->text(), QStringLiteral("Amplifier & bias"));
        QTest::keyClicks(tabs.renameEditor(), "Forgotten");
        QTest::keyClick(tabs.renameEditor(), Qt::Key_Escape);
        QCOMPARE(tabs.renameEditor(), nullptr);
        QCOMPARE(first->name(), QStringLiteral("Amplifier & bias"));

        // Reset Name, in the menu now: the first prompt names it again.
        {
            std::unique_ptr<QMenu> menu(tabs.tabMenu(0));
            QAction* reset = menu->findChild<QAction*>(QStringLiteral("claudeResetTabName"));
            QVERIFY(reset->isEnabled());
            reset->trigger();
        }
        QCOMPARE(first->name(), QString());
        QCOMPARE(tabs.tabWidget()->tabText(0), QStringLiteral("Explain the amplifier"));
        // Kept as it was shown, it still follows the first prompt; emptied,
        // too.
        tabs.renameConversation(first);
        QTest::keyClick(tabs.renameEditor(), Qt::Key_Return);
        QCOMPARE(first->name(), QString());
        first->setName("Named");
        tabs.renameConversation(first);
        tabs.renameEditor()->clear();
        QTest::keyClick(tabs.renameEditor(), Qt::Key_Return);
        QCOMPARE(first->name(), QString());
        QCOMPARE(first->title(), QStringLiteral("Explain the amplifier"));

        // A double click on a tab; a click elsewhere keeps what was written.
        ClaudeCodePanel* second = tabs.newConversation();
        QTest::mouseDClick(bar, Qt::LeftButton, Qt::NoModifier, bar->tabRect(1).center());
        QVERIFY(tabs.renameEditor() != nullptr);
        QVERIFY(bar->tabRect(1).intersects(tabs.renameEditor()->geometry()));
        tabs.renameEditor()->setText("Filter design");
        tabs.renameEditor()->setFocus();
        second->composer()->setFocus();
        QTRY_COMPARE(second->name(), QStringLiteral("Filter design"));
        QCOMPARE(tabs.renameEditor(), nullptr);
        // Another conversation brought forward keeps it too.
        tabs.renameConversation(second);
        tabs.renameEditor()->setText("Filter design, 2nd order");
        tabs.showConversation(first);
        QCOMPARE(second->name(), QStringLiteral("Filter design, 2nd order"));
        QCOMPARE(tabs.renameEditor(), nullptr);

        // A tab closed while it is renamed; the editor goes with it.
        tabs.renameConversation(second);
        QPointer<QLineEdit> gone = tabs.renameEditor();
        QVERIFY(tabs.closeConversation(second, false));
        QCOMPARE(tabs.renameEditor(), nullptr);
        QTRY_VERIFY(gone == nullptr);
        QCOMPARE(first->name(), QString());

        // New begins a conversation without its name.
        first->setName("Old");
        first->newConversation();
        QCOMPARE(first->name(), QString());
        QCOMPARE(first->title(), QStringLiteral("New conversation"));
    }

    // What the pen drew on the document a prompt names goes with the
    // prompt, read (setDrawingsProvider()) - once for each change: drawn,
    // the next prompt has it; unchanged, the one after has not; changed,
    // again; all taken away, said once. With the document chip off it is
    // not said, and is at the next prompt that names the document. A new
    // conversation is told afresh, and never that a drawing it was not told
    // of went. It asks for a reading knowing the revision it last told, so
    // that one unchanged is not read again.
    void whatThePenDrewGoesWithThePrompt()
    {
        skipWithoutShell();
        const QString work = fresh("drawn");
        const QString deck = work + "/talk.pptx";
        {
            QFile f(deck);
            QVERIFY(f.open(QIODevice::WriteOnly));
        }
        quint64 revision = 0;
        QString reading;
        QList<quint64> known;   // what each prompt asked knowing
        ClaudeCodeTabs tabs;
        tabs.setDefaultDirectory(work);
        tabs.setDocumentProvider([&deck] { return deck; });
        tabs.setDrawingsProvider([&deck, &revision, &reading, &known](const QString& file, quint64 told) {
            known << told;
            return file == deck ? std::make_pair(revision, reading) : std::make_pair(quint64(0), QString());
        });
        tabs.resize(440, 700);
        tabs.show();
        ClaudeCodePanel* panel = tabs.current();
        QFile::remove(dir.filePath("resumer-prompts"));
        panel->session()->setProgram(script("resumer", kResumer));
        int sent = 0;
        // \a text sent, and what reached Claude of it.
        const auto ask = [this, panel, &sent](const QString& text) {
            panel->composer()->setPlainText(text);
            panel->sendComposer();
            QElapsedTimer t;
            t.start();
            QStringList lines;
            do {
                QTest::qWait(20);
                lines = read(dir.filePath("resumer-prompts")).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
            } while ((lines.size() <= sent || panel->session()->isBusy()) && t.elapsed() < 10000);
            sent = int(lines.size());
            return lines.isEmpty() ? QString() : lines.last();
        };
        QString got = ask("one");
        QVERIFY2(got.contains("one") && got.contains("talk.pptx") && !got.contains("Drawn on it"), qPrintable(got));
        revision = 4;
        reading = "slide 1, stroke 1: a red pen ring around the paragraph \"Results\" (its box 10, 10 to 90, 40 points)";
        got = ask("two");
        QVERIFY2(got.contains("two") && got.contains("Drawn on it with the pen") && got.contains("ring around the paragraph"), qPrintable(got));
        got = ask("three");
        QVERIFY2(got.contains("three") && !got.contains("Drawn on it"), qPrintable(got));
        QCOMPARE(known.last(), quint64(4));
        revision = 5;
        reading += "\nslide 1, stroke 2: a blue pen dot";
        got = ask("four");
        QVERIFY2(got.contains("four") && got.contains("stroke 2: a blue pen dot"), qPrintable(got));
        revision = 6;
        reading.clear();
        got = ask("five");
        QVERIFY2(got.contains("five") && got.contains("taken away"), qPrintable(got));
        got = ask("six");
        QVERIFY2(got.contains("six") && !got.contains("taken away") && !got.contains("Drawn on it"), qPrintable(got));
        QCOMPARE(known.last(), quint64(0));
        // The document chip off: no document, no drawing; on again, both.
        revision = 7;
        reading = "slide 2, stroke 1: a green pen line";
        panel->attachButton()->setChecked(false);
        got = ask("seven");
        QVERIFY2(got.contains("seven") && !got.contains("talk.pptx") && !got.contains("Drawn on it"), qPrintable(got));
        panel->attachButton()->setChecked(true);
        got = ask("eight");
        QVERIFY2(got.contains("eight") && got.contains("a green pen line"), qPrintable(got));
        // A new conversation is told afresh; one told nothing is not told
        // that it went.
        panel->newConversation();
        got = ask("nine");
        QVERIFY2(got.contains("nine") && got.contains("a green pen line"), qPrintable(got));
        panel->newConversation();
        revision = 8;
        reading.clear();
        got = ask("ten");
        QVERIFY2(got.contains("ten") && !got.contains("taken away") && !got.contains("Drawn on it"), qPrintable(got));
        panel->session()->stop();
    }

    // Pinning, the user's choice: not pinned at first (the prompts name
    // the document in front, as always); the pin by the composer pins the
    // schematic in front, ⋯ > Pin to a Schematic any open one; pinned, the
    // prompts name it (the document chip or not) and the session's tools
    // are given it; one closed is said to be; Unpin, and New, unpin; the
    // tab says it; a Save As moves it.
    void aConversationIsPinnedToASchematic()
    {
        const QString work = fresh("pins");
        const QString a = work + "/amp.sch", b = work + "/filter.sch", t = work + "/notes.txt";
        for (const QString& f : {a, b, t}) {
            QFile file(f);
            QVERIFY(file.open(QIODevice::WriteOnly));
        }
        QString front = a;
        QStringList open{a, b};
        ClaudeCodeTabs tabs;
        tabs.setDefaultDirectory(work);
        tabs.setDocumentProvider([&front] { return front; });
        tabs.setSchematicsProvider([&open] { return open; });
        tabs.resize(440, 700);
        tabs.show();
        ClaudeCodePanel* panel = tabs.current();
        QToolButton* pin = panel->pinButton();
        QVERIFY(panel->pinnedDocument().isEmpty());
        QVERIFY(panel->session()->document().isEmpty());
        QVERIFY(pin->isEnabled());
        QVERIFY(!pin->isChecked());
        QVERIFY(pin->text().isEmpty());
        QVERIFY(panel->attachButton()->isVisibleTo(panel));
        QCOMPARE(panel->attachButton()->text(), QStringLiteral("amp.sch"));
        // A text document in front: nothing to pin.
        front = t;
        tabs.refreshDocument();
        QVERIFY(!pin->isEnabled());
        QCOMPARE(panel->pinnableDocument(), QString());

        // Pinned from the composer.
        front = a;
        tabs.refreshDocument();
        QSignalSpy pinned(panel, &ClaudeCodePanel::pinChanged);
        pin->click();
        QCOMPARE(pinned.count(), 1);
        QVERIFY(panel->isPinnedTo(a));
        QCOMPARE(panel->session()->document(), panel->pinnedDocument());
        QVERIFY(pin->isChecked());
        QCOMPARE(pin->text(), QStringLiteral("amp.sch"));
        QVERIFY(pin->property("pinned").toBool());
        QVERIFY(!panel->attachButton()->isVisibleTo(panel));
        QVERIFY(tabs.tabWidget()->tabToolTip(0).contains("Pinned to"));
        QVERIFY(tabs.tabWidget()->tabToolTip(0).contains("amp.sch"));
        // The document in front changes; the pin stays.
        front = b;
        tabs.refreshDocument();
        QVERIFY(panel->isPinnedTo(a));
        QCOMPARE(pin->text(), QStringLiteral("amp.sch"));

        // The menu: every open schematic, the pinned one checked; another
        // chosen.
        QMenu* menu = panel->pinMenu();
        emit menu->aboutToShow();
        QStringList items;
        QAction* other = nullptr;
        QAction* unpin = nullptr;
        for (QAction* x : menu->actions()) {
            if (x->isSeparator()) continue;
            items << x->text() + (x->isChecked() ? "*" : "") + (x->isEnabled() ? "" : " (off)");
            if (x->text() == "filter.sch") other = x;
            if (x->objectName() == "claudeUnpin") unpin = x;
        }
        QCOMPARE(items, QStringList({"amp.sch*", "filter.sch", "Unpin"}));
        other->trigger();
        QVERIFY(panel->isPinnedTo(b));
        QCOMPARE(panel->session()->document(), panel->pinnedDocument());

        // The prompts name it - with the document chip off too - and not
        // the document in front.
#ifndef Q_OS_WIN   // (the fake claude is a shell script)
        {
            QFile::remove(dir.filePath("prompts"));
            panel->session()->setProgram(script("writer", kWriter));
            front = a;
            panel->attachButton()->setChecked(false);
            panel->composer()->setPlainText("Check the gain");
            panel->sendComposer();
            QTRY_VERIFY_WITH_TIMEOUT(read(dir.filePath("prompts")).contains("Check the gain"), 10000);
            const QString sent = read(dir.filePath("prompts"));
            QVERIFY2(sent.contains("pinned to") && sent.contains("filter.sch"), qPrintable(sent));
            QVERIFY(!sent.contains("The document open in Qucs-S"));
            QVERIFY(!sent.contains("amp.sch"));
            panel->session()->stop();
            panel->attachButton()->setChecked(true);
        }
#endif

        // Closed: said so, and still pinned.
        open = {a};
        tabs.refreshDocument();
        QVERIFY(pin->toolTip().contains("not open"));
        emit menu->aboutToShow();
        QStringList later;
        for (QAction* x : menu->actions())
            if (!x->isSeparator()) later << x->text() + (x->isChecked() ? "*" : "");
        QCOMPARE(later, QStringList({"amp.sch", "filter.sch (not open)*", "Unpin"}));

        // Unpinned from the menu: as at first.
        for (QAction* x : menu->actions())
            if (x->objectName() == "claudeUnpin") unpin = x;
        QVERIFY(unpin != nullptr && unpin->isEnabled());
        unpin->trigger();
        QVERIFY(panel->pinnedDocument().isEmpty());
        QVERIFY(panel->session()->document().isEmpty());
        QVERIFY(panel->attachButton()->isVisibleTo(panel));
        QVERIFY(!pin->isChecked());
        QVERIFY(!tabs.tabWidget()->tabToolTip(0).contains("Pinned to"));
        emit menu->aboutToShow();
        for (QAction* x : menu->actions())
            if (x->objectName() == "claudeUnpin") QVERIFY(!x->isEnabled());

        // A Save As moves it; another conversation, pinned to nothing, is
        // not touched; New unpins.
        open = {a, b};
        panel->pinDocument(a);
        ClaudeCodePanel* second = tabs.newConversation();
        QVERIFY(second->pinnedDocument().isEmpty());   // (a new one: not pinned)
        const QString moved = work + "/amp2.sch";
        QVERIFY(QFile::copy(a, moved));
        tabs.documentRenamed(a, moved);
        QVERIFY(panel->isPinnedTo(moved));
        QVERIFY(second->pinnedDocument().isEmpty());
        panel->newConversation();
        QVERIFY(panel->pinnedDocument().isEmpty());
        QVERIFY(panel->session()->document().isEmpty());
    }

    // Any document, not a schematic alone: the pin by the composer pins a
    // text or a script in front; ⋯ > Pin to a File lists the open documents
    // that are not schematics (⋯ > Pin to a Schematic, the schematics, as
    // before); pinned, the prompts name it; one closed is said to be, in
    // its own menu; /pin pins the one in front; a Save As moves it.
    void aConversationIsPinnedToAnyFile()
    {
        const QString work = fresh("pinfiles");
        const QString a = work + "/amp.sch", t = work + "/notes.txt", py = work + "/fit.py";
        for (const QString& f : {a, t, py}) {
            QFile file(f);
            QVERIFY(file.open(QIODevice::WriteOnly));
        }
        QString front = t;
        QStringList schematics{a}, files{t, py};
        ClaudeCodeTabs tabs;
        tabs.setDefaultDirectory(work);
        tabs.setDocumentProvider([&front] { return front; });
        tabs.setSchematicsProvider([&schematics] { return schematics; });
        tabs.setFilesProvider([&files] { return files; });
        tabs.resize(440, 700);
        tabs.show();
        ClaudeCodePanel* panel = tabs.current();
        QToolButton* pin = panel->pinButton();

        // A text document in front: pinned from the composer.
        QVERIFY(pin->isEnabled());
        QCOMPARE(panel->pinnableDocument(), t);
        QVERIFY(pin->toolTip().contains("notes.txt"));
        pin->click();
        QVERIFY(panel->isPinnedTo(t));
        QCOMPARE(panel->session()->document(), panel->pinnedDocument());
        QCOMPARE(pin->text(), QStringLiteral("notes.txt"));
        QVERIFY(!pin->toolTip().contains("not open"));
        QVERIFY(tabs.tabWidget()->tabToolTip(0).contains("notes.txt"));

        // The menus: the files in Pin to a File, the one pinned checked;
        // the schematics alone in Pin to a Schematic.
        const auto items = [](QMenu* menu) {
            emit menu->aboutToShow();
            QStringList shown;
            for (QAction* x : menu->actions())
                if (!x->isSeparator()) shown << x->text() + (x->isChecked() ? "*" : "") + (x->isEnabled() ? "" : " (off)");
            return shown;
        };
        QMenu* fileMenu = panel->pinFileMenu();
        QVERIFY(fileMenu != nullptr);
        QCOMPARE(fileMenu->title(), QStringLiteral("Pin to a File"));
        QCOMPARE(items(fileMenu), QStringList({"notes.txt*", "fit.py", "Unpin"}));
        QCOMPARE(items(panel->pinMenu()), QStringList({"amp.sch", "Unpin"}));
        // Another chosen from it; the schematic menu still pins a schematic.
        for (QAction* x : fileMenu->actions())
            if (x->text() == "fit.py") x->trigger();
        QVERIFY(panel->isPinnedTo(py));
        QCOMPARE(panel->session()->document(), panel->pinnedDocument());
        for (QAction* x : panel->pinMenu()->actions())
            if (x->text() == "amp.sch") x->trigger();
        QVERIFY(panel->isPinnedTo(a));
        panel->pinDocument(py);

        // The prompts name it, whichever document is in front.
#ifndef Q_OS_WIN   // (the fake claude is a shell script)
        {
            QFile::remove(dir.filePath("prompts"));
            panel->session()->setProgram(script("writer", kWriter));
            front = a;
            panel->composer()->setPlainText("Fit the curve");
            panel->sendComposer();
            QTRY_VERIFY_WITH_TIMEOUT(read(dir.filePath("prompts")).contains("Fit the curve"), 10000);
            const QString sent = read(dir.filePath("prompts"));
            QVERIFY2(sent.contains("pinned to") && sent.contains("fit.py"), qPrintable(sent));
            QVERIFY(!sent.contains("amp.sch"));
            panel->session()->stop();
        }
#endif

        // Closed: said so, in its own menu (not the schematics').
        files = {t};
        tabs.refreshDocument();
        QVERIFY(pin->toolTip().contains("not open"));
        QCOMPARE(items(fileMenu), QStringList({"notes.txt", "fit.py (not open)*", "Unpin"}));
        QCOMPARE(items(panel->pinMenu()), QStringList({"amp.sch", "Unpin"}));
        files = {};
        panel->pinDocument(QString());
        QCOMPARE(items(fileMenu), QStringList({"No other saved file is open (off)", "Unpin (off)"}));
        files = {t, py};

        // /pin: the document in front, whatever it is; none, said.
        front = py;
        tabs.refreshDocument();
        QVERIFY(panel->runCommand("/pin"));
        QVERIFY(panel->isPinnedTo(py));
        panel->pinDocument(QString());
        front = work + "/unsaved";   // (open nowhere: no file of a document)
        tabs.refreshDocument();
        QVERIFY(!pin->isEnabled());
        QVERIFY(panel->runCommand("/pin"));
        QVERIFY(panel->pinnedDocument().isEmpty());

        // A Save As moves it.
        panel->pinDocument(t);
        const QString moved = work + "/notes2.txt";
        QVERIFY(QFile::copy(t, moved));
        tabs.documentRenamed(t, moved);
        QVERIFY(panel->isPinnedTo(moved));
        // A conversation opened later pins any document too.
        ClaudeCodePanel* second = tabs.newConversation();
        files = {moved, py};
        front = py;
        tabs.refreshDocument();
        QCOMPARE(second->pinnableDocument(), py);
        QCOMPARE(items(second->pinFileMenu()), QStringList({"notes2.txt", "fit.py", "Unpin (off)"}));
    }

    // Kept on disk: saved, read back, listed the latest first, forgotten;
    // which are open; only the latest kept, not those open; ids that would
    // leave the folder refused.
    void theHistoryKeepsConversations()
    {
        namespace history = qucs_s::claude::history;
        QDir(history::directory()).removeRecursively();
        QVERIFY(history::directory().startsWith(dir.path()));   // (not the user's)
        QVERIFY(history::saved().isEmpty());
        QVERIFY(history::save("a1", {{"title", "First"}, {"sessionId", "s-a"}, {"folder", "/w"}, {"entries", QJsonArray{1}}}));
        QTest::qWait(5);
        QVERIFY(history::save("b2", {{"title", "Second"}, {"sessionId", "s-b"}, {"folder", "/w"}}));
        QList<history::Summary> all = history::saved();
        QCOMPARE(all.size(), 2);
        QCOMPARE(all.at(0).id, QStringLiteral("b2"));   // the latest first
        QCOMPARE(all.at(1).title, QStringLiteral("First"));
        QCOMPARE(all.at(1).sessionId, QStringLiteral("s-a"));
        QCOMPARE(history::load("a1").value("entries").toArray().size(), 1);
        QVERIFY(!history::save("../evil", {}));
        QVERIFY(history::load("../evil").isEmpty());

        history::setOpen({"a1", "b2"}, "b2");
        QString current;
        QCOMPARE(history::open(&current), QStringList({"a1", "b2"}));
        QCOMPARE(current, QStringLiteral("b2"));
        // The latest two kept - and a1, open, whatever its age.
        QVERIFY(history::save("c3", {{"title", "Third"}}, 2));
        QVERIFY(history::save("d4", {{"title", "Fourth"}}, 2));
        QStringList ids;
        for (const history::Summary& s : history::saved()) ids << s.id;
        QVERIFY(ids.contains("a1") && ids.contains("d4") && ids.contains("c3"));
        QVERIFY(!ids.contains("b2") || ids.size() <= 4);
        history::remove("a1");
        QVERIFY(history::load("a1").isEmpty());
        QVERIFY(!history::open().contains("a1"));
        QDir(history::directory()).removeRecursively();
    }

    // A session to continue: the next start carries --resume; when Claude
    // Code no longer has it, the prompt goes to a new conversation and a
    // notice says so. The program's commands, less its terminal's, are
    // kept from its start.
    void aSessionIsResumedOrBegunAfresh()
    {
        skipWithoutShell();
        QFile::remove(dir.filePath("resumer-args"));
        QFile::remove(dir.filePath("resumer-prompts"));
        Session s;
        s.setProgram(script("resumer", kResumer));
        s.setWorkingDirectory(fresh("resumework1"));
        QSignalSpy notices(&s, &Session::notice);
        QSignalSpy turns(&s, &Session::turnFinished);
        QSignalSpy failures(&s, &Session::failed);
        s.resume("gone-1");
        QCOMPARE(s.sessionId(), QStringLiteral("gone-1"));
        QVERIFY(s.send("Hello again"));
        QVERIFY(turns.wait(10000));
        QVERIFY(turns.last().at(0).value<TurnResult>().ok);
        QCOMPARE(failures.count(), 0);
        bool told = false;
        for (const QList<QVariant>& n : notices) told = told || n.at(0).toString().contains("no longer has");
        QVERIFY(told);
        const QString args = read(dir.filePath("resumer-args"));
        QVERIFY(args.contains("--resume\ngone-1"));   // tried first...
        QCOMPARE(args.count("--resume"), 1);            // ...then without
        QCOMPARE(read(dir.filePath("resumer-prompts")).count("Hello again"), 1);
        QCOMPARE(s.sessionId(), QStringLiteral("fresh-1"));
        QCOMPARE(s.slashCommands(), QStringList({"compact", "context", "my-skill"}));   // (doctor: its terminal's)
        s.stop();
        // One it has: continued, no notice.
        notices.clear();
        s.resume("fresh-1");
        QVERIFY(s.send("And more"));
        QVERIFY(turns.wait(10000));
        QVERIFY(read(dir.filePath("resumer-args")).contains("--resume\nfresh-1"));
        s.stop();
    }

    // The command line of a prompt edited: the session continued up to a
    // message, as a new one - only when a session is continued. The last
    // message of the conversation, the program's own (not a subagent's).
    void aRewindIsOnTheCommandLine()
    {
        qucs_s::claude::Options o;
        o.resume = "s-1";
        o.resumeAt = "m1";
        o.fork = true;
        const QStringList args = qucs_s::claude::arguments(o);
        const qsizetype at = args.indexOf("--resume");
        QVERIFY(at >= 0);
        QCOMPARE(args.mid(at, 5), QStringList({"--resume", "s-1", "--resume-session-at", "m1", "--fork-session"}));
        o.resume.clear();
        QVERIFY(!qucs_s::claude::arguments(o).contains("--resume-session-at") && !qucs_s::claude::arguments(o).contains("--fork-session"));

        Session s;
        QCOMPARE(s.lastMessageId(), QString());
        s.handleLine(R"({"type":"assistant","uuid":"u1","message":{"content":[{"type":"text","text":"Hi."}]}})");
        QCOMPARE(s.lastMessageId(), QStringLiteral("u1"));
        s.handleLine(R"({"type":"assistant","uuid":"u2","parent_tool_use_id":"t9","message":{"content":[{"type":"text","text":"sub"}]}})");
        QCOMPARE(s.lastMessageId(), QStringLiteral("u1"));   // (a subagent's: its own transcript)
        s.handleLine(R"({"type":"user","uuid":"u3","message":{"content":[{"type":"tool_result","tool_use_id":"t1","content":"x"}]}})");
        QCOMPARE(s.lastMessageId(), QStringLiteral("u3"));
        s.resume("other");
        QCOMPARE(s.lastMessageId(), QString());   // (not known until said)
    }

    // A prompt edited and sent again (it could be stopped, not changed):
    // Edit beside it sets it and all after it aside and puts it in the
    // composer; Cancel (or Esc) puts all back. Sent, the conversation goes
    // back to where it stood before it - Claude Code started on the session
    // up to the message before it, as a new session - and goes on from the
    // edited prompt. The first prompt: a new conversation. A turn under way
    // is stopped for it. Where the program cannot go back, all is as it
    // was, and the edited prompt is in the box again.
    void aPromptIsEditedAndSentAgain()
    {
        skipWithoutShell();
        QFile::remove(dir.filePath("rewinder-starts"));
        QFile::remove(dir.filePath("rewinder-prompts"));
        const QString work = fresh("rewindwork");
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(work);
        panel.session()->setProgram(script("rewinder", kRewinder));
        QSignalSpy turns(panel.session(), &Session::turnFinished);
        const auto say = [&](const QString& text) {
            panel.composer()->setPlainText(text);
            panel.sendComposer();
            return turns.wait(10000);
        };
        // The prompts, by their place in the conversation.
        const auto prompts = [&panel] {
            QList<QPair<qsizetype, QJsonObject>> list;
            const QJsonArray entries = panel.conversationJson().value("entries").toArray();
            for (qsizetype i = 0; i < entries.size(); ++i)
                if (entries.at(i).toObject().value("kind").toInt() == 0) list << qMakePair(i, entries.at(i).toObject());
            return list;
        };
        const auto lastStart = [this] { return read(dir.filePath("rewinder-starts")).split('\n', Qt::SkipEmptyParts).last(); };
        QVERIFY(say("one"));
        QVERIFY(say("two"));
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains("Reply 2."));
        // Where each stood: the first before anything, the second after m1.
        auto list = prompts();
        QCOMPARE(list.size(), 2);
        QVERIFY(list.at(0).second.contains("at") && list.at(0).second.value("at").toString().isEmpty());
        QCOMPARE(list.at(1).second.value("session").toString(), QStringLiteral("s-1"));
        QCOMPARE(list.at(1).second.value("at").toString(), QStringLiteral("m1"));
        const qsizetype two = list.at(1).first;
        // An Edit beside each prompt, not in an export.
        const QString html = panel.transcript()->toHtml();
        QVERIFY2(html.contains("href=\"edit:0\"") && html.contains(QStringLiteral("href=\"edit:%1\"").arg(two)), qPrintable(html.left(2000)));
        QVERIFY(!panel.conversationMarkdown().contains("Edit"));

        // For a look: QUCS_TEST_GRAB=<dir> saves the dock, then editing.
        const QString grabDir = qEnvironmentVariable("QUCS_TEST_GRAB");
        if (!grabDir.isEmpty()) {
            panel.resize(420, 520);
            panel.show();
            panel.renderNow();
            QTest::qWait(50);
            panel.grab().save(grabDir + "/claude-edit-links.png");
        }
        // Edited, a draft in the composer: set aside, and back on Cancel.
        panel.composer()->setPlainText("a draft");
        QVERIFY(panel.editPrompt(two));
        QVERIFY(panel.isEditing() && panel.editBar()->isVisibleTo(&panel));
        if (!grabDir.isEmpty()) {
            QTest::qWait(50);
            panel.grab().save(grabDir + "/claude-editing.png");
        }
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("two"));
        panel.renderNow();
        QVERIFY(!panel.transcriptText().contains("Reply 2.") && panel.transcriptText().contains("Reply 1."));
        QCOMPARE(prompts().size(), 2);   // (kept as it is until sent)
        panel.cancelEdit();
        QVERIFY(!panel.isEditing() && !panel.editBar()->isVisibleTo(&panel));
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("a draft"));
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains("Reply 2."));
        QVERIFY(panel.editPrompt(two));
        QTest::keyClick(panel.composer(), Qt::Key_Escape);
        QVERIFY(!panel.isEditing());
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("a draft"));

        // Sent: the program again, on s-1 up to m1, as a new session.
        QVERIFY(panel.editPrompt(two));
        panel.composer()->setPlainText("TWO, edited");
        panel.sendComposer();
        QVERIFY(turns.wait(10000));
        QVERIFY2(lastStart().contains("--resume s-1 --resume-session-at m1 --fork-session"), qPrintable(lastStart()));
        QVERIFY(panel.session()->sessionId().startsWith("forked-"));
        QVERIFY(!panel.isEditing() && !panel.editBar()->isVisibleTo(&panel));
        panel.renderNow();
        QString text = panel.transcriptText();
        QVERIFY2(text.contains("Reply 1.") && text.contains("TWO, edited") && text.contains("Reply 3.") && !text.contains("Reply 2."),
                 qPrintable(text));
        list = prompts();
        QCOMPARE(list.size(), 2);
        QCOMPARE(list.at(1).second.value("text").toString(), QStringLiteral("TWO, edited"));
        QCOMPARE(list.at(1).second.value("at").toString(), QStringLiteral("m1"));   // (where it stands: where the one it replaced stood)
        // The next prompt stands after the forked session's last message.
        QVERIFY(say("three"));
        QCOMPARE(prompts().at(2).second.value("at").toString(), QStringLiteral("m3"));
        QVERIFY(prompts().at(2).second.value("session").toString().startsWith("forked-"));

        // The first prompt edited: a new conversation, nothing continued.
        QVERIFY(panel.editPrompt(0));
        panel.composer()->setPlainText("ONE again");
        panel.sendComposer();
        QVERIFY(turns.wait(10000));
        QVERIFY2(!lastStart().contains("--resume"), qPrintable(lastStart()));
        panel.renderNow();
        text = panel.transcriptText();
        QVERIFY2(text.contains("ONE again") && text.contains("Reply 5.") && !text.contains("Reply 1.") && !text.contains("three"),
                 qPrintable(text));
        QCOMPARE(prompts().size(), 1);

        // A turn under way: stopped for the edit; Cancel puts it back, stopped.
        panel.composer()->setPlainText("slow one");
        panel.sendComposer();
        QTRY_VERIFY_WITH_TIMEOUT(panel.session()->isBusy() && panel.transcriptText().contains("sleep 100"), 10000);
        const qsizetype slow = prompts().last().first;
        QVERIFY(panel.editPrompt(slow));
        QVERIFY(!panel.session()->isBusy());
        panel.cancelEdit();
        const QJsonArray kept = panel.conversationJson().value("entries").toArray();
        QCOMPARE(kept.last().toObject().value("kind").toInt(), 5);   // Summary
        QCOMPARE(kept.last().toObject().value("text").toString(), QStringLiteral("Stopped"));
        for (const QJsonValue& v : kept)
            if (v.toObject().value("kind").toInt() == 2) QVERIFY(v.toObject().value("tool").toInt() != 0);   // (none running)

        // Where the program cannot go back: all as it was, the prompt in the box.
        panel.restoreConversation({{"sessionId", "s-1"}, {"folder", work}, {"entries", QJsonArray{
            QJsonObject{{"kind", 0}, {"text", "first"}, {"session", ""}, {"at", ""}}, QJsonObject{{"kind", 1}, {"text", "Reply first."}},
            QJsonObject{{"kind", 0}, {"text", "second"}, {"session", "s-1"}, {"at", "bad-point"}},
            QJsonObject{{"kind", 1}, {"text", "Reply second."}}}}});
        QSignalSpy refused(panel.session(), &Session::rewindFailed);
        QVERIFY(panel.editPrompt(2));
        panel.composer()->setPlainText("second, edited");
        panel.sendComposer();
        QVERIFY(refused.wait(10000));
        panel.renderNow();
        text = panel.transcriptText();
        QVERIFY2(text.contains("Reply second.") && text.contains("could not go back to before that prompt")
                     && text.contains("No message found with message.uuid of: bad-point") && !text.contains("second, edited"),
                 qPrintable(text));
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("second, edited"));
        QCOMPARE(panel.session()->sessionId(), QStringLiteral("s-1"));
        QVERIFY(!panel.isEditing() && panel.canEdit(2));
        panel.session()->stop();
    }

    // Where the prompts of one of Claude Code's own sessions stood, from
    // its file: each the nearest message before it (not an attachment), a
    // command as typed, not a subagent's or a meta line; its last message.
    // Brought back, its prompts can be edited, and the next goes on from
    // the last.
    void aSessionsPromptsKnowWhereTheyStood()
    {
        namespace history = qucs_s::claude::history;
        const QString work = fresh("pointswork");
        QString folderName = work;
        for (QChar& c : folderName)
            if (!(c.isLetterOrNumber() && c.unicode() < 128)) c = '-';
        const QString projects = history::claudeDirectory() + "/projects/" + folderName;
        QVERIFY(projects.startsWith(dir.path()));   // (not the user's)
        QDir().mkpath(projects);
        const QString id = "9o1n75-0000-2222";
        QFile file(projects + "/" + id + ".jsonl");
        QVERIFY(file.open(QIODevice::WriteOnly));
        const auto line = [&](const char* uuid, const char* parent, const char* type, const QJsonValue& content, bool meta = false,
                              bool side = false) {
            QJsonObject o{{"type", type}, {"uuid", uuid}, {"parentUuid", parent ? QJsonValue(parent) : QJsonValue()}, {"cwd", work},
                          {"sessionId", id}, {"message", QJsonObject{{"role", type}, {"content", content}}}};
            if (meta) o.insert("isMeta", true);
            if (side) o.insert("isSidechain", true);
            file.write(QJsonDocument(o).toJson(QJsonDocument::Compact) + "\n");
        };
        const QJsonArray said{QJsonObject{{"type", "text"}, {"text", "Said."}}};
        line("u1", nullptr, "user", "Explain the filter");
        line("a1", "u1", "attachment", QJsonValue());
        line("u2", "a1", "assistant", said);
        line("a2", "u2", "attachment", QJsonValue());
        line("u3", "a2", "user", "Next question");
        line("u4", "u3", "user", "meta stuff", true);
        line("s1", "u3", "assistant", said, false, true);
        line("u5", "u4", "assistant", said);
        line("u6", "u5", "user", "<command-name>/compact</command-name>\n<command-args>keep the math</command-args>");
        line("u7", "u6", "assistant", said);
        file.close();
        const history::SessionPoints points = history::sessionPoints(file.fileName());
        QCOMPARE(points.prompts.size(), 3);
        QCOMPARE(points.prompts.at(0), qMakePair(QStringLiteral("Explain the filter"), QString()));
        QCOMPARE(points.prompts.at(1), qMakePair(QStringLiteral("Next question"), QStringLiteral("u2")));
        QCOMPARE(points.prompts.at(2), qMakePair(QStringLiteral("/compact keep the math"), QStringLiteral("u5")));
        QCOMPARE(points.last, QStringLiteral("u7"));

        ClaudeCodePanel panel;
        panel.setDefaultDirectory(work);
        QVERIFY(panel.importClaudeSession(file.fileName()));
        QCOMPARE(panel.session()->lastMessageId(), QStringLiteral("u7"));
        QStringList at;
        const QJsonArray entries = panel.conversationJson().value("entries").toArray();
        for (qsizetype i = 0; i < entries.size(); ++i)
            if (entries.at(i).toObject().value("kind").toInt() == 0) {
                at << entries.at(i).toObject().value("at").toString();
                QVERIFY(panel.canEdit(i));
            }
        QCOMPARE(at, QStringList({"", "u2", "u5"}));
        // Kept before prompts knew where they stood: placed from the file.
        panel.restoreConversation({{"sessionId", id}, {"folder", work}, {"entries", QJsonArray{
            QJsonObject{{"kind", 0}, {"text", "Explain the filter"}}, QJsonObject{{"kind", 1}, {"text", "Said."}},
            QJsonObject{{"kind", 0}, {"text", "Next question"}}}}});
        QVERIFY(panel.canEdit(0) && panel.canEdit(2));
        QCOMPARE(panel.conversationJson().value("entries").toArray().at(2).toObject().value("at").toString(), QStringLiteral("u2"));
        QCOMPARE(panel.session()->lastMessageId(), QStringLiteral("u7"));
        // One whose file is gone: its prompts not placed, no Edit.
        panel.restoreConversation({{"sessionId", "gone-9"}, {"folder", work}, {"entries", QJsonArray{
            QJsonObject{{"kind", 0}, {"text", "Old prompt"}}}}});
        QVERIFY(!panel.canEdit(0));
        QVERIFY(file.remove());
    }

    // A conversation kept and brought back: what was said, its name, its
    // folder, its pin, its session (continued from the next prompt); a
    // tool that had not finished is said not to have. The tabs keep them
    // as they change and which are open; a new set of tabs brings those
    // back (unless told not to); /quit closes one, which stays kept.
    void aConversationIsKeptAndBroughtBack()
    {
        namespace history = qucs_s::claude::history;
        QDir(history::directory()).removeRecursively();
        const QString work = fresh("keptwork");
        const QString schematic = work + "/amp.sch";
        QFile(schematic).open(QIODevice::WriteOnly);
        {
            ClaudeCodePanel panel;
            panel.setDefaultDirectory(work);
            panel.restoreConversation({{"name", "Amplifier"}, {"folder", work}, {"pinned", schematic}, {"sessionId", "s-kept"},
                                       {"entries", QJsonArray{QJsonObject{{"kind", 0}, {"text", "Check the gain"}},
                                                              QJsonObject{{"kind", 1}, {"text", "It is **20 dB**."}},
                                                              QJsonObject{{"kind", 2}, {"text", "Bash"}, {"extra", "ls"}, {"id", "t1"}, {"tool", 0}},
                                                              QJsonObject{{"kind", 9}, {"text", "junk"}}}}});
            QCOMPARE(panel.title(), QStringLiteral("Amplifier"));
            QVERIFY(panel.isPinnedTo(schematic));
            QCOMPARE(panel.session()->sessionId(), QStringLiteral("s-kept"));
            QCOMPARE(panel.workingDirectory(), work);
            const QString md = panel.conversationMarkdown();
            QVERIFY(md.contains("Check the gain"));
            QVERIFY(md.contains("It is **20 dB**."));
            QVERIFY(md.contains("- ✕ **Bash** `ls`"));
            QVERIFY(md.contains("It had not finished"));
            QVERIFY(!md.contains("junk"));
            // As kept: the same again.
            const QJsonObject kept = panel.conversationJson();
            QCOMPARE(kept.value("title").toString(), QStringLiteral("Amplifier"));
            QCOMPARE(kept.value("sessionId").toString(), QStringLiteral("s-kept"));
            QCOMPARE(kept.value("entries").toArray().size(), 3);
        }

        QString first;
        {
            ClaudeCodeTabs tabs;
            tabs.setDefaultDirectory(work);
            ClaudeCodePanel* panel = tabs.current();
            panel->session()->setProgram(dir.filePath("no-such-claude"));   // (the prompt stays; the turn fails)
            panel->composer()->setPlainText("Explain the filter");
            panel->sendComposer();
            panel->setName("Filter");
            tabs.saveConversations();
            first = panel->conversationId();
            QVERIFY(!first.isEmpty());
            QCOMPARE(history::open(), QStringList{first});
            QCOMPARE(history::saved().first().title, QStringLiteral("Filter"));
            // A second, in front; the empty third not kept.
            ClaudeCodePanel* second = tabs.newConversation();
            second->session()->setProgram(dir.filePath("no-such-claude"));
            second->composer()->setPlainText("Size the capacitor");
            second->sendComposer();
            tabs.newConversation();
            tabs.showConversation(second);
            QTRY_COMPARE(history::open().size(), 2);   // (a moment later)
        }   // (closed: kept)
        {
            ClaudeCodeTabs again;
            again.setDefaultDirectory(work);
            QVERIFY(again.restoreConversations());
            QCOMPARE(again.count(), 2);
            QCOMPARE(again.panels().at(0)->title(), QStringLiteral("Filter"));
            QCOMPARE(again.panels().at(0)->conversationId(), first);
            QCOMPARE(again.current(), again.panels().at(1));   // the one in front
            again.panels().at(0)->renderNow();
            QVERIFY(again.panels().at(0)->transcriptText().contains("Explain the filter"));
            // /quit: closed, and kept to resume.
            ClaudeCodePanel* quitting = again.panels().at(0);
            quitting->composer()->setPlainText("/quit");
            quitting->sendComposer();
            QTRY_COMPARE(again.count(), 1);
            QVERIFY(!history::load(first).isEmpty());
            QCOMPARE(history::open().size(), 1);
            // /resume with its id: back.
            ClaudeCodePanel* front = again.current();
            front->composer()->setPlainText("/resume " + first);
            front->sendComposer();
            QTRY_COMPARE(again.count(), 2);
            QCOMPARE(again.current()->conversationId(), first);
            QCOMPARE(again.current()->title(), QStringLiteral("Filter"));
        }
        // Not reopened when told not to.
        qucs_s::claude::history::setReopenAtStart(false);
        {
            ClaudeCodeTabs none;
            QVERIFY(!none.restoreConversations());
            QCOMPARE(none.count(), 1);
            QVERIFY(!none.current()->hasConversation());
        }
        qucs_s::claude::history::setReopenAtStart(true);
        QDir(history::directory()).removeRecursively();
    }

    // What each turn took is shown as chosen (⋯ > Show Usage), in every
    // conversation at once, in its exports and in /status; kept with the
    // conversation, its totals going on from there. A conversation kept
    // before, whose lines hold their costs as text, shows them as chosen
    // too.
    void usageIsShownAsChosen()
    {
        using qucs_s::claude::TokenUsage;
        {
            QucsSettingsFile settings;
            for (const char* key : {"ClaudeCode/showPromptTokens", "ClaudeCode/showConversationTokens",
                                    "ClaudeCode/showPromptCost", "ClaudeCode/showConversationCost"})
                settings.remove(QLatin1String(key));
        }
        QCOMPARE(ClaudeCodePanel::usageShown(), 0);   // none of it at first
        const QString work = fresh("usagework");
        const QJsonObject tokens{{"input", 2000}, {"output", 1500}, {"cacheRead", 40000}, {"cacheWrite", 3000}};
        const QJsonObject allTokens{{"input", 5000}, {"output", 4000}, {"cacheRead", 300000}, {"cacheWrite", 9000}};
        const QJsonObject conversation{
            {"folder", work},
            {"entries", QJsonArray{QJsonObject{{"kind", 0}, {"text", "Size R1"}},
                                   QJsonObject{{"kind", 1}, {"text", "R1 is 4.7k."}},
                                   // Kept before: its costs are text.
                                   QJsonObject{{"kind", 5}, {"text", "Done in 3.0 s  ·  $0.021  ·  $0.150 in all  ·  4 steps"}},
                                   QJsonObject{{"kind", 0}, {"text", "And R2?"}},
                                   QJsonObject{{"kind", 5}, {"text", "Done in 2.0 s"}, {"result", "changed amp.sch"},
                                               {"tokens", tokens}, {"allTokens", allTokens}, {"cost", 0.046}, {"allCost", 0.196}}}}};
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(work);
        panel.restoreConversation(conversation);
        ClaudeCodePanel other;
        other.setDefaultDirectory(work);
        other.restoreConversation(conversation);
        // Its totals go on from its last turn's.
        QCOMPARE(panel.session()->conversationTokens().total(), qint64(318000));
        QVERIFY(qAbs(panel.session()->conversationCost() - 0.196) < 1e-9);

        // At first the line says how the turn went, alone - the one kept
        // before too, its costs as text taken out.
        panel.renderNow();
        QString text = panel.transcriptText();
        QVERIFY2(text.contains("Done in 3.0 s  ·  4 steps"), qPrintable(text));
        QVERIFY(text.contains("Done in 2.0 s  ·  changed amp.sch"));
        QVERIFY(!text.contains("tokens"));
        QVERIFY(!text.contains("$"));
        QVERIFY(!panel.conversationMarkdown().contains("$"));
        QVERIFY(!panel.conversationMarkdown().contains("tokens"));
        QVERIFY(!panel.conversationMarkdown().contains("- **Tokens:**"));

        // Chosen in the menu of one conversation: shown in both, the
        // other drawn again.
        other.renderNow();
        QVERIFY(!other.transcriptText().contains("tokens"));
        auto* promptCost = panel.findChild<QAction*>(QStringLiteral("claudeShowPromptCost"));
        auto* allCost = panel.findChild<QAction*>(QStringLiteral("claudeShowConversationCost"));
        auto* promptTokens = panel.findChild<QAction*>(QStringLiteral("claudeShowPromptTokens"));
        auto* allTokens_ = panel.findChild<QAction*>(QStringLiteral("claudeShowConversationTokens"));
        QVERIFY(promptCost && allCost && promptTokens && allTokens_);
        for (const QAction* a : {promptCost, allCost, promptTokens, allTokens_}) QVERIFY(!a->isChecked());
        promptTokens->trigger();
        allTokens_->trigger();
        QCOMPARE(ClaudeCodePanel::usageShown(), int(ClaudeCodePanel::PromptTokens | ClaudeCodePanel::ConversationTokens));
        QTRY_VERIFY(other.transcriptText().contains("Done in 2.0 s  ·  46.5k tokens  ·  318k tokens in all  ·  changed amp.sch"));
        QVERIFY(!other.transcriptText().contains("$"));
        QVERIFY(panel.conversationMarkdown().contains("*Done in 2.0 s  ·  46.5k tokens  ·  318k tokens in all  ·  changed amp.sch*"));
        QVERIFY(panel.conversationMarkdown().contains("- **Tokens:** "));
        QVERIFY(!panel.conversationMarkdown().contains("- **Cost:**"));
        QVERIFY(panel.conversationText().contains("(Done in 2.0 s  ·  46.5k tokens  ·  318k tokens in all  ·  changed amp.sch)"));
        promptCost->trigger();
        allCost->trigger();
        promptTokens->trigger();
        QCOMPARE(ClaudeCodePanel::usageShown(),
                 int(ClaudeCodePanel::ConversationTokens | ClaudeCodePanel::PromptCost | ClaudeCodePanel::ConversationCost));
        QTRY_VERIFY(other.transcriptText().contains("Done in 2.0 s  ·  318k tokens in all  ·  $0.046  ·  $0.196 in all  ·  changed amp.sch"));
        // The line kept before shows its costs as the others.
        QVERIFY(other.transcriptText().contains("Done in 3.0 s  ·  $0.021  ·  $0.150 in all  ·  4 steps"));
        QVERIFY(other.conversationMarkdown().contains("- **Cost:** $0.196"));
        other.composer()->setPlainText("/status");
        other.sendComposer();
        other.renderNow();
        QVERIFY(other.transcriptText().contains("Cost: $0.196"));
        QVERIFY(other.transcriptText().contains(QLocale().toString(318000) + " tokens"));

        // Kept with its numbers, and read back as they were.
        const QJsonArray kept = panel.conversationJson().value("entries").toArray();
        const QJsonObject last = kept.last().toObject();
        QCOMPARE(last.value("tokens").toObject(), tokens);
        QCOMPARE(last.value("allCost").toDouble(), 0.196);
        const QJsonObject before = kept.at(2).toObject();
        QCOMPARE(before.value("text").toString(), QStringLiteral("Done in 3.0 s"));
        QCOMPARE(before.value("result").toString(), QStringLiteral("4 steps"));
        QCOMPARE(before.value("cost").toDouble(), 0.021);
        QCOMPARE(before.value("allCost").toDouble(), 0.150);

        // Nothing of it: the line says how the turn went, alone.
        ClaudeCodePanel::setUsageShown(0);
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains("Done in 2.0 s  ·  changed amp.sch"));
        QVERIFY(!panel.transcriptText().contains("tokens"));
    }

    // Claude Code's own sessions of the folder: listed (a title given with
    // /rename, else the first prompt), brought back from their file - the
    // prompts, replies and tools; what it adds itself, a subagent's, left
    // out - and continued; /resume with a session's id goes on with it; the
    // list filters, and forgets only the dock's own.
    void claudeCodesOwnSessionsAreResumed()
    {
        namespace history = qucs_s::claude::history;
        QDir(history::directory()).removeRecursively();
        const QString work = fresh("claudesessions");
        QString folderName = work;
        for (QChar& c : folderName)
            if (!(c.isLetterOrNumber() && c.unicode() < 128)) c = '-';
        const QString projects = history::claudeDirectory() + "/projects/" + folderName;
        QVERIFY(projects.startsWith(dir.path()));   // (not the user's)
        QDir().mkpath(projects);
        const QString id = "5e55ion-0000-1111";
        QFile file(projects + "/" + id + ".jsonl");
        QVERIFY(file.open(QIODevice::WriteOnly));
        const auto line = [&](const QJsonObject& o) { file.write(QJsonDocument(o).toJson(QJsonDocument::Compact) + "\n"); };
        const auto msg = [](const QJsonValue& content) { return QJsonObject{{"role", "user"}, {"content", content}}; };
        line({{"type", "user"}, {"cwd", work}, {"sessionId", id}, {"message", msg("Explain the filter")}});
        line({{"type", "user"}, {"isMeta", true}, {"cwd", work}, {"message", msg("meta stuff")}});
        line({{"type", "assistant"}, {"cwd", work}, {"message", QJsonObject{{"content", QJsonArray{
             QJsonObject{{"type", "thinking"}, {"thinking", "only-in-its-thinking"}}, QJsonObject{{"type", "text"}, {"text", "It is a **low-pass**."}}}}}}});
        line({{"type", "assistant"}, {"cwd", work}, {"message", QJsonObject{{"content", QJsonArray{
             QJsonObject{{"type", "tool_use"}, {"id", "tu1"}, {"name", "Bash"}, {"input", QJsonObject{{"command", "ls"}}}}}}}}});
        line({{"type", "user"}, {"cwd", work}, {"message", msg(QJsonArray{QJsonObject{{"type", "tool_result"}, {"tool_use_id", "tu1"}, {"content", "a.sch\nb.sch"}}})}});
        line({{"type", "assistant"}, {"cwd", work}, {"message", QJsonObject{{"content", QJsonArray{
             QJsonObject{{"type", "tool_use"}, {"id", "tu2"}, {"name", "Bash"}, {"input", QJsonObject{{"command", "cat x"}}}}}}}}});
        line({{"type", "user"}, {"cwd", work}, {"message", msg(QJsonArray{QJsonObject{{"type", "tool_result"}, {"tool_use_id", "tu2"}, {"is_error", true},
             {"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", "no such file\nmore"}}}}}})}});
        line({{"type", "user"}, {"cwd", work}, {"message", msg("<command-name>/compact</command-name>\n<command-message>compact</command-message>\n<command-args>keep the math</command-args>")}});
        line({{"type", "user"}, {"cwd", work}, {"message", msg("<local-command-stdout>Compacted</local-command-stdout>")}});
        line({{"type", "assistant"}, {"isSidechain", true}, {"cwd", work}, {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", "subagent says"}}}}}}});
        line({{"type", "custom-title"}, {"customTitle", "Filter talk"}, {"sessionId", id}});
        file.close();

        const QList<history::Summary> sessions = history::claudeSessions(work);
        QCOMPARE(sessions.size(), 1);
        QCOMPARE(sessions.first().title, QStringLiteral("Filter talk"));
        QCOMPARE(sessions.first().sessionId, id);
        QCOMPARE(sessions.first().folder, work);
        QCOMPARE(history::claudeSessionFile(id), file.fileName());
        QVERIFY(history::claudeSessionFile("no-such-session").isEmpty());

#ifndef Q_OS_WIN
        // The folder through a link (a workspace on another disk; /tmp and
        // /var on macOS): Claude Code files its sessions under the real
        // path, and they are found. One filed
        // under the path as spelled is found too - the newest first.
        const QString link = dir.filePath("claudesessions-link");
        QFile::remove(link);
        QVERIFY(QFile::link(work, link));
        QList<history::Summary> viaLink = history::claudeSessions(link);
        QCOMPARE(viaLink.size(), 1);
        QCOMPARE(viaLink.first().sessionId, id);
        QString spelled = QDir::cleanPath(QFileInfo(link).absoluteFilePath());
        for (QChar& c : spelled)
            if (!(c.isLetterOrNumber() && c.unicode() < 128)) c = '-';
        QVERIFY(spelled != folderName);
        QDir().mkpath(history::claudeDirectory() + "/projects/" + spelled);
        QFile later(history::claudeDirectory() + "/projects/" + spelled + "/1a7e5e55-2222.jsonl");
        QVERIFY(later.open(QIODevice::WriteOnly));
        later.write(QJsonDocument(QJsonObject{{"type", "user"}, {"cwd", link}, {"sessionId", "1a7e5e55-2222"}, {"message", msg("Later talk")}})
                        .toJson(QJsonDocument::Compact) + "\n");
        later.close();
        QVERIFY(later.open(QIODevice::ReadWrite));
        QVERIFY(later.setFileTime(QDateTime::currentDateTime().addSecs(60), QFileDevice::FileModificationTime));
        later.close();
        viaLink = history::claudeSessions(link);
        QCOMPARE(viaLink.size(), 2);
        QCOMPARE(viaLink.first().sessionId, QStringLiteral("1a7e5e55-2222"));
        QCOMPARE(viaLink.last().sessionId, id);
        QVERIFY(QFile::remove(later.fileName()));
        QFile::remove(link);
#endif

        ClaudeCodeTabs tabs;
        tabs.setDefaultDirectory(work);
        QVERIFY(history::save("kept1", {{"title", "Kept one"}, {"folder", work}, {"sessionId", "s-k"},
                                        {"entries", QJsonArray{QJsonObject{{"kind", 0}, {"text", "Old prompt"}}}}}));
        const QList<history::Summary> all = tabs.resumable(work);
        QCOMPARE(all.size(), 2);
        QCOMPARE(all.at(0).id, QStringLiteral("kept1"));
        QCOMPARE(all.at(1).claudeFile, file.fileName());

        // The list: filtered; the dock's one forgotten; Claude Code's kept.
        QScopedPointer<QDialog> dialog(tabs.resumeDialog(work, QString()));
        auto* list = dialog->findChild<QTreeWidget*>("claudeResumeList");
        auto* filter = dialog->findChild<QLineEdit*>("claudeResumeFilter");
        auto* forget = dialog->findChild<QPushButton*>("claudeResumeDelete");
        QVERIFY(list && filter && forget);
        QCOMPARE(list->topLevelItemCount(), 2);
        filter->setText("filter talk");
        QVERIFY(list->topLevelItem(0)->isHidden());
        QVERIFY(!list->topLevelItem(1)->isHidden());
        QVERIFY(!forget->isEnabled());   // (Claude Code's own)
        filter->clear();
        list->setCurrentItem(list->topLevelItem(0));
        QVERIFY(forget->isEnabled());
        forget->click();
        QCOMPARE(list->topLevelItemCount(), 1);
        QVERIFY(history::load("kept1").isEmpty());

        // Brought back from its file, and continued.
        ClaudeCodePanel* panel = tabs.resume(sessions.first());
        QVERIFY(panel != nullptr);
        QCOMPARE(panel->title(), QStringLiteral("Filter talk"));
        QCOMPARE(panel->session()->sessionId(), id);
        QCOMPARE(panel->workingDirectory(), work);
        const QString md = panel->conversationMarkdown();
        QVERIFY(md.contains("> Explain the filter"));
        QVERIFY(md.contains("It is a **low-pass**."));
        QVERIFY(md.contains("- ✓ **Bash** `ls`"));
        QVERIFY(md.contains("a.sch"));
        QVERIFY(md.contains("- ✕ **Bash** `cat x`"));
        QVERIFY(md.contains("Failed: no such file"));
        QVERIFY(md.contains("> /compact keep the math"));
        QVERIFY(!md.contains("meta stuff"));
        QVERIFY(!md.contains("subagent says"));
        QVERIFY(!md.contains("Compacted"));
        QVERIFY(!md.contains("only-in-its-thinking"));   // (not a short word: the export names the folder, and a temporary folder's name can hold it)
        // Open already: the same, in front.
        QCOMPARE(tabs.resume(sessions.first()), panel);
        const int tabsNow = tabs.count();
        // /resume with its id: that one (open: in front).
        tabs.newConversation()->composer()->setPlainText("/resume " + id);
        tabs.current()->sendComposer();
        QTRY_COMPARE(tabs.current(), panel);
        QCOMPARE(tabs.count(), tabsNow + 1);
        QDir(history::directory()).removeRecursively();
    }

    // An image dropped on the chat box or the conversation, or pasted, is
    // attached to the next prompt: a small picture above the box, its ×
    // taking it off. Sent, Claude is given each - an image block of its
    // data before the text (the CLI's stream-json, as the API has it),
    // its file said - and it stays in the prompt's line, kept with the
    // conversation and back in the box when the prompt is edited. One too
    // large for the API is scaled and written smaller; what is no image is
    // not taken; text pasted or dropped is text.
    // A picture in the conversation has an entry of its own in the view's
    // menu, Open in Viewer, which opens it in a tab.
    void aPictureInTheConversationOpensInAViewer()
    {
        const QString work = fresh("menuwork");
        QImage drawn(200, 90, QImage::Format_RGB32);
        drawn.fill(Qt::white);
        for (int x = 0; x < 200; ++x) drawn.setPixel(x, 45, qRgb(0, 0, 200));
        const QString file = work + "/picture.png";
        QVERIFY(drawn.save(file));

        ClaudeCodePanel panel;
        panel.setDefaultDirectory(work);
        panel.resize(700, 500);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        QSignalSpy opened(&panel, &ClaudeCodePanel::openFileRequested);
        // Dropped on the box and sent: the prompt's line holds it.
        QMimeData files;
        files.setUrls({QUrl::fromLocalFile(file)});
        QDragEnterEvent enter(QPoint(10, 10), Qt::CopyAction, &files, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(panel.composer()->viewport(), &enter);
        QDropEvent drop(QPointF(10, 10), Qt::CopyAction, &files, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(panel.composer()->viewport(), &drop);
        QCOMPARE(panel.attachedImages(), QStringList{file});
        panel.composer()->setPlainText(QStringLiteral("Here it is."));
        panel.session()->setProgram(script("writer", kWriter));
        panel.sendComposer();
        QTRY_VERIFY_WITH_TIMEOUT(read(dir.filePath("prompts")).contains("Here it is"), 10000);
        panel.renderNow();

        // Where the picture is in the view.
        QTextDocument* doc = panel.transcript()->document();
        QTextCursor at;
        for (QTextBlock b = doc->begin(); b.isValid() && at.isNull(); b = b.next())
            for (QTextBlock::iterator it = b.begin(); !it.atEnd(); ++it)
                if (it.fragment().isValid() && it.fragment().charFormat().isImageFormat()) {
                    at = QTextCursor(doc);
                    at.setPosition(it.fragment().position() + 1);
                    break;
                }
        QVERIFY2(!at.isNull(), "the picture was not drawn in the conversation");
        const QRect box = panel.transcript()->cursorRect(at);
        const QPoint on(std::max(0, box.center().x() - 20), box.center().y());

        // Its file is found there, and the menu holds the entry first.
        QCOMPARE(panel.imageAt(on), file);
        const std::unique_ptr<QMenu> menu = panel.transcriptMenu(on);
        QVERIFY(menu != nullptr);
        auto* open = menu->findChild<QAction*>(QStringLiteral("claudeOpenImage"));
        QVERIFY2(open != nullptr, "no Open in Viewer entry on the picture");
        QCOMPARE(menu->actions().value(0), open);
        QCOMPARE(open->text(), ClaudeCodePanel::tr("Open in Viewer"));
        QVERIFY(menu->actions().value(1) != nullptr && menu->actions().value(1)->isSeparator());
        QVERIFY(menu->actions().size() > 2);   // (the usual entries are still under it)
        // It asks for that very file to be opened, which the window gives
        // to gotoPage - a picture opens in a tab of the built-in viewer.
        open->trigger();
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.first().first().toString(), file);

        // Not on the words: the menu is the usual one there.
        QTextCursor words(doc);
        words.movePosition(QTextCursor::End);
        const QPoint elsewhere = panel.transcript()->cursorRect(words).center();
        QVERIFY(panel.imageAt(elsewhere).isEmpty());
        const std::unique_ptr<QMenu> plain = panel.transcriptMenu(elsewhere);
        QVERIFY(plain != nullptr && plain->findChild<QAction*>(QStringLiteral("claudeOpenImage")) == nullptr);

        // Its file gone since it was drawn: no entry, since there is
        // nothing to open.
        QVERIFY(QFile::remove(file));
        QVERIFY(panel.imageAt(on).isEmpty());
        QVERIFY(panel.transcriptMenu(on)->findChild<QAction*>(QStringLiteral("claudeOpenImage")) == nullptr);
    }

    // Reply, in the conversation's menu: text selected, and only then. A right
    // click is a mouse's, through the window, as the menu's choice is a click.
    void replyIsOfferedWhereTextIsSelected()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "replyoffered");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        feedReply(panel, QStringLiteral("Both batches are running.\n\nThe second paragraph."));
        QTextBrowser* view = panel.transcript();
        QWidget* port = view->viewport();
        const QTextCursor words = view->document()->find(QStringLiteral("batches"));
        const QPoint on = view->cursorRect(words).center();

        // Nothing selected: not offered.
        QVERIFY(!view->textCursor().hasSelection());
        const QStringList usual{"Copy (off)", "Copy Link Location (off)", "Select All"};
        QCOMPARE(rightClick(port, on), usual);
        // Selected: first, the usual ones under it.
        QVERIFY(choose(view, "batches", "running"));
        const QStringList withReply{"Reply", "Copy", "Copy Link Location (off)", "Select All"};
        QCOMPARE(rightClick(port, on), withReply);
        // (Set off from them; its letter underlined as theirs are.)
        const std::unique_ptr<QMenu> menu = panel.transcriptMenu(on);
        QCOMPARE(menu->actions().value(0)->objectName(), QStringLiteral("claudeReply"));
        QVERIFY(menu->actions().value(1)->isSeparator());
        QCOMPARE(menu->actions().value(0)->text(), QStringLiteral("&Reply"));
        // Selected, anywhere: as Copy has it.
        QVERIFY(choose(view, "second", "paragraph"));
        QCOMPARE(rightClick(port, on), withReply);
        // Spaces alone: nothing to quote, and Copy as ever.
        QVERIFY(choose(view, " ", " "));
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral(" "));
        QCOMPARE(rightClick(port, on), QStringList({"Copy", "Copy Link Location (off)", "Select All"}));
        // Let go of: not offered again.
        QTextCursor none = view->textCursor();
        none.clearSelection();
        view->setTextCursor(none);
        QCOMPARE(rightClick(port, on), usual);
    }

    void replyQuotesTheSelectionInTheComposer()
    {
        skipWithoutShell();
        ClaudeCodePanel panel;
        showForReply(panel, "replyquotes");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        const QString sent = dir.filePath("resumer-prompts");
        QFile::remove(sent);
        feedReply(panel, QStringLiteral("Both batches are running.\n\nThe second paragraph."));
        QTextBrowser* view = panel.transcript();
        QPlainTextEdit* composer = panel.composer();
        const QString before = panel.transcriptText();

        // The composer's text, exactly; the cursor on a line of its own under
        // it, a blank line apart (a line right under a quote is the quote's).
        QVERIFY(choose(view, "batches", "running"));
        QStringList items = rightClick(view->viewport(), onSelection(view), "Reply");
        QCOMPARE(items.value(0), QStringLiteral("Reply"));
        // Nothing sent: no turn, not a word to the program.
        QVERIFY(!panel.session()->isBusy());
        QVERIFY(!QFile::exists(sent));
        QCOMPARE(composer->toPlainText(), QStringLiteral("> batches are running\n\n"));
        QCOMPARE(composer->textCursor().position(), composer->document()->characterCount() - 1);
        QVERIFY(!composer->textCursor().hasSelection());
        // The focus there. (Offscreen, the menu leaves no window active; a
        // desktop's stays.)
        panel.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&panel));
        QTRY_VERIFY(composer->hasFocus());
        // The conversation as it was, and the selection left as it was.
        QVERIFY(!panel.session()->isBusy());
        QVERIFY(!QFile::exists(sent));
        QCOMPARE(panel.transcriptText(), before);
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("batches are running"));

        // A second: added under it.
        QVERIFY(choose(view, "second", "paragraph"));
        rightClick(view->viewport(), onSelection(view), "Reply");
        QCOMPARE(composer->toPlainText(), QStringLiteral("> batches are running\n\n> second paragraph\n\n"));
        QVERIFY(!QFile::exists(sent));
        // One step to undo.
        composer->undo();
        const QString undone = composer->toPlainText();
        QCOMPARE(undone, QStringLiteral("> batches are running\n\n"));
        composer->redo();
        QCOMPARE(composer->toPlainText(), QStringLiteral("> batches are running\n\n> second paragraph\n\n"));

        // The keys choose it too: it comes first.
        QVERIFY(choose(view, "Both", "Both"));
        QVERIFY(rightClickThen(view->viewport(), onSelection(view), [](QMenu* menu) {
            QTest::keyClick(menu, Qt::Key_Down);
            QTest::keyClick(menu, Qt::Key_Return);
        }));
        QCOMPARE(composer->toPlainText(), QStringLiteral("> batches are running\n\n> second paragraph\n\n> Both\n\n"));

        // What is written goes under the quotes, and all of it goes when the
        // user sends it (the blank lines at its end not).
        panel.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&panel));
        QTRY_VERIFY(composer->hasFocus());
        QTest::keyClicks(composer, "why?");
        QCOMPARE(composer->toPlainText(), QStringLiteral("> batches are running\n\n> second paragraph\n\n> Both\n\nwhy?"));
        QVERIFY(!QFile::exists(sent));
        QTest::keyClick(composer, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(read(sent).contains(R"(> batches are running\n\n> second paragraph\n\n> Both\n\nwhy?)"), 10000);
        QCOMPARE(composer->toPlainText(), QString());
        QTRY_VERIFY_WITH_TIMEOUT(!panel.session()->isBusy(), 10000);
        panel.session()->reset();
    }

    void replyKeepsWhatTheComposerHolds()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "replydraft");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        feedReply(panel, QStringLiteral("Quote me."));
        QTextBrowser* view = panel.transcript();
        QPlainTextEdit* composer = panel.composer();
        const auto replyOn = [view, composer](const QString& draft) {
            composer->setPlainText(draft);
            choose(view, "Quote", "me.");
            rightClick(view->viewport(), onSelection(view), "Reply");
            return composer->toPlainText();
        };
        // A blank line apart from it, whatever it ends with; all of it kept.
        QCOMPARE(replyOn("my draft"), QStringLiteral("my draft\n\n> Quote me.\n\n"));
        QCOMPARE(replyOn("my draft\n"), QStringLiteral("my draft\n\n> Quote me.\n\n"));
        QCOMPARE(replyOn("my draft\n\n"), QStringLiteral("my draft\n\n> Quote me.\n\n"));
        QCOMPARE(replyOn("my draft\n\n\n"), QStringLiteral("my draft\n\n\n> Quote me.\n\n"));
        QCOMPARE(replyOn("  "), QStringLiteral("  \n\n> Quote me.\n\n"));
        // Under the draft, wherever its cursor is, what is selected in it
        // not replaced; the cursor under the quote.
        composer->setPlainText("first line\nsecond line");
        QTextCursor in = composer->textCursor();
        in.setPosition(2);
        in.setPosition(7, QTextCursor::KeepAnchor);
        composer->setTextCursor(in);
        choose(view, "Quote", "me.");
        rightClick(view->viewport(), onSelection(view), "Reply");
        QCOMPARE(composer->toPlainText(), QStringLiteral("first line\nsecond line\n\n> Quote me.\n\n"));
        QVERIFY(!composer->textCursor().hasSelection());
        QCOMPARE(composer->textCursor().position(), composer->document()->characterCount() - 1);
        // A command being typed: the list it brought goes, the text stays.
        composer->setPlainText("/co");
        QVERIFY(panel.commandList()->isVisible());
        choose(view, "Quote", "me.");
        rightClick(view->viewport(), onSelection(view), "Reply");
        QCOMPARE(composer->toPlainText(), QStringLiteral("/co\n\n> Quote me.\n\n"));
        QVERIFY(!panel.commandList()->isVisible());
        // A prompt being edited is what it holds: the quote under that, and
        // gone with it if the edit is cancelled, what it held before back.
        {
            const QJsonObject first{{"kind", 0}, {"text", "First"}, {"session", "s-1"}, {"at", ""}};
            const QJsonObject one{{"kind", 1}, {"text", "Said one."}};
            const QJsonObject second{{"kind", 0}, {"text", "Second"}, {"session", "s-1"}, {"at", "u-1"}};
            panel.restoreConversation(QJsonObject{{"entries", QJsonArray{first, one, second, QJsonObject{{"kind", 1}, {"text", "Two."}}}}});
            panel.renderNow();
            composer->setPlainText("held before");
            QVERIFY(panel.editPrompt(2));
            panel.renderNow();
            QCOMPARE(composer->toPlainText(), QStringLiteral("Second"));
            choose(view, "Said", "one.");
            rightClick(view->viewport(), onSelection(view), "Reply");
            QCOMPARE(composer->toPlainText(), QStringLiteral("Second\n\n> Said one.\n\n"));
            QVERIFY(panel.isEditing());
            panel.cancelEdit();
            QCOMPARE(composer->toPlainText(), QStringLiteral("held before"));
            panel.newConversation();
            panel.renderNow();
        }
        // Grown as it needs (eight lines at most), the cursor in sight.
        composer->clear();
        const int least = composer->height();
        QString many;
        for (int i = 0; i < 40; ++i) many += QStringLiteral("Line%1\n\n").arg(i);
        feedReply(panel, many);
        choose(view, "Line0", "Line39");
        rightClick(view->viewport(), onSelection(view), "Reply");
        QVERIFY(composer->toPlainText().endsWith(QStringLiteral(">\n> Line39\n\n")));
        QTRY_VERIFY(composer->height() > least);
        QTRY_VERIFY2(composer->viewport()->rect().intersects(composer->cursorRect()), qPrintable(QString::number(composer->cursorRect().y())));
    }

    // What a quote holds: what the reader saw, read as lines.
    void replyReadsParagraphsAndLines()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "replylines");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        feedReply(panel, QStringLiteral("First para **bold** and *it* and `code`.\n\nSecond para\nsoft broken.\n\nThird  \nhard broken.\n\n"
                                        "Sixth<br/>seventh.\n\n# A heading\n\nFourth.\n\n---\n\nFifth.\n\nzero\u200Bwidth and no\u00A0break."));
        QCOMPARE(quoteOf(panel, "First", "para"), QStringLiteral("> First para\n\n"));
        QCOMPARE(quoteOf(panel, "bold", "code"), QStringLiteral("> bold and it and code\n\n"));
        // Paragraphs: a line each, a quote's blank line where they stand apart.
        // (selectedText() has U+2029 there.)
        QCOMPARE(quoteOf(panel, "First", "soft broken."), QStringLiteral("> First para bold and it and code.\n>\n> Second para soft broken.\n\n"));
        QCOMPARE(quoteOf(panel, "code.", "Second"), QStringLiteral("> code.\n>\n> Second\n\n"));
        // From the space between two words: no line indented.
        QCOMPARE(quoteOf(panel, " and it", "Second"), QStringLiteral("> and it and code.\n>\n> Second\n\n"));
        // A selection to the start of the next one holds none of it.
        panel.composer()->clear();
        {
            QTextBrowser* view = panel.transcript();
            const QTextCursor second = view->document()->find(QStringLiteral("Second"));
            const QTextCursor first = view->document()->find(QStringLiteral("First"));
            QTextCursor c(view->document());
            c.setPosition(first.selectionStart());
            c.setPosition(second.selectionStart(), QTextCursor::KeepAnchor);
            view->setTextCursor(c);
            QVERIFY(c.selectedText().endsWith(QChar::ParagraphSeparator));
            rightClick(view->viewport(), onSelection(view), "Reply");
            QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("> First para bold and it and code.\n\n"));
        }
        // A hard break: a block as a paragraph is to Qt's Markdown, drawn apart.
        QCOMPARE(quoteOf(panel, "Third", "hard broken."), QStringLiteral("> Third\n>\n> hard broken.\n\n"));
        // A <br>: a line in its block. (selectedText() has U+2028 there.)
        QVERIFY(choose(panel.transcript(), "Sixth", "seventh."));
        QVERIFY(panel.transcript()->textCursor().selectedText().contains(QChar::LineSeparator));
        QCOMPARE(quoteOf(panel, "Sixth", "seventh."), QStringLiteral("> Sixth\n> seventh.\n\n"));
        QCOMPARE(quoteOf(panel, "A heading", "Fourth"), QStringLiteral("> A heading\n>\n> Fourth\n\n"));
        QCOMPARE(quoteOf(panel, "Fourth", "Fifth"), QStringLiteral("> Fourth.\n>\n> ----\n>\n> Fifth\n\n"));
        // No character the reader did not see, a space as a space.
        QCOMPARE(quoteOf(panel, "zero", "break."), QStringLiteral("> zerowidth and no break.\n\n"));
        QVERIFY(panel.transcriptText().contains(QChar(0x200B)));
    }

    void replyReadsListsCodeAndTables()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "replyblocks");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        feedReply(panel, QStringLiteral("Intro.\n\nPoints:\n\n- Passing: all\n- Open: why\n  - Nested: this\n\nAfter the points.\n\n"
                                        "* Circled: one\n\nAfter the circle.\n\n"
                                        "3. three\n4. four\n5. five\n\nAfter the numbers.\n\n"
                                        "> Said before.\n> \n> And again.\n\nAfter the quote.\n\n"
                                        "Run:\n\n```sh\nninja -C build\n\n  ctest\n```\n\nAfter the code.\n\n"
                                        "Then:\n\n    indented code\n\nAfter indented.\n\n"
                                        "| Head1 | Head2 |\n|---|---|\n| One | Two |\n| Three | Four |\n\nAfter the table."));
        // Items in a list, with the marks drawn, a line each.
        QCOMPARE(quoteOf(panel, "Passing", "why"), QStringLiteral("> • Passing: all\n> • Open: why\n\n"));
        QCOMPARE(quoteOf(panel, "Points", "Nested"), QStringLiteral("> Points:\n>\n> • Passing: all\n> • Open: why\n>   • Nested\n\n"));
        QCOMPARE(quoteOf(panel, "Nested", "After the points"), QStringLiteral(">   • Nested: this\n>\n> After the points\n\n"));
        // Up to the start of an item: not that item, nor its mark.
        {
            QTextBrowser* view = panel.transcript();
            QTextCursor c = view->document()->find(QStringLiteral("Intro"));
            c.setPosition(c.selectionStart());
            c.setPosition(view->document()->find(QStringLiteral("Passing")).selectionStart(), QTextCursor::KeepAnchor);
            view->setTextCursor(c);
            panel.composer()->clear();
            rightClick(view->viewport(), onSelection(view), "Reply");
            QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("> Intro.\n>\n> Points:\n\n"));
        }
        // From the end of an item: not that item, nor its mark.
        {
            QTextBrowser* view = panel.transcript();
            QTextCursor c = view->document()->find(QStringLiteral("all"));
            c.setPosition(c.selectionEnd());
            c.setPosition(view->document()->find(QStringLiteral("Nested")).selectionEnd(), QTextCursor::KeepAnchor);
            view->setTextCursor(c);
            panel.composer()->clear();
            rightClick(view->viewport(), onSelection(view), "Reply");
            QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("> • Open: why\n>   • Nested\n\n"));
        }
        // Numbered as they are drawn, not from one.
        QCOMPARE(quoteOf(panel, "four", "five"), QStringLiteral("> 4. four\n> 5. five\n\n"));
        // Each kind's mark.
        QCOMPARE(quoteOf(panel, "Circled", "After the circle"), QStringLiteral("> ◦ Circled: one\n>\n> After the circle\n\n"));
        // Within one: its words.
        QCOMPARE(quoteOf(panel, "Open", "why"), QStringLiteral("> Open: why\n\n"));
        // A quote in the reply, deeper in this one.
        QCOMPARE(quoteOf(panel, "Said", "again"), QStringLiteral("> > Said before.\n>\n> > And again\n\n"));
        // Code: indented, as it is set off, its blank line and spaces kept.
        QCOMPARE(quoteOf(panel, "Run", "After the code"),
                 QStringLiteral("> Run:\n>\n>     ninja -C build\n>\n>       ctest\n>\n> After the code\n\n"));
        QCOMPARE(quoteOf(panel, "ninja", "ctest"), QStringLiteral(">     ninja -C build\n>\n>       ctest\n\n"));
        QCOMPARE(quoteOf(panel, "-C", "build"), QStringLiteral("> -C build\n\n"));
        QCOMPARE(quoteOf(panel, "Then", "After indented"), QStringLiteral("> Then:\n>\n>     indented code\n>\n> After indented\n\n"));
        // A table: within a cell its words; across cells, the cells chosen, a
        // row to a line; through it, all of it.
        QCOMPARE(quoteOf(panel, "Thr", "ree"), QStringLiteral("> Three\n\n"));
        QCOMPARE(quoteOf(panel, "Two", "Three"), QStringLiteral("> One | Two\n> Three | Four\n\n"));
        QCOMPARE(quoteOf(panel, "One", "Two"), QStringLiteral("> One | Two\n\n"));
        QCOMPARE(quoteOf(panel, "After indented", "After the table"),
                 QStringLiteral("> After indented.\n>\n> Head1 | Head2\n> One | Two\n> Three | Four\n>\n> After the table\n\n"));
    }

    void replyReadsMathAsItWasWritten()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "replymath");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        feedReply(panel, QStringLiteral("The value $\\epsilon_{eff}$ is low, twice $x$$x$ here.\n\n$$\\int_0^1 f(x)\\,dx$$\n\nAfter \\(a+b\\) it."));
        QCOMPARE(mathIn(panel.transcript()->document()).size(), 4);   // (the same one twice in a row: one fragment)
        // No object's place: the formula, between its dollars.
        QCOMPARE(quoteOf(panel, "The value", "is low"), QStringLiteral("> The value $\\epsilon_{eff}$ is low\n\n"));
        QCOMPARE(quoteOf(panel, "twice", "here"), QStringLiteral("> twice $x$$x$ here\n\n"));
        QCOMPARE(quoteOf(panel, "here", "After"), QStringLiteral("> here.\n>\n> $$\\int_0^1 f(x)\\,dx$$\n>\n> After\n\n"));
        QCOMPARE(quoteOf(panel, "After", "it."), QStringLiteral("> After $a+b$ it.\n\n"));
        // The formula alone.
        {
            QTextBrowser* view = panel.transcript();
            const QTextCursor after = view->document()->find(QStringLiteral(" is low"));
            QTextCursor c(view->document());
            c.setPosition(after.selectionStart() - 1);
            c.setPosition(after.selectionStart(), QTextCursor::KeepAnchor);
            view->setTextCursor(c);
            panel.composer()->clear();
            rightClick(view->viewport(), onSelection(view), "Reply");
            QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("> $\\epsilon_{eff}$\n\n"));
        }
    }

    // All the conversation's kinds of text, with what only works the view left out.
    void replyReadsThePromptsAndToolsToo()
    {
        skipWithoutShell();
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("replykinds"));
        panel.session()->setProgram(script("writer", kWriter));
        panel.resize(640, 800);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        panel.composer()->setPlainText(QStringLiteral("Typed line one\nline two\n\n  typed line three $E_g$"));
        panel.sendComposer();
        QTRY_VERIFY_WITH_TIMEOUT(panel.permissionCard()->isVisible(), 10000);
        panel.renderNow();
        QTextBrowser* view = panel.transcript();
        // A prompt's lines as typed, none apart unless typed so.
        QCOMPARE(quoteOf(panel, "Typed", "three"), QStringLiteral("> Typed line one\n> line two\n>\n>   typed line three\n\n"));
        // Its math too.
        {
            const QTextCursor line = view->document()->find(QStringLiteral("  typed"));
            QTextCursor c(view->document());
            c.setPosition(line.selectionStart());
            c.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
            view->setTextCursor(c);
            panel.composer()->clear();
            rightClick(view->viewport(), onSelection(view), "Reply");
            QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("> typed line three $E_g$\n\n"));
        }
        // A caption over its prompt, without the Edit beside it.
        QVERIFY(view->document()->find(QStringLiteral("Edit")).hasSelection());
        QCOMPARE(quoteOf(panel, "You", "Typed line one"), QStringLiteral("> You\n>\n> Typed line one\n> line two\n>\n>   typed line three $E_g$\n\n"));
        // Nothing but the Edit: nothing to quote.
        QVERIFY(choose(view, "Edit", "Edit"));
        QVERIFY(!rightClick(view->viewport(), onSelection(view)).contains("Reply"));
        // A tool's line, without its twisty.
        panel.composer()->clear();
        const QString tool = view->toPlainText();
        QVERIFY2(tool.contains(QStringLiteral("▸ ")), qPrintable(tool));
        QTextCursor row = view->document()->find(QStringLiteral("▸ "));
        QVERIFY(!row.isNull());
        row.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
        view->setTextCursor(row);
        rightClick(view->viewport(), onSelection(view), "Reply");
        QVERIFY2(panel.composer()->toPlainText().startsWith(QStringLiteral("> ○  Write")), qPrintable(panel.composer()->toPlainText()));
        // Every line a quote's, whatever is chosen - and no mark of frames,
        // objects, blocks.
        view->selectAll();
        panel.composer()->clear();
        rightClick(view->viewport(), view->viewport()->rect().center(), "Reply");
        const QString all = panel.composer()->toPlainText();
        QVERIFY2(all.startsWith(QStringLiteral("> You\n>\n> Typed line one")), qPrintable(all));
        for (const QString& line : all.chopped(2).split(QLatin1Char('\n')))
            QVERIFY2(line.startsWith(QStringLiteral("> ")) || line == QStringLiteral(">"), qPrintable(line));
        for (const QChar c : {QChar(QChar::ParagraphSeparator), QChar(QChar::LineSeparator), QChar(QChar::ObjectReplacementCharacter), QChar(0xFDD0), QChar(0xFDD1)})
            QVERIFY(!all.contains(c));
        // (The card's question left waiting.)
        panel.session()->reset();

        // A row of tools, opened: without its twisty, each on its line, none
        // apart; the line of the turn under them apart.
        ClaudeCodePanel rows;
        rows.setDefaultDirectory(fresh("replyrows"));
        rows.resize(640, 800);
        rows.show();
        QVERIFY(QTest::qWaitForWindowExposed(&rows));
        const auto used = [&rows](const QString& id, const QString& name, const QJsonObject& input) {
            const QJsonObject use{{"type", "tool_use"}, {"id", id}, {"name", name}, {"input", input}};
            const QJsonObject message{{"content", QJsonArray{use}}};
            rows.session()->handleLine(QJsonDocument(QJsonObject{{"type", "assistant"}, {"message", message}}).toJson(QJsonDocument::Compact));
            const QJsonObject gave{{"type", "tool_result"}, {"tool_use_id", id}, {"content", "gave"}};
            const QJsonObject answer{{"content", QJsonArray{gave}}};
            rows.session()->handleLine(QJsonDocument(QJsonObject{{"type", "user"}, {"message", answer}}).toJson(QJsonDocument::Compact));
        };
        used("a1", "Read", QJsonObject{{"file_path", "/work/one.cpp"}});
        used("a2", "Read", QJsonObject{{"file_path", "/work/two.cpp"}});
        rows.toggle(QStringLiteral("group:a1"));
        rows.addNote(QStringLiteral("A note under them."));
        rows.renderNow();
        QTextBrowser* rowsView = rows.transcript();
        QVERIFY(rowsView->toPlainText().contains(QStringLiteral("▾ ✓  Read 2 files")));
        QCOMPARE(quoteOf(rows, "Read 2 files", "A note"), QStringLiteral("> Read 2 files\n> ✓  Read   /work/one.cpp\n> ✓  Read   /work/two.cpp\n>\n> A note\n\n"));
        QVERIFY(choose(rowsView, "▾ ", "Read 2 files"));
        rows.composer()->clear();
        QCOMPARE(rightClick(rowsView->viewport(), onSelection(rowsView), "Reply").value(0), QStringLiteral("Reply"));
        QCOMPARE(rows.composer()->toPlainText(), QStringLiteral("> ✓  Read 2 files\n\n"));
    }

    // A long selection whole, each line of it, in moderate time.
    void replyOfALongSelectionIsWhole()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "replylong");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        QString markdown, expected;
        for (int i = 0; i < 3000; ++i) {
            const QString line = QStringLiteral("Paragraph %1 of a long reply, with words enough to fill a line of it.").arg(i);
            markdown += line + QStringLiteral("\n\n");
            expected += (i > 0 ? QStringLiteral(">\n") : QString()) + QStringLiteral("> ") + line + QLatin1Char('\n');
        }
        expected += QLatin1Char('\n');
        feedReply(panel, markdown);
        QCOMPARE(quoteOf(panel, "Paragraph 0 ", "Paragraph 2999 of a long reply, with words enough to fill a line of it."), expected);
        QVERIFY(expected.size() > 200000);
    }

    // A reply being written: what is selected stays as more comes, and a
    // Reply holds the words alone.
    void aReplyBeingWrittenCanBeQuoted()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "replystream");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        QTextBrowser* view = panel.transcript();
        feedReply(panel, QStringLiteral("An earlier reply."));
        feedPiece(panel, QStringLiteral("Streaming one.\n\nStreaming two"), true);
        QVERIFY(panel.transcriptText().endsWith(QStringLiteral("Streaming two ▍")));
        // Selected: still so at the next piece, and the next.
        QVERIFY(choose(view, "one.", "two"));
        const QString chosen = view->textCursor().selectedText();
        feedPiece(panel, QStringLiteral(" goes on"));
        QCOMPARE(view->textCursor().selectedText(), chosen);
        feedPiece(panel, QStringLiteral(" and on"));
        QCOMPARE(view->textCursor().selectedText(), chosen);
        QVERIFY(panel.transcriptText().endsWith(QStringLiteral("Streaming two goes on and on ▍")));
        rightClick(view->viewport(), onSelection(view), "Reply");
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("> one.\n>\n> Streaming two\n\n"));
        // To the end, the mark of writing with it: not in the quote.
        QVERIFY(choose(view, "goes on", "▍"));
        QVERIFY(view->textCursor().selectedText().endsWith(QStringLiteral("▍")));
        panel.composer()->clear();
        rightClick(view->viewport(), onSelection(view), "Reply");
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("> goes on and on\n\n"));
        // That one too stays what it was as more comes - the words, no mark,
        // none of what comes.
        feedPiece(panel, QStringLiteral(" and more"));
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("goes on and on"));
        // A piece comes while the menu is up: the quote is what was selected
        // when it was asked for, and the selection stays.
        QVERIFY(choose(view, "two", "more"));
        panel.composer()->clear();
        ClaudeCodePanel* inMenu = &panel;
        rightClick(view->viewport(), onSelection(view), "Reply", [inMenu] { feedPiece(*inMenu, QStringLiteral(" still")); });
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("> two goes on and on and more\n\n"));
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("two goes on and on and more"));
        // Let go of while the menu is up: what it offered, what was selected
        // when it opened.
        QVERIFY(choose(view, "one.", "one."));
        panel.composer()->clear();
        rightClick(view->viewport(), onSelection(view), "Reply", [view] {
            QTextCursor none = view->textCursor();
            none.clearSelection();
            view->setTextCursor(none);
        });
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("> one.\n\n"));
        // From a finished reply into this one: the same.
        QVERIFY(choose(view, "earlier", "still"));
        const QString across = view->textCursor().selectedText();
        feedPiece(panel, QStringLiteral(" further"));
        QCOMPARE(view->textCursor().selectedText(), across);
        // The mark alone: nothing to quote.
        QVERIFY(choose(view, "▍", "▍"));
        QCOMPARE(rightClick(view->viewport(), onSelection(view)), QStringList({"Copy", "Copy Link Location (off)", "Select All"}));
        // Read again as more comes, the words move: still the same words.
        QVERIFY(choose(view, "further", "further"));
        feedPiece(panel, QStringLiteral(" **bold"));
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("further"));
        QVERIFY(choose(view, "bold", "bold"));
        feedPiece(panel, QStringLiteral("er** after"));
        QVERIFY(!panel.transcriptText().contains(QStringLiteral("**")));
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("bold"));
        const int moved = view->textCursor().selectionStart();
        QCOMPARE(view->document()->find(QStringLiteral("bolder")).selectionStart(), moved);
        // Chosen backwards: its anchor at its far end, moved as well.
        {
            feedPiece(panel, QStringLiteral(" and **back"));
            QTextCursor c = view->document()->find(QStringLiteral("after"));
            const int s = c.selectionStart(), e = c.selectionEnd();
            c.setPosition(e);
            c.setPosition(s, QTextCursor::KeepAnchor);
            view->setTextCursor(c);
            feedPiece(panel, QStringLiteral("**"));
            QCOMPARE(view->textCursor().selectedText(), QStringLiteral("after"));
            QVERIFY(view->textCursor().position() < view->textCursor().anchor());
            // (Before what moved: where it was.)
            QCOMPARE(view->textCursor().position(), s);
            feedPiece(panel, QStringLiteral(" and **bolded tail"));
            c = view->document()->find(QStringLiteral("tail"));
            const int ts = c.selectionStart(), te = c.selectionEnd();
            c.setPosition(te);
            c.setPosition(ts, QTextCursor::KeepAnchor);
            view->setTextCursor(c);
            feedPiece(panel, QStringLiteral("**"));
            QCOMPARE(view->textCursor().selectedText(), QStringLiteral("tail"));
            QCOMPARE(view->textCursor().position(), ts - 2);
            QCOMPARE(view->textCursor().anchor(), te - 2);
        }
        // The same words elsewhere: the ones nearest it, where it was.
        feedPiece(panel, QStringLiteral(" same **x same same"));
        {
            QTextCursor c = view->document()->find(QStringLiteral("same"));
            c = view->document()->find(QStringLiteral("same"), c);
            const int second = c.selectionStart();
            view->setTextCursor(c);
            feedPiece(panel, QStringLiteral("**"));
            QCOMPARE(view->textCursor().selectedText(), QStringLiteral("same"));
            QCOMPARE(view->textCursor().selectionStart(), second - 2);
        }
        // Finished: the last piece written over all it had, the selection stays.
        QVERIFY(choose(view, "bold", "bold"));
        feedReply(panel, QStringLiteral("Streaming one.\n\nStreaming two goes on and on and more still further **bolder** after and done."));
        QVERIFY(!panel.transcriptText().contains(QStringLiteral("▍")));
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("bold"));
    }

    // A task in the background ending while a reply is written: its note
    // above the reply, which goes on, written once. (Each note ended it, and
    // its next piece began a copy of it all.)
    void aNoteWhileAReplyIsWrittenLeavesItWhole()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "replynote");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        auto feed = [&panel](const QJsonObject& m) { panel.session()->handleLine(QJsonDocument(m).toJson(QJsonDocument::Compact)); };
        feed({{"type", "system"}, {"subtype", "task_started"}, {"task_id", "t1"}, {"tool_use_id", "u1"},
              {"description", "Run production cases"}, {"task_type", "local_bash"}, {"is_backgrounded", true}});
        feedReply(panel, QStringLiteral("An earlier reply."));
        feedPiece(panel, QStringLiteral("Yes. The implant step"), true);
        feed({{"type", "system"}, {"subtype", "task_notification"}, {"task_id", "t1"}, {"status", "completed"}, {"summary", "done"}});
        panel.renderNow();
        const QString note = QString::fromUtf8("“Run production cases”, sent to the background, has finished.");
        QVERIFY(panel.transcriptText().contains(note));
        QVERIFY(panel.transcriptText().endsWith(QStringLiteral("Yes. The implant step ▍")));
        feedPiece(panel, QStringLiteral(" cannot predict"));
        panel.addNote(QStringLiteral("A second note."));
        feedPiece(panel, QStringLiteral(" channelling."));
        // (Drawn from the note on: as drawn whole.)
        const QString part = drawn(panel.transcript()->document());
        panel.renderNow(true);
        QCOMPARE(part, drawn(panel.transcript()->document()));
        const QString text = panel.transcriptText();
        QCOMPARE(text.count(QStringLiteral("Yes. The implant step")), 1);
        QVERIFY(text.endsWith(QStringLiteral("Yes. The implant step cannot predict channelling. ▍")));
        QVERIFY(text.indexOf(QStringLiteral("An earlier reply.")) < text.indexOf(note));
        QVERIFY(text.indexOf(note) < text.indexOf(QStringLiteral("A second note.")));
        QVERIFY(text.indexOf(QStringLiteral("A second note.")) < text.indexOf(QStringLiteral("Yes. The implant step")));
        // Finished: in the reply's place, still once.
        feedReply(panel, QStringLiteral("Yes. The implant step cannot predict channelling, so I wrote one."));
        const QString after = panel.transcriptText();
        QCOMPARE(after.count(QStringLiteral("Yes. The implant step")), 1);
        QVERIFY(!after.contains(QStringLiteral("▍")));
        QVERIFY(after.trimmed().endsWith(QStringLiteral("so I wrote one.")));
        // A note after it: below it, as before.
        panel.addNote(QStringLiteral("A note after."));
        panel.renderNow();
        QVERIFY(panel.transcriptText().indexOf(QStringLiteral("so I wrote one.")) < panel.transcriptText().indexOf(QStringLiteral("A note after.")));
    }

    // A selection elsewhere: what is drawn after it, or drawn again, leaves it.
    void aSelectionStaysAsTheConversationIsDrawn()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "replydrawn");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        QTextBrowser* view = panel.transcript();
        feedReply(panel, QStringLiteral("The first reply."));
        // Up to the end of all there is: not on with what comes after.
        QVERIFY(choose(view, "first", "reply."));
        QCOMPARE(view->textCursor().selectionEnd(), view->document()->characterCount() - 1);
        feedReply(panel, QStringLiteral("The second reply."));
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("first reply."));
        panel.addNote(QStringLiteral("A note after it."));
        panel.renderNow();
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("first reply."));
        // In what is drawn again whole (another look, say): the same text.
        panel.renderNow(true);
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("first reply."));
        // Backwards too: the anchor where it was.
        QTextCursor back = view->document()->find(QStringLiteral("second"));
        const int s = back.selectionStart(), e = back.selectionEnd();
        back.setPosition(e);
        back.setPosition(s, QTextCursor::KeepAnchor);
        view->setTextCursor(back);
        panel.renderNow(true);
        QCOMPARE(view->textCursor().anchor(), e);
        QCOMPARE(view->textCursor().position(), s);
        // Into a reply whose words are written over: nothing selected, not
        // all that came after it.
        feedPiece(panel, QStringLiteral("Written at first"), true);
        QVERIFY(choose(view, "second", "at first"));
        feedReply(panel, QStringLiteral("Other words altogether."));
        QVERIFY(!view->textCursor().hasSelection());
        // The mark of that reply gone with it: nothing kept short by it.
        feedReply(panel, QStringLiteral("A later reply."));
        QVERIFY(choose(view, "later", "reply."));
        feedReply(panel, QStringLiteral("One after it."));
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("later reply."));
        // Gone from the conversation: nothing selected - no stray selection.
        panel.newConversation();
        panel.renderNow();
        QVERIFY(!view->textCursor().hasSelection());
        // Sideways too: a formula wider than the view, scrolled along.
        panel.newConversation();
        feedReply(panel, QStringLiteral("Wide:\n\n$$") + QStringLiteral("x+").repeated(120) + QStringLiteral("x$$\n\nleft right"));
        feedPiece(panel, QStringLiteral("Written now"), true);
        QScrollBar* across = view->horizontalScrollBar();
        QTRY_VERIFY(across->maximum() > 100);
        QVERIFY(choose(view, "right", "right"));
        across->setValue(40);
        feedPiece(panel, QStringLiteral(" and more"));
        QCOMPARE(across->value(), 40);
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("right"));
        panel.newConversation();
        // Out of sight in the reply being written, the view following its
        // end: on it goes, following.
        {
            QString rows;
            for (int i = 0; i < 200; ++i) rows += QStringLiteral("Line%1\n\n").arg(i);
            feedPiece(panel, rows, true);
            QVERIFY(choose(view, "Line3", "Line3"));
            QScrollBar* down = view->verticalScrollBar();
            down->setValue(down->maximum());
            QVERIFY(panel.followsTheEnd());
            feedPiece(panel, QStringLiteral("More\n\nAnd more\n\nAnd yet more"));
            QVERIFY(panel.followsTheEnd());
            QCOMPARE(down->value(), down->maximum());
            QCOMPARE(view->textCursor().selectedText(), QStringLiteral("Line3"));
            panel.newConversation();
        }
        // A view scrolled up stays where it is, what is selected in the
        // reply being written out of its sight.
        QString many;
        for (int i = 0; i < 200; ++i) many += QStringLiteral("Row%1\n\n").arg(i);
        feedPiece(panel, many, true);
        QVERIFY(view->verticalScrollBar()->maximum() > 100);
        view->verticalScrollBar()->setValue(view->verticalScrollBar()->maximum() / 2);
        const int top = view->verticalScrollBar()->value();
        QVERIFY(!panel.followsTheEnd());
        QVERIFY(choose(view, "Row3", "Row3"));   // (out of sight: Qt would bring it in)
        view->verticalScrollBar()->setValue(top);
        feedPiece(panel, QStringLiteral(" and more"));
        QCOMPARE(view->verticalScrollBar()->value(), top);
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("Row3"));
    }

    // Selected with the mouse, as a user does it.
    void aDragSelectsWhatReplyQuotes()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "replydrag");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        feedReply(panel, QStringLiteral("Both batches are running.\n\nThe second paragraph."));
        QTextBrowser* view = panel.transcript();
        const QTextCursor from = view->document()->find(QStringLiteral("batches"));
        const QTextCursor to = view->document()->find(QStringLiteral("second"));
        QTextCursor a(view->document()), z(view->document());
        a.setPosition(from.selectionStart());
        z.setPosition(to.selectionEnd());
        const QPoint start = view->cursorRect(a).center(), end = view->cursorRect(z).center();
        QTest::mousePress(view->viewport(), Qt::LeftButton, Qt::NoModifier, start);
        QTest::mouseMove(view->viewport(), (start + end) / 2);
        QTest::mouseMove(view->viewport(), end);
        QTest::mouseRelease(view->viewport(), Qt::LeftButton, Qt::NoModifier, end);
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("batches are running.\u2029The second"));
        rightClick(view->viewport(), end, "Reply");
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("> batches are running.\n>\n> The second\n\n"));

        // In a reply being written, pieces coming along the drag: from where
        // it was pressed to where it is let go.
        feedPiece(panel, QStringLiteral("Streamed words being written"), true);
        const auto place = [view](const QString& word, bool atEnd) {
            const QTextCursor found = view->document()->find(word);
            QTextCursor c(view->document());
            c.setPosition(atEnd ? found.selectionEnd() : found.selectionStart());
            return view->cursorRect(c).center();
        };
        const QPoint press = place(QStringLiteral("words"), false);
        QTest::mouseMove(view->viewport(), press + QPoint(0, 40));   // (no double click)
        QTest::mousePress(view->viewport(), Qt::LeftButton, Qt::NoModifier, press);
        feedPiece(panel, QStringLiteral(" still"));   // (pressed: no selection yet)
        QTest::mouseMove(view->viewport(), place(QStringLiteral("being"), true));
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("words being"));
        feedPiece(panel, QStringLiteral(" more"));
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("words being"));
        const QPoint let = place(QStringLiteral("written"), true);
        QTest::mouseMove(view->viewport(), let);
        QTest::mouseRelease(view->viewport(), Qt::LeftButton, Qt::NoModifier, let);
        QCOMPARE(view->textCursor().selectedText(), QStringLiteral("words being written"));
        panel.composer()->clear();
        rightClick(view->viewport(), let, "Reply");
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("> words being written\n\n"));
    }

    // Copy and Select All in the same menu, as before.
    void copyAndSelectAllStayBesideReply()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "replycopy");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        feedReply(panel, QStringLiteral("Both batches are running.\n\nSee [the docs](https://example.com/docs) here."));
        QTextBrowser* view = panel.transcript();
        QVERIFY(choose(view, "batches", "running"));
        QApplication::clipboard()->setText(QStringLiteral("before"));
        rightClick(view->viewport(), onSelection(view), "Copy");
        QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("batches are running"));
        QCOMPARE(panel.composer()->toPlainText(), QString());
        rightClick(view->viewport(), onSelection(view), "Select All");
        QCOMPARE(view->textCursor().selectionStart(), 0);
        QCOMPARE(view->textCursor().selectionEnd(), view->document()->characterCount() - 1);
        QCOMPARE(panel.composer()->toPlainText(), QString());
        // Copy Link Location on a link.
        const QPoint link = view->cursorRect(view->document()->find(QStringLiteral("the docs"))).center();
        QApplication::clipboard()->setText(QStringLiteral("before"));
        const QStringList items = rightClick(view->viewport(), link, "Copy Link Location");
        QCOMPARE(items, QStringList({"Reply", "Copy", "Copy Link Location", "Select All"}));
        QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("https://example.com/docs"));
    }

    // Copy Link Location: of the link under the pointer, however far the
    // conversation is scrolled, and none where there is none.
    void copyLinkLocationIsOfTheLinkUnderThePointer()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "linkunder");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        QString markdown = QStringLiteral("See [the first docs](https://example.com/first) here.\n\n");
        for (int i = 0; i < 100; ++i) markdown += QStringLiteral("Row %1\n\n").arg(i);
        markdown += QStringLiteral("See [the last docs](https://example.com/last) here.\n\nThe end.");
        feedReply(panel, markdown);
        QTextBrowser* view = panel.transcript();
        QWidget* port = view->viewport();
        QClipboard* clipboard = QApplication::clipboard();
        const auto on = [view](const QString& words) { return view->cursorRect(view->document()->find(words)).center() - QPoint(3, 0); };
        const QStringList off{"Copy (off)", "Copy Link Location (off)", "Select All"};
        const QStringList able{"Copy (off)", "Copy Link Location", "Select All"};
        // Not scrolled.
        view->verticalScrollBar()->setValue(0);
        const QPoint first = on(QStringLiteral("the first docs"));
        QCOMPARE(view->anchorAt(first), QStringLiteral("https://example.com/first"));
        clipboard->setText(QStringLiteral("before"));
        QCOMPARE(rightClick(port, first, "Copy Link Location"), able);
        QCOMPARE(clipboard->text(), QStringLiteral("https://example.com/first"));
        // Scrolled down: the link there, whichever it is.
        view->verticalScrollBar()->setValue(view->verticalScrollBar()->maximum());
        const QPoint last = on(QStringLiteral("the last docs"));
        QVERIFY(port->rect().contains(last));
        clipboard->setText(QStringLiteral("before"));
        QCOMPARE(rightClick(port, last, "Copy Link Location"), able);
        QCOMPARE(clipboard->text(), QStringLiteral("https://example.com/last"));
        // Where the first would be were it not scrolled: on no link now.
        QVERIFY(view->anchorAt(first).isEmpty());
        QCOMPARE(rightClick(port, first), off);
        // Scrolled along: a link further on in its line than the view has
        // gone, beside a formula wider than the view.
        panel.newConversation();
        feedReply(panel, QStringLiteral("Wide:\n\n$$") + QStringLiteral("x+").repeated(120)
                             + QStringLiteral("x$$\n\nSome words in front of the link, all on their way to [it](https://example.com/along), and on."));
        QScrollBar* across = view->horizontalScrollBar();
        QTRY_VERIFY(across->maximum() > 200);
        const auto inTheLink = [view] {   // (between its two letters)
            QTextCursor c = view->document()->find(QStringLiteral("it,"));
            c.setPosition(c.selectionStart() + 1);
            return view->cursorRect(c).center();
        };
        // (Taking it 40 pixels from the view's edge: at that place of the
        // document, words in front of it.)
        across->setValue(inTheLink().x() - 40);
        QVERIFY(across->value() > 80);
        const QPoint along = inTheLink();
        QVERIFY2(port->rect().contains(along), qPrintable(QString::number(along.x())));
        QCOMPARE(view->anchorAt(along), QStringLiteral("https://example.com/along"));
        clipboard->setText(QStringLiteral("before"));
        QCOMPARE(rightClick(port, along, "Copy Link Location"), able);
        QCOMPARE(clipboard->text(), QStringLiteral("https://example.com/along"));
        // The same right to left, where a scroll bar counts from the other end.
        view->setLayoutDirection(Qt::RightToLeft);
        QTRY_VERIFY(across->maximum() > 200);
        across->setValue(0);
        across->setValue(across->maximum() - (inTheLink().x() - 40));
        const QPoint mirrored = inTheLink();
        QVERIFY2(port->rect().contains(mirrored), qPrintable(QString::number(mirrored.x())));
        QCOMPARE(view->anchorAt(mirrored), QStringLiteral("https://example.com/along"));
        const std::unique_ptr<QMenu> menu = panel.transcriptMenu(mirrored);
        QVERIFY(menu->actions().value(1) != nullptr);
        QCOMPARE(menu->actions().value(1)->text().remove(QLatin1Char('&')), QStringLiteral("Copy Link Location"));
        QVERIFY(menu->actions().value(1)->isEnabled());
        view->setLayoutDirection(Qt::LeftToRight);
    }

    // A reply's first block as its Markdown has it, whatever it opens with.
    void aReplyOpensAsItsMarkdownHasIt()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "replyopens");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        QTextBrowser* view = panel.transcript();
        QTextDocument* doc = view->document();
        // A conversation of that reply: the block its words are in.
        const auto opening = [&panel, doc](const QString& markdown, const QString& words) {
            panel.newConversation();
            feedReply(panel, markdown);
            return doc->find(words, 0, QTextDocument::FindCaseSensitively).block();
        };
        const auto caption = QStringLiteral("● Claude");
        // A plain paragraph, as it was: close under the caption, the next one
        // apart by its own margin.
        QTextBlock b = opening(QStringLiteral("Just words.\n\nMore words."), QStringLiteral("Just"));
        QCOMPARE(b.previous().text(), caption);
        QCOMPARE(b.blockFormat().topMargin(), 2.0);
        QCOMPARE(b.blockFormat().bottomMargin(), 0.0);
        QVERIFY(b.next().blockFormat().topMargin() > 0);
        // Fenced code: as the lines after it, on the same shade.
        b = opening(QStringLiteral("```\nfirst code line\nsecond code line\n```"), QStringLiteral("first code"));
        QVERIFY(b.blockFormat().hasProperty(QTextFormat::BlockCodeFence));
        QCOMPARE(b.blockFormat().background(), b.next().blockFormat().background());
        QCOMPARE(b.blockFormat().leftMargin(), b.next().blockFormat().leftMargin());
        QCOMPARE(b.blockFormat().topMargin(), 2.0);
        QCOMPARE(quoteOf(panel, "first code", "second code line"), QStringLiteral(">     first code line\n>     second code line\n\n"));
        // Indented code.
        b = opening(QStringLiteral("    indented first\n    indented second\n\nThen words."), QStringLiteral("indented first"));
        QVERIFY(b.blockFormat().hasProperty(QTextFormat::BlockCodeLanguage));
        QCOMPARE(b.blockFormat().background(), b.next().blockFormat().background());
        // A heading.
        b = opening(QStringLiteral("# A heading first\n\nThen words."), QStringLiteral("A heading"));
        QCOMPARE(b.blockFormat().headingLevel(), 1);
        // A quote: indented as its next paragraph is, with its bar beside it.
        b = opening(QStringLiteral("> quoted first\n>\n> quoted second\n\nThen words."), QStringLiteral("quoted first"));
        QCOMPARE(b.blockFormat().intProperty(QTextFormat::BlockQuoteLevel), 1);
        QCOMPARE(b.blockFormat().leftMargin(), b.next().blockFormat().leftMargin());
        QCOMPARE(b.blockFormat().topMargin(), 2.0);
        {
            QTextCursor words(b);
            const int middle = view->cursorRect(words).center().y();
            QList<QRectF> bars = qucs_s::markdown::QuoteBars::bars(view);
            QVERIFY(std::any_of(bars.cbegin(), bars.cend(), [middle](const QRectF& bar) { return bar.top() <= middle && middle <= bar.bottom(); }));
        }
        QCOMPARE(quoteOf(panel, "quoted first", "quoted second"), QStringLiteral("> > quoted first\n>\n> > quoted second\n\n"));
        // A rule: drawn, not an empty line.
        b = opening(QStringLiteral("---\n\nAfter the rule."), QStringLiteral("After the rule")).previous();
        QVERIFY(b.blockFormat().hasProperty(QTextFormat::BlockTrailingHorizontalRulerWidth));
        QCOMPARE(b.previous().text(), caption);
        // A list: its first item right under the caption, no empty line over it.
        b = opening(QStringLiteral("- item one\n- item two"), QStringLiteral("item one"));
        QVERIFY(b.textList() != nullptr);
        QCOMPARE(b.next().textList(), b.textList());
        QCOMPARE(b.previous().text(), caption);
        QCOMPARE(b.blockFormat().topMargin(), 2.0);
        QCOMPARE(quoteOf(panel, "item one", "item two"), QStringLiteral("> • item one\n> • item two\n\n"));
        b = opening(QStringLiteral("7. seven\n8. eight"), QStringLiteral("seven"));
        QCOMPARE(b.textList()->itemText(b), QStringLiteral("7."));
        QCOMPARE(b.previous().text(), caption);
        // A list of HTML's: the first block its first item, in Qt's reading.
        b = opening(QStringLiteral("<ul><li>html one</li><li>html two</li></ul>"), QStringLiteral("html one"));
        QVERIFY(b.textList() != nullptr);
        QCOMPARE(b.next().textList(), b.textList());
        // A table, display math: as they were.
        b = opening(QStringLiteral("| a | b |\n|---|---|\n| 1 | 2 |"), QStringLiteral("b"));
        QVERIFY(QTextCursor(b).currentTable() != nullptr);
        b = opening(QStringLiteral("$$E = mc^2$$\n\nThen words."), QStringLiteral("Then")).previous();
        QCOMPARE(b.blockFormat().alignment(), Qt::AlignHCenter);
        QCOMPARE(mathIn(doc).size(), 1);
        // Nothing to it yet: nothing goes, the mark of writing under the caption.
        panel.newConversation();
        feedPiece(panel, QStringLiteral("  "), true);
        QVERIFY2(panel.transcriptText().endsWith(caption + QStringLiteral("\n ▍")), qPrintable(panel.transcriptText()));
        // Being written: from its first piece, drawn in part as drawn whole.
        panel.newConversation();
        feedPiece(panel, QStringLiteral("```\nwriting first"), true);
        b = doc->find(QStringLiteral("writing first")).block();
        QVERIFY(b.blockFormat().hasProperty(QTextFormat::BlockCodeFence));
        feedPiece(panel, QStringLiteral("\nwriting second\n```\n\nThen words"));
        b = doc->find(QStringLiteral("writing first")).block();
        QVERIFY(b.blockFormat().hasProperty(QTextFormat::BlockCodeFence));
        const QTextBlockFormat inPart = b.blockFormat();
        const int countInPart = doc->blockCount();
        panel.renderNow(true);
        QCOMPARE(doc->find(QStringLiteral("writing first")).block().blockFormat(), inPart);
        QCOMPARE(doc->blockCount(), countInPart);
        // After a line of tools, no caption of its own: the same.
        panel.newConversation();
        const QJsonObject use{{"type", "tool_use"}, {"id", "t1"}, {"name", "Read"}, {"input", QJsonObject{{"file_path", "/work/one.cpp"}}}};
        const QJsonObject message{{"content", QJsonArray{use}}};
        panel.session()->handleLine(QJsonDocument(QJsonObject{{"type", "assistant"}, {"message", message}}).toJson(QJsonDocument::Compact));
        feedReply(panel, QStringLiteral("- after the tool\n- and on"));
        b = doc->find(QStringLiteral("after the tool")).block();
        QVERIFY(b.textList() != nullptr);
        QVERIFY2(b.previous().text().contains(QStringLiteral("Read")), qPrintable(b.previous().text()));
    }

    // Conversations in tabs: to the composer of the one it was chosen in.
    void replyGoesToTheTabItWasChosenIn()
    {
        ClaudeCodeTabs tabs;
        tabs.resize(640, 800);
        tabs.show();
        QVERIFY(QTest::qWaitForWindowExposed(&tabs));
        ClaudeCodePanel* first = tabs.current();
        ClaudeCodePanel* second = tabs.newConversation();
        QVERIFY(first != second && tabs.current() == second);
        first->composer()->setPlainText(QStringLiteral("first's draft"));
        second->composer()->setPlainText(QStringLiteral("second's draft"));
        feedReply(*first, QStringLiteral("Said in the first."));
        feedReply(*second, QStringLiteral("Said in the second."));
        QVERIFY(choose(first->transcript(), "Said", "first."));   // (selected behind, in the first)
        QVERIFY(choose(second->transcript(), "Said", "second."));
        rightClick(second->transcript()->viewport(), onSelection(second->transcript()), "Reply");
        QCOMPARE(second->composer()->toPlainText(), QStringLiteral("second's draft\n\n> Said in the second.\n\n"));
        QCOMPARE(first->composer()->toPlainText(), QStringLiteral("first's draft"));
        // The other in front: to its own.
        tabs.showConversation(first);
        QTRY_VERIFY(first->transcript()->isVisible());
        rightClick(first->transcript()->viewport(), onSelection(first->transcript()), "Reply");
        QCOMPARE(first->composer()->toPlainText(), QStringLiteral("first's draft\n\n> Said in the first.\n\n"));
        QCOMPARE(second->composer()->toPlainText(), QStringLiteral("second's draft\n\n> Said in the second.\n\n"));
        // Another tab brought forward while the menu is up: still its own.
        first->composer()->clear();
        ClaudeCodeTabs* all = &tabs;
        rightClick(first->transcript()->viewport(), onSelection(first->transcript()), "Reply", [all, second] { all->showConversation(second); });
        QCOMPARE(first->composer()->toPlainText(), QStringLiteral("> Said in the first.\n\n"));
        QCOMPARE(second->composer()->toPlainText(), QStringLiteral("second's draft\n\n> Said in the second.\n\n"));
    }

    // What a permission asks about can be selected too: quoted as well.
    void replyFromThePermissionCard()
    {
        skipWithoutShell();
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("replycard"));
        panel.session()->setProgram(script("writer", kWriter));
        QFile::remove(dir.filePath("answers"));   // (an earlier test's)
        panel.resize(640, 800);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        panel.composer()->setPlainText(QStringLiteral("Write it"));
        panel.sendComposer();
        QTRY_VERIFY_WITH_TIMEOUT(panel.permissionCard()->isVisible(), 10000);
        auto* detail = panel.permissionCard()->findChild<QPlainTextEdit*>(QStringLiteral("claudeCardDetail"));
        auto* subject = panel.permissionCard()->findChild<QLabel*>(QStringLiteral("claudeCardSubject"));
        QVERIFY(detail != nullptr && subject != nullptr);
        QTRY_VERIFY(subject->isVisible());
        QPlainTextEdit* composer = panel.composer();
        // The subject: its own two items as before, and Reply when selected.
        const QPoint on(4, subject->height() / 2);
        QCOMPARE(rightClick(subject, on), QStringList({"Copy (off)", "Select All"}));
        QVERIFY(!subject->hasSelectedText());
        subject->setSelection(0, 3);
        const QString three = subject->selectedText();
        QCOMPARE(rightClick(subject, on), QStringList({"Reply", "Copy", "Select All"}));
        QApplication::clipboard()->setText(QStringLiteral("before"));
        rightClick(subject, on, "Copy");
        QCOMPARE(QApplication::clipboard()->text(), three);
        rightClick(subject, on, "Reply");
        QCOMPARE(composer->toPlainText(), QStringLiteral("> ") + three + QStringLiteral("\n\n"));
        rightClick(subject, on, "Select All");
        QCOMPARE(subject->selectedText(), subject->text());
        // Over two lines: two lines, in the quote and in what is copied.
        const QString wholeSubject = subject->text();
        subject->setText(QStringLiteral("line one\nline two"));
        subject->setSelection(5, 7);
        QCOMPARE(subject->selectedText(), QStringLiteral("one\u2029lin"));
        // (Copied first: Reply puts the focus in the composer, and a label that
        // loses the focus may lose its selection with it - on Linux it does,
        // and Copy was off there.)
        rightClick(subject, on, "Copy");
        QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("one\nlin"));
        composer->clear();
        rightClick(subject, on, "Reply");
        QCOMPARE(composer->toPlainText(), QStringLiteral("> one\n> lin\n\n"));
        subject->setText(wholeSubject);
        // The details: a line to a line, the box's own items under it.
        QVERIFY(detail->isVisible());
        composer->clear();
        detail->setPlainText(QStringLiteral("line one\n\n  line three\nline four"));   // (as a command of several lines shows)
        QTextCursor c = detail->textCursor();
        c.movePosition(QTextCursor::Start);
        c.movePosition(QTextCursor::Down, QTextCursor::KeepAnchor, 2);
        c.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
        detail->setTextCursor(c);
        const QPoint in = detail->cursorRect().center();
        const QStringList items = rightClick(detail->viewport(), in, "Reply");
        QCOMPARE(items.value(0), QStringLiteral("Reply"));
        QVERIFY(items.contains("Copy") && items.contains("Select All"));
        QCOMPARE(composer->toPlainText(), QStringLiteral("> line one\n>\n>   line three\n\n"));
        c.clearSelection();
        detail->setTextCursor(c);
        QVERIFY(!rightClick(detail->viewport(), in).contains("Reply"));
        // Nothing answered, nothing sent.
        QVERIFY(panel.permissionCard()->isVisible());
        QVERIFY(!QFile::exists(dir.filePath("answers")));
        panel.session()->reset();
    }

    // A picture and a selection: both entries; the picture named in a quote.
    void replyAboveTheUsualEntriesBesideOpenInViewer()
    {
        skipWithoutShell();
        const QString work = fresh("replyimage");
        const QString file = work + "/pic.png";
        QImage plot(120, 80, QImage::Format_RGB32);
        plot.fill(Qt::blue);
        QVERIFY(plot.save(file));
        ClaudeCodePanel panel;
        showForReply(panel, "replyimagework");
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        feedReply(panel, QStringLiteral("Before it.\n\n![the plot](%1)\n\nAfter it.").arg(QUrl::fromLocalFile(file).toString()));
        QTextBrowser* view = panel.transcript();
        QTextCursor at;
        for (QTextBlock b = view->document()->begin(); b.isValid() && at.isNull(); b = b.next())
            for (QTextBlock::iterator it = b.begin(); !it.atEnd(); ++it)
                if (it.fragment().charFormat().isImageFormat()) {
                    at = QTextCursor(view->document());
                    at.setPosition(it.fragment().position() + 1);
                    break;
                }
        QVERIFY(!at.isNull());
        const QRect box = view->cursorRect(at);
        const QPoint on(std::max(0, box.center().x() - 20), box.center().y());
        QCOMPARE(panel.imageAt(on), file);
        QVERIFY(choose(view, "Before", "After"));
        const QStringList items = rightClick(view->viewport(), on, "Reply");
        QCOMPARE(items, QStringList({"Open in Viewer", "Reply", "Copy", "Copy Link Location (off)", "Select All"}));
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("> Before it.\n>\n> ![the plot](%1)\n>\n> After\n\n").arg(file));
        const std::unique_ptr<QMenu> menu = panel.transcriptMenu(on);
        QCOMPARE(menu->actions().value(0)->objectName(), QStringLiteral("claudeOpenImage"));
        QVERIFY(menu->actions().value(1)->isSeparator());
        QCOMPARE(menu->actions().value(2)->objectName(), QStringLiteral("claudeReply"));
        QVERIFY(menu->actions().value(3)->isSeparator());
        // A prompt's picture: its file, no name but that.
        panel.composer()->setPlainText(QStringLiteral("See this"));
        QVERIFY(panel.attachImageFiles({file}));
        panel.sendComposer();
        panel.renderNow();
        QTRY_VERIFY_WITH_TIMEOUT(!panel.session()->isBusy(), 10000);
        panel.renderNow();
        QCOMPARE(quoteOf(panel, "See", "this"), QStringLiteral("> See this\n\n"));
        const QTextCursor said = view->document()->find(QStringLiteral("See this"));
        QTextCursor c(view->document());
        c.setPosition(said.selectionStart());
        c.movePosition(QTextCursor::NextBlock);
        c.movePosition(QTextCursor::EndOfBlock);
        c.setPosition(said.selectionStart(), QTextCursor::KeepAnchor);
        view->setTextCursor(c);
        panel.composer()->clear();
        rightClick(view->viewport(), onSelection(view), "Reply");
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("> See this\n>\n> ![](%1)\n\n").arg(file));
    }

    void imagesDroppedAreShownToClaude()
    {
        const QString work = fresh("dropwork");
        const QString cache = fresh("dropcache");
        qputenv("QUCS_CACHE_DIR", cache.toUtf8());
        QImage plot(300, 120, QImage::Format_RGB32);
        plot.fill(Qt::white);
        for (int x = 0; x < 300; ++x) plot.setPixel(x, 60 + int(40 * std::sin(x / 20.0)), qRgb(0, 0, 200));
        QVERIFY(plot.save(work + "/plot.png"));
        QImage big(2400, 1600, QImage::Format_RGB32);   // (noise: too large for the API as a PNG)
        QRandomGenerator noise(7);
        for (int y = 0; y < big.height(); ++y) {
            auto* line = reinterpret_cast<quint32*>(big.scanLine(y));
            for (int x = 0; x < big.width(); ++x) line[x] = 0xff000000u | (noise.generate() & 0xffffffu);
        }
        QVERIFY(big.save(work + "/big.png"));
        QFile notes(work + "/notes.sch");
        QVERIFY(notes.open(QIODevice::WriteOnly) && notes.write("<Qucs Schematic 1.0>\n") > 0);
        notes.close();

        // As Claude is given them: a PNG as it is; the noise as a JPEG of
        // 2000 pixels, within the limit; a schematic no image.
        QString type, why;
        QFile plotFile(work + "/plot.png");
        QVERIFY(plotFile.open(QIODevice::ReadOnly));
        QCOMPARE(qucs_s::claude::imageForClaude(work + "/plot.png", &type), plotFile.readAll());
        QCOMPARE(type, QStringLiteral("image/png"));
        const QByteArray smaller = qucs_s::claude::imageForClaude(work + "/big.png", &type);
        QCOMPARE(type, QStringLiteral("image/jpeg"));
        QVERIFY(smaller.size() <= 3932160 && !smaller.isEmpty());
        QCOMPARE(QImage::fromData(smaller).size(), QSize(2000, 1333));
        QVERIFY(qucs_s::claude::imageForClaude(work + "/notes.sch", &type, &why).isEmpty() && why.contains("notes.sch"));
        // An SVG whose <use> references ask for more than is drawn here is
        // not sent, and at once: QtSvg would expand every one of them as it
        // read.
        {
            QByteArray defs = "<rect id='r0' width='1' height='1'/>";
            for (int i = 1; i <= 15; ++i) {
                defs += "<g id='r" + QByteArray::number(i) + "'>";
                for (int k = 0; k < 4; ++k) defs += "<use xlink:href='#r" + QByteArray::number(i - 1) + "'/>";
                defs += "</g>";
            }
            QFile bomb(work + "/bomb.svg");
            QVERIFY(bomb.open(QIODevice::WriteOnly));
            bomb.write("<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' width='100' height='100'>"
                       "<defs>" + defs + "</defs><use xlink:href='#r15'/></svg>");
            bomb.close();
            QElapsedTimer clock;
            clock.start();
            QVERIFY(qucs_s::claude::imageForClaude(work + "/bomb.svg", &type, &why).isEmpty());
            QVERIFY2(why.contains("<use>"), qPrintable(why));
            QVERIFY2(clock.elapsed() < 10000, qPrintable(QString::number(clock.elapsed())));
        }
        QCOMPARE(qucs_s::claude::promptContent("words", {}).toString(), QStringLiteral("words"));

        ClaudeCodePanel panel;
        panel.setDefaultDirectory(work);
        panel.resize(440, 700);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        QVERIFY(!panel.imageStrip()->isVisible());
        // Files dropped on the box: the image taken, the schematic not, no
        // name put in as text.
        QMimeData files;
        files.setUrls({QUrl::fromLocalFile(work + "/plot.png"), QUrl::fromLocalFile(work + "/notes.sch")});
        QDragEnterEvent enter(QPoint(10, 10), Qt::CopyAction, &files, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(panel.composer()->viewport(), &enter);
        QVERIFY(enter.isAccepted());
        QDropEvent drop(QPointF(10, 10), Qt::CopyAction, &files, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(panel.composer()->viewport(), &drop);
        QVERIFY(drop.isAccepted());
        QCOMPARE(panel.attachedImages(), QStringList{work + "/plot.png"});
        QVERIFY(panel.composer()->toPlainText().isEmpty());
        QVERIFY(panel.imageStrip()->isVisible());
        QCOMPARE(panel.imageStrip()->findChildren<QFrame*>("claudeImage").size(), 1);
        QVERIFY(panel.sendButton()->isEnabled());   // (an image alone may be sent)
        // The same file again: once. Another on the conversation: taken.
        QCoreApplication::sendEvent(panel.composer()->viewport(), &drop);
        QCOMPARE(panel.attachedImages().size(), 1);
        QImage dot(40, 40, QImage::Format_RGB32);
        dot.fill(Qt::darkMagenta);
        QVERIFY(dot.save(work + "/dot.jpg"));
        QMimeData another;
        another.setUrls({QUrl::fromLocalFile(work + "/dot.jpg")});
        QDragEnterEvent onViewEnter(QPoint(30, 30), Qt::CopyAction, &another, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(panel.transcript()->viewport(), &onViewEnter);
        QVERIFY(onViewEnter.isAccepted());
        QDropEvent onView(QPointF(30, 30), Qt::CopyAction, &another, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(panel.transcript()->viewport(), &onView);
        QCOMPARE(panel.attachedImages(), (QStringList{work + "/plot.png", work + "/dot.jpg"}));
        panel.removeAttachedImage(1);
        QCOMPARE(panel.attachedImages().size(), 1);
        // A schematic alone: not taken - on the conversation not even let
        // in (no drop there but an image's).
        QMimeData schematic;
        schematic.setUrls({QUrl::fromLocalFile(work + "/notes.sch")});
        QDragEnterEvent other(QPoint(10, 10), Qt::CopyAction, &schematic, Qt::LeftButton, Qt::NoModifier);
        other.ignore();
        QCoreApplication::sendEvent(panel.transcript()->viewport(), &other);
        QVERIFY(!other.isAccepted());
        QVERIFY(!panel.attachImages(&schematic));
        // A PDF neither (Qt reads its first page as a picture: not all of it).
        {
            QPdfWriter pdf(work + "/paper.pdf");
            QPainter p(&pdf);
            p.drawText(100, 100, "a page");
        }
        QVERIFY(QImageReader(work + "/paper.pdf").canRead() || !QImageReader::supportedImageFormats().contains("pdf"));
        QVERIFY(!panel.attachImageFiles({work + "/paper.pdf"}));
        // A screenshot pasted: kept as a PNG in the cache, as it was.
        QImage shot(64, 48, QImage::Format_RGB32);
        shot.fill(qRgb(255, 0, 0));
        QApplication::clipboard()->setImage(shot);
        panel.composer()->setFocus();
        QTest::keyClick(panel.composer(), Qt::Key_V, Qt::ControlModifier);
        QCOMPARE(panel.attachedImages().size(), 2);
        const QString pasted = panel.attachedImages().at(1);
        QVERIFY2(pasted.startsWith(cache + "/claude-images/") && pasted.endsWith(".png"), qPrintable(pasted));
        QCOMPARE(QImage(pasted).size(), QSize(64, 48));
        QCOMPARE(QImage(pasted).pixel(3, 3), qRgb(255, 0, 0));
        QVERIFY(panel.composer()->toPlainText().isEmpty());
        // Text with a picture of itself (a spreadsheet's cells copied): text.
        auto* cells = new QMimeData;
        cells->setText("A1 B1");
        QImage table(30, 12, QImage::Format_RGB32);
        table.fill(Qt::darkGreen);
        cells->setImageData(table);
        QApplication::clipboard()->setMimeData(cells);
        QTest::keyClick(panel.composer(), Qt::Key_V, Qt::ControlModifier);
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("A1 B1"));
        QCOMPARE(panel.attachedImages().size(), 2);
        panel.composer()->clear();
        // Text pasted: text.
        QApplication::clipboard()->setText("What does the plot show?");
        QTest::keyClick(panel.composer(), Qt::Key_V, Qt::ControlModifier);
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("What does the plot show?"));
        QCOMPARE(panel.attachedImages().size(), 2);
        // Its × takes the screenshot off; the noise attached.
        QList<QToolButton*> removes = panel.imageStrip()->findChildren<QToolButton*>("claudeImageRemove");
        QCOMPARE(removes.size(), 2);
        removes.last()->click();
        QCOMPARE(panel.attachedImages(), QStringList{work + "/plot.png"});
        QVERIFY(panel.attachImageFiles({work + "/big.png"}));
        QCOMPARE(panel.imageStrip()->findChildren<QFrame*>("claudeImage").size(), 2);

#ifndef Q_OS_WIN   // (the fake claude is a shell script)
        // Sent: each image's block, then the text with their files said.
        QFile::remove(dir.filePath("prompts"));
        panel.session()->setProgram(script("writer", kWriter));
        panel.sendComposer();
        // (A shell started and two images encoded: 10.45 s with this Mac's
        // processors all kept busy, past the 10 s it had.)
        QTRY_VERIFY_WITH_TIMEOUT(read(dir.filePath("prompts")).contains("plot show"), 30000);
        const QJsonObject message = QJsonDocument::fromJson(read(dir.filePath("prompts")).section('\n', 0, 0).toUtf8()).object();
        const QJsonArray content = message.value("message").toObject().value("content").toArray();
        QCOMPARE(content.size(), 3);
        const QJsonObject first = content.at(0).toObject(), second = content.at(1).toObject(), text = content.at(2).toObject();
        QCOMPARE(first.value("type").toString(), QStringLiteral("image"));
        QCOMPARE(first.value("source").toObject().value("type").toString(), QStringLiteral("base64"));
        QCOMPARE(first.value("source").toObject().value("media_type").toString(), QStringLiteral("image/png"));
        plotFile.seek(0);
        QCOMPARE(QByteArray::fromBase64(first.value("source").toObject().value("data").toString().toLatin1()), plotFile.readAll());
        QCOMPARE(second.value("source").toObject().value("media_type").toString(), QStringLiteral("image/jpeg"));
        QCOMPARE(QImage::fromData(QByteArray::fromBase64(second.value("source").toObject().value("data").toString().toLatin1())).width(), 2000);
        QCOMPARE(text.value("type").toString(), QStringLiteral("text"));
        QVERIFY(text.value("text").toString().startsWith("What does the plot show?"));
        QVERIFY2(text.value("text").toString().contains("(2 images attached, from: " + QDir::toNativeSeparators(work + "/plot.png")),
                 qPrintable(text.value("text").toString()));
        QVERIFY(panel.attachedImages().isEmpty() && !panel.imageStrip()->isVisible());
        // In its line: the two, small; its text the words alone.
        panel.renderNow();
        const auto pictures = [](QTextDocument* doc) {
            QList<QTextImageFormat> out;
            for (QTextBlock b = doc->begin(); b.isValid(); b = b.next())
                for (QTextBlock::iterator it = b.begin(); !it.atEnd(); ++it)
                    if (it.fragment().charFormat().isImageFormat()) out << it.fragment().charFormat().toImageFormat();
            return out;
        };
        QList<QTextImageFormat> shown = pictures(panel.transcript()->document());
        QCOMPARE(shown.size(), 2);
        QCOMPARE(shown.at(0).name(), QUrl::fromLocalFile(work + "/plot.png").toString());
        QCOMPARE(shown.at(0).width(), 240.0);
        QVERIFY(shown.at(1).width() <= 240 && shown.at(1).height() <= 180);
        QVERIFY(!panel.transcriptText().contains("images attached"));
        // Kept with the conversation, and back; in its export.
        ClaudeCodePanel again;
        again.setDefaultDirectory(work);
        again.restoreConversation(panel.conversationJson());
        again.renderNow();
        QCOMPARE(pictures(again.transcript()->document()).size(), 2);
        // Edited: its images back in the box with its text; cancelled, gone.
        QVERIFY(panel.editPrompt(0));
        QCOMPARE(panel.attachedImages(), (QStringList{work + "/plot.png", work + "/big.png"}));
        panel.cancelEdit();
        QVERIFY(panel.attachedImages().isEmpty());
        panel.session()->stop();
        QTRY_VERIFY(!panel.session()->isBusy());
        panel.session()->reset();
#endif
        qunsetenv("QUCS_CACHE_DIR");
    }

    // What is dropped on the composer that is not an image goes in where it
    // was dropped: a file as its path, not its URL; a link as it is; text as
    // it is - again and again, nothing else between. (Put in by the panel:
    // Qt's own insertion of a dropped URL read a line it had not laid out, in
    // a box whose scroll bar had just come - the dock's fuzz, seed 300, step
    // 217, at an 18-point font; a crash this test does not reproduce, its
    // geometry being the fonts'.)
    void filesDroppedOnTheComposerAreTheirPaths()
    {
        const QString work = fresh("dropped");
        QFile notes(work + "/notes.txt");
        QVERIFY(notes.open(QIODevice::WriteOnly));
        notes.write("text\n");
        notes.close();
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(work);
        panel.resize(420, 700);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        const auto dropped = [&panel](const QMimeData& data) {
            QDragEnterEvent enter(QPoint(4, 4), Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(panel.composer()->viewport(), &enter);
            QDropEvent drop(QPointF(4, 4), Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(panel.composer()->viewport(), &drop);
            QCoreApplication::processEvents();
            return drop.isAccepted();
        };
        QMimeData files;
        files.setUrls({QUrl::fromLocalFile(work + "/notes.txt"), QUrl::fromLocalFile(work), QUrl("https://example.com/page")});
        const QString expected = QDir::toNativeSeparators(work + "/notes.txt") + "\n" + QDir::toNativeSeparators(work) + "\nhttps://example.com/page";
        for (int i = 0; i < 3; ++i) {
            panel.composer()->clear();
            QVERIFY(dropped(files));
            QCOMPARE(panel.composer()->toPlainText(), expected);
        }
        QVERIFY(panel.attachedImages().isEmpty());
        // Text as it is, where it was dropped (the box's start).
        panel.composer()->setPlainText("after");
        QMimeData words;
        words.setText("before ");
        QVERIFY(dropped(words));
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("before after"));
    }

    // Long texts the dock is given - a permission for a file of a long path,
    // its four buttons, a question with a long URL in it, long choices and a
    // field's long title, six images attached - leave it as narrow at its
    // least as with none of them. (A QLabel asks for its longest word's width
    // and a row for all its buttons' and pictures': the dock fuzzed on 3
    // November was up to 8,741 pixels wide at its least.)
    // A long line of code wraps at the view's width, and nothing sideways is
    // left of it (a reply's code line took the whole conversation sideways,
    // every line cut off at the left).
    void aLongCodeLineWrapsAndStaysOneLine()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "codewraps");
        panel.resize(420, 700);
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        QTextBrowser* view = panel.transcript();
        QTextDocument* doc = view->document();
        const auto settle = [] {
            QCoreApplication::processEvents();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
            QCoreApplication::processEvents();
        };
        // Every line of the conversation within the view, its text as far as
        // the page's right edge at the most.
        const auto widest = [doc] {
            qreal most = 0;
            for (QTextBlock b = doc->begin(); b.isValid(); b = b.next())
                for (int i = 0; i < b.layout()->lineCount(); ++i) most = std::max(most, b.layout()->position().x() + b.layout()->lineAt(i).x() + b.layout()->lineAt(i).naturalTextWidth());
            return most;
        };
        // (Laid out first: Qt lays out lazily, and a block not yet laid out has no lines.)
        const auto block = [doc](const QString& word) {
            const QTextBlock b = doc->find(word, 0, QTextDocument::FindCaseSensitively).block();
            doc->documentLayout()->blockBoundingRect(b);
            return b;
        };
        const QString said = QStringLiteral("launchctl setenv SPICE_LIB_DIR \"/opt/qucs-models Shared/ngspice-osdi-release-2026-11/bin/macos/apple-silicon\"");
        const QString path = QLatin1Char('/') + QStringLiteral("segment/").repeated(40);
        const QString solid(400, QLatin1Char('x'));
        // From the start of the block \a first is in to the end of the one \a last is
        // in, chosen and copied. (By position: words that repeat are found early.)
        const auto copied = [view, doc, &block](const QString& first, const QString& last) {
            const QTextBlock to = block(last);
            QTextCursor c(doc);
            c.setPosition(block(first).position());
            c.setPosition(to.position() + to.length() - 1, QTextCursor::KeepAnchor);
            view->setTextCursor(c);
            view->copy();
            return QApplication::clipboard()->text();
        };

        // The same whichever way the line comes.
        const QList<std::tuple<QString, QString, QString>> kinds{
            {"without a language", "```\n" + said + "\n```", said},
            {"with a language", "```bash\n" + said + "\n```", said},
            {"among other lines", "```\nshort first\n" + said + "\nshort last\n```", said},
            {"no spaces at all", "```\n" + solid + "\n```", solid},
            {"a long path", "```\n" + path + "\n```", path},
            {"in a list", "- an item\n\n  ```\n  " + said + "\n  ```\n", said},
            {"in a quote", "> ```\n> " + said + "\n> ```\n", said},
            {"indented code", "    " + said + "\n", said},
        };
        for (const auto& [name, markdown, line] : kinds) {
            panel.newConversation();
            feedReply(panel, markdown);
            settle();
            const QByteArray what = name.toUtf8();
            QVERIFY2(view->horizontalScrollBar()->maximum() == 0, what.constData());
            QVERIFY2(widest() <= view->viewport()->width(), what.constData());
            const QTextBlock b = block(line.left(12));
            // One line of the text still, on as many of the view's as it takes.
            QVERIFY2(b.text() == line, what.constData());
            QVERIFY2(b.layout()->lineCount() > 1, what.constData());
            // Code still: its font, its shade, what it is known by.
            QVERIFY2(b.begin().fragment().charFormat().font().family() == QFontDatabase::systemFont(QFontDatabase::FixedFont).family(), what.constData());
            QVERIFY2(b.blockFormat().background().style() != Qt::NoBrush, what.constData());
            QVERIFY2(b.blockFormat().hasProperty(QTextFormat::BlockCodeLanguage), what.constData());
            // Copied as it was written, with no line breaks put in.
            QVERIFY2(copied(line.left(12), line.left(12)) == line, what.constData());
            // (Copied with the block whole, to a program that takes Markdown too:
            // a fence's line whole in it. A part of a block has no format to go
            // by, nor indented code a fence, and Qt's writer wraps those at 80
            // columns as a paragraph. It did before; the plain text is whole.)
            view->selectAll();
            view->copy();
            QVERIFY2(QApplication::clipboard()->text().contains(line), what.constData());
            if (b.blockFormat().hasProperty(QTextFormat::BlockCodeFence))
                QVERIFY2(QApplication::clipboard()->mimeData()->data("text/markdown").contains(line.toUtf8()), what.constData());
            QTextCursor none = view->textCursor();
            none.clearSelection();
            view->setTextCursor(none);
        }

        // As one of several lines, all of them wrapped, the copy theirs.
        panel.newConversation();
        feedReply(panel, "```\n" + said + "\n" + solid + "\n" + path + "\n```");
        settle();
        QCOMPARE(view->horizontalScrollBar()->maximum(), 0);
        QCOMPARE(copied(said.left(12), path.left(12)), QString(said + "\n" + solid + "\n" + path));
        // Reply quotes it whole, one line of the quote: as words alone, and among
        // other lines as code, known by its fence though it wraps.
        QCOMPARE(quoteOf(panel, said.left(12), said.right(12)), QString("> " + said + "\n\n"));
        panel.newConversation();
        feedReply(panel, "```\n" + said + "\nshort after\n```");
        settle();
        QCOMPARE(quoteOf(panel, said.left(12), QStringLiteral("short after")), QString(">     " + said + "\n>     short after\n\n"));
        panel.composer()->clear();

        // Written piece by piece: wrapped at each.
        panel.newConversation();
        feedPiece(panel, "```\n" + said.left(60), true);
        feedPiece(panel, said.mid(60));
        settle();
        QCOMPARE(view->horizontalScrollBar()->maximum(), 0);
        QVERIFY(block(said.left(12)).layout()->lineCount() > 1);

        // Its indentation kept, on the line's first row, no empty row for it.
        // Spaces at its end take no room.
        const QString indented = QStringLiteral("        ") + solid;
        panel.newConversation();
        feedReply(panel, "```\n" + indented + "\nshort" + QString(500, QLatin1Char(' ')) + "\n```");
        settle();
        QCOMPARE(view->horizontalScrollBar()->maximum(), 0);
        QCOMPARE(block(QStringLiteral("xxx")).text(), indented);
        QVERIFY(block(QStringLiteral("xxx")).layout()->lineCount() > 0);
        QVERIFY(block(QStringLiteral("xxx")).layout()->lineAt(0).textLength() > 8);
        QCOMPARE(copied(QStringLiteral("xxx"), QStringLiteral("xxx")), indented);

        // Wrapped again as the dock is sized: on one row where there is room.
        panel.newConversation();
        feedReply(panel, "```\n" + said + "\n```");
        settle();
        const QTextBlock line = block(said.left(12));
        const int rows = line.layout()->lineCount();
        panel.resize(1600, 700);
        settle();
        QCOMPARE(line.layout()->lineCount(), 1);
        QCOMPARE(view->horizontalScrollBar()->maximum(), 0);
        panel.resize(420, 700);
        settle();
        QCOMPARE(line.layout()->lineCount(), rows);
        QCOMPARE(view->horizontalScrollBar()->maximum(), 0);
        QVERIFY(widest() <= view->viewport()->width());
        // On its shade all the way down, from above its first row to the room to
        // the right of its last, which ends short of the view's edge.
        const QRectF drawn = doc->documentLayout()->blockBoundingRect(line).translated(0, -view->verticalScrollBar()->value());
        const QImage seen = view->viewport()->grab().toImage();
        const qreal ratio = seen.devicePixelRatio();
        const QColor shade = line.blockFormat().background().color();
        // (Within a step or two: a platform's palette may be a little see-through.)
        const auto shaded = [&seen, ratio, shade](qreal x, qreal y) {
            const QColor c = seen.pixelColor(int(x * ratio), int(y * ratio));
            return std::abs(c.red() - shade.red()) <= 2 && std::abs(c.green() - shade.green()) <= 2 && std::abs(c.blue() - shade.blue()) <= 2;
        };
        const qreal bottom = drawn.bottom() - line.blockFormat().bottomMargin();
        QVERIFY(shaded(view->viewport()->width() - 14, drawn.top() + line.blockFormat().topMargin() + 1));
        QVERIFY(shaded(view->viewport()->width() - 14, bottom - 2));
        QVERIFY(!shaded(view->viewport()->width() - 14, bottom + line.blockFormat().bottomMargin() + 3));

        // These never took the view sideways, and do not now.
        const QString tableOfWords = "| " + QString(150, QLatin1Char('a')) + " | " + QString(150, QLatin1Char('b')) + " |\n|---|---|\n| x | y |\n";
        for (const QString& markdown : {"see `" + said + "` there", "see `" + solid + "` there", solid, "# " + solid, tableOfWords}) {
            panel.newConversation();
            feedReply(panel, markdown);
            settle();
            QVERIFY2(view->horizontalScrollBar()->maximum() == 0, qPrintable(markdown));
        }

        // A formula or a table wider than the view has it scroll sideways, as
        // it must to be seen; the view stays at its start, and the words and
        // code around it wrapped as ever, not at the wide thing's width.
        const QString manyColumns = "|" + QStringLiteral("col|").repeated(40) + "\n|" + QStringLiteral("-|").repeated(40) + "\n|" + QStringLiteral("1|").repeated(40) + "\n";
        const QString words = QStringLiteral("ordinary words ").repeated(30);
        for (const QString& wide : {"$$" + QStringLiteral("x+").repeated(120) + "x$$", manyColumns}) {
            panel.newConversation();
            feedReply(panel, words + "\n\n" + wide + "\n\n```\n" + said + "\n```\n");
            settle();
            const QByteArray what = wide.left(20).toUtf8();
            QVERIFY2(view->horizontalScrollBar()->maximum() > 0, what.constData());
            QVERIFY2(view->horizontalScrollBar()->value() == 0, what.constData());
            feedReply(panel, words);
            settle();
            QVERIFY2(view->horizontalScrollBar()->value() == 0, what.constData());
            for (const QString& around : {QStringLiteral("ordinary"), said.left(12)}) {
                const QTextBlock b = block(around);
                QVERIFY2(b.layout()->lineCount() > 1, what.constData());
                for (int i = 0; i < b.layout()->lineCount(); ++i)
                    QVERIFY2(b.layout()->position().x() + b.layout()->lineAt(i).naturalTextWidth() <= view->viewport()->width(), what.constData());
            }
        }

    }

    // A word with no place to break a line costs Qt the square of its length to
    // lay out, at each layout: a million characters froze the dock for 110 s. So
    // past 2000 characters it has places to break, wherever in the transcript it
    // is, and they are in nothing that is read from it. (No time is held to: this
    // holds the places, which is what the time comes from.)
    void aLongWordHasPlacesToBreakWhereverItIs()
    {
        ClaudeCodePanel panel;
        showForReply(panel, "longwords");
        panel.resize(420, 700);
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        QTextBrowser* view = panel.transcript();
        QTextDocument* doc = view->document();
        const auto settle = [] {
            QCoreApplication::processEvents();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
            QCoreApplication::processEvents();
        };
        const QChar zero(0x200B);
        // The longest stretch of the document with no place to break a line.
        const auto longestRun = [doc, zero] {
            int most = 0;
            for (QTextBlock b = doc->begin(); b.isValid(); b = b.next()) {
                int run = 0;
                const QString text = b.text();
                for (const QChar c : text) {
                    run = c.isSpace() || c == zero ? 0 : run + 1;
                    most = std::max(most, run);
                }
            }
            return most;
        };
        // (Laid out first: Qt lays out lazily, and a block not yet laid out has no lines.)
        const auto block = [doc](const QString& word) {
            const QTextBlock b = doc->find(word, 0, QTextDocument::FindCaseSensitively).block();
            doc->documentLayout()->blockBoundingRect(b);
            return b;
        };
        const auto chooseBlock = [view, doc, &block](const QString& word) {
            const QTextBlock b = block(word);
            QTextCursor c(doc);
            c.setPosition(b.position());
            c.setPosition(b.position() + b.length() - 1, QTextCursor::KeepAnchor);
            view->setTextCursor(c);
        };
        const QString word(30000, QLatin1Char('w'));
        const auto shown = [&panel, zero] { return panel.transcriptText().remove(zero); };
        const auto holds = [&](const char* what) {
            settle();
            const QByteArray said = what;
            if (longestRun() > 2000) qWarning("%s: a run of %d", what, longestRun());
            QVERIFY2(longestRun() <= 2000, said.constData());
            QVERIFY2(view->horizontalScrollBar()->maximum() == 0, said.constData());
            QVERIFY2(shown().contains(word), said.constData());
        };

        // In a reply, whatever it is written as.
        const QString half = word.left(15000);
        const QList<std::pair<const char*, QString>> replies{
            {"a paragraph", word},
            {"a paragraph, words before and after", "before " + word + " after"},
            {"inline code", "see `" + word + "` there"},
            {"fenced code", "```\n" + word + "\n```"},
            {"indented code", "    " + word + "\n"},
            {"a heading", "# " + word},
            {"a list", "- item\n- " + word},
            {"a quote", "> " + word},
            {"a table", "| a | b |\n|---|---|\n| " + word + " | y |\n"},
            {"a link", "[" + word + "](https://example.com/)"},
        };
        for (const auto& [what, markdown] : replies) {
            panel.newConversation();
            feedReply(panel, markdown);
            holds(what);
        }
        // Across two formats, one run still.
        panel.newConversation();
        feedReply(panel, "**" + half + "**" + half);
        settle();
        QVERIFY(longestRun() <= 2000);
        QVERIFY(shown().contains(word));
        QCOMPARE(block(half.left(9)).begin().fragment().charFormat().fontWeight(), int(QFont::Bold));

        // Being written: the mark of writing stays after it, and a selection
        // through it is kept to the word as more comes.
        panel.newConversation();
        feedPiece(panel, word, true);
        holds("being written");
        QVERIFY(shown().endsWith(word + QStringLiteral(" ▍")));
        chooseBlock(QStringLiteral("www"));
        QTextCursor keep = view->textCursor();
        keep.setPosition(block(QStringLiteral("www")).position());
        keep.setPosition(doc->find(QStringLiteral(" ▍")).selectionStart(), QTextCursor::KeepAnchor);
        view->setTextCursor(keep);
        const QString chosen = view->textCursor().selectedText();
        feedPiece(panel, QStringLiteral(" and more"));
        QCOMPARE(view->textCursor().selectedText(), chosen);
        QVERIFY(shown().endsWith(word + QStringLiteral(" and more ▍")));

        // In a prompt.
        panel.newConversation();
        panel.composer()->setPlainText(word);
        panel.sendButton()->click();
        panel.renderNow();
        holds("a prompt");

        // In a tool's input and output, drawn when the tool is opened.
        panel.newConversation();
        const auto feed = [&panel](const QJsonObject& m) { panel.session()->handleLine(QJsonDocument(m).toJson(QJsonDocument::Compact)); };
        feed({{"type", "assistant"},
              {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "tool_use"}, {"id", "t1"}, {"name", "Bash"}, {"input", QJsonObject{{"command", word}}}}}}}}});
        feed({{"type", "user"},
              {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "tool_result"}, {"tool_use_id", "t1"}, {"content", word}, {"is_error", true}}}}}}});
        panel.renderNow();
        emit view->anchorClicked(QUrl("toggle:tool:t1"));
        panel.renderNow();
        holds("a tool's output");

        // In what Claude Code or the panel says.
        panel.newConversation();
        emit panel.session()->failed(word);
        panel.renderNow();
        holds("a failure");
        panel.newConversation();
        emit panel.session()->notice(word);
        panel.renderNow();
        holds("a notice");

        // Words of 2000 letters are as they were, each row full; 2001 is not.
        panel.newConversation();
        feedReply(panel, QString(2000, QLatin1Char('k')) + " " + QString(2000, QLatin1Char('l')));
        settle();
        QVERIFY(!doc->toRawText().contains(zero));
        panel.newConversation();
        feedReply(panel, QString(2001, QLatin1Char('k')));
        settle();
        QVERIFY(doc->toRawText().contains(zero));
        // Its rows end close to the view's edge, every one but its last.
        panel.newConversation();
        feedReply(panel, "```\n" + word + "\n```");
        settle();
        {
            const QTextBlock b = block(QStringLiteral("www"));
            QVERIFY(b.layout()->lineCount() > 100);
            const qreal letter = QFontMetricsF(b.begin().fragment().charFormat().font()).horizontalAdvance(QLatin1Char('w'));
            const qreal room = b.layout()->lineAt(0).width();
            for (int i = 0; i + 1 < b.layout()->lineCount(); ++i)
                QVERIFY2(b.layout()->lineAt(i).naturalTextWidth() >= room - 8 * letter, qPrintable(QString::number(i)));
            // Sized again: wrapped again.
            const int rows = b.layout()->lineCount();
            panel.resize(800, 700);
            settle();
            QVERIFY(b.layout()->lineCount() < rows);
            QCOMPARE(view->horizontalScrollBar()->maximum(), 0);
            panel.resize(420, 700);
            settle();
            QCOMPARE(b.layout()->lineCount(), rows);
        }

        // Copied as it was written, in every form a program may take.
        chooseBlock(QStringLiteral("www"));
        view->copy();
        const QMimeData* copied = QApplication::clipboard()->mimeData();
        QCOMPARE(copied->text(), word);
        QVERIFY(!copied->html().contains(zero));
        QVERIFY(copied->html().contains(word));
        QVERIFY(!QString::fromUtf8(copied->data("text/markdown")).contains(zero));
        QVERIFY(!copied->hasFormat("application/vnd.oasis.opendocument.text"));   // (zipped, with them in it)
        // A selection with none has all its usual forms.
        panel.newConversation();
        feedReply(panel, QStringLiteral("Plain words."));
        settle();
        view->selectAll();
        view->copy();
        QVERIFY(QApplication::clipboard()->mimeData()->hasFormat("application/vnd.oasis.opendocument.text"));
        // And a space of no width that is the text's own is copied as written.
        panel.newConversation();
        const QString own = QStringLiteral("zero") + zero + QStringLiteral("width");
        feedReply(panel, own);
        settle();
        chooseBlock(own.left(4));
        view->copy();
        QCOMPARE(QApplication::clipboard()->text(), own);
        // Reply quotes it whole.
        panel.newConversation();
        feedReply(panel, word);
        settle();
        panel.composer()->clear();
        chooseBlock(QStringLiteral("www"));
        rightClick(view->viewport(), onSelection(view), QStringLiteral("Reply"));
        QCOMPARE(panel.composer()->toPlainText(), QString("> " + word + "\n\n"));
        panel.composer()->clear();

        // The composer's text is what is sent, so it holds no places to break: its
        // lines break anywhere while it holds such a word, and it says so before
        // the word is laid out, however it comes.
        {
            QPlainTextEdit* composer = panel.composer();
            QTextOption::WrapMode laidOutWith = QTextOption::NoWrap;
            connect(composer->document(), &QTextDocument::contentsChange, composer, [&laidOutWith, composer] { laidOutWith = composer->wordWrapMode(); });
            const QTextOption::WrapMode words = QTextOption::WrapAtWordBoundaryOrAnywhere;
            QCOMPARE(composer->wordWrapMode(), words);
            // Pasted.
            QApplication::clipboard()->setText(word);
            composer->setFocus();
            composer->paste();
            QCOMPARE(laidOutWith, QTextOption::WrapAnywhere);
            QCOMPARE(composer->wordWrapMode(), QTextOption::WrapAnywhere);
            QCOMPARE(composer->toPlainText(), word);
            QVERIFY(composer->height() > 0);
            // Short again: whole words again.
            composer->clear();
            QCOMPARE(composer->wordWrapMode(), words);
            // Short words pasted, or many of them: as ever.
            QApplication::clipboard()->setText(QStringLiteral("many short words ").repeated(500));
            composer->paste();
            QCOMPARE(laidOutWith, words);
            QCOMPARE(composer->wordWrapMode(), words);
            composer->clear();
            // Typed up to it: the mode changes as the word passes the length.
            composer->setPlainText(QString(2000, QLatin1Char('t')));
            QCOMPARE(composer->wordWrapMode(), words);
            composer->moveCursor(QTextCursor::End);
            QTest::keyClick(composer, Qt::Key_T);
            QCOMPARE(composer->wordWrapMode(), QTextOption::WrapAnywhere);
            composer->clear();
            // Quoted, by Reply.
            panel.newConversation();
            feedReply(panel, word);
            settle();
            laidOutWith = QTextOption::NoWrap;
            chooseBlock(QStringLiteral("www"));
            rightClick(view->viewport(), onSelection(view), QStringLiteral("Reply"));
            QCOMPARE(laidOutWith, QTextOption::WrapAnywhere);
            QCOMPARE(composer->toPlainText(), QString("> " + word + "\n\n"));
            composer->clear();
        }

        // Drawn again from the start: the same, not broken twice over.
        const int size = doc->characterCount();
        panel.renderNow(true);
        QCOMPARE(doc->characterCount(), size);

        // A million characters, once.
        panel.newConversation();
        const QString blob(1000000, QLatin1Char('q'));
        feedReply(panel, "```\n" + blob + "\n```\n\nThen words.");
        settle();
        QVERIFY(longestRun() <= 2000);
        QCOMPARE(view->horizontalScrollBar()->maximum(), 0);
        QVERIFY(shown().contains(blob));
        // The fragment after it where it was: the words still follow.
        QVERIFY(shown().endsWith(QStringLiteral("Then words.")));
    }

    // ⋯ > Extras > Show Prompt Dates: each prompt's date, MM/DD/YYYY, at the far
    // end of its "You  Edit" line, above its bubble. Drawn
    // over the transcript, not in it; each prompt's time kept with the conversation.
    void promptDatesShowInEachPromptsCorner()
    {
        ClaudeCodePanel::setPromptDatesShown(false);
        ClaudeCodePanel panel;
        showForReply(panel, "promptdates");
        panel.resize(420, 700);
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        QTextBrowser* view = panel.transcript();
        QTextDocument* doc = view->document();
        auto* action = panel.findChild<QAction*>("claudeShowPromptDates");
        QVERIFY(action != nullptr);
        QVERIFY(action->isCheckable());
        auto* extras = qobject_cast<QMenu*>(action->parent());
        QVERIFY(extras != nullptr);
        QCOMPARE(extras->title().remove('&'), QStringLiteral("Extras"));
        emit extras->aboutToShow();
        QVERIFY(!action->isChecked());   // (off at first)

        // Sent: its time kept, to the millisecond.
        const QString longFirst = QStringLiteral("a first line of many words that goes on ").repeated(4).trimmed();
        const QString prompt = longFirst + QStringLiteral("\nand a second line that goes on as long as the first does, and longer than it too");
        const qint64 before = QDateTime::currentMSecsSinceEpoch();
        panel.composer()->setPlainText(prompt);
        panel.sendButton()->click();
        const qint64 after = QDateTime::currentMSecsSinceEpoch();
        panel.renderNow();
        const QJsonObject kept = panel.conversationJson().value("entries").toArray().first().toObject();
        const qint64 when = kept.value("when").toInteger();
        QVERIFY(when >= before && when <= after);
        const QString date = QDateTime::fromMSecsSinceEpoch(when).toLocalTime().date().toString("MM/dd/yyyy");
        QVERIFY(QRegularExpression("^\\d\\d/\\d\\d/\\d{4}$").match(date).hasMatch());

        // The prompt's bubble and its first two blocks.
        const auto bubble = [doc]() -> QTextFrame* {
            for (QTextFrame* f : doc->rootFrame()->childFrames())
                if (f->frameFormat().background().style() != Qt::NoBrush) return f;
            return nullptr;
        };
        const auto firstBlock = [doc, &bubble] { return doc->findBlock(bubble()->firstPosition()); };
        // A block's lines as they are now. Qt lays a document out lazily, after a
        // change and in steps when busy: a block not yet laid out again has no
        // lines, and a QTextLine taken before reads one that is gone (a width of
        // 631 px, or a crash). blockBoundingRect() lays it out first.
        const auto laidOut = [doc](const QTextBlock& b) {
            doc->documentLayout()->blockBoundingRect(b);
            return b.layout();
        };
        QVERIFY(bubble() != nullptr);
        // Not shown: none drawn.
        QVERIFY(panel.promptDates().isEmpty());
        QVERIFY(laidOut(firstBlock())->lineCount() > 0);
        const qreal firstWidth = laidOut(firstBlock())->lineAt(0).naturalTextWidth();
        const int firstRows = laidOut(firstBlock())->lineCount();
        const QImage without = view->viewport()->grab().toImage();

        // Shown, from the menu: the date, on the caption's line above the bubble,
        // level with the caption's words, its right end at the bubble's; the
        // prompt laid out as it was.
        action->trigger();
        QVERIFY(ClaudeCodePanel::promptDatesShown());
        panel.renderNow();
        QCoreApplication::processEvents();
        emit extras->aboutToShow();
        QVERIFY(action->isChecked());
        QList<QPair<QRectF, QString>> dates = panel.promptDates();
        QCOMPARE(dates.size(), 1);
        QCOMPARE(dates.first().second, date);
        const QRectF at = dates.first().first;
        const qreal scrolled = view->verticalScrollBar()->value();
        const QRectF box = doc->documentLayout()->frameBoundingRect(bubble()).translated(0, -scrolled);
        QVERIFY2(std::abs(at.right() - box.right()) < 1.0, qPrintable(QStringLiteral("%1 %2").arg(at.right()).arg(box.right())));
        QVERIFY2(at.bottom() <= box.top() + 1, qPrintable(QStringLiteral("date %1..%2, the bubble from %3").arg(at.top()).arg(at.bottom()).arg(box.top())));
        const QTextBlock caption = firstBlock().previous();
        QVERIFY(caption.text().startsWith(QStringLiteral("You")));
        const QRectF captionBox = doc->documentLayout()->blockBoundingRect(caption).translated(0, -scrolled);
        QVERIFY(laidOut(caption)->lineCount() > 0);
        const QTextLine captionLine = laidOut(caption)->lineAt(0);
        const qreal captionBaseline = captionBox.top() + captionLine.y() + captionLine.ascent();
        const qreal dateBaseline = at.top() + QFontMetricsF(caption.begin().fragment().charFormat().font()).ascent();
        QVERIFY2(std::abs(dateBaseline - captionBaseline) < 1.0, qPrintable(QStringLiteral("%1 %2").arg(dateBaseline).arg(captionBaseline)));
        QVERIFY(at.left() > captionBox.left() + captionLine.naturalTextWidth() + 12);   // (clear of "You  Edit")
        QCOMPARE(firstBlock().blockFormat().rightMargin(), 0.0);
        QCOMPARE(laidOut(firstBlock())->lineCount(), firstRows);
        QCOMPARE(laidOut(firstBlock())->lineAt(0).naturalTextWidth(), firstWidth);
        // Drawn: ink where it is, none there without it.
        const QImage with = view->viewport()->grab().toImage();
        const qreal ratio = with.devicePixelRatio();
        const QColor page = view->palette().color(QPalette::Base);
        const auto inkedOn = [ratio](const QImage& image, const QRectF& r, const QColor& under) {
            int n = 0;
            for (int y = int(r.top() * ratio); y < int(r.bottom() * ratio); ++y)
                for (int x = int(r.left() * ratio); x < int(r.right() * ratio); ++x)
                    if (image.pixelColor(x, y) != under) ++n;
            return n;
        };
        QVERIFY(inkedOn(with, at, page) > 10);
        QCOMPARE(inkedOn(without, at, page), 0);
        const QRect pixels(int(at.left() * ratio), int(at.top() * ratio), int(at.width() * ratio), int(at.height() * ratio));
        QVERIFY(with.copy(pixels) != without.copy(pixels));
        ClaudeCodePanel::setPromptDatesShown(false);
        panel.renderNow();
        QCoreApplication::processEvents();
        QVERIFY(view->viewport()->grab().toImage().copy(pixels) != with.copy(pixels));
        ClaudeCodePanel::setPromptDatesShown(true);
        panel.renderNow();
        QCoreApplication::processEvents();
        QVERIFY(view->viewport()->grab().toImage().copy(pixels) == with.copy(pixels));
        // The date and time in full, under the pointer.
        QHelpEvent tip(QEvent::ToolTip, at.center().toPoint(), view->viewport()->mapToGlobal(at.center().toPoint()));
        QCoreApplication::sendEvent(view->viewport(), &tip);
        QTRY_VERIFY(QToolTip::isVisible());
        QCOMPARE(QToolTip::text(), QLocale().toString(QDateTime::fromMSecsSinceEpoch(when).toLocalTime(), QLocale::LongFormat));
        QToolTip::hideText();

        // In nothing read from the transcript: copied, quoted.
        view->selectAll();
        view->copy();
        QVERIFY(!QApplication::clipboard()->text().contains(date));
        QVERIFY(QApplication::clipboard()->text().contains(longFirst));
        panel.composer()->clear();
        QVERIFY(choose(view, "a first line", "longer than it too"));
        rightClick(view->viewport(), onSelection(view), QStringLiteral("Reply"));
        QVERIFY(!panel.composer()->toPlainText().contains(date));
        panel.composer()->clear();
        // Sized: still in the corner.
        panel.resize(700, 700);
        panel.renderNow();
        QCoreApplication::processEvents();
        dates = panel.promptDates();
        QCOMPARE(dates.size(), 1);
        QVERIFY(std::abs(dates.first().first.right() - doc->documentLayout()->frameBoundingRect(bubble()).right()) < 1.0);
        // Too narrow for both (the dock is never this narrow; its text is laid
        // out so here): the caption's words alone, the date not over them.
        // Room for the caption's words and the date side by side, none for the
        // 12 px between them, whatever the fonts: the widths as laid out now,
        // after the resize (captionLine is of the layout before it).
        const QTextLayout* captionNow = laidOut(firstBlock().previous());
        QVERIFY(captionNow->lineCount() > 0);
        const int narrow = int(std::ceil(2 * doc->documentMargin() + captionNow->lineAt(0).naturalTextWidth() + dates.first().first.width()));
        QVERIFY2(narrow < 2 * doc->documentMargin() + 200, qPrintable(QString::number(narrow)));
        view->setLineWrapMode(QTextEdit::FixedPixelWidth);
        view->setLineWrapColumnOrWidth(narrow);
        QCOMPARE(doc->pageSize().width(), qreal(narrow));
        QTRY_VERIFY(panel.promptDates().isEmpty());
        view->setLineWrapMode(QTextEdit::WidgetWidth);
        QTRY_COMPARE(panel.promptDates().size(), 1);
        panel.resize(420, 700);
        panel.renderNow();

        // Brought back: the same date. A conversation of before, its prompts' times
        // not kept: none, nothing kept clear.
        ClaudeCodePanel again;
        again.resize(420, 700);
        again.show();
        QVERIFY(QTest::qWaitForWindowExposed(&again));
        again.restoreConversation(panel.conversationJson());
        again.renderNow();
        QCOMPARE(again.promptDates().size(), 1);
        QCOMPARE(again.promptDates().first().second, date);
        again.restoreConversation(QJsonObject{{"entries", QJsonArray{QJsonObject{{"kind", 0}, {"text", "An old prompt"}}}}});
        again.renderNow();
        QVERIFY(again.promptDates().isEmpty());
        // A prompt of Claude Code's own session: the time it kept.
        const QString jsonl = fresh("promptdates-history") + "/s.jsonl";
        {
            QFile f(jsonl);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(R"({"type":"user","timestamp":"2025-03-04T05:06:07.890Z","cwd":"/tmp","sessionId":"s1","message":{"role":"user","content":"From the history"}})" "\n");
        }
        QVERIFY(again.importClaudeSession(jsonl));
        again.renderNow();
        QCOMPARE(again.promptDates().size(), 1);
        QCOMPARE(again.promptDates().first().second,
                 QDateTime::fromString("2025-03-04T05:06:07.890Z", Qt::ISODateWithMs).toLocalTime().date().toString("MM/dd/yyyy"));
        QCOMPARE(again.conversationJson().value("entries").toArray().first().toObject().value("when").toInteger(),
                 QDateTime::fromString("2025-03-04T05:06:07.890Z", Qt::ISODateWithMs).toMSecsSinceEpoch());

        // Off: gone from every conversation, each drawing itself again.
        action->trigger();
        QVERIFY(!ClaudeCodePanel::promptDatesShown());
        QTRY_VERIFY(panel.promptDates().isEmpty());
        QTRY_VERIFY(again.promptDates().isEmpty());
        // And on again from the other: both, and the first's menu ticked as it opens.
        auto* other = again.findChild<QAction*>("claudeShowPromptDates");
        other->trigger();
        QTRY_COMPARE(panel.promptDates().size(), 1);
        QTRY_COMPARE(again.promptDates().size(), 1);
        QVERIFY(!action->isChecked());   // (as it was left)
        emit extras->aboutToShow();
        QVERIFY(action->isChecked());
        // On paper too, drawn the same way.
        QString error;
        QVERIFY2(panel.exportConversation(fresh("promptdates-pdf") + "/c.pdf", ClaudeCodePanel::ExportFormat::Pdf, &error), qPrintable(error));
        ClaudeCodePanel::setPromptDatesShown(false);
    }

    // ⋯ > Conversation Cache: one of three, Compact Idle Conversations at
    // first; Compact Earlier has Claude Code compact
    // near 200k tokens (its autoCompactWindow), told as Auto-Compact is.
    void theConversationCacheIsOneOfThree()
    {
        QucsSettingsFile().remove("ClaudeCode/conversationCache");
        QCOMPARE(ClaudeCodePanel::cacheChoice(), ClaudeCodePanel::CacheChoice::CompactIdle);
        ClaudeCodePanel panel;
        auto* menu = panel.findChild<QMenu*>("claudeConversationCache");
        QVERIFY(menu != nullptr);
        QCOMPARE(menu->title().remove('&'), QStringLiteral("Conversation Cache"));
        QCOMPARE(menu->actions().size(), 3);
        // In the ⋯ menu, just above Auto-Compact.
        {
            auto* compact = panel.findChild<QAction*>("claudeAutoCompact");
            QVERIFY(compact != nullptr);
            const QList<QAction*> items = compact->associatedObjects().isEmpty() ? QList<QAction*>()
                                          : qobject_cast<QMenu*>(compact->associatedObjects().first())->actions();
            const qsizetype at = items.indexOf(compact);
            QVERIFY(at > 0);
            QCOMPARE(items.at(at - 1), menu->menuAction());
        }
        const auto checked = [menu] {
            emit menu->aboutToShow();
            QStringList on;
            for (QAction* a : menu->actions())
                if (a->isChecked()) on << a->objectName();
            return on;
        };
        QCOMPARE(checked(), QStringList{"claudeCacheCompactIdle"});
        QCOMPARE(panel.session()->autoCompactWindow(), 0);
        panel.findChild<QAction*>("claudeCacheWarn")->trigger();
        QCOMPARE(ClaudeCodePanel::cacheChoice(), ClaudeCodePanel::CacheChoice::Warn);
        // One at a time as it is chosen, before the menu opens again.
        QVERIFY(!panel.findChild<QAction*>("claudeCacheCompactIdle")->isChecked());
        QCOMPARE(checked(), QStringList{"claudeCacheWarn"});
        // Compact Earlier: this conversation and any other, and one opened later.
        ClaudeCodePanel other;
        panel.findChild<QAction*>("claudeCacheCompactEarly")->trigger();
        QCOMPARE(checked(), QStringList{"claudeCacheCompactEarly"});
        QCOMPARE(panel.session()->autoCompactWindow(), 200000);
        QCOMPARE(other.session()->autoCompactWindow(), 200000);
        ClaudeCodePanel later;
        QCOMPARE(later.session()->autoCompactWindow(), 200000);
        // As Claude Code is told it: not at all unless one is given (the user's
        // own settings, or the program's choice).
        qucs_s::claude::Options options;
        const auto settingsOf = [](const QStringList& args) {
            return QJsonDocument::fromJson(args.at(args.indexOf("--settings") + 1).toUtf8()).object();
        };
        QVERIFY(!settingsOf(qucs_s::claude::arguments(options)).contains("autoCompactWindow"));
        options.autoCompactWindow = 200000;
        QCOMPARE(settingsOf(qucs_s::claude::arguments(options)).value("autoCompactWindow").toInt(), 200000);
        QCOMPARE(settingsOf(qucs_s::claude::arguments(options)).value("autoCompactEnabled").toBool(), true);
        // Back to compacting idle ones: Claude Code's own window again.
        panel.findChild<QAction*>("claudeCacheCompactIdle")->trigger();
        QCOMPARE(panel.session()->autoCompactWindow(), 0);
        QCOMPARE(later.session()->autoCompactWindow(), 0);
        // The context it read, from what the program says.
        qucs_s::claude::Session s;
        QCOMPARE(s.turnContextTokens(), qint64(-1));
        s.handleLine(R"({"type":"assistant","message":{"content":[{"type":"text","text":"x"}],"usage":{"input_tokens":7,"cache_read_input_tokens":1000,"cache_creation_input_tokens":20}}})");
        QCOMPARE(s.turnContextTokens(), qint64(1027));
        s.handleLine(R"({"type":"assistant","parent_tool_use_id":"t9","message":{"content":[{"type":"text","text":"x"}],"usage":{"input_tokens":5,"cache_read_input_tokens":9}}})");
        QCOMPARE(s.turnContextTokens(), qint64(1027));   // (a subagent's: its own)
        s.handleLine(R"({"type":"system","subtype":"compact_boundary","compact_metadata":{"pre_tokens":1027}})");
        QCOMPARE(s.turnContextTokens(), qint64(0));
    }

    // Warn Before an Expensive Send: a prompt to a long conversation whose cache
    // has gone (an hour after its last turn) is held, with what it would cost;
    // Compact First compacts it, then sends the prompt; Send Anyway sends it.
    void aColdLongConversationIsHeld()
    {
        skipWithoutShell();
        ClaudeCodePanel::setCacheChoice(ClaudeCodePanel::CacheChoice::Warn);
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("cachewarn"));
        panel.session()->setProgram(script("cacher", kCacher));
        panel.resize(640, 800);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        const QString prompts = dir.filePath("cacher-prompts");
        const auto sent = [&prompts] {
            QFile f(prompts);
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
        };
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        const auto conversation = [](qint64 context, qint64 lastTurnAt) {
            return QJsonObject{{"sessionId", "cache-1"},
                               {"cache", QJsonObject{{"contextTokens", context}, {"lastTurnAt", lastTurnAt}, {"model", "claude-opus-5-5"}}},
                               {"entries", QJsonArray{QJsonObject{{"kind", 0}, {"text", "Earlier"}}}}};
        };
        QFile::remove(prompts);
        panel.restoreConversation(conversation(560000, now - 2 * 3600 * 1000));
        QCOMPARE(panel.contextTokens(), qint64(560000));
        auto* note = panel.cacheNote();
        auto* text = note->findChild<QLabel*>("claudeCacheNoteText");
        QVERIFY(!note->isVisible());

        // Held: nothing sent, the prompt kept, what it would cost said.
        panel.composer()->setPlainText(QStringLiteral("A new question"));
        panel.sendComposer();
        QVERIFY(note->isVisible());
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("A new question"));
        QVERIFY2(text->text().contains(QStringLiteral("560k")) && text->text().contains(QStringLiteral("2 h 0 min"))
                     && text->text().contains(QStringLiteral("$4.48")), qPrintable(text->text()));
        QTest::qWait(300);
        QVERIFY(sent().isEmpty());
        // Cancel: nothing sent, the prompt still there.
        note->findChild<QPushButton*>("claudeCacheNoteCancel")->click();
        QVERIFY(!note->isVisible());
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("A new question"));
        // Send Anyway: sent as it is, the composer emptied; its context and time
        // known after it.
        panel.sendComposer();
        QVERIFY(note->isVisible());
        note->findChild<QPushButton*>("claudeSendAnyway")->click();
        QVERIFY(!note->isVisible());
        QTRY_VERIFY(sent().contains(QStringLiteral("A new question")));
        QVERIFY(panel.composer()->toPlainText().isEmpty());
        QTRY_VERIFY(!panel.session()->isBusy());
        QCOMPARE(panel.contextTokens(), qint64(305010));
        QVERIFY(panel.lastTurnAt() >= now);
        QCOMPARE(panel.conversationJson().value("cache").toObject().value("contextTokens").toInteger(), qint64(305010));
        // Warm now: not held.
        panel.composer()->setPlainText(QStringLiteral("And another"));
        panel.sendComposer();
        QVERIFY(!note->isVisible());
        QTRY_VERIFY(sent().contains(QStringLiteral("And another")));
        QTRY_VERIFY(!panel.session()->isBusy());

        // Compact First: /compact, then the prompt once it is compacted.
        QFile::remove(prompts);
        panel.restoreConversation(conversation(560000, now - 2 * 3600 * 1000));
        panel.composer()->setPlainText(QStringLiteral("After compacting"));
        panel.sendComposer();
        QVERIFY(note->isVisible());
        note->findChild<QPushButton*>("claudeCompactFirst")->click();
        QVERIFY(!note->isVisible());
        QVERIFY(panel.composer()->toPlainText().isEmpty());
        QTRY_VERIFY(sent().contains(QStringLiteral("After compacting")));
        const QStringList lines = sent().split('\n', Qt::SkipEmptyParts);
        QCOMPARE(lines.size(), 2);
        QVERIFY(lines.at(0).contains(QStringLiteral("/compact\"")));
        QVERIFY(lines.at(1).contains(QStringLiteral("After compacting")));
        // (Waited for: the transcript is drawn on a 40 ms timer, and on CI's
        // loaded macOS runner it was read before that timer had fired.)
        QTRY_VERIFY2(panel.transcriptText().contains(QStringLiteral("/compact")), qPrintable(panel.transcriptText().right(400)));
        QTRY_VERIFY(!panel.session()->isBusy());

        // Not held: short, or warm, or another choice.
        for (const auto& [context, lastTurnAt, choice] :
             {std::tuple{qint64(50000), now - 2 * 3600 * 1000, ClaudeCodePanel::CacheChoice::Warn},
              std::tuple{qint64(560000), now - 10 * 60 * 1000, ClaudeCodePanel::CacheChoice::Warn},
              std::tuple{qint64(560000), now - 2 * 3600 * 1000, ClaudeCodePanel::CacheChoice::CompactEarly}}) {
            ClaudeCodePanel::setCacheChoice(choice);
            QFile::remove(prompts);
            panel.restoreConversation(conversation(context, lastTurnAt));
            panel.composer()->setPlainText(QStringLiteral("Straight through"));
            panel.sendComposer();
            QVERIFY(!note->isVisible());
            QTRY_VERIFY(sent().contains(QStringLiteral("Straight through")));
            QTRY_VERIFY(!panel.session()->isBusy());
        }

        // A session of Claude Code's own: its context and time from its file.
        ClaudeCodePanel::setCacheChoice(ClaudeCodePanel::CacheChoice::Warn);
        const QString jsonl = fresh("cachewarn-history") + "/s.jsonl";
        {
            QFile f(jsonl);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(R"({"type":"user","timestamp":"2025-03-04T05:06:07.890Z","cwd":"/tmp","sessionId":"s1","message":{"role":"user","content":"Hello"}})" "\n");
            f.write(R"({"type":"assistant","timestamp":"2025-03-04T05:07:00.000Z","message":{"model":"claude-sonnet-5-5","content":[{"type":"text","text":"Hi"}],"usage":{"input_tokens":3,"cache_read_input_tokens":200000,"cache_creation_input_tokens":40}}})" "\n");
        }
        QVERIFY(panel.importClaudeSession(jsonl));
        QCOMPARE(panel.contextTokens(), qint64(200043));
        QCOMPARE(panel.lastTurnAt(), QDateTime::fromString("2025-03-04T05:07:00.000Z", Qt::ISODateWithMs).toMSecsSinceEpoch());
        panel.composer()->setPlainText(QStringLiteral("Back to it"));
        panel.sendComposer();
        QVERIFY(note->isVisible());
        QVERIFY2(note->findChild<QLabel*>("claudeCacheNoteText")->text().contains(QStringLiteral("$0.80")), qPrintable(text->text()));
        // A new conversation: nothing held.
        panel.newConversation();
        QVERIFY(!note->isVisible());
        QCOMPARE(panel.contextTokens(), qint64(0));
        ClaudeCodePanel::setCacheChoice(ClaudeCodePanel::CacheChoice::CompactIdle);
    }

    // Compact Idle Conversations (the default): a long one is compacted 50
    // minutes after its last turn, its cache warm - from a conversation brought
    // back as well, at once when those 50 minutes have passed in the hour.
    void aLongIdleConversationIsCompactedWhileWarm()
    {
        skipWithoutShell();
        ClaudeCodePanel::setCacheChoice(ClaudeCodePanel::CacheChoice::CompactIdle);
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("cacheidle"));
        panel.session()->setProgram(script("cacher", kCacher));
        panel.resize(640, 800);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        const QString prompts = dir.filePath("cacher-prompts");
        const auto sent = [&prompts] {
            QFile f(prompts);
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
        };
        const auto conversation = [](qint64 context, qint64 lastTurnAt, const QString& session) {
            return QJsonObject{{"sessionId", session},
                               {"cache", QJsonObject{{"contextTokens", context}, {"lastTurnAt", lastTurnAt}}},
                               {"entries", QJsonArray{QJsonObject{{"kind", 0}, {"text", "Earlier"}}}}};
        };
        const qint64 minute = 60 * 1000;
        // Fifty minutes, less 400 ms, after its last turn: compacted in a moment.
        QFile::remove(prompts);
        panel.restoreConversation(conversation(300000, QDateTime::currentMSecsSinceEpoch() - 50 * minute + 400, "cache-1"));
        QTRY_VERIFY_WITH_TIMEOUT(sent().contains(QStringLiteral("/compact\"")), 10000);
        panel.renderNow();
        QVERIFY2(panel.transcriptText().contains(QStringLiteral("Compacting this conversation (300k tokens)")), qPrintable(panel.transcriptText()));
        QTRY_VERIFY(!panel.session()->isBusy());
        QCOMPARE(panel.contextTokens(), qint64(0));
        QVERIFY(!panel.conversationJson().value("cache").toObject().contains("contextTokens"));
        QCOMPARE(sent().split('\n', Qt::SkipEmptyParts).size(), 1);
        // Brought back 55 minutes after: at once, a minute of its cache left.
        QFile::remove(prompts);
        panel.restoreConversation(conversation(300000, QDateTime::currentMSecsSinceEpoch() - 55 * minute, "cache-1"));
        QTRY_VERIFY_WITH_TIMEOUT(sent().contains(QStringLiteral("/compact\"")), 10000);
        QTRY_VERIFY(!panel.session()->isBusy());
        // Not: short; its cache gone already; no session to compact; another choice.
        for (const auto& [context, ago, session, choice] :
             {std::tuple{qint64(50000), 50 * minute - 300, QStringLiteral("cache-1"), ClaudeCodePanel::CacheChoice::CompactIdle},
              std::tuple{qint64(300000), 59 * minute + 30000, QStringLiteral("cache-1"), ClaudeCodePanel::CacheChoice::CompactIdle},
              std::tuple{qint64(300000), 50 * minute - 300, QString(), ClaudeCodePanel::CacheChoice::CompactIdle},
              std::tuple{qint64(300000), 50 * minute - 300, QStringLiteral("cache-1"), ClaudeCodePanel::CacheChoice::Warn},
              std::tuple{qint64(300000), 50 * minute - 300, QStringLiteral("cache-1"), ClaudeCodePanel::CacheChoice::CompactEarly}}) {
            ClaudeCodePanel::setCacheChoice(choice);
            QFile::remove(prompts);
            panel.restoreConversation(conversation(context, QDateTime::currentMSecsSinceEpoch() - ago, session));
            QCOMPARE(panel.idleCompactIn(), qint64(-1));   // (not even due)
            QTest::qWait(1200);
            QVERIFY2(sent().isEmpty(), qPrintable(QStringLiteral("%1 tokens, %2 ms ago").arg(context).arg(ago)));
        }
        // Chosen again with one waiting: compacted.
        ClaudeCodePanel::setCacheChoice(ClaudeCodePanel::CacheChoice::Warn);
        panel.restoreConversation(conversation(300000, QDateTime::currentMSecsSinceEpoch() - 50 * minute + 300, "cache-1"));
        ClaudeCodePanel::setCacheChoice(ClaudeCodePanel::CacheChoice::CompactIdle);
        QTRY_VERIFY_WITH_TIMEOUT(sent().contains(QStringLiteral("/compact\"")), 10000);
        QTRY_VERIFY(!panel.session()->isBusy());
        // After a turn that read a long context: armed for 50 minutes from its
        // end (not waited for). Compacted: not armed.
        QCOMPARE(panel.idleCompactIn(), qint64(-1));
        panel.composer()->setPlainText(QStringLiteral("A question"));
        panel.sendComposer();
        QTRY_VERIFY(sent().contains(QStringLiteral("A question")));
        QTRY_VERIFY(!panel.session()->isBusy());
        QCOMPARE(panel.contextTokens(), qint64(305010));
        QVERIFY2(panel.idleCompactIn() > 49 * minute && panel.idleCompactIn() <= 50 * minute, qPrintable(QString::number(panel.idleCompactIn())));
        // Another choice: not armed; this one again: armed.
        ClaudeCodePanel::setCacheChoice(ClaudeCodePanel::CacheChoice::Warn);
        QCOMPARE(panel.idleCompactIn(), qint64(-1));
        ClaudeCodePanel::setCacheChoice(ClaudeCodePanel::CacheChoice::CompactIdle);
        QVERIFY(panel.idleCompactIn() > 49 * minute);
        // A new conversation: nothing.
        panel.newConversation();
        QCOMPARE(panel.contextTokens(), qint64(0));
        QCOMPARE(panel.idleCompactIn(), qint64(-1));
    }

    void longTextsLeaveTheDockNarrow()
    {
        const QString work = fresh("narrow");
        FakeHost host;
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(work);
        panel.session()->setToolHost(&host);
        panel.resize(420, 700);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        // (Widgets put in a card already shown are shown by a queued call: a
        // hidden one takes no room.)
        const auto least = [&panel] {
            QCoreApplication::processEvents();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
            return panel.minimumSizeHint().width();
        };
        const int alone = least();
        const int hinted = panel.sizeHint().width();   // (what a dock never sized takes)
        const auto feed = [&panel](const QJsonObject& m) { panel.session()->handleLine(QJsonDocument(m).toJson(QJsonDocument::Compact)); };
        const QString path = work + "/" + QString(40, 'n') + "/" + QString(120, 'x') + ".sch";

        // A permission of one of the host's tools, about a long path, that
        // edits may be allowed for: all four buttons.
        feed({{"type", "control_request"}, {"request_id", "p1"},
              {"request", QJsonObject{{"subtype", "can_use_tool"}, {"tool_name", "mcp__fake__change"}, {"input", QJsonObject{{"what", path}}},
                                      {"permission_suggestions", QJsonArray{QJsonObject{{"type", "setMode"}, {"mode", "acceptEdits"},
                                                                                        {"destination", "session"}}}}}}});
        QTRY_VERIFY(panel.permissionCard()->isVisible());
        for (QToolButton* b : {panel.allowButton(), panel.allowEditsButton(), panel.allowToolsButton(), panel.denyButton()}) QVERIFY(b->isVisible());
        auto* subject = panel.permissionCard()->findChild<QLabel*>("claudeCardSubject");
        QVERIFY(subject != nullptr && subject->text().contains(path));   // (whole, for what reads it)
        QVERIFY2(least() <= alone, qPrintable(QStringLiteral("%1 at the least with the permission, %2 without").arg(least()).arg(alone)));
        // (Its four buttons whole in it, not the path.)
        QVERIFY2(panel.sizeHint().width() <= 2 * hinted, qPrintable(QStringLiteral("a size hint of %1, %2 without").arg(panel.sizeHint().width()).arg(hinted)));
        // Its path wrapped where it must be, every character drawn: as tall as
        // its text laid out so at its width (a QLabel's height for a width
        // holds the long word in one line: 75 pixels for 105), ink from its
        // first line to its last (QLabel draws the word as one line, cut).
        QTextLayout wrapped(subject->text(), subject->font());
        QTextOption anywhere;
        anywhere.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        wrapped.setTextOption(anywhere);
        qreal needed = 0;
        int lines = 0;
        wrapped.beginLayout();
        for (QTextLine l = wrapped.createLine(); l.isValid(); l = wrapped.createLine(), ++lines) {
            l.setLineWidth(subject->contentsRect().width());
            needed += l.height() + subject->fontMetrics().leading();
        }
        wrapped.endLayout();
        QVERIFY2(lines >= 3 && subject->height() >= int(needed),
                 qPrintable(QStringLiteral("%1 pixels high for %2 lines, %3 pixels").arg(subject->height()).arg(lines).arg(needed)));
        const QImage shot = subject->grab().toImage();
        const auto inked = [&shot](int from, int to) {
            for (int y = from; y < to; ++y)
                for (int x = 0; x < shot.width(); ++x)
                    if (shot.pixel(x, y) != shot.pixel(0, 0)) return true;
            return false;
        };
        const int line = subject->fontMetrics().height() * shot.height() / subject->height();
        QVERIFY(inked(0, line));
        QVERIFY(inked(shot.height() - line, shot.height()));
        // Narrowed to its least: the buttons cut, none hidden.
        panel.resize(alone, 700);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
        QVERIFY(panel.allowToolsButton()->width() < panel.allowToolsButton()->sizeHint().width());
        QCOMPARE(panel.allowToolsButton()->text(), QStringLiteral("Allow Qucs-S Control"));
        panel.resize(420, 700);
        panel.denyButton()->click();
        QTRY_VERIFY(!panel.permissionCard()->isVisible());
        // Another server's tool of a long name, in the card's title ("Claude
        // wants to use mcp__…").
        const QString tool = "mcp__github-enterprise-server__create_or_update_pull_request_review_comment_reply";
        feed({{"type", "control_request"}, {"request_id", "p2"},
              {"request", QJsonObject{{"subtype", "can_use_tool"}, {"tool_name", tool}, {"input", QJsonObject{{"body", "x"}}}}}});
        QTRY_VERIFY(panel.permissionCard()->isVisible());
        QVERIFY(panel.permissionCard()->findChild<QLabel*>("claudeCardTitle")->text().contains(tool));
        QVERIFY2(least() <= alone, qPrintable(QStringLiteral("%1 at the least with the tool's name, %2 without").arg(least()).arg(alone)));
        panel.denyButton()->click();
        QTRY_VERIFY(!panel.permissionCard()->isVisible());

        // A question with a long URL, then choices of long names, then a
        // form with a long title and a choice of long names.
        const QString url = "https://example.com/" + QString(300, 'u');
        const QString longChoice = "a choice of a name long enough to fill a line of the dock on its own";
        feed({{"type", "control_request"}, {"request_id", "e1"},
              {"request", QJsonObject{{"subtype", "elicitation"}, {"mcp_server_name", "fake"}, {"message", "Open " + url + "?"},
                                      {"requested_schema", QJsonObject{{"type", "object"},
                                                                       {"properties", QJsonObject{{"pick", QJsonObject{{"type", "string"},
                                                                                                                        {"enum", QJsonArray{longChoice, longChoice + " too", "short"}}}}}}}}}}});
        QTRY_VERIFY(panel.askCard()->isVisible());
        auto* question = panel.askCard()->findChild<QLabel*>("claudeCardTitle");
        QVERIFY(question != nullptr && question->text().contains(url));
        QVERIFY2(least() <= alone, qPrintable(QStringLiteral("%1 at the least with the question, %2 without").arg(least()).arg(alone)));
        QList<QToolButton*> choices = panel.askCard()->findChildren<QToolButton*>("claudeAskOption");
        QCOMPARE(choices.size(), 3);
        QCOMPARE(choices.first()->text(), longChoice);
        feed({{"type", "control_request"}, {"request_id", "e2"},
              {"request", QJsonObject{{"subtype", "elicitation"}, {"mcp_server_name", "fake"}, {"message", "Settings"},
                                      {"requested_schema",
                                       QJsonObject{{"type", "object"},
                                                   {"properties", QJsonObject{{"name", QJsonObject{{"type", "string"}, {"title", QString(200, 't')}}},
                                                                              {"kind", QJsonObject{{"type", "string"}, {"enum", QJsonArray{longChoice, "x"}}}}}}}}}}});
        choices.first()->click();
        QTRY_VERIFY(panel.askCard()->findChild<QComboBox*>("claudeAskField_kind") != nullptr);
        QVERIFY2(least() <= alone, qPrintable(QStringLiteral("%1 at the least with the form, %2 without").arg(least()).arg(alone)));
        // A form of no fields, put away after it: no warning of a layout
        // emptied (QFormLayout::takeAt(0) of an empty one warns).
        QTest::failOnWarning(QRegularExpression("takeAt"));
        feed({{"type", "control_request"}, {"request_id", "e3"},
              {"request", QJsonObject{{"subtype", "elicitation"}, {"mcp_server_name", "fake"}, {"message", "Go on?"},
                                      {"requested_schema", QJsonObject{{"type", "object"}, {"properties", QJsonObject()}}}}}});
        panel.askCard()->findChild<QToolButton*>("claudeAskSubmit")->click();
        QTRY_VERIFY(panel.askCard()->findChild<QComboBox*>("claudeAskField_kind") == nullptr);
        QTRY_VERIFY(panel.askCard()->findChild<QToolButton*>("claudeAskSubmit") != nullptr);
        panel.askCard()->findChild<QToolButton*>("claudeAskSubmit")->click();
        QTRY_VERIFY(!panel.askCard()->isVisible());

        // Six images attached: in a row that scrolls.
        QStringList images;
        for (int i = 0; i < 6; ++i) {
            QImage image(96, 56, QImage::Format_RGB32);
            image.fill(QColor::fromHsv(i * 50, 200, 200));
            images << work + QStringLiteral("/i%1.png").arg(i);
            QVERIFY(image.save(images.last()));
        }
        QVERIFY(panel.attachImageFiles(images));
        QCOMPARE(panel.imageStrip()->findChildren<QFrame*>("claudeImage").size(), 6);
        QVERIFY(panel.imageStrip()->isVisible());
        QVERIFY2(least() <= alone, qPrintable(QStringLiteral("%1 at the least with six images, %2 without").arg(least()).arg(alone)));
        panel.session()->setToolHost(nullptr);
    }

    // QUCS_CHAT_FUZZ=<seconds> (QUCS_CHAT_FUZZ_SEED): image files of every
    // format Qt reads, damaged - bytes flipped, cut, repeated, sizes in
    // their headers made huge (a decompression bomb), formats spliced -
    // given to imageForClaude(), dropped and pasted on the panel, its strip
    // drawn. Nothing may crash, hang or trip a sanitizer.
    void fuzz()
    {
        const int seconds = qEnvironmentVariableIntValue("QUCS_CHAT_FUZZ");
        if (seconds <= 0) QSKIP("set QUCS_CHAT_FUZZ to a number of seconds");
        QRandomGenerator rng(quint32(qEnvironmentVariableIntValue("QUCS_CHAT_FUZZ_SEED") + 1));
        const QString work = fresh("chatfuzz");
        qputenv("QUCS_CACHE_DIR", fresh("chatfuzzcache").toUtf8());
        // Seeds: a picture in each format.
        QImage picture(97, 61, QImage::Format_ARGB32);
        for (int y = 0; y < picture.height(); ++y)
            for (int x = 0; x < picture.width(); ++x) picture.setPixel(x, y, qRgba(x * 2, y * 4, (x * y) % 256, 128 + x));
        QList<QPair<QString, QByteArray>> seeds;
        for (const char* format : {"PNG", "JPEG", "GIF", "BMP", "TIFF", "WEBP", "ICO", "PPM", "XPM", "TGA"}) {
            QByteArray bytes;
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            if (picture.save(&buffer, format)) seeds.append(qMakePair(QString::fromLatin1(format).toLower(), bytes));
        }
        seeds.append(qMakePair(QStringLiteral("svg"), QByteArray("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"50\"><rect width=\"100\" height=\"50\" fill=\"red\"/></svg>")));
        QVERIFY(seeds.size() >= 5);
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(work);
        panel.resize(440, 700);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        QElapsedTimer timer;
        timer.start();
        int files = 0, taken = 0, given = 0;
        while (timer.elapsed() < seconds * 1000LL) {
            const auto& seed = seeds.at(int(rng.bounded(quint32(seeds.size()))));
            QByteArray bytes = seed.second;
            for (int m = 1 + int(rng.bounded(4u)); m-- > 0 && !bytes.isEmpty();) {
                const int at = int(rng.bounded(quint32(bytes.size())));
                switch (rng.bounded(6u)) {
                case 0: bytes[at] = char(rng.bounded(256u)); break;
                case 1: bytes.truncate(at); break;
                case 2: bytes.insert(at, bytes.mid(at, int(rng.bounded(64u)))); break;
                case 3: bytes.remove(at, int(rng.bounded(32u))); break;
                case 4:   // (a size field made huge: the four bytes at an early place 0xff)
                    for (int k = 0; k < 4 && at % 64 + k < bytes.size(); ++k) bytes[at % 64 + k] = char(0xff);
                    break;
                default: bytes.append(seeds.at(int(rng.bounded(quint32(seeds.size())))).second.left(int(rng.bounded(200u)))); break;
                }
            }
            const QString path = work + QStringLiteral("/fz%1.%2").arg(files % 50).arg(rng.bounded(5u) == 0 ? QStringLiteral("png") : seed.first);
            {
                QFile f(path);
                QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
                f.write(bytes);
            }
            ++files;
            QString type, why;
            if (!qucs_s::claude::imageForClaude(path, &type, &why).isEmpty()) ++given;
            (void)qucs_s::claude::promptContent(QStringLiteral("x"), {path});
            QMimeData data;
            if (rng.bounded(2u)) data.setUrls({QUrl::fromLocalFile(path)});
            else data.setImageData(QImage::fromData(bytes));
            if (panel.attachImages(&data)) ++taken;
            if (panel.attachedImages().size() > 10)
                while (!panel.attachedImages().isEmpty()) panel.removeAttachedImage(0);
            QCoreApplication::processEvents();
        }
        while (!panel.attachedImages().isEmpty()) panel.removeAttachedImage(0);
        qunsetenv("QUCS_CACHE_DIR");
        qInfo("%d files: %d given to Claude, %d attached", files, given, taken);
    }

    // A reply's images no wider than the panel: a wide plot at the width it
    // has (less the margins, a list's indent), its height in proportion, as
    // it narrows and widens - never past its own size; a small one as it is.
    // (Qt's text layout draws an image at its own size: a plot ran past the
    // panel's edge, as the Markdown preview's had.)
    void repliesImagesFitThePanel()
    {
        const QString work = fresh("imagework");
        QImage wide(1600, 400, QImage::Format_RGB32), small(60, 20, QImage::Format_RGB32);
        wide.fill(Qt::darkCyan);
        small.fill(Qt::darkRed);
        QVERIFY(wide.save(work + "/plot.png") && small.save(work + "/small.png"));
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(work);
        panel.resize(440, 700);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        panel.session()->setProgram("claude");
        panel.session()->handleLine(QJsonDocument(QJsonObject{
            {"type", "assistant"},
            {"message", QJsonObject{{"content", QJsonArray{QJsonObject{
                {"type", "text"},
                {"text", QStringLiteral("The response:\n\n![plot](%1/plot.png)\n\nand ![dot](%1/small.png)\n\n- in a list:\n\n  ![again](%1/plot.png)").arg(work)}}}}}}})
                                        .toJson(QJsonDocument::Compact));
        panel.renderNow();
        QTextBrowser* view = panel.transcript();
        auto images = [view] {
            QList<QSizeF> out;
            for (QTextBlock b = view->document()->begin(); b.isValid(); b = b.next())
                for (QTextBlock::iterator it = b.begin(); !it.atEnd(); ++it)
                    if (it.fragment().charFormat().isImageFormat()) {
                        const QTextImageFormat f = it.fragment().charFormat().toImageFormat();
                        out << QSizeF(f.width(), f.height());
                    }
            return out;
        };
        auto check = [&](const char* when) {
            const QList<QSizeF> got = images();
            QVERIFY2(got.size() >= 3, when);
            const qreal room = view->viewport()->width() - 2 * view->document()->documentMargin();
            for (int k : {0, 2}) {
                QVERIFY2(got.at(k).width() > 0 && got.at(k).width() <= room && got.at(k).width() <= 1600, qPrintable(QStringLiteral("%1: %2 in %3").arg(when).arg(got.at(k).width()).arg(room)));
                QVERIFY2(std::abs(got.at(k).height() - got.at(k).width() / 4) < 1, when);
            }
            QVERIFY2(got.at(2).width() < got.at(0).width(), when);   // (the list's indent)
            QVERIFY2(got.at(1) == QSizeF(60, 20), when);
            QVERIFY2(view->document()->idealWidth() <= view->viewport()->width() + 1, when);
        };
        check("at 440");
        const qreal at440 = images().at(0).width();
        panel.resize(900, 700);
        QTRY_VERIFY(images().at(0).width() > at440 + 300);
        check("at 900");
        panel.resize(300, 700);
        QTRY_VERIFY(images().at(0).width() < at440);
        check("at 300");
        // Rendered again (a reply goes on): fitted again - hidden too (a
        // tab behind another, no resize to fit them on).
        panel.renderNow();
        check("rendered again");
        panel.hide();
        panel.session()->handleLine(QJsonDocument(QJsonObject{
            {"type", "assistant"},
            {"message", QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", QStringLiteral("More: ![plot](%1/plot.png)").arg(work)}}}}}}})
                                        .toJson(QJsonDocument::Compact));
        panel.renderNow();
        QCOMPARE(images().size(), 4);
        QVERIFY2(images().at(3).width() > 0 && images().at(3).width() <= view->viewport()->width(), qPrintable(QString::number(images().at(3).width())));
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        panel.resize(2400, 700);
        QTRY_COMPARE(images().at(0).width(), 1600.0);   // (never enlarged)
    }

    // The resume list's columns: each one's edge dragged by the mouse - the
    // conversation's had been stretched, out of the user's reach -, the
    // widths kept for the next time; a folder's path cut in its middle, its
    // end (the project) seen.
    void resumeColumnsAreResized()
    {
        using namespace qucs_s::claude;
        QucsSettingsFile().remove("ClaudeCode/resumeColumns");
        const QString work = fresh("resumecolumns");
        const QString folder = work + "/a/rather/deep/folder/of/the/workspace/filter_prj";
        QVERIFY(history::save("cols1", {{"title", "A conversation whose first prompt is long enough to be cut short in its column"},
                                        {"folder", folder}, {"sessionId", "s-cols"},
                                        {"entries", QJsonArray{QJsonObject{{"kind", 0}, {"text", "Old prompt"}}}}}));
        ClaudeCodeTabs tabs;
        tabs.setDefaultDirectory(work);

        // (What each cell is drawn with: its elision, by column.)
        class Recorder : public QProxyStyle
        {
        public:
            QMap<int, Qt::TextElideMode> elide;
            void drawControl(ControlElement element, const QStyleOption* option, QPainter* painter, const QWidget* widget) const override
            {
                if (const auto* item = qstyleoption_cast<const QStyleOptionViewItem*>(option); item && element == CE_ItemViewItem)
                    const_cast<Recorder*>(this)->elide[item->index.column()] = item->textElideMode;
                QProxyStyle::drawControl(element, option, painter, widget);
            }
        };
        auto drag = [](QHeaderView* header, int section, int by) {
            const QPoint from(header->sectionViewportPosition(section) + header->sectionSize(section) - 1, header->height() / 2);
            QTest::mousePress(header->viewport(), Qt::LeftButton, {}, from);
            for (int step = 1; step <= 4; ++step) QTest::mouseMove(header->viewport(), from + QPoint(by * step / 4, 0));
            QTest::mouseRelease(header->viewport(), Qt::LeftButton, {}, from + QPoint(by, 0));
        };
        QList<int> widths;
        {
            QScopedPointer<QDialog> dialog(tabs.resumeDialog(work, QString()));
            dialog->resize(900, 400);
            dialog->show();
            QVERIFY(QTest::qWaitForWindowExposed(dialog.data()));
            auto* list = dialog->findChild<QTreeWidget*>("claudeResumeList");
            QVERIFY(list);
            QHeaderView* header = list->header();
            // Narrower, then wider: each of the first three columns.
            for (int s = 0; s < 3; ++s) {
                const int before = header->sectionSize(s);
                drag(header, s, -30);
                QVERIFY2(header->sectionSize(s) <= before - 20, qPrintable(QStringLiteral("column %1: %2 -> %3").arg(s).arg(before).arg(header->sectionSize(s))));
                const int narrowed = header->sectionSize(s);
                drag(header, s, 60);
                QVERIFY2(header->sectionSize(s) >= narrowed + 40, qPrintable(QStringLiteral("column %1: %2 -> %3").arg(s).arg(narrowed).arg(header->sectionSize(s))));
            }
            for (int s = 0; s < 3; ++s)
                QVERIFY2(header->sectionResizeMode(s) == QHeaderView::Interactive, qPrintable(QString::number(s)));
            // The folder's cut in its middle (its end shown), the title's at
            // its end.
            header->resizeSection(1, 160);
            Recorder recorder;
            list->setStyle(&recorder);
            list->viewport()->grab();
            QCOMPARE(recorder.elide.value(1, Qt::ElideNone), Qt::ElideMiddle);
            QCOMPARE(recorder.elide.value(0, Qt::ElideNone), Qt::ElideRight);
            list->setStyle(nullptr);
            for (int s = 0; s < 3; ++s) widths << header->sectionSize(s);
            dialog->reject();
        }
        // Opened again: as they were left.
        QScopedPointer<QDialog> again(tabs.resumeDialog(work, QString()));
        again->resize(900, 400);
        again->show();
        QVERIFY(QTest::qWaitForWindowExposed(again.data()));
        QHeaderView* header = again->findChild<QTreeWidget*>("claudeResumeList")->header();
        for (int s = 0; s < 3; ++s) QCOMPARE(header->sectionSize(s), widths.at(s));
        again->reject();
        QucsSettingsFile().remove("ClaudeCode/resumeColumns");
        QDir(history::directory()).removeRecursively();
    }

    // Slash commands: the dock's own run here (never sent to Claude), Claude
    // Code's sent as typed - no note of the document, which would be taken
    // for arguments; a path is no command. Typing "/" offers them: the
    // arrows choose, Tab puts one in, Enter runs it, Esc puts them away.
    void slashCommandsAreUnderstood()
    {
        QucsSettingsFile().remove("ClaudeCode/slashCommands");
        const QString work = fresh("slashwork");
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(work);
        panel.setDocumentProvider([work] { return work + "/amp.sch"; });
        panel.resize(440, 700);
        panel.show();
        QSignalSpy closing(&panel, &ClaudeCodePanel::closeRequested);
        QSignalSpy resuming(&panel, &ClaudeCodePanel::resumeRequested);
        QSignalSpy ending(&panel, &ClaudeCodePanel::conversationEnding);

        // The dock's.
        QVERIFY(panel.runCommand("/help"));
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains("/resume"));
        QVERIFY(panel.transcriptText().contains("/compact"));   // Claude Code's, named
        QVERIFY(panel.runCommand("/status"));
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains("not started yet"));
        QVERIFY(panel.runCommand("/rename Filter work"));
        QCOMPARE(panel.title(), QStringLiteral("Filter work"));
        QVERIFY(panel.runCommand("/permissions plan"));
        bool plan = false;
        for (QAction* a : panel.permissionActions()) plan = plan || (a->isChecked() && a->data().toString() == "plan");
        QVERIFY(plan);
        QVERIFY(panel.runCommand("/permissions ask"));
        QString some;
        for (QAction* a : panel.modelActions())
            if (!a->data().toString().isEmpty() && some.isEmpty()) some = a->data().toString();
        QVERIFY(!some.isEmpty());
        QVERIFY(panel.runCommand("/model " + some));
        QCOMPARE(panel.session()->model(), some);
        QVERIFY(panel.runCommand("/quit"));
        QCOMPARE(closing.count(), 1);
        QVERIFY(panel.runCommand("/resume filter"));
        QCOMPARE(resuming.last().at(0).toString(), QStringLiteral("filter"));
        QVERIFY(panel.runCommand("/clear"));
        QVERIFY(ending.count() >= 1);
        QVERIFY(!panel.hasConversation());
        QCOMPARE(panel.title(), QStringLiteral("New conversation"));
        // Not the dock's: Claude Code's, or none.
        QVERIFY(!panel.runCommand("/compact keep the math"));
        QVERIFY(!panel.runCommand("/Users/me/amp.sch explain it"));
        QVERIFY(!panel.runCommand("plain words"));

#ifndef Q_OS_WIN   // (the fake claude is a shell script)
        QFile::remove(dir.filePath("prompts"));
        panel.session()->setProgram(script("writer", kWriter));
        panel.composer()->setPlainText("/compact keep the math");
        panel.sendComposer();
        QTRY_VERIFY_WITH_TIMEOUT(read(dir.filePath("prompts")).contains("keep the math"), 10000);
        QVERIFY(!read(dir.filePath("prompts")).contains("The document open in Qucs-S"));
        panel.session()->stop();
        QTRY_VERIFY(!panel.session()->isBusy());
        panel.session()->reset();
        QFile::remove(dir.filePath("prompts"));
        panel.composer()->setPlainText("/Users/me/amp.sch explain it");
        panel.sendComposer();
        QTRY_VERIFY_WITH_TIMEOUT(read(dir.filePath("prompts")).contains("explain it"), 10000);
        QVERIFY(read(dir.filePath("prompts")).contains("The document open in Qucs-S"));   // (a prompt)
        panel.session()->stop();
        QTRY_VERIFY(!panel.session()->isBusy());
        panel.session()->reset();
#endif

        // The list as "/" is typed.
        QListWidget* list = panel.commandList();
        panel.composer()->setPlainText("/re");
        QVERIFY(list->isVisible());
        QStringList offered;
        for (int i = 0; i < list->count(); ++i) offered << list->item(i)->data(Qt::UserRole).toString();
        QCOMPARE(offered.mid(0, 3), QStringList({"resume", "rename", "review"}));
        QVERIFY(offered.contains("security-review"));   // (containing it, after)
        QTest::keyClick(panel.composer(), Qt::Key_Down);
        QTest::keyClick(panel.composer(), Qt::Key_Tab);
        QCOMPARE(panel.composer()->toPlainText(), QStringLiteral("/rename "));
        QVERIFY(!list->isVisible());
        panel.composer()->setPlainText("/sta");
        QVERIFY(list->isVisible());
        QTest::keyClick(panel.composer(), Qt::Key_Escape);
        QVERIFY(!list->isVisible());
        panel.composer()->setPlainText("/hel");
        QTest::keyClick(panel.composer(), Qt::Key_Return);   // runs /help
        QVERIFY(panel.composer()->toPlainText().isEmpty());
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains("Commands"));
        panel.composer()->setPlainText("/nothing-like-it");
        QVERIFY(!list->isVisible());
        panel.composer()->setPlainText("/re x");
        QVERIFY(!list->isVisible());
        // Claude Code's, as it said at its start, kept for the list.
        QucsSettingsFile().setValue("ClaudeCode/slashCommands", QStringList{"my-skill", "compact"});
        panel.composer()->setPlainText("/my");
        QCOMPARE(list->count(), 1);
        QCOMPARE(list->item(0)->data(Qt::UserRole).toString(), QStringLiteral("my-skill"));
        panel.composer()->clear();
        QucsSettingsFile().remove("ClaudeCode/slashCommands");
    }

    // Renames among everything else the tabs go through - opened, closed,
    // moved, brought forward, begun again, their menus - in any order:
    // one editor at most, over a tab that is there, and every tab says
    // its conversation's title.
    void renamingSurvivesAnything()
    {
        ClaudeCodeTabs tabs;
        tabs.setDefaultDirectory(fresh("renamefuzz"));
        tabs.resize(360, 500);
        tabs.show();
        tabs.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&tabs));
        QTabBar* bar = tabs.tabWidget()->tabBar();
        std::mt19937 rng(20260925);
        const auto pick = [&rng](int n) { return int(rng() % unsigned(n)); };
        const QStringList words{"", " ", "Amplifier", "&&", "a & b", "  spaced   out  ", "Ω filter",
                                QString(150, QLatin1Char('x')), "\t", "New conversation", "émoji 🎛"};
        int renaming = 0;   // rounds with a rename under way
        for (int round = 0; round < 1500; ++round) {
            const QList<ClaudeCodePanel*> all = tabs.panels();
            ClaudeCodePanel* some = all.at(pick(int(all.size())));
            QLineEdit* editor = tabs.renameEditor();
            switch (pick(14)) {
            case 0: tabs.renameConversation(some); break;
            case 1: if (editor) editor->insert(words.at(pick(int(words.size())))); break;   // (typed)
            case 2: if (editor) QTest::keyClick(editor, Qt::Key_Return); break;
            case 3: if (editor) QTest::keyClick(editor, Qt::Key_Escape); break;
            case 4: if (editor) some->composer()->setFocus(); break;
            case 5: if (tabs.count() < 7) tabs.newConversation(); break;
            case 6: tabs.closeConversation(some, false); break;
            case 7: tabs.showConversation(some); break;
            case 8: if (tabs.count() > 1) bar->moveTab(pick(tabs.count()), pick(tabs.count())); break;
            case 9: some->setName(words.at(pick(int(words.size())))); break;
            case 10: some->newConversation(); break;
            case 11: {
                std::unique_ptr<QMenu> menu(tabs.tabMenu(pick(tabs.count())));
                const QList<QAction*> actions = menu->actions();
                QAction* a = actions.at(pick(int(actions.size())));
                if (!a->isSeparator() && a->isEnabled()) a->trigger();
                break;
            }
            case 12: {
                const QRect r = bar->tabRect(pick(tabs.count()));
                QTest::mouseDClick(bar, Qt::LeftButton, Qt::NoModifier, r.center());
                break;
            }
            default:
                if (editor) editor->setText(words.at(pick(int(words.size()))));
                QCoreApplication::processEvents();   // (the menus' queued items)
                break;
            }
            QVERIFY(tabs.count() >= 1);
            if (QLineEdit* now = tabs.renameEditor()) {
                ++renaming;
                QVERIFY(now->isVisible());
                QVERIFY(bar->rect().intersects(now->geometry()));
            }
            // (One that finished goes a moment later, hidden.)
            const QList<QLineEdit*> editors = bar->findChildren<QLineEdit*>();
            QCOMPARE(std::count_if(editors.cbegin(), editors.cend(), [](QLineEdit* e) { return !e->isHidden(); }),
                     tabs.renameEditor() != nullptr ? 1 : 0);
            for (int i = 0; i < tabs.count(); ++i) {
                auto* panel = qobject_cast<ClaudeCodePanel*>(tabs.tabWidget()->widget(i));
                QVERIFY(panel != nullptr);
                QCOMPARE(tabs.tabWidget()->tabText(i), QString(panel->title()).replace("&", "&&"));
                QCOMPARE(panel->name(), panel->name().simplified());
            }
        }
        QVERIFY(renaming > 150);
    }

    // The dock: the conversation as it goes, the permission card and its
    // buttons, Enter to send, the suggestions, a file Claude changed.
    void theDockShowsTheConversation()
    {
        skipWithoutShell();
        QFile::remove(dir.filePath("answers"));
        const QString work = fresh("dockwork");
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(work);
        panel.setDocumentProvider([work] { return work + "/amp.sch"; });
        panel.session()->setProgram(script("writer", kWriter));
        panel.resize(420, 700);
        panel.show();
        QCOMPARE(panel.workingDirectory(), work);
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains(QDir::toNativeSeparators(work).section('/', -1)));

        // A suggestion fills the prompt.
        emit panel.transcript()->anchorClicked(QUrl("prompt:0"));
        QVERIFY(panel.composer()->toPlainText().contains("open schematic"));
        QVERIFY(panel.attachButton()->isChecked());

        panel.composer()->setPlainText("Write hi to out.txt");
        QSignalSpy changed(&panel, &ClaudeCodePanel::filesChanged);
        QSignalSpy asks(panel.session(), &Session::permissionRequested);
        QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
        QApplication::sendEvent(panel.composer(), &enter);
        QVERIFY(panel.composer()->toPlainText().isEmpty());
        QCOMPARE(panel.sendButton()->text(), QStringLiteral("Stop"));

        QVERIFY(asks.wait(10000));
        QVERIFY(read(dir.filePath("prompts")).contains("amp.sch"));   // the open document went along
        QVERIFY(panel.permissionCard()->isVisible());
        QVERIFY(panel.allowEditsButton()->isVisible());
        panel.allowButton()->click();
        QVERIFY(!panel.permissionCard()->isVisible());
        QVERIFY(changed.count() == 1 || changed.wait(10000));
        QCOMPARE(changed.last().at(0).toStringList(), QStringList{work + "/out.txt"});
        panel.renderNow();
        const QString text = panel.transcriptText();
        QVERIFY(text.contains("Write hi to out.txt"));
        QVERIFY(text.contains("amp.sch"));
        QVERIFY(text.contains("I will write the file."));
        QVERIFY(text.contains("Write"));
        QVERIFY(text.contains("Done: wrote out.txt."));   // Markdown, drawn
        // What the turn took: none of it at first (as usageShown() has it
        // before any is chosen).
        QCOMPARE(ClaudeCodePanel::usageShown(), 0);
        QVERIFY2(text.contains("Done in 1.2 s  ·  2 steps  ·  changed out.txt"), qPrintable(text));
        QVERIFY(!text.contains("tokens"));
        QVERIFY(!text.contains("$"));
        // Its tokens, as soon as chosen; each kind of them in its tooltip.
        ClaudeCodePanel::setUsageShown(ClaudeCodePanel::PromptTokens | ClaudeCodePanel::ConversationTokens);
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains("Done in 1.2 s  ·  12.8k tokens  ·  2 steps  ·  changed out.txt"));
        QVERIFY(!panel.transcriptText().contains("tokens in all"));   // (the conversation's is the prompt's)
        QVERIFY(toolTipOf(panel.transcript()->document(), "12.8k tokens").contains(QLocale().toString(10500)));
        // The costs shown, and the tokens not, as soon as chosen.
        ClaudeCodePanel::setUsageShown(ClaudeCodePanel::PromptCost | ClaudeCodePanel::ConversationCost);
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains("Done in 1.2 s  ·  $0.012  ·  2 steps  ·  changed out.txt"));
        QVERIFY(!panel.transcriptText().contains("tokens"));
        ClaudeCodePanel::setUsageShown(ClaudeCodePanel::ConversationTokens);
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains("12.8k tokens in all"));
        ClaudeCodePanel::setUsageShown(0);
        panel.renderNow();
        QVERIFY(panel.transcriptText().contains("Done in 1.2 s  ·  2 steps  ·  changed out.txt"));
        QCOMPARE(panel.sendButton()->text(), QStringLiteral("Send"));
        QVERIFY(panel.stateLabel()->text().contains("ready"));

        panel.newConversation();
        panel.renderNow();
        QVERIFY(!panel.transcriptText().contains("Write hi"));
        QVERIFY(panel.session()->sessionId().isEmpty());
    }

    // Nothing going on, nothing drawn - also after the look changed.
    void anIdleDockIsQuiet()
    {
        ClaudeCodePanel panel;
        panel.setDefaultDirectory(fresh("quiet"));
        panel.show();
        QTest::qWait(200);
        int drawn = 0;
        connect(panel.transcript()->document(), &QTextDocument::contentsChanged, &panel, [&drawn] { ++drawn; });
        QTest::qWait(400);
        QCOMPARE(drawn, 0);

        QPalette dark = QApplication::palette();
        dark.setColor(QPalette::Base, QColor(0x1b, 0x1c, 0x20));
        dark.setColor(QPalette::Text, QColor(0xe6, 0xe6, 0xe6));
        const QPalette before = QApplication::palette();
        QApplication::setPalette(dark);
        QTest::qWait(300);
        drawn = 0;
        QTest::qWait(400);
        QCOMPARE(drawn, 0);
        QApplication::setPalette(before);
    }

    // In the application, the conversation's text takes the editing keys:
    // Cmd+C copies the text chosen there and Cmd+A chooses all of it; Cut,
    // Paste, Delete and Backspace do nothing - the schematic open behind it,
    // all of it chosen, untouched. (Its text read-only, Qt left the keys to
    // the window's Edit menu: Copy copied the schematic's selection, Delete
    // and Cut took its parts. Right-click > Copy alone worked.) Edit > Copy
    // from the menu copies the text chosen too.
    void theConversationsTextTakesTheKeys()
    {
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        QucsSettings.firstRun = false;
        QucsSettings.NgspiceExecutable = QStandardPaths::findExecutable("sh");
        QucsSettings.S4Qworkdir = dir.filePath("s4q");
        QucsSettings.tempFilesDir.setPath(dir.filePath("s4q"));
        QDir().mkpath(dir.filePath("s4q"));
        QucsVersion = VersionTriplet(PACKAGE_VERSION);
        Module::registerModules();
        const QString workspace = fresh("keysWorkspace");
        QucsSettings.qucsWorkspaceDir.setPath(workspace);
        QDir(qucs_s::claude::history::directory()).removeRecursively();

        QucsApp app(false);
        MainGuard guard(&app);
        ClaudeCodePanel* panel = app.claudeCode()->current();
        QVERIFY(panel != nullptr);
        app.resize(1200, 800);
        app.show();
        app.claudeDockWidget()->show();
        QVERIFY(QTest::qWaitForWindowExposed(&app));
        app.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&app));
        // A schematic, all of it chosen.
        const QString file = workspace + "/rc.sch";
        QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/ngspice/RF/Miscellaneous/RCL_resonance.sch"), file));
        QFile::setPermissions(file, QFile::ReadOwner | QFile::WriteOwner);
        QVERIFY(app.gotoPage(file, false, false));
        auto* doc = dynamic_cast<Schematic*>(app.getDoc());
        QVERIFY(doc != nullptr);
        const std::size_t parts = doc->a_DocComps.size();
        QVERIFY(parts > 2);
        doc->selectElements(doc->allBoundingRect().marginsAdded(QMargins{1, 1, 1, 1}), true, false);
        // A reply, some of it chosen, the conversation in focus.
        panel->session()->setProgram("claude");
        panel->session()->handleLine(R"({"type":"assistant","message":{"content":[{"type":"text","text":"The cutoff is 1.59 kHz here."}]}})");
        QTextBrowser* view = panel->transcript();
        QTRY_VERIFY(view->toPlainText().contains("1.59 kHz"));
        const QTextCursor chosen = view->document()->find(QStringLiteral("1.59 kHz"));
        QVERIFY(!chosen.isNull());
        view->setTextCursor(chosen);
        view->setFocus();
        QTRY_VERIFY(view->hasFocus());
        QApplication::clipboard()->setText(QStringLiteral("before"));
        QTest::keySequence(view, QKeySequence::Copy);
        QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("1.59 kHz"));
        // The others: nothing here, nothing to the schematic.
        QTest::keySequence(view, QKeySequence::Cut);
        QTest::keySequence(view, QKeySequence::Paste);
        QTest::keyClick(view, Qt::Key_Backspace);
        QTest::keyClick(view, Qt::Key_Delete);
        QCOMPARE(doc->a_DocComps.size(), parts);
        QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("1.59 kHz"));
        QVERIFY(view->toPlainText().contains("1.59 kHz"));
        QCOMPARE(app.getDoc(), static_cast<QucsDoc*>(doc));
        // All of the conversation.
        QTest::keySequence(view, QKeySequence::SelectAll);
        QCOMPARE(view->textCursor().selectionStart(), 0);
        QCOMPARE(view->textCursor().selectionEnd(), view->document()->characterCount() - 1);
        // Edit > Copy from the menu: the text chosen.
        view->setTextCursor(chosen);
        QApplication::clipboard()->setText(QStringLiteral("before"));
        QVERIFY(QMetaObject::invokeMethod(&app, "slotEditCopy"));
        QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("1.59 kHz"));
        // Reply: the quote in the dock's composer, the focus there, and what
        // is typed next its - not the schematic's, all of it still chosen.
        QCOMPARE(rightClick(view->viewport(), view->cursorRect(chosen).center(), "Reply").value(0), QStringLiteral("Reply"));
        QPlainTextEdit* composer = panel->composer();
        QCOMPARE(composer->toPlainText(), QStringLiteral("> 1.59 kHz\n\n"));
        app.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&app));
        QTRY_VERIFY(composer->hasFocus());
        QTest::keyClicks(QApplication::focusWidget(), "why");
        QTest::keyClick(QApplication::focusWidget(), Qt::Key_Backspace);
        QCOMPARE(composer->toPlainText(), QStringLiteral("> 1.59 kHz\n\nwh"));
        QCOMPARE(doc->a_DocComps.size(), parts);
        QCOMPARE(app.getDoc(), static_cast<QucsDoc*>(doc));
        panel->session()->reset();
        app.closeAllFiles();
    }

    // In the application: the dock works in the workspace folder and moves
    // with it, the status bar says what Claude does and brings the dock,
    // and a file Claude changed is loaded again - unless it has unsaved
    // changes in Qucs-S.
    void theApplicationWorksWithTheDock()
    {
        QucsSettings.DefaultSimulator = spicecompat::simNgspice;
        QucsSettings.firstRun = false;
        QucsSettings.NgspiceExecutable = QStandardPaths::findExecutable("sh");
        QucsSettings.XyceExecutable = "xyce";
        QucsSettings.SpiceOpusExecutable = "spiceopus";
        QucsSettings.S4Qworkdir = dir.filePath("s4q");
        QucsSettings.tempFilesDir.setPath(dir.filePath("s4q"));
        QDir().mkpath(dir.filePath("s4q"));
        QucsVersion = VersionTriplet(PACKAGE_VERSION);
        Module::registerModules();
        const QString workspace = fresh("workspace");
        QucsSettings.qucsWorkspaceDir.setPath(workspace);
        QDir(qucs_s::claude::history::directory()).removeRecursively();   // (none to reopen)

        QucsApp app(false);
        MainGuard guard(&app);
        ClaudeCodeTabs* tabs = app.claudeCode();
        QVERIFY(tabs != nullptr);
        ClaudeCodePanel* panel = tabs->current();
        QVERIFY(panel != nullptr);
        QCOMPARE(panel->workingDirectory(), QDir(workspace).absolutePath());
        QVERIFY(app.claudeDockWidget()->isHidden());

        // The status bar.
        auto* chip = app.findChild<QToolButton*>("statusClaude");
        QVERIFY(chip != nullptr);
        panel->session()->setProgram(QString());
        QVERIFY(chip->text().contains("not installed"));
        panel->session()->setProgram("claude");
        panel->session()->handleLine(R"({"type":"control_request","request_id":"r1","request":{"subtype":"can_use_tool","tool_name":"Bash","input":{"command":"ls"}}})");
        QVERIFY(chip->text().contains("needs you"));
        QVERIFY(!app.claudeDockWidget()->isHidden());   // a question brings the dock
        QVERIFY(panel->permissionCard()->isVisibleTo(panel));
        panel->session()->reset();
        QVERIFY(!panel->permissionCard()->isVisibleTo(panel));
        app.resize(1200, 800);
        app.show();
        chip->click();
        QVERIFY(app.claudeDockWidget()->isHidden());
        chip->click();
        QVERIFY(app.claudeDockWidget()->isVisible());
        // It goes down to the status bar, the dock at the bottom beside it.
        QDockWidget* bottom = app.messages()->msgDock;
        bottom->show();
        QTRY_VERIFY(bottom->isVisible() && bottom->height() > 0);
        QTRY_VERIFY(bottom->geometry().right() < app.claudeDockWidget()->geometry().left());
        QVERIFY(app.claudeDockWidget()->geometry().bottom() > bottom->geometry().top());

        // A second conversation waits behind the first: the chip says so
        // (and that another is there), and leads to it.
        ClaudeCodePanel* second = tabs->newConversation();
        tabs->showConversation(panel);
        second->session()->setProgram("claude");
        second->session()->handleLine(R"({"type":"control_request","request_id":"r2","request":{"subtype":"can_use_tool","tool_name":"Bash","input":{"command":"ls"}}})");
        QVERIFY(chip->text().contains("needs you"));
        QVERIFY(chip->toolTip().contains("New conversation"));
        chip->click();
        QCOMPARE(tabs->current(), second);
        QVERIFY(app.claudeDockWidget()->isVisible());
        second->session()->reset();
        QVERIFY(tabs->closeConversation(second, false));
        QCOMPARE(tabs->current(), panel);

        // Another workspace: the dock goes along.
        const QString other = fresh("workspace2");
        QucsSettings.qucsWorkspaceDir.setPath(other);
        tabs->setDefaultDirectory(QucsSettings.qucsWorkspaceDir.absolutePath());
        QCOMPARE(panel->workingDirectory(), QDir(other).absolutePath());

        // A schematic Claude changed.
        const QString file = workspace + "/rc.sch";
        QVERIFY(QFile::copy(QStringLiteral(QUCS_EXAMPLES_DIR "/ngspice/RF/Miscellaneous/RCL_resonance.sch"), file));
        QFile::setPermissions(file, QFile::ReadOwner | QFile::WriteOwner);
        QVERIFY(app.gotoPage(file, false, false));
        auto* doc = dynamic_cast<Schematic*>(app.getDoc());
        QVERIFY(doc != nullptr);
        const auto resistance = [doc] {
            for (auto* c : doc->a_DocComps)
                if (c->Name == "R1") return c->Props.front()->Value;
            return QString();
        };
        QCOMPARE(resistance(), QStringLiteral("30"));
        QString text = read(file);
        QVERIFY(text.contains("\"30\""));
        const auto rewrite = [&](const QString& from, const QString& to) {
            text.replace(from, to);
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(text.toUtf8());
        };
        rewrite("\"30\"", "\"47\"");
        app.reloadChangedFiles({file});
        doc = dynamic_cast<Schematic*>(app.getDoc());
        QCOMPARE(resistance(), QStringLiteral("47"));
        panel->renderNow();
        QVERIFY(panel->transcriptText().contains("rc.sch loaded again"));
        // Whose edit, to the tools: the file's, when nothing says whose - a
        // conversation's, when its turn reports it changed the file.
        QCOMPARE(doc->recentEdits().last().by, QucsDoc::kOnDisk);
        rewrite("\"47\"", "\"39\"");
        emit panel->filesChanged({file});
        doc = dynamic_cast<Schematic*>(app.getDoc());
        QCOMPARE(resistance(), QStringLiteral("39"));
        QCOMPARE(doc->recentEdits().last().by, panel->session()->caller());
        rewrite("\"39\"", "\"47\"");
        app.reloadChangedFiles({file});
        QCOMPARE(resistance(), QStringLiteral("47"));

        // Unsaved changes of its own: left as it is.
        doc->setChanged(true, true);
        rewrite("\"47\"", "\"68\"");
        app.reloadChangedFiles({file});
        QCOMPARE(resistance(), QStringLiteral("47"));
        panel->renderNow();
        QVERIFY(panel->transcriptText().contains("unsaved changes"));
        doc->setChanged(false);

        // Changed while its symbol is edited: loaded, the symbol still in
        // front, and the schematic's nodes are its own.
        app.symEdit->trigger();
        QVERIFY(doc->getSymbolMode());
        doc->setChanged(false);   // (the symbol it had not, made)
        rewrite("\"68\"", "\"56\"");
        app.reloadChangedFiles({file});
        QCOMPARE(resistance(), QStringLiteral("56"));
        QVERIFY(doc->getSymbolMode());
        QVERIFY(doc->a_Nodes->empty());
        QCOMPARE(app.symEdit->text(), QStringLiteral("Edit Schematic"));
        app.symEdit->trigger();
        QVERIFY(!doc->getSymbolMode());
        QVERIFY(!doc->a_DocNodes.empty());
        doc->setChanged(false);   // (made again, the file has none)

        // A spreadsheet Claude changed ("could not
        // be loaded again", the old table kept - and saved over Claude's):
        // loaded again, the cell in front kept.
        const QString csv = workspace + "/results.csv";
        const auto writeCsv = [&](const QByteArray& text) {
            QFile f(csv);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(text);
        };
        writeCsv("t,v\n0,1\n1,2\n2,3\n");
        QVERIFY(app.gotoPage(csv, false, false));
        auto* sheet = dynamic_cast<SheetDoc*>(app.getDoc());
        QVERIFY(sheet != nullptr);
        sheet->view()->setCurrentIndex(sheet->view()->model()->index(2, 1));
        writeCsv("t,v,w\n0,1,9\n1,2,8\n2,3,7\n");
        app.reloadChangedFiles({csv});
        QCOMPARE(sheet->sheet().columnCount(), 3);
        QCOMPARE(sheet->sheet().at(2, 2).text, QStringLiteral("8"));
        QCOMPARE(sheet->view()->currentIndex().row(), 2);
        QCOMPARE(sheet->view()->currentIndex().column(), 1);
        QVERIFY(!sheet->getDocChanged());
        panel->renderNow();
        QVERIFY(panel->transcriptText().contains("results.csv loaded again"));

        // Unsaved changes of its own: not loaded, and its Save asks before
        // writing over what Claude wrote - Cancel keeps Claude's.
        sheet->setCell(0, 0, "time");
        QVERIFY(sheet->getDocChanged());
        QTest::qWait(1100);   // (a newer time on the file than its load)
        writeCsv("t,v\n5,5\n");
        app.reloadChangedFiles({csv});
        QCOMPARE(sheet->sheet().at(0, 0).text, QStringLiteral("time"));
        const auto saveAnswering = [&](const QString& button) {
            QString asked;
            QTimer answer;
            connect(&answer, &QTimer::timeout, [&] {
                auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
                if (box == nullptr || box->objectName() != "writeOverChanged") return;
                asked = box->text();
                for (QAbstractButton* b : box->buttons())
                    if (b->text() == button) b->click();
                answer.stop();
            });
            answer.start(20);
            const bool saved = app.saveFile(sheet);
            return std::make_pair(saved, asked);
        };
        auto [saved, asked] = saveAnswering("Cancel");
        QVERIFY(!saved);
        QVERIFY2(asked.contains("results.csv was changed by another program"), qPrintable(asked));
        QCOMPARE(read(csv), QStringLiteral("t,v\n5,5\n"));
        std::tie(saved, asked) = saveAnswering("Write Over It");
        QVERIFY(saved);
        QVERIFY(read(csv).startsWith("time,"));
        std::tie(saved, asked) = saveAnswering("Write Over It");   // (saved here since: not asked)
        QVERIFY(saved && asked.isEmpty());

        // Written by another program: followed too, as schematics are.
        QTest::qWait(1100);
        writeCsv("t,v\n7,7\n");
        QTRY_COMPARE_WITH_TIMEOUT(sheet->sheet().at(1, 0).text, QStringLiteral("7"), 10000);
        QVERIFY(app.closeAllFiles());
    }
};

QTEST_MAIN(TestClaudeCode)
#include "test_claude_code.moc"
