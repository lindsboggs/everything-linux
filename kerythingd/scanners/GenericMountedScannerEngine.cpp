// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.

#include "GenericMountedScannerEngine.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <linux/limits.h>
#include <linux/msdos_fs.h>
#include <sys/ioctl.h>
#include <sys/vfs.h>
#include <linux/stat.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <QFile>

#include "FileRecord.h"
#include "Protocol.h"
#include "ScopedTimer.h"

namespace GenericMountedScannerEngine {

namespace {

constexpr uint32_t kInvalidRecordIndex = 0xFFFFFFFF;
constexpr uint64_t kProgressEvery = 4096;
constexpr std::size_t kGetdentsBufferSize = 256 * 1024;

bool fatalIo(int error){return error==EIO||error==ENODEV||error==ENXIO||error==ESTALE||error==ENOTCONN;}
struct LinuxDirent64 {
    ino64_t d_ino;
    off64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

struct StreamState {
    std::vector<FileRecord> records;
    std::vector<char> stringPool;
    uint32_t totalStringPoolLength = 0;

    static constexpr uint32_t kTargetIpcBufferSizeMB = 4;
    static constexpr uint32_t kMaxIpcBufferSizeBytes =
        (kTargetIpcBufferSizeMB * 1024 * 1024) -
        Protocol::HeaderSize -
        sizeof(Protocol::ScanIndexResultChunkType);

    static constexpr uint32_t kRecordsPerIpcChunk =
        kMaxIpcBufferSizeBytes / sizeof(FileRecord);

    bool flush(
        const ScannerHelper::FileRecordChunkCallback& onFileRecordChunk,
        const ScannerHelper::StringPoolChunkCallback& onStringPoolChunk
    ) {
        if (!records.empty()) {
            std::vector<FileRecord> fileRecordChunk = std::move(records);
            records.clear();
            records.reserve(kRecordsPerIpcChunk);

            if (!onFileRecordChunk(fileRecordChunk)) {
                std::cerr << "[GenericMountedScannerEngine] scan aborted by file record receiver\n";
                return false;
            }
        }

        if (!stringPool.empty()) {
            std::vector<char> stringPoolChunk = std::move(stringPool);
            totalStringPoolLength += static_cast<uint32_t>(stringPoolChunk.size());

            stringPool.clear();
            stringPool.reserve(kMaxIpcBufferSizeBytes);

            if (!onStringPoolChunk(stringPoolChunk)) {
                std::cerr << "[GenericMountedScannerEngine] scan aborted by string pool receiver\n";
                return false;
            }
        }

        return true;
    }

    bool addRecord(
        uint64_t inode,
        uint64_t parentInode,
        std::string_view name,
        uint64_t size,
        uint64_t modificationTime,
        uint32_t creationTime,
        uint8_t flags,
        const ScannerHelper::FileRecordChunkCallback& onFileRecordChunk,
        const ScannerHelper::StringPoolChunkCallback& onStringPoolChunk
    ) {
        if (name.size() > std::numeric_limits<uint16_t>::max()) {
            return true;
        }

        if (totalStringPoolLength + stringPool.size() + name.size() >
            std::numeric_limits<uint32_t>::max()) {
            return true;
        }

        if (records.size() >= kRecordsPerIpcChunk ||
            stringPool.size() + name.size() >= kMaxIpcBufferSizeBytes) {
            if (!flush(onFileRecordChunk, onStringPoolChunk)) {
                return false;
            }
        }

        FileRecord record{};
        record.fsIndex = inode;
        record.parentFsIndex = parentInode;
        record.parentRecordIdx = kInvalidRecordIndex;
        record.size = size;
        record.modificationTime = modificationTime;
        record.creationTime = creationTime;
        record.nameOffset = totalStringPoolLength + static_cast<uint32_t>(stringPool.size());
        record.nameLen = static_cast<uint16_t>(name.size());
        record.flags = flags;

        records.push_back(record);
        stringPool.insert(stringPool.end(), name.begin(), name.end());

        return true;
    }
};

struct PendingDirectory {
    std::string path;
    uint64_t inode = 0;
};

void reportError(const ScannerHelper::ErrorCallback& onError, const QString& message)
{
    if (onError) {
        onError(message);
    }

    std::cerr << "[GenericMountedScannerEngine] "
              << message.toStdString()
              << "\n";
}

std::string decodeMountInfoField(const std::string& input)
{
    std::string out;
    out.reserve(input.size());

    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '\\' &&
            i + 3 < input.size() &&
            input[i + 1] >= '0' && input[i + 1] <= '7' &&
            input[i + 2] >= '0' && input[i + 2] <= '7' &&
            input[i + 3] >= '0' && input[i + 3] <= '7') {
            const int value =
                (input[i + 1] - '0') * 64 +
                (input[i + 2] - '0') * 8 +
                (input[i + 3] - '0');

            out.push_back(static_cast<char>(value));
            i += 3;
        } else {
            out.push_back(input[i]);
        }
    }

