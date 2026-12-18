// SPDX-License-Identifier: GPL-3.0-or-later
#include "FileOperations.h"
#include "FileModel.h"
#include "LiveUpdateEvent.h"
#include <gio/gio.h>
#include <gio/gdesktopappinfo.h>
#include <QDateTime>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QStorageInfo>
#include <QStandardPaths>
#include <QTextStream>
#include <QUrl>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace {
QString renameError(int code) {
    if (code == EEXIST || code == ENOTEMPTY) return QStringLiteral("A file with that name already exists");
    return QString::fromLocal8Bit(strerror(code));
}
bool renameNoReplace(const QString& from, const QString& to, QString* error) {
    const auto source = QFile::encodeName(from), target = QFile::encodeName(to);
    if (::syscall(SYS_renameat2, AT_FDCWD, source.constData(), AT_FDCWD, target.constData(), RENAME_NOREPLACE) == 0) return true;
    if (errno != EINVAL && errno != ENOSYS) { *error = renameError(errno); return false; }
    // Some filesystems (older NFS/CIFS/FUSE, vfat on old kernels) don't support
    // RENAME_NOREPLACE. Check for the target, then use plain rename(); the small
    // check-then-rename window is the best these filesystems allow.
    struct stat st{};
    if (::lstat(target.constData(), &st) == 0) { *error = renameError(EEXIST); return false; }
    if (errno != ENOENT) { *error = renameError(errno); return false; }
    if (::rename(source.constData(), target.constData()) == 0) return true;
    *error = renameError(errno); return false;
}
// Recursive delete that never follows symlinks and never leaves the starting
// mount: entries on another device or mount (including same-device bind mounts)
// are skipped and reported.
void note(QStringList* problems, const QString& where, const QString& what) {
    *problems << (where.isEmpty() ? what : where + ": " + what);
}
QString lastError() { return QString::fromLocal8Bit(strerror(errno)); }
struct MountRef {
    dev_t device = 0;
    quint64 mountId = 0;
    bool hasMountId = false; // STATX_MNT_ID needs Linux 5.8
};
struct DirIdentity { dev_t device = 0; ino_t inode = 0; };
bool sameDir(int fd, const DirIdentity& id) {
    struct stat st{};
    return ::fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) && st.st_dev == id.device && st.st_ino == id.inode;
}
bool onMount(const struct statx& stx, const MountRef& mount) {
    if (makedev(stx.stx_dev_major, stx.stx_dev_minor) != mount.device) return false;
    if (mount.hasMountId && (stx.stx_mask & STATX_MNT_ID) && stx.stx_mnt_id != mount.mountId) return false;
    // A bind mount of a folder from the same filesystem has the same st_dev.
    if ((stx.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) && (stx.stx_attributes & STATX_ATTR_MOUNT_ROOT)) return false;
    return true;
}
// `dir` is an open descriptor of the folder holding `name` (identity `dirId`).
// Only one descriptor is held at any depth: descending hands `dir` over to the
// child folder, and coming back reopens the parent through ".." and checks it is
// still the same folder. On return `dir` is that folder again, or -1 if it could
// not be reopened (the caller must then stop).
bool removeTree(int& dir, const DirIdentity& dirId, const char* name, const MountRef& mount,
                QStringList* problems, const QString& where) {
    struct statx stx{};
    if (::statx(dir, name, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, STATX_TYPE | STATX_INO | STATX_MNT_ID, &stx)) {
        note(problems, where, lastError()); return false;
    }
    if (!onMount(stx, mount)) { note(problems, where, "on another filesystem (mount point); skipped"); return false; }
    if (!S_ISDIR(stx.stx_mode)) {
        if (::unlinkat(dir, name, 0) == 0) return true;
        note(problems, where, lastError()); return false;
    }
    int fd = ::openat(dir, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { note(problems, where, lastError()); return false; }
    const DirIdentity id{makedev(stx.stx_dev_major, stx.stx_dev_minor), ino_t(stx.stx_ino)};
    // The directory must still be the one checked above, not a swapped-in mount or link.
    if (!sameDir(fd, id)) { ::close(fd); note(problems, where, "changed during deletion; skipped"); return false; }
    std::vector<QByteArray> children;
    {
        const int listFd = ::dup(fd);
        DIR* list = listFd >= 0 ? ::fdopendir(listFd) : nullptr;
        if (!list) {
            note(problems, where, lastError());
            if (listFd >= 0) ::close(listFd);
            ::close(fd); return false;
        }
        while (auto* entry = ::readdir(list)) {
            const QByteArray child(entry->d_name);
            if (child != "." && child != "..") children.push_back(child);
        }
        ::closedir(list);
    }
    ::close(dir); dir = -1; // descend holding only this folder
    bool ok = true;
    for (const auto& child : children) {
        const auto childName = QFile::decodeName(child);
        ok = removeTree(fd, id, child.constData(), mount, problems, where.isEmpty() ? childName : where + "/" + childName) && ok;
        if (fd < 0) return false; // lost our place; the problem is already reported
    }
    dir = ::openat(fd, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    ::close(fd);
    if (dir < 0 || !sameDir(dir, dirId)) {
        if (dir >= 0) ::close(dir);
        dir = -1; note(problems, where, "folder moved during deletion; stopped"); return false;
    }
    if (!ok) return false;
    if (::unlinkat(dir, name, AT_REMOVEDIR) == 0) return true;
    note(problems, where, lastError()); return false;
}
bool removePermanently(const QString& path, QString* error) {
    const QFileInfo info(path);
    const auto parentPath = QFile::encodeName(info.absolutePath()), name = QFile::encodeName(info.fileName());
    int parent = ::open(parentPath.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parent < 0) { *error = lastError(); return false; }
    // Stay on the parent directory's mount: a selected mount point (or anything
    // mounted below the selection, bind mounts included) is never descended into.
    struct statx stx{};
    bool ok = false; QStringList problems;
    if (::statx(parent, "", AT_EMPTY_PATH, STATX_INO | STATX_MNT_ID, &stx)) problems << lastError();
    else {
        const MountRef mount{makedev(stx.stx_dev_major, stx.stx_dev_minor), stx.stx_mnt_id,
                             (stx.stx_mask & STATX_MNT_ID) != 0};
        const DirIdentity parentId{mount.device, ino_t(stx.stx_ino)};
        ok = removeTree(parent, parentId, name.constData(), mount, &problems, {});
    }
    if (parent >= 0) ::close(parent);
    if (!ok) {
        *error = problems.isEmpty() ? QStringLiteral("Permanent deletion failed") : problems.first();
        if (problems.size() > 1) *error += QStringLiteral(" (and %1 more problems)").arg(problems.size() - 1);
    }
    return ok;
}
}

const QString& FileOperations::invalidUtf8PathError() {
    static const QString message = QStringLiteral("Files with invalid UTF-8 names cannot be modified from here");
    return message;
}

std::optional<FileOperationRequest> FileOperations::capture(const FileModel& model, int row) {
    const auto url = model.localUrlForRow(row);
    if (!url) return {};
    const auto h = model.recordHandleForRow(row);
    if (!h) return {};
    return model.withResultDevice(*h, [&](const IndexController::DeviceIndex* d) -> std::optional<FileOperationRequest> {
        if (!d || h->recordIdx >= d->fileRecords.size()) return {};
        const auto& rec = d->fileRecords[h->recordIdx];
        const auto ns = d->namespaceForRecord(h->recordIdx);
        LiveUpdateOperation op;
        op.kind = LiveUpdateOperationKind::DeleteEntry;
        op.inode = rec.fsIndex; op.parentInode = rec.parentFsIndex;
        op.fsNamespace = ns.fsNamespace; op.parentFsNamespace = ns.parentFsNamespace;
        const auto name = d->recordName(h->recordIdx);
        op.name = liveUpdateNameFromBytes(name.data(), qsizetype(name.size()));
        // The URL's path decodes names lossily; check the raw bytes of every component.
        const auto rawPath = d->getFullPath(h->recordIdx);
        const bool invalidUtf8 = liveUpdateNameHasEscapedBytes(op.name) ||
            liveUpdateNameHasEscapedBytes(liveUpdateNameFromBytes(rawPath.data(), qsizetype(rawPath.size())));
        op.size = rec.size; op.modificationTime = rec.modificationTime; op.creationTime = rec.creationTime;
        op.flags = rec.flags; op.flagsMask = 0x1f;
        op.isDirectory = rec.flags & FileRecord_IsDir; op.isSymlink = rec.flags & FileRecord_IsSymlink;
        FileOperationRequest request{d->deviceId, url->toLocalFile(), {}, op};
        request.invalidUtf8Path = invalidUtf8;
        return request;
    });
}

bool FileOperations::trash(const QString& path, QString* error) {
    // GIO's local implementation uses the freedesktop home/.Trash/$uid/
    // .Trash-$uid paths, escaped .trashinfo, and the filesystem's ownership
    // semantics (including FAT, which cannot store POSIX permission bits).
    GError* failure = nullptr;
    auto* file = g_file_new_for_path(QFile::encodeName(path).constData());
    const bool ok = g_file_trash(file, nullptr, &failure);
    if (!ok) *error = failure ? QString::fromUtf8(failure->message) : QString("Trash failed");
    g_clear_error(&failure); g_object_unref(file);
    return ok;
}

FileOperationResult FileOperations::run(IndexController& index, const std::vector<FileOperationRequest>& requests) {
    FileOperationResult result;
    QHash<QString, std::vector<LiveUpdateOperation>> changes;
    for (const auto& r : requests) {
        QString error, destination;
        bool mounted = false;
        for (const auto& s : index.indexSummaries()) if (s.deviceId == r.deviceId) mounted = s.mounted;
        struct stat st{};
        // Checked first: the lossy path must never reach a filesystem call.
        if (r.invalidUtf8Path || liveUpdateNameHasEscapedBytes(r.entry.name)) error = invalidUtf8PathError();
        else if (!mounted) error = "Drive is offline";
        else if (::lstat(QFile::encodeName(r.path).constData(), &st)) error = QString::fromLocal8Bit(strerror(errno));
        else if (quint64(st.st_ino) != r.entry.inode) error = "File changed since selection";
        else if (QDir::cleanPath(r.path) == QDir::cleanPath(QStorageInfo(QFileInfo(r.path).absolutePath()).rootPath())) error = "Cannot change a filesystem root";
        else if (!r.renameTo.isEmpty()) {
            if (r.renameTo == "." || r.renameTo == ".." || r.renameTo.contains('/') || r.renameTo.contains(QChar(0))) error = "Invalid filename";
            else {
                destination = QDir(QFileInfo(r.path).absolutePath()).filePath(r.renameTo);
                if (destination == r.path) continue;
                renameNoReplace(r.path, destination, &error);
            }
        } else if (r.permanent) {
            removePermanently(r.path, &error);
        } else {
            trash(r.path, &error);
        }
        if (!error.isEmpty()) { result.errors << r.path + ": " + error; continue; }
        changes[r.deviceId].push_back(r.entry);
        if (!r.renameTo.isEmpty()) {
            auto upsert = r.entry; upsert.kind = LiveUpdateOperationKind::Upsert; upsert.name = r.renameTo;
            changes[r.deviceId].push_back(upsert);
        }
        ++result.completed;
    }
    for (auto it = changes.begin(); it != changes.end(); ++it) {
        const auto applied = index.applyLiveUpdateOperations(it.key(), it.value(), true);
        result.changedDevices << it.key();
        if (applied.needsRescan || applied.missingParent || applied.unsupported)
            result.errors << "File operation succeeded; index needs a refresh: " + it.key();
    }
    return result;
}

void FileOperations::showInFileManager(const QStringList& filePaths) {
    QStringList uris;
    for (const auto& path : filePaths)
        if (!path.isEmpty()) uris << QUrl::fromLocalFile(QFileInfo(path).absoluteFilePath()).toString(QUrl::FullyEncoded);
    if (uris.isEmpty()) return;

    const QString folder = QFileInfo(filePaths.first()).absolutePath();
    const auto openFolder = [folder] { QDesktopServices::openUrl(QUrl::fromLocalFile(folder)); };

    static const QString service = QStringLiteral("org.freedesktop.FileManager1");
    auto bus = QDBusConnection::sessionBus();
    auto* daemon = bus.isConnected() ? bus.interface() : nullptr;
    bool available = daemon && daemon->isServiceRegistered(service).value();
    if (!available && daemon) {
        // A D-Bus-activatable file manager is started by the bus on first call.
        const auto activatable = daemon->activatableServiceNames();
        available = activatable.isValid() && activatable.value().contains(service);
    }
    if (!available) { openFolder(); return; }

    auto message = QDBusMessage::createMethodCall(service, QStringLiteral("/org/freedesktop/FileManager1"),
                                                  service, QStringLiteral("ShowItems"));
    message << uris << QString(); // URIs, startup id
    // Asynchronous: activating a file manager can take seconds, and the GUI must not wait.
    auto* watcher = new QDBusPendingCallWatcher(bus.asyncCall(message, 15000));
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, watcher, [openFolder](QDBusPendingCallWatcher* call) {
        if (call->isError()) openFolder();
        call->deleteLater();
    });
}

