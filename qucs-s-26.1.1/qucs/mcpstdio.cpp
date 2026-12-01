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
#include <poll.h>
#include <unistd.h>
#define QUCS_DUP dup
#define QUCS_DUP2 dup2
#define QUCS_FILENO fileno
#endif

namespace qucs_s::mcp {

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
    const auto write = [out](const QJsonObject& message) {
        out->write(QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n');
        out->flush();
    };
    server->setSend(write);
    QPointer<QTimer> closer(startupCloser);
    // The requests being answered, and whether stdin has ended: the server
    // ends when both are over, not before the last answer is written.
    struct Pending {
        int open = 0;
        bool ended = false;
    };
    auto* pending = new Pending;
    const auto finish = [pending] {
        if (!pending->ended || pending->open > 0) return;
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
    const auto watchTheClient = [server, window, pending, finish, fd] {
#ifndef Q_OS_WIN
        auto* watch = new QTimer(server);
        watch->setInterval(250);
        QObject::connect(watch, &QTimer::timeout, server, [watch, window, pending, finish, fd] {
            pollfd answers{fd, POLLOUT, 0};
            if (::poll(&answers, 1, 0) <= 0 || (answers.revents & (POLLHUP | POLLERR)) == 0) return;
            watch->stop();
            const QList<qucs_s::git::Job*> jobs = window->findChildren<qucs_s::git::Job*>();
            fprintf(stderr, "qucs-s --mcp-server: the client is gone; %d git job(s) stopped\n", int(jobs.size()));
            for (qucs_s::git::Job* job : jobs) delete job;   // (its git stopped, as Cancel stops it)
            pending->open = 0;
            finish();
        });
        watch->start();
#else
        Q_UNUSED(server) Q_UNUSED(window) Q_UNUSED(pending) Q_UNUSED(finish) Q_UNUSED(fd)
#endif
    };
    std::thread reader([server, take, pending, finish, watchTheClient] {
        std::string line;
        while (std::getline(std::cin, line)) {
            const QByteArray bytes = QByteArray::fromStdString(line);
            QMetaObject::invokeMethod(server, [take, bytes] { take(bytes); }, Qt::QueuedConnection);
        }
        QMetaObject::invokeMethod(server, [pending, finish, watchTheClient] {
            pending->ended = true;
            finish();
            if (pending->open > 0) watchTheClient();
        }, Qt::QueuedConnection);
    });
    reader.detach();
    return app.exec();
}

} // namespace qucs_s::mcp