    return out;
}

std::string normalizePath(std::string path)
{
    while (path.size() > 1 && path.ends_with('/')) {
        path.pop_back();
    }

    return path.empty() ? std::string("/") : std::move(path);
}

bool isPathBelowOrEqual(std::string_view path, std::string_view root)
{
    if (path == root) {
        return true;
    }

    if (root == "/") {
        return path.starts_with("/");
    }

    return path.size() > root.size() &&
           path.starts_with(root) &&
           path[root.size()] == '/';
}

std::unordered_set<std::string> nestedMountPointsForRoot(const std::string& rootMountPoint)
{
    std::unordered_set<std::string> nestedMountPoints;

    std::ifstream in("/proc/self/mountinfo");
    if (!in) {
        return nestedMountPoints;
    }

    const std::string normalizedRoot = normalizePath(rootMountPoint);

    std::string line;
    while (std::getline(in, line)) {
        const auto sep = line.find(" - ");
        if (sep == std::string::npos) {
            continue;
        }

        const std::string left = line.substr(0, sep);

        std::istringstream iss(left);
        std::string id;
        std::string parent;
        std::string majorMinor;
        std::string mountRoot;
        std::string mountPoint;
        std::string options;

        if (!(iss >> id >> parent >> majorMinor >> mountRoot >> mountPoint >> options)) {
            continue;
        }

        const std::string decodedMountPoint = normalizePath(decodeMountInfoField(mountPoint));

        if (decodedMountPoint == normalizedRoot) {
            continue;
        }

        if (isPathBelowOrEqual(decodedMountPoint, normalizedRoot)) {
            nestedMountPoints.insert(decodedMountPoint);
        }
    }

    return nestedMountPoints;
}

uint8_t flagsFromMode(mode_t mode)
{
    uint8_t flags = 0;

    if (S_ISDIR(mode)) {
        flags |= FileRecord_IsDir;
    }

    if (S_ISLNK(mode)) {
        flags |= FileRecord_IsSymlink;
    }

    if (!(mode & 0222)) flags |= FileRecord_IsReadOnly;
    return flags;
}

// FAT DOS attributes are independent of dot names and mount-synthesized modes.
// Open metadata-only (no content reads), and reject replacement/mount races.
void addFatAttributes(int dirFd, const char* name, const struct stat& st, uint8_t& flags)
{
    constexpr uint8_t nativeBits = FileRecord_IsHidden | FileRecord_IsSystem | FileRecord_IsReadOnly;
    flags &= ~nativeBits;
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) return;
    const int fd = ::openat(dirFd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return;
    struct stat check {};
    struct statfs fs {};
    uint32_t attributes = 0;
    if (::fstat(fd, &check) == 0 && check.st_dev == st.st_dev && check.st_ino == st.st_ino &&
        (check.st_mode & S_IFMT) == (st.st_mode & S_IFMT) &&
        ::fstatfs(fd, &fs) == 0 && fs.f_type == MSDOS_SUPER_MAGIC &&
        ::ioctl(fd, FAT_IOCTL_GET_ATTRIBUTES, &attributes) == 0) {
        flags |= ((attributes & ATTR_RO) ? FileRecord_IsReadOnly : 0) |
                 ((attributes & ATTR_HIDDEN) ? FileRecord_IsHidden : 0) |
                 ((attributes & ATTR_SYS) ? FileRecord_IsSystem : 0);
    }
    ::close(fd);
}

// statx exposes birth time and immutable attributes without opening each file.
// Retry with fstatat on older/unsupported kernels/filesystems; never use ctime
// (inode metadata-change time) as creation time.
bool readMetadata(int dirFd, const char* name, struct stat& st,
                  uint32_t& created, uint8_t& attributes, bool nativeFat)
{
    struct statx sx {};
    if (::statx(dirFd, name, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT,
                STATX_BASIC_STATS | STATX_BTIME, &sx) == 0) {
        st.st_ino = sx.stx_ino;
        st.st_mode = sx.stx_mode;
        st.st_size = sx.stx_size;
        st.st_dev = makedev(sx.stx_dev_major, sx.stx_dev_minor);
        st.st_mtim.tv_sec = sx.stx_mtime.tv_sec;
        created = (sx.stx_mask & STATX_BTIME) ? fileRecordCreationTime(sx.stx_btime.tv_sec) : 0;
        attributes = flagsFromMode(st.st_mode);
        if (sx.stx_attributes_mask & sx.stx_attributes & STATX_ATTR_IMMUTABLE) {
            attributes |= FileRecord_IsReadOnly;
        }
    } else {
        if (::fstatat(dirFd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) return false;
        created = 0;
        attributes = flagsFromMode(st.st_mode);
    }
    if (nativeFat) addFatAttributes(dirFd, name, st, attributes);
    return true;
}

uint64_t mtimeSecondsFromStat(const struct stat& st)
{
#if defined(__APPLE__)
    return static_cast<uint64_t>(st.st_mtimespec.tv_sec);
#else
    return static_cast<uint64_t>(st.st_mtim.tv_sec);
#endif
}

bool shouldSkipName(const char* name)
{
    return std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0;
}

std::string childPath(const std::string& parent, std::string_view name)
{
    if (parent == "/") {
        std::string out;
        out.reserve(1 + name.size());
        out.push_back('/');
        out.append(name);
        return out;
    }

    std::string out;
    out.reserve(parent.size() + 1 + name.size());
    out.append(parent);
    out.push_back('/');
    out.append(name);
    return out;
}

struct ScanStats {
    uint64_t openedDirectories = 0;
    uint64_t failedDirectoryOpens = 0;
    uint64_t getdentsCalls = 0;
    uint64_t getdentsFailures = 0;
    uint64_t statFailures = 0;
    uint64_t skippedCrossDeviceDirectories = 0;
    uint64_t skippedNestedMountPoints = 0;
    std::size_t maxPendingDirectories = 0;
};

} // namespace

bool scanMountedDevice(
    const QString& primaryMountPoint,
    const ScannerHelper::FileRecordChunkCallback& onFileRecordChunk,
    const ScannerHelper::StringPoolChunkCallback& onStringPoolChunk,
    const ScannerHelper::ErrorCallback& onError,
    const ScannerHelper::CancelCallback& shouldCancel,
    const ScannerHelper::ProgressCallback& onProgress
) {
    ScopedTimer totalTimer(("[GenericMountedScannerEngine] total mounted scan for " + primaryMountPoint).toStdString());

    if (primaryMountPoint.trimmed().isEmpty()) {
        reportError(onError, QStringLiteral("generic mounted scanner requires a mount point"));
        return false;
    }

    const QByteArray encodedMountPoint = QFile::encodeName(primaryMountPoint);
    const std::string rootPath = normalizePath(encodedMountPoint.constData());

    struct statfs rootFs {};
    if (::statfs(rootPath.c_str(), &rootFs) != 0) {
        reportError(onError, QStringLiteral("statfs failed for mount point %1: %2")
            .arg(primaryMountPoint, QString::fromLocal8Bit(std::strerror(errno))));
        return false;
    }
    const bool nativeFat = rootFs.f_type == MSDOS_SUPER_MAGIC;

    struct stat rootStat {};
    uint32_t rootCreationTime = 0;
    uint8_t rootFlags = 0;
    if (!readMetadata(AT_FDCWD, rootPath.c_str(), rootStat, rootCreationTime, rootFlags, nativeFat)) {
        reportError(
            onError,
            QStringLiteral("lstat failed for mount point %1: %2")
                .arg(primaryMountPoint, QString::fromLocal8Bit(std::strerror(errno)))
        );
        return false;
    }

    if (!S_ISDIR(rootStat.st_mode)) {
        reportError(onError, QStringLiteral("mount point is not a directory: %1").arg(primaryMountPoint));
        return false;
    }

    if (!ScannerHelper::scanPolicy.pathAllowed(QString::fromStdString(rootPath),primaryMountPoint,nativeFat)) return true;
    const dev_t rootDev = rootStat.st_dev;
    const uint64_t rootInode = static_cast<uint64_t>(rootStat.st_ino);
    const auto nestedMountPoints = nestedMountPointsForRoot(rootPath);

    StreamState stream;
    stream.records.reserve(StreamState::kRecordsPerIpcChunk);
    stream.stringPool.reserve(StreamState::kMaxIpcBufferSizeBytes);

    if (!stream.addRecord(
            rootInode,
            rootInode,
            std::string_view{},
            0,
            mtimeSecondsFromStat(rootStat),
            rootCreationTime,
            rootFlags,
            onFileRecordChunk,
            onStringPoolChunk)) {
        return false;
    }

    std::vector<PendingDirectory> stack;
    stack.push_back(PendingDirectory{
        .path = rootPath,
        .inode = rootInode
    });

    uint64_t processed = 0;

    std::vector<char> buffer(kGetdentsBufferSize);
    ScanStats stats;
    stats.maxPendingDirectories = stack.size();

    while (!stack.empty()) {
        if (shouldCancel && shouldCancel()) {
            return false;
        }

        PendingDirectory current = std::move(stack.back());
        stack.pop_back();

        const int dirFd = ::open(
            current.path.c_str(),
            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW
        );

        if (dirFd < 0) {
            ++stats.failedDirectoryOpens;
            if(fatalIo(errno)){reportError(onError,QStringLiteral("Drive disappeared or returned an I/O error during scan"));return false;}
            continue;
        }

        ++stats.openedDirectories;

        while (true) {
            if (shouldCancel && shouldCancel()) {
                ::close(dirFd);
                return false;
            }

            const int nread = static_cast<int>(
                ::syscall(SYS_getdents64, dirFd, buffer.data(), buffer.size())
            );

            ++stats.getdentsCalls;

            if (nread < 0) {
                if(errno==EINTR)continue;
                ++stats.getdentsFailures;
                reportError(onError,QStringLiteral("Directory read failed; previous index retained"));::close(dirFd);return false;
            }

            if (nread == 0) {
                break;
            }

            for (int pos = 0; pos < nread; ) {
                const auto* entry = reinterpret_cast<const LinuxDirent64*>(buffer.data() + pos);
                pos += entry->d_reclen;

                const char* name = entry->d_name;
                if (!name || shouldSkipName(name)) {
                    continue;
                }

                struct stat st {};
                uint32_t creationTime = 0;
                uint8_t flags = 0;
                if (!readMetadata(dirFd, name, st, creationTime, flags, nativeFat)) {
                    ++stats.statFailures;
                    if(fatalIo(errno)){reportError(onError,QStringLiteral("Drive I/O failed during scan"));::close(dirFd);return false;}
                    continue;
                }

                if (!nativeFat && name[0] == '.') flags |= FileRecord_IsHidden;
                const bool isDirectory = S_ISDIR(st.st_mode);

                /*
                 * Skip entries that belong to another mounted filesystem.
                 *
                 * st_dev catches normal filesystem boundaries such as /proc, /dev,
                 * /sys, and another disk mounted under this tree.
                 *
                 * mountinfo catches bind mounts, including bind mounts that may
                 * have the same st_dev as the root filesystem.
                 *
                 * Build the absolute child path only for directories. Files do not
                 * need it, and avoiding this allocation matters on trees with
                 * millions of entries.
                 */
                std::string absoluteChildPath;
                if (isDirectory) {
                    if (st.st_dev != rootDev) {
                        ++stats.skippedCrossDeviceDirectories;
                        continue;
                    }

                    absoluteChildPath = childPath(current.path, name);

                    if (nestedMountPoints.contains(normalizePath(absoluteChildPath))) {
                        ++stats.skippedNestedMountPoints;
                        continue;
                    }
                }

                if (!ScannerHelper::scanPolicy.attributesAllowed(flags)) continue;
                if (!ScannerHelper::scanPolicy.pathAllowed(QString::fromStdString(
                        isDirectory ? absoluteChildPath : childPath(current.path,name)),primaryMountPoint,nativeFat)) continue;
                const std::string_view nameView(name);

                if (!stream.addRecord(
                        static_cast<uint64_t>(st.st_ino),
                        current.inode,
                        nameView,
                        S_ISREG(st.st_mode) ? static_cast<uint64_t>(st.st_size) : 0,
                        mtimeSecondsFromStat(st),
                        creationTime,
                        flags,
                        onFileRecordChunk,
                        onStringPoolChunk)) {
                    ::close(dirFd);
                    return false;
                        }

                ++processed;

                if (onProgress && ((processed & (kProgressEvery - 1)) == 0)) {
                    onProgress(Protocol::ScanProgress{
                        .phase = QStringLiteral("Scanning files"),
                        .unit = QStringLiteral("objects"),
                        .processed = processed,
                        .total = 0
                    });
                }

                if (!isDirectory) {
                    continue;
                }

                stack.push_back(PendingDirectory{
                    .path = std::move(absoluteChildPath),
                    .inode = static_cast<uint64_t>(st.st_ino)
                });

                stats.maxPendingDirectories = std::max(
                    stats.maxPendingDirectories,
                    stack.size()
                );
            }
        }

        ::close(dirFd);
    }

    if (!stream.flush(onFileRecordChunk, onStringPoolChunk)) {
        return false;
    }

    if (onProgress) {
        onProgress(Protocol::ScanProgress{
            .phase = QStringLiteral("Scanning files"),
            .unit = QStringLiteral("objects"),
            .processed = processed,
            .total = processed
        });
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cerr << "[GenericMountedScannerEngine] emitted stringPoolBytes="
              << stream.totalStringPoolLength
              << " recordsProcessed="
              << processed
              << " openedDirectories="
              << stats.openedDirectories
              << " failedDirectoryOpens="
              << stats.failedDirectoryOpens
              << " getdentsCalls="
              << stats.getdentsCalls
              << " getdentsFailures="
              << stats.getdentsFailures
              << " statFailures="
              << stats.statFailures
              << " skippedCrossDeviceDirectories="
              << stats.skippedCrossDeviceDirectories
              << " skippedNestedMountPoints="
              << stats.skippedNestedMountPoints
              << " maxPendingDirectories="
              << stats.maxPendingDirectories
              << "\n";
#endif

    struct stat after{};
    if(::lstat(rootPath.c_str(),&after)!=0||after.st_dev!=rootDev||quint64(after.st_ino)!=rootInode) {
        reportError(onError,QStringLiteral("Mount changed during scan; previous index retained"));return false;
    }
    return true;
}

} // namespace GenericMountedScannerEngine