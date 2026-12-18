// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.
#include "FanotifyHandleResolver.h"
#include "FileRecord.h"
#include "LiveUpdateEvent.h"
#include <linux/stat.h>
#include <linux/msdos_fs.h>
#include <linux/btrfs.h>
#include <linux/btrfs_tree.h>
#include <sys/ioctl.h>
#include <sys/vfs.h>

#include <cerrno>
#include <cstring>
#include <memory>

#include <QByteArray>
#include <QFile>
#include <QDir>
#include <QFileInfo>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace {
    ResolvedFanotifyHandle resolvedFromStat(const struct stat& st)
    {
        ResolvedFanotifyHandle resolved;
        resolved.ok = true;
        resolved.inode = static_cast<quint64>(st.st_ino);
        resolved.size = static_cast<quint64>(st.st_size);
        resolved.modificationTime = static_cast<qint64>(st.st_mtim.tv_sec);
        resolved.mode = static_cast<quint32>(st.st_mode);
        resolved.isDirectory = S_ISDIR(st.st_mode);
        resolved.isSymlink = S_ISLNK(st.st_mode);
        if (resolved.isDirectory) resolved.flags |= FileRecord_IsDir;
        if (resolved.isSymlink) resolved.flags |= FileRecord_IsSymlink;
        if (!(st.st_mode & 0222)) resolved.flags |= FileRecord_IsReadOnly;
        resolved.flagsMask = FileRecord_IsDir | FileRecord_IsSymlink | FileRecord_IsReadOnly;
        return resolved;
    }

    void addStatxMetadata(ResolvedFanotifyHandle& resolved, int fd, const char* name, int flags)
    {
        struct statx sx {};
        if (::statx(fd, name, flags | AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT,
                    STATX_BTIME | STATX_BASIC_STATS, &sx) != 0) return;
        // Avoid mixing metadata from two different children during a rename race.
        if ((sx.stx_mask & STATX_INO) && sx.stx_ino != resolved.inode) return;
        if (sx.stx_mask & STATX_BTIME) {
            resolved.creationTime = fileRecordCreationTime(sx.stx_btime.tv_sec);
        }
        if (sx.stx_attributes_mask & sx.stx_attributes & STATX_ATTR_IMMUTABLE) {
            resolved.flags |= FileRecord_IsReadOnly;
        }
    }

    void addNtfsAttributes(ResolvedFanotifyHandle& resolved, int fd)
    {
        constexpr quint8 nativeBits = FileRecord_IsHidden | FileRecord_IsSystem | FileRecord_IsReadOnly;
        // ntfs3 returns system.ntfs_attrib as a native-endian u32 containing
        // STANDARD_INFORMATION flags (fs/ntfs3/xattr.c). Failed/unsupported
        // reads must not clear existing DOS flags during a live update.
        resolved.flagsMask &= ~nativeBits;
        quint32 attributes = 0;
        if (fd < 0 || ::fgetxattr(fd, "system.ntfs_attrib", &attributes, sizeof(attributes)) != sizeof(attributes)) return;
        resolved.flags &= ~nativeBits;
        resolved.flags |= ((attributes & 1) ? FileRecord_IsReadOnly : 0) |
                          ((attributes & 2) ? FileRecord_IsHidden : 0) |
                          ((attributes & 4) ? FileRecord_IsSystem : 0);
        resolved.flagsMask |= nativeBits;
    }

    void addFatAttributes(ResolvedFanotifyHandle& resolved, int fd)
    {
        constexpr quint8 nativeBits = FileRecord_IsHidden | FileRecord_IsSystem | FileRecord_IsReadOnly;
        resolved.flagsMask &= ~nativeBits;
        resolved.flags &= ~nativeBits;
        struct statfs fs {};
        quint32 attributes = 0;
        if (fd < 0 || ::fstatfs(fd, &fs) != 0 || fs.f_type != MSDOS_SUPER_MAGIC ||
            ::ioctl(fd, FAT_IOCTL_GET_ATTRIBUTES, &attributes) != 0) return;
        resolved.flags |= ((attributes & ATTR_RO) ? FileRecord_IsReadOnly : 0) |
                          ((attributes & ATTR_HIDDEN) ? FileRecord_IsHidden : 0) |
                          ((attributes & ATTR_SYS) ? FileRecord_IsSystem : 0);
        resolved.flagsMask |= nativeBits;
    }

    QString errnoText(const char* operation)
    {
        return QStringLiteral("%1: %2")
            .arg(QString::fromLatin1(operation),
                 QString::fromLocal8Bit(std::strerror(errno)));
    }
}

FanotifyHandleResolver::FanotifyHandleResolver(QString mountPoint, bool nativeNtfs, bool nativeFat)
    : mountPoint_(std::move(mountPoint)), nativeNtfs_(nativeNtfs), nativeFat_(nativeFat)
{
}

