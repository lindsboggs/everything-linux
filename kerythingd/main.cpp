// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Reikooters; Everything for Linux contributors
#include <QCoreApplication>
#include <QLocalSocket>
#include <QFile>
#include <QDir>
#include <cstdlib>
#include <iostream>
#include <pwd.h>
#include <poll.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include "AppIdentity.h"
#include "Server.h"

int main(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);
    bool validPid = false, validUid = false;
    const auto pid = argc == 2 ? QString::fromLocal8Bit(argv[1]).toInt(&validPid) : 0;
    const auto caller = qEnvironmentVariable("PKEXEC_UID").toUInt(&validUid);
    const auto *account = validUid ? ::getpwuid(static_cast<uid_t>(caller)) : nullptr;
    const QString homeDir = (account && account->pw_dir && account->pw_dir[0] != '\0')
        ? QDir::cleanPath(QString::fromLocal8Bit(account->pw_dir))
        : QString();
    if (::geteuid() != 0 || !validUid || !account || !QDir::isAbsolutePath(homeDir) ||
        !validPid || !AppIdentity::processMatches(pid, static_cast<uid_t>(caller), "/usr/bin/everything")) {
        std::cerr << "Everything daemon: only the installed Everything app may launch this helper\n";
        return 1;
    }
    app.setProperty("everythingAppPid", pid);
    QFile environment(QStringLiteral("/proc/%1/environ").arg(pid));
    if(!environment.open(QIODevice::ReadOnly)){std::cerr<<"Cannot read caller XDG paths\n";return 1;}
    const auto entries = environment.readAll().split('\0');
    auto xdg = [&](const QByteArray& key, const QString& fallback) {
        for (const auto& entry : entries) if (entry.startsWith(key + '=')) {
            const auto path = QString::fromLocal8Bit(entry.mid(key.size()+1));
            if (QDir::isAbsolutePath(path)) return QDir::cleanPath(path);
        }
        return QDir::cleanPath(homeDir + fallback);
    };
    const auto cache = xdg("XDG_CACHE_HOME", "/.cache");
    const auto config = xdg("XDG_CONFIG_HOME", "/.config");
    const auto state = xdg("XDG_STATE_HOME", "/.local/state");
    app.setProperty("everythingIgnoredPaths", QStringList{
        QDir::cleanPath(cache + "/Reikooters/Everything"),
        QDir::cleanPath(cache + "/thumbnails"),
        QDir::cleanPath(homeDir + "/.cache/thumbnails"),
        QDir::cleanPath(config + "/Reikooters"),
        QDir::cleanPath(state + "/Reikooters/Everything")});
    const int pidfd = ::syscall(SYS_pidfd_open, pid, 0);
    if (pidfd < 0) { ::perror("Everything pidfd_open"); return 1; }
    // One blocking kernel event binds lifetime to this exact process even while
    // a scan is busy, including SIGKILL; there is no timer/polling loop.
    std::thread([pidfd] {
        pollfd event{pidfd, POLLIN, 0};
        while (::poll(&event, 1, -1) < 0 && errno == EINTR) {}
        ::_exit(0);
    }).detach();

    QLocalSocket socket;
    socket.setSocketOptions(QLocalSocket::AbstractNamespaceOption);
    socket.connectToServer(AppIdentity::socketName(pid));
    if (!socket.waitForConnected(2000) ||
        !AppIdentity::peerMatches(socket.socketDescriptor(), caller, pid, "/usr/bin/everything")) {
        std::cerr << "Everything daemon: app rendezvous failed: " << socket.errorString().toStdString() << "\n"; return 1;
    }

    // Existing read-only top-level btrfs fanotify mounts stay in this process's
    // namespace. Receive host mount changes, but never propagate ours back.
    // Directories live on private tmpfs, not the host /run.
    // Kernel teardown cleans them even when the GUI or helper is killed.
    if (::unshare(CLONE_NEWNS) != 0 ||
        ::mount(nullptr, "/", nullptr, MS_REC | MS_SLAVE, nullptr) != 0 ||
        ::mount("tmpfs", AppIdentity::RuntimeRoot, "tmpfs",
                MS_NOSUID | MS_NODEV | MS_NOEXEC, "mode=0700,size=1m") != 0) { ::perror("Everything private runtime"); return 1; }
    QObject::connect(&socket, &QLocalSocket::disconnected, &app, [] { ::_exit(0); });
    Server server(&socket);
    return app.exec();
}