QList<FileOperations::OpenWithApp> FileOperations::applicationsForFile(const QString& filePath) {
    QList<OpenWithApp> apps;
    if (filePath.isEmpty()) return apps;
    // Guess from the file name only. Sniffing the content (g_file_query_info with
    // STANDARD_CONTENT_TYPE) reads the file on the GUI thread, which can hang on a
    // slow or dead network/FUSE mount just from opening the context menu.
    gboolean uncertain = FALSE;
    const QByteArray baseName = QFile::encodeName(QFileInfo(filePath).fileName());
    gchar* contentType = g_content_type_guess(baseName.constData(), nullptr, 0, &uncertain);
    if (!contentType) return apps;

    const auto append = [&apps](GAppInfo* info, bool isDefault) {
        const char* id = info ? g_app_info_get_id(info) : nullptr;
        if (!id) return;
        const QString appId = QString::fromUtf8(id);
        for (const auto& existing : std::as_const(apps)) if (existing.id == appId) return;
        OpenWithApp app{appId, QString::fromUtf8(g_app_info_get_name(info)), {}, isDefault};
        if (GIcon* icon = g_app_info_get_icon(info)) { // transfer none
            if (G_IS_THEMED_ICON(icon)) {
                const gchar* const* names = g_themed_icon_get_names(G_THEMED_ICON(icon));
                if (names && names[0]) app.iconName = QString::fromUtf8(names[0]);
            } else if (G_IS_FILE_ICON(icon)) {
                if (gchar* path = g_file_get_path(g_file_icon_get_file(G_FILE_ICON(icon)))) {
                    app.iconName = QFile::decodeName(path);
                    g_free(path);
                }
            }
        }
        apps.push_back(std::move(app));
    };

    if (GAppInfo* defaultApp = g_app_info_get_default_for_type(contentType, FALSE)) {
        append(defaultApp, true);
        g_object_unref(defaultApp);
    }
    GList* all = g_app_info_get_all_for_type(contentType);
    for (GList* item = all; item; item = item->next) append(G_APP_INFO(item->data), false);
    g_list_free_full(all, g_object_unref);
    g_free(contentType);
    return apps;
}