std::optional<quint64> FanotifyHandleResolver::btrfsSubvolumeIdOfChild(
    const QByteArray& parentHandleBytes,
    qint32 parentHandleType,
    const QString& name) const
{
    if (name.isEmpty()) {
        return std::nullopt;
    }

    const int parentFd = openHandle(parentHandleBytes, parentHandleType);
    if (parentFd < 0) {
        return std::nullopt;
    }

    // Exact entry bytes: QFile::encodeName() would mangle non-UTF-8 names.
    const QByteArray nameNative = liveUpdateNameBytes(name);
    std::optional<quint64> rootId;

    // statx(STATX_SUBVOL) reports the Btrfs root id without opening the entry.
    struct statx stx {};
    if (::statx(parentFd, nameNative.constData(), AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT,
                STATX_SUBVOL, &stx) == 0 &&
        (stx.stx_mask & STATX_SUBVOL) != 0 &&
        stx.stx_subvol != 0) {
        rootId = stx.stx_subvol;
    }

    // Older kernels: ask Btrfs which tree the directory itself lives in.
    if (!rootId) {
        const int childFd = ::openat(
            parentFd,
            nameNative.constData(),
            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC
        );

        if (childFd >= 0) {
            btrfs_ioctl_ino_lookup_args args {};
            args.treeid = 0;
            args.objectid = BTRFS_FIRST_FREE_OBJECTID;

            if (::ioctl(childFd, BTRFS_IOC_INO_LOOKUP, &args) == 0 && args.treeid != 0) {
                rootId = args.treeid;
            }

            ::close(childFd);
        }
    }

    ::close(parentFd);
    return rootId;
}

QString FanotifyHandleResolver::pathForHandle(const QByteArray& bytes, qint32 type) const {
    const int fd = openHandle(bytes, type);
    if (fd < 0) return {};
    const auto path = QFileInfo(QStringLiteral("/proc/self/fd/%1").arg(fd)).symLinkTarget();
    ::close(fd); return path;
}
QString FanotifyHandleResolver::watchPathForHostPath(const QString& path) const {
    // Resolve the nearest existing ancestor, also covering not-yet-created caches.
    auto ancestor = path; QString suffix;
    while (!ancestor.isEmpty()) {
        alignas(struct file_handle) unsigned char storage[sizeof(struct file_handle)+128] {};
        auto* handle = reinterpret_cast<struct file_handle*>(storage);
        handle->handle_bytes = 128; int mountId = 0;
        if (::name_to_handle_at(AT_FDCWD, QFile::encodeName(ancestor).constData(), handle, &mountId, 0) == 0) {
            const auto resolved = pathForHandle(QByteArray(reinterpret_cast<char*>(handle->f_handle), handle->handle_bytes), handle->handle_type);
            return resolved.isEmpty() ? QString() : QDir::cleanPath(resolved + suffix);
        }
        const auto parent = QFileInfo(ancestor).path(); if (parent == ancestor) break;
        suffix = '/' + QFileInfo(ancestor).fileName() + suffix; ancestor = parent;
    }
    return {};
}
FanotifyHandleResolver::~FanotifyHandleResolver()
{
    if (mountFd_ >= 0) {
        ::close(mountFd_);
        mountFd_ = -1;
    }
}

int FanotifyHandleResolver::openMountFd(QString* errorText) const
{
    if (mountFd_ >= 0) {
        return mountFd_;
    }

    const QByteArray mountPointNative = QFile::encodeName(mountPoint_);

    mountFd_ = ::open(
        mountPointNative.constData(),
        O_RDONLY | O_DIRECTORY | O_CLOEXEC
    );

    if (mountFd_ < 0 && errorText) {
        *errorText = QStringLiteral("failed to open mount point %1: %2")
            .arg(mountPoint_, QString::fromLocal8Bit(std::strerror(errno)));
    }

    return mountFd_;
}

