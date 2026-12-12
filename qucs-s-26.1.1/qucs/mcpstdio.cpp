/*
 * mcpstdio.cpp - Qucs-S's tools as an MCP server on stdin and stdout,
 *                with no window on screen (qucs-s --mcp-server)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "mcpstdio.h"

#include "claudejobs.h"
#include "gitrepo.h"

#include "main.h"
#include "mcpserver.h"
#include "qucs.h"
#include "qucscontrol.h"
#include "qucsdoc.h"
#include "schematic.h"

#include <QApplication>
#include <QFile>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QMessageBox>
#include <QPointer>
#include <QTimer>

#include <atomic>
#include <cstdio>
#include <iostream>
#include <string>
#include <thread>

#ifdef Q_OS_WIN
#include <io.h>
#define QUCS_DUP _dup
#define QUCS_DUP2 _dup2
#define QUCS_FILENO _fileno
#else
#include <cerrno>
#include <csignal>
#include <poll.h>
#include <unistd.h>
#define QUCS_DUP dup
#define QUCS_DUP2 dup2
#define QUCS_FILENO fileno
#endif

namespace qucs_s::mcp {

namespace {
#ifndef Q_OS_WIN
// (A handler, not SIG_IGN: whatever runs a program for the server, the
// program gets the default back at its exec, as SIG_IGN it would keep -
// QProcess restores it in its child itself. Qt may well have set SIGPIPE
// aside already; the server does not lean on it.)
void noSigpipe(int) {}

// The line written whole. Where the answers' end does not block - a client
// that made it so, or a parent that left it so - a full pipe is waited on
// until the client reads, as a blocking end waits: not the client gone.
// (It was: the answer cut at the pipe's size, and the server ended.)
bool writeAll(int fd, const QByteArray& line)
{
    const char* p = line.constData();
    qsizetype left = line.size();
    while (left > 0) {
        const ssize_t n = ::write(fd, p, size_t(left));
        if (n > 0) {
            p += n;
            left -= n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd w{fd, POLLOUT, 0};   // (its end closed meanwhile: the next write says so)
            if (::poll(&w, 1, -1) < 0 && errno != EINTR) return false;
        } else {
            return false;
        }
    }
    return true;
}
#endif
// The server is over: lines still read are dropped.
std::atomic<bool> s_over{false};
} // namespace

bool askedFor(int argc, char* argv[])
{
    for (int i = 1; i < argc; ++i)
        if (qstrcmp(argv[i], "--mcp-server") == 0 || qstrcmp(argv[i], "-mcp-server") == 0) return true;
    return false;
}

QString workspaceAsked(int argc, char* argv[])
{
    for (int i = 1; i < argc; ++i) {
        const QString a = QString::fromLocal8Bit(argv[i]);
        if ((a == QLatin1String("--workspace") || a == QLatin1String("-workspace")) && i + 1 < argc) return QString::fromLocal8Bit(argv[i + 1]);
        if (a.startsWith(QLatin1String("--workspace="))) return a.mid(12);
    }
    return {};
}

void prepareHeadless()
{
    // No window on screen, and no claude or gh run by the dock of this
    // instance (the client is what talks to Claude).
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    if (qEnvironmentVariableIsEmpty("QUCS_CLAUDE")) qputenv("QUCS_CLAUDE", "/nonexistent/claude");
    if (qEnvironmentVariableIsEmpty("QUCS_GH")) qputenv("QUCS_GH", "/nonexistent/gh");
}

QTimer* closeDialogsWhileStarting()
{
    // What would ask at the start (no ngspice found, a first run) waits
    // for no one: closed, and said on stderr.
    auto* timer = new QTimer;
    timer->setInterval(100);
    QObject::connect(timer, &QTimer::timeout, [] {
        if (QWidget* dialog = QApplication::activeModalWidget()) {
            // (A message box's title may be empty - on macOS it has none:
            // its first line then, "No simulation backend found!".)
            QString what = dialog->windowTitle();
            if (auto* box = qobject_cast<QMessageBox*>(dialog); box != nullptr && (what.isEmpty() || what == QLatin1String("Error")))
                what = box->text().section(QLatin1Char('\n'), 0, 0).trimmed();
            fprintf(stderr, "qucs-s --mcp-server: closed \"%s\" at the start\n", qPrintable(what));
            dialog->close();
        }
    });
    timer->start();
    return timer;
}

int runStdio(QApplication& app, QucsApp* window, QTimer* startupCloser)
{
    auto* control = window->findChild<QucsControl*>();
    if (control == nullptr) {
        fprintf(stderr, "qucs-s --mcp-server: Claude's tools are not in this build\n");
        return 1;
    }
    // Messages go out on a copy of stdout; stdout itself is stderr from
    // here on, so that nothing else can write into the stream.
    fflush(stdout);
    const int fd = QUCS_DUP(QUCS_FILENO(stdout));
    QUCS_DUP2(QUCS_FILENO(stderr), QUCS_FILENO(stdout));
    auto* out = new QFile(&app);
    if (fd < 0 || !out->open(fd, QIODevice::WriteOnly, QFileDevice::AutoCloseHandle)) {
        fprintf(stderr, "qucs-s --mcp-server: stdout cannot be written\n");
        return 1;
    }
#ifndef Q_OS_WIN
    // A client that closes its end of the answers - stdin left open - is
    // gone: the write fails, and the server stops what it waited for and
    // ends. (The failure went unseen and the server on, a clone's git with
    // it; and where nothing had set SIGPIPE aside, its default would end
    // the server at that write, the git going on.)
    struct sigaction quiet {};
    quiet.sa_handler = noSigpipe;
    sigemptyset(&quiet.sa_mask);
    ::sigaction(SIGPIPE, &quiet, nullptr);
#endif
    control->setHeadless(true);   // (a message box in a call: answered for no one)
    // (Its jobs are its own, this run's: the file of the window's jobs is the
    // application's, which a server neither reads nor writes.)
    qucs_s::claude::jobs::Registry::instance().reset();
    auto* server = new Server(control, &app);
    // (One conversation: what changed since its last call is told, as the
    // dock's are told.)
    constexpr quint64 caller = 1;
    server->setCaller(caller);
    // Called as its line is taken (each on the main thread, in turn): a
    // request after it - a resource read, another call - finds its change
    // made, unless the tool goes on in the background (a simulation).
    server->setCall([control](const QString& tool, const QJsonObject& arguments, std::function<void(const QJsonObject&)> done) {
        control->callToolFor(caller, tool, arguments, done);
    });
    QPointer<QTimer> closer(startupCloser);
    // The requests being answered, whether stdin has ended, and whether the
    // client is gone: the server ends when the first two are over, not
    // before the last answer is written - or when the client is gone.
    struct Pending {
        int open = 0;
        bool ended = false;
        bool gone = false;      // the client gone: nothing more written
        bool stopped = false;   // ... and what it waited for stopped: the end
    };
    auto* pending = new Pending;
    const auto finish = [pending] {
        if (!pending->stopped && (pending->gone || !pending->ended || pending->open > 0)) return;
        if (s_over.exchange(true)) return;
        // Unsaved changes are the client's to save: left, and said.
        int unsaved = 0;
        if (QucsMain != nullptr)
            for (QucsDoc* d : QucsMain->allDocuments())
                if (d->getDocChanged()) {
                    ++unsaved;
                    if (auto* sch = dynamic_cast<Schematic*>(d)) sch->setChanged(false);
                    d->setDocChanged(false);
                }
        if (unsaved > 0) fprintf(stderr, "qucs-s --mcp-server: %d document(s) with unsaved changes left as they were saved\n", unsaved);
        QCoreApplication::quit();
    };
    // The client gone: what it waited for stopped (a clone could take ten
    // minutes, and its git outlive the server), and the server ends. (Later,
    // from the event loop: a write that finds it gone may be a git job's
    // own answer, its job not to be deleted under it.)
    const auto clientGone = [server, window, pending, finish](const char* how) {
        if (pending->gone) return;
        pending->gone = true;
        QTimer::singleShot(0, server, [window, pending, finish, how] {
            const QList<qucs_s::git::Job*> jobs = window->findChildren<qucs_s::git::Job*>();
            fprintf(stderr, "qucs-s --mcp-server: the client is gone (%s); %d git job(s) stopped\n", how, int(jobs.size()));
            for (qucs_s::git::Job* job : jobs) delete job;   // (its git stopped, as Cancel stops it)
            pending->stopped = true;
            finish();
        });
    };
    const auto write = [out, fd, pending, clientGone](const QJsonObject& message) {
        if (pending->gone) return;
        const QByteArray line = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
#ifdef Q_OS_WIN
        Q_UNUSED(fd)
        if (out->write(line) != line.size() || !out->flush()) clientGone("its end of the answers closed");
#else
        Q_UNUSED(out)   // (open only to own the descriptor)
        if (!writeAll(fd, line)) clientGone("its end of the answers closed");
#endif
    };
    server->setSend(write);
    const auto take = [server, write, closer, pending, finish](const QByteArray& line) {
        if (line.trimmed().isEmpty()) return;
        if (closer) closer->deleteLater();   // (the client is here: dialogs from now on are the tools')
        QJsonParseError error;
        const QJsonDocument doc = QJsonDocument::fromJson(line, &error);
        if (!doc.isObject()) {
            // (A list of requests is JSON: a batch, which MCP has no more -
            // not a "Parse error: no error occurred".)
            const bool parsed = error.error == QJsonParseError::NoError;
            write({{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                   {QStringLiteral("id"), QJsonValue()},
                   {QStringLiteral("error"),
                    QJsonObject{{QStringLiteral("code"), parsed ? -32600 : -32700},
                                {QStringLiteral("message"), parsed ? (doc.isArray() ? QStringLiteral("Invalid Request: a batch of requests is not taken - "
                                                                                                    "one request a line")
                                                                                  : QStringLiteral("Invalid Request: a request is an object"))
                                                                   : QStringLiteral("Parse error: %1").arg(error.errorString())}}}});
            return;
        }
        const QJsonObject message = doc.object();
        // A request is answered; a notification or an answer to the
        // server's own request is not.
        const bool answered = message.contains(QLatin1String("method")) && message.contains(QLatin1String("id"));
        if (answered) ++pending->open;
        server->handle(message, [write, answered, pending, finish](const QJsonObject& response) {
            if (!answered) return;
            // (Empty: a call the client cancelled - over, not answered.)
            if (!response.isEmpty()) write(response);
            --pending->open;
            finish();
        });
    };
    // Lines in on a thread of their own (stdin signals on no platform's
    // event loop alike), each handled on the main thread; at its end, the
    // server ends.
    // Its input over with answers still owed: the client may be waiting for
    // them (it sent its last request), or gone - its end of the answers'
    // pipe closed too. Gone, what it waited for is stopped (a clone could
    // take ten minutes, and its git outlive the server) and the server ends.
    const auto watchTheClient = [server, clientGone, fd] {
#ifndef Q_OS_WIN
        auto* watch = new QTimer(server);
        watch->setInterval(250);
        QObject::connect(watch, &QTimer::timeout, server, [watch, clientGone, fd] {
            pollfd answers{fd, POLLOUT, 0};
            if (::poll(&answers, 1, 0) <= 0 || (answers.revents & (POLLHUP | POLLERR)) == 0) return;
            watch->stop();
            clientGone("both its ends closed");
        });
        watch->start();
#else
        Q_UNUSED(server) Q_UNUSED(clientGone) Q_UNUSED(fd)
#endif
    };
    // (The lines go by an object never deleted: the server may end with
    // stdin still open - its client gone - and a line read then finds the
    // server, and the application, deleted.)
    auto* relay = new QObject;
    std::thread reader([relay, take, pending, finish, watchTheClient] {
        std::string line;
        while (std::getline(std::cin, line) && !s_over) {
            const QByteArray bytes = QByteArray::fromStdString(line);
            QMetaObject::invokeMethod(relay, [take, bytes] {
                if (!s_over) take(bytes);
            }, Qt::QueuedConnection);
        }
        QMetaObject::invokeMethod(relay, [pending, finish, watchTheClient] {
            if (s_over) return;
            pending->ended = true;
            finish();
            if (pending->open > 0) watchTheClient();
        }, Qt::QueuedConnection);
    });
    reader.detach();
    return app.exec();
}

} // namespace qucs_s::mcp