bool FileOperations::launchWithApplication(const QString& appId, const QStringList& filePaths, QString* errorMessage) {
    const auto fail = [errorMessage](const QString& message) {
        if (errorMessage) *errorMessage = message;
        return false;
    };
    if (appId.isEmpty()) return fail(QStringLiteral("No application selected"));
    GDesktopAppInfo* app = g_desktop_app_info_new(appId.toUtf8().constData());
    if (!app) return fail(QStringLiteral("Application not found: %1").arg(appId));

    GList* uris = nullptr;
    for (const auto& path : filePaths) {
        if (path.isEmpty()) continue;
        GFile* file = g_file_new_for_path(QFile::encodeName(path).constData());
        uris = g_list_prepend(uris, g_file_get_uri(file));
        g_object_unref(file);
    }
    uris = g_list_reverse(uris);

    GError* error = nullptr;
    // GIO converts URIs to paths for applications whose Exec only takes %f/%F.
    const bool ok = g_app_info_launch_uris(G_APP_INFO(app), uris, nullptr, &error);
    QString message;
    if (!ok) message = error ? QString::fromUtf8(error->message) : QStringLiteral("Could not start %1").arg(appId);
    g_clear_error(&error);
    g_list_free_full(uris, g_free);
    g_object_unref(app);
    return ok ? true : fail(message);
}