int FanotifyHandleResolver::openHandle(
    const QByteArray& handleBytes,
    qint32 handleType,
    QString* errorText,
    bool readOnly) const
{
    if (handleBytes.isEmpty()) {
        if (errorText) {
            *errorText = QStringLiteral("empty fanotify file handle");
        }

        return -1;
    }

    const qsizetype allocationSize =
        static_cast<qsizetype>(sizeof(struct file_handle)) + handleBytes.size();

    auto storage = std::make_unique<unsigned char[]>(
        static_cast<std::size_t>(allocationSize)
    );

    auto* handle = reinterpret_cast<struct file_handle*>(storage.get());
    handle->handle_bytes = static_cast<unsigned int>(handleBytes.size());
    handle->handle_type = static_cast<int>(handleType);

    std::memcpy(
        handle->f_handle,
        handleBytes.constData(),
        static_cast<std::size_t>(handleBytes.size())
    );

    QString mountError;
    const int mountFd = openMountFd(&mountError);
    if (mountFd < 0) {
        if (errorText) {
            *errorText = mountError;
        }

        return -1;
    }

    const int fd = ::open_by_handle_at(
        mountFd,
        handle,
        (readOnly ? O_RDONLY | O_NONBLOCK : O_PATH) | O_CLOEXEC | O_NOFOLLOW
    );

    if (fd < 0 && errorText) {
        *errorText = QStringLiteral("open_by_handle_at failed for %1: %2")
            .arg(mountPoint_, QString::fromLocal8Bit(std::strerror(errno)));

        if (errno == EOPNOTSUPP || errno == ESTALE || errno == EPERM) {
            *errorText += QStringLiteral(
                ". This filesystem may not provide stable file handles required for live updates."
            );
        }
    }

    return fd;
}

ResolvedFanotifyHandle FanotifyHandleResolver::resolveObjectHandle(
    const QByteArray& handleBytes,
    qint32 handleType) const
{
    QString errorText;
    const int fd = openHandle(handleBytes, handleType, &errorText);

    if (fd < 0) {
        ResolvedFanotifyHandle resolved;
        resolved.errorText = errorText;
        return resolved;
    }

    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        ResolvedFanotifyHandle resolved;
        resolved.errorText = errnoText("fstat failed");
        ::close(fd);
        return resolved;
    }

    auto resolved = resolvedFromStat(st);
    addStatxMetadata(resolved, fd, "", AT_EMPTY_PATH);
    if (nativeNtfs_ || nativeFat_) {
        // Inspect the handle with O_PATH first: never open a device/FIFO for I/O.
        int attributesFd = -1;
        if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) {
            attributesFd = openHandle(handleBytes, handleType, nullptr, true);
            struct stat check {};
            if (attributesFd >= 0 && (::fstat(attributesFd, &check) != 0 ||
                check.st_dev != st.st_dev || check.st_ino != st.st_ino ||
                (check.st_mode & S_IFMT) != (st.st_mode & S_IFMT))) {
                ::close(attributesFd);
                attributesFd = -1;
            }
        }
        if (nativeNtfs_) addNtfsAttributes(resolved, attributesFd);
        else addFatAttributes(resolved, attributesFd);
        if (attributesFd >= 0) ::close(attributesFd);
    }
    ::close(fd);
    return resolved;
}

ResolvedFanotifyHandle FanotifyHandleResolver::resolveChildByParentHandleAndName(
    const QByteArray& parentHandleBytes,
    qint32 parentHandleType,
    const QString& name) const
{
    if (name.isEmpty()) {
        ResolvedFanotifyHandle resolved;
        resolved.errorText = QStringLiteral("empty child name");
        return resolved;
    }

    QString errorText;
    const int parentFd = openHandle(parentHandleBytes, parentHandleType, &errorText);

    if (parentFd < 0) {
        ResolvedFanotifyHandle resolved;
        resolved.errorText = errorText;
        return resolved;
    }

    // Exact entry bytes: QFile::encodeName() would mangle non-UTF-8 names.
    const QByteArray nameNative = liveUpdateNameBytes(name);

    struct stat st {};
    if (::fstatat(
            parentFd,
            nameNative.constData(),
            &st,
            AT_SYMLINK_NOFOLLOW
        ) != 0) {
        ResolvedFanotifyHandle resolved;
        resolved.errorText = errnoText("fstatat failed");
        ::close(parentFd);
        return resolved;
    }

    auto resolved = resolvedFromStat(st);
    addStatxMetadata(resolved, parentFd, nameNative.constData(), 0);
    if (nativeNtfs_ || nativeFat_) {
        int childFd = -1;
        if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) {
            childFd = ::openat(parentFd, nameNative.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            struct stat check {};
            if (childFd >= 0 && (::fstat(childFd, &check) != 0 ||
                check.st_dev != st.st_dev || check.st_ino != st.st_ino ||
                (check.st_mode & S_IFMT) != (st.st_mode & S_IFMT))) {
                ::close(childFd);
                childFd = -1;
            }
        }
        if (nativeNtfs_) addNtfsAttributes(resolved, childFd);
        else addFatAttributes(resolved, childFd);
        if (childFd >= 0) ::close(childFd);
    } else {
        resolved.flagsMask |= FileRecord_IsHidden;
        if (name.startsWith('.') && name != QStringLiteral(".") && name != QStringLiteral("..")) {
            resolved.flags |= FileRecord_IsHidden;
        }
    }
    ::close(parentFd);
    return resolved;
}