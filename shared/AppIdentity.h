// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QString>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace AppIdentity {
inline constexpr char RuntimeRoot[]="/usr/lib/everything/runtime";
inline bool isPrivateMount(const QString& path) {
    const auto root=QString::fromLatin1(RuntimeRoot);
    return path==root||path.startsWith(root+'/')||path=="/run/kerythingd"||path.startsWith("/run/kerythingd/");
}
inline QString socketName(qint64 pid) {
    return QStringLiteral("everything.app.%1").arg(pid);
}
// Check the kernel's peer credentials and the actual executable inode, not argv.
// Both installed executables and their parent directories are root-owned.
inline bool processMatches(pid_t pid, uid_t uid, const char *installed) {
    struct stat process{}, actual{}, expected{};
    auto base = QByteArray("/proc/") + QByteArray::number(pid);
    return pid > 0 && ::stat(base.constData(), &process) == 0 && process.st_uid == uid &&
        ::stat((base + "/exe").constData(), &actual) == 0 &&
        ::stat(installed, &expected) == 0 && expected.st_uid == 0 &&
        !(expected.st_mode & (S_IWGRP | S_IWOTH)) && S_ISREG(expected.st_mode) &&
        actual.st_dev == expected.st_dev && actual.st_ino == expected.st_ino;
}
inline bool peerMatches(int fd, uid_t uid, pid_t pid, const char *installed) {
    struct ucred peer{};
    socklen_t length = sizeof(peer);
    return ::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) == 0 &&
        length == sizeof(peer) && peer.uid == uid && peer.pid == pid &&
        (!installed || processMatches(peer.pid, uid, installed));
}
}