QString FileOperations::shellQuotePath(const QString& path) {
    if (path.isEmpty()) return QStringLiteral("''");
    static constexpr QStringView safePunctuation = u"_@%+=:,./-";
    const bool safe = std::all_of(path.cbegin(), path.cend(), [](QChar c) {
        return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9') ||
               safePunctuation.contains(c);
    });
    if (safe) return path;
    QString quoted = path;
    quoted.replace(u'\'', QStringLiteral("'\\''"));
    return u'\'' + quoted + u'\'';
}

QString FileOperations::shellQuotePaths(const QStringList& paths) {
    QStringList quoted;
    quoted.reserve(paths.size());
    for (const auto& path : paths) quoted << shellQuotePath(path);
    return quoted.join(u' ');
}

std::optional<FileOperations::ExportFormat> FileOperations::exportFormatForFileName(const QString& fileName) {
    const QString suffix = QFileInfo(fileName).suffix().toLower();
    if (suffix == u"csv") return ExportFormat::Csv;
    if (suffix == u"txt") return ExportFormat::Txt;
    if (suffix == u"efu") return ExportFormat::Efu;
    return std::nullopt;
}

namespace {
QString csvField(const QString& value, bool alwaysQuote = false) {
    const bool needsQuotes = alwaysQuote || value.contains(u',') || value.contains(u'"') ||
                             value.contains(u'\n') || value.contains(u'\r') ||
                             (!value.isEmpty() && (value.front().isSpace() || value.back().isSpace()));
    if (!needsQuotes) return value;
    QString escaped = value;
    escaped.replace(u'"', QStringLiteral("\"\""));
    return u'"' + escaped + u'"';
}
QString localTime(quint64 secs) {
    return QDateTime::fromSecsSinceEpoch(qint64(secs)).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
}
QString fileTime(quint64 secs) {
    // Windows FILETIME: 100 ns intervals since 1601-01-01 UTC.
    static constexpr quint64 EpochDifference = 11644473600ULL;
    return QString::number((secs + EpochDifference) * 10000000ULL);
}
}

