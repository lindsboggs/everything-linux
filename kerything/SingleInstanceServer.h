// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#ifndef KERYTHING_SINGLEINSTANCESERVER_H
#define KERYTHING_SINGLEINSTANCESERVER_H

#include <QObject>
#include <QLocalServer>
#include <QString>

#include <optional>

// Command-line launch request: everything [-s QUERY] [-p DIR].
namespace LaunchArguments {
    // A quoted folder-scope term for DIR, always ending in '/': "/home/me/Music/".
    // Relative paths resolve against the current directory; symlinks are
    // resolved when DIR exists, so the term matches indexed (real) paths.
    // Embedded quotes and backslashes are escaped as \" and \\ (the search parser's quoting).
    QString folderScopeQuery(const QString& directory);
    // Folder scope first, then the search text; either may be empty.
    QString initialSearchQuery(const QString& searchText, const QString& directory);
}

class SingleInstanceServer final : public QObject {
    Q_OBJECT

public:
    explicit SingleInstanceServer(QString serverName, QObject* parent = nullptr);

    bool isPrimary() const noexcept;
    bool notifyPrimary(const QString& command = QStringLiteral("OPEN_WINDOW")) const;

    // Protocol: one UTF-8 line per connection. "OPEN_WINDOW" is unchanged;
    // "OPEN_WINDOW_SEARCH <base64url(UTF-8 query)>" opens a window searching
    // for the query (base64 keeps newlines and spaces inside the one line).
    static QString searchCommand(const QString& query);
    static std::optional<QString> parseSearchCommand(const QString& command);

Q_SIGNALS:
    void requestOpenWindow();
    void requestOpenWindowWithSearch(const QString& query);
    void requestCommand(const QString& command);

private Q_SLOTS:
    void onNewConnection();

private:
    void removeStaleServerIfNeeded();

    static constexpr qsizetype MaxCommandBytes = 64 * 1024;

    QString serverName_;
    QLocalServer server_;
    bool primary_ = false;
};

#endif // KERYTHING_SINGLEINSTANCESERVER_H