// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#include "SingleInstanceServer.h"

#include <QByteArray>
#include <QDir>
#include <QFileInfo>
#include <QLocalSocket>
#include <QTextStream>

#include <memory>

namespace {
const QString SearchCommandPrefix = QStringLiteral("OPEN_WINDOW_SEARCH ");
}

QString LaunchArguments::folderScopeQuery(const QString& directory) {
    if (directory.trimmed().isEmpty()) return {};
    const QFileInfo info(QDir::current(), directory);
    QString path = info.canonicalFilePath();
    if (path.isEmpty()) path = QDir::cleanPath(info.absoluteFilePath());
    if (!path.endsWith(u'/')) path += u'/';
    // Inside quotes the search parser reads \" as a quote and \\ as a backslash.
    path.replace(u'\\', QStringLiteral("\\\\"));
    path.replace(u'"', QStringLiteral("\\\""));
    return u'"' + path + u'"';
}

QString LaunchArguments::initialSearchQuery(const QString& searchText, const QString& directory) {
    const QString scope = folderScopeQuery(directory);
    const QString text = searchText.trimmed();
    if (scope.isEmpty()) return text;
    if (text.isEmpty()) return scope;
    return scope + u' ' + text;
}

QString SingleInstanceServer::searchCommand(const QString& query) {
    return SearchCommandPrefix + QString::fromLatin1(
        query.toUtf8().toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}

std::optional<QString> SingleInstanceServer::parseSearchCommand(const QString& command) {
    if (!command.startsWith(SearchCommandPrefix)) return std::nullopt;
    const auto decoded = QByteArray::fromBase64Encoding(
        command.mid(SearchCommandPrefix.size()).trimmed().toLatin1(),
        QByteArray::Base64UrlEncoding | QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded) return std::nullopt;
    return QString::fromUtf8(*decoded);
}

SingleInstanceServer::SingleInstanceServer(QString serverName, QObject* parent)
    : QObject(parent),
      serverName_(std::move(serverName)) {
    server_.setSocketOptions(QLocalServer::AbstractNamespaceOption);
    // Remove a stale server entry from a previous crash/shutdown if needed.
    removeStaleServerIfNeeded();

    // Try to become the primary instance by listening on the local server name.
    if (server_.listen(serverName_)) {
        primary_ = true;

        // When a second process connects, handle its incoming command.
        connect(&server_, &QLocalServer::newConnection,
                this, &SingleInstanceServer::onNewConnection);
    }
}

bool SingleInstanceServer::isPrimary() const noexcept {
    return primary_;
}

bool SingleInstanceServer::notifyPrimary(const QString& command) const {
    // Client-side IPC: connect to the primary instance and send a command.
    QLocalSocket socket;
    socket.setSocketOptions(QLocalSocket::AbstractNamespaceOption);
    socket.connectToServer(serverName_, QIODevice::WriteOnly);

    if (!socket.waitForConnected(1000)) {
        return false;
    }

    // Commands are encoded as plain text for simplicity.
    QTextStream out(&socket);
    out << command << '\n';
    out.flush();

    socket.flush();
    socket.waitForBytesWritten(1000);
    socket.disconnectFromServer();
    return true;
}

void SingleInstanceServer::onNewConnection() {
    // Iterate through all pending connections and process them.
    while (QLocalSocket* socket = server_.nextPendingConnection()) {
        // A command can arrive across several readyRead notifications. Buffer
        // bytes until the newline terminator, or until the client disconnects.
        auto buffer = std::make_shared<QByteArray>();
        auto handled = std::make_shared<bool>(false);
        auto dispatch = [this, socket, buffer, handled]() {
            if (*handled)
                return;
            *handled = true;
            const qsizetype newline = buffer->indexOf('\n');
            const QString message =
                QString::fromUtf8(newline >= 0 ? buffer->left(newline) : *buffer).trimmed();
            buffer->clear();

            if (message == QStringLiteral("OPEN_WINDOW")) {
                Q_EMIT requestOpenWindow();
            } else if (const auto query = parseSearchCommand(message)) {
                Q_EMIT requestOpenWindowWithSearch(*query);
            } else if (!message.isEmpty()) {
                Q_EMIT requestCommand(message);
            }
        };
        connect(socket, &QLocalSocket::readyRead, this, [socket, buffer, handled, dispatch]() {
            if (*handled) {
                socket->readAll();
                return;
            }
            buffer->append(socket->readAll());
            if (buffer->size() > MaxCommandBytes) {
                // Never let a peer grow the primary instance's memory without bound.
                *handled = true;
                buffer->clear();
                socket->disconnectFromServer();
                return;
            }
            if (!buffer->contains('\n'))
                return;
            dispatch();
            socket->disconnectFromServer();
        });

        // EOF without a trailing newline still delivers the buffered command.
        connect(socket, &QLocalSocket::disconnected, this, [socket, buffer, handled, dispatch]() {
            if (!*handled) {
                buffer->append(socket->readAll());
                dispatch();
            }
            socket->deleteLater();
        });
    }
}

void SingleInstanceServer::removeStaleServerIfNeeded() {
    // Probe whether something is already listening on this server name.
    QLocalSocket socket;
    socket.setSocketOptions(QLocalSocket::AbstractNamespaceOption);
    socket.connectToServer(serverName_);

    if (socket.waitForConnected(100)) {
        socket.disconnectFromServer();
        return;
    }

    // If nothing is actually listening, remove stale state from a previous run.
    // Abstract sockets have no stale filesystem entry.
}