bool FileOperations::exportResults(const QString& outputPath, ExportFormat format, const FileModel& model,
                                   QString* errorMessage) {
    QSaveFile file(outputPath);
    if (!file.open(QIODevice::WriteOnly)) {
        if (errorMessage) *errorMessage = file.errorString();
        return false;
    }
    QTextStream out(&file);
    out.setEncoding(QStringConverter::Utf8);

    if (format == ExportFormat::Csv)
        out << "Filename,Path,Size,Date Modified,Date Created,Attributes\r\n";
    else if (format == ExportFormat::Efu)
        out << "Filename,Size,Date Modified,Date Created,Attributes\r\n";

    const int rows = model.rowCount();
    for (int row = 0; row < rows; ++row) {
        const auto info = model.rowInfo(row);
        if (!info) continue; // a row whose index went away mid-export
        switch (format) {
        case ExportFormat::Txt:
            out << info->fullPath << '\n';
            break;
        case ExportFormat::Csv: {
            QString attributes;
            if (info->isDirectory) attributes += u'D';
            if (info->isHidden) attributes += u'H';
            if (info->isSystem) attributes += u'S';
            if (info->isReadOnly) attributes += u'R';
            out << csvField(info->name) << ',' << csvField(info->folder) << ','
                << (info->isDirectory ? QString() : QString::number(info->size)) << ','
                << localTime(info->modificationTime) << ','
                << (info->creationTime ? localTime(info->creationTime) : QString()) << ','
                << attributes << "\r\n";
            break;
        }
        case ExportFormat::Efu: {
            int attributes = 0;
            if (info->isReadOnly) attributes |= 0x1;
            if (info->isHidden) attributes |= 0x2;
            if (info->isSystem) attributes |= 0x4;
            if (info->isDirectory) attributes |= 0x10;
            out << csvField(info->fullPath, true) << ','
                << (info->isDirectory ? QString() : QString::number(info->size)) << ','
                << fileTime(info->modificationTime) << ','
                << (info->creationTime ? fileTime(info->creationTime) : QString()) << ','
                << attributes << "\r\n";
            break;
        }
        }
    }

    out.flush();
    if (out.status() != QTextStream::Ok || !file.commit()) {
        if (errorMessage) *errorMessage = file.errorString();
        return false;
    }
    return true;
}
