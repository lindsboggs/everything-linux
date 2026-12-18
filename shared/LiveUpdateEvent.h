// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.

#ifndef KERYTHING_LIVEUPDATEEVENT_H
#define KERYTHING_LIVEUPDATEEVENT_H

#include <QByteArray>
#include <QString>
#include <QStringView>
#include <QtGlobal>
#include <vector>

#include <linux/fanotify.h>

/*
 * Lossless filesystem-name text for live updates.
 *
 * Linux names are arbitrary bytes. Live-update names travel in QString fields
 * (and over IPC as QDataStream UTF-16), so a plain QString::fromUtf8() would
 * turn every invalid byte into U+FFFD and the GUI could no longer find,
 * delete or rename the indexed entry. Instead, valid UTF-8 decodes as usual
 * and each byte of an invalid sequence becomes the lone surrogate U+DC80+byte
 * (PEP 383 "surrogateescape"). QDataStream carries lone surrogates verbatim,
 * so liveUpdateNameBytes() restores the exact original bytes on either side.
 * Valid UTF-8 names are unchanged, so the wire format and version are too.
 */
inline QString liveUpdateNameFromBytes(const char* data, qsizetype size)
{
    QString out;
    out.reserve(size);
    const auto* p = reinterpret_cast<const unsigned char*>(data);
    qsizetype i = 0;
    while (i < size) {
        const unsigned char c = p[i];
        if (c < 0x80) {
            out += QChar(char16_t(c));
            ++i;
            continue;
        }
        const int len = (c >= 0xC2 && c <= 0xDF) ? 2 : (c >= 0xE0 && c <= 0xEF) ? 3 : (c >= 0xF0 && c <= 0xF4) ? 4 : 0;
        char32_t cp = 0;
        bool ok = len != 0 && i + len <= size;
        if (ok) {
            cp = c & (0x7F >> len);
            for (int k = 1; k < len; ++k) {
                const unsigned char cc = p[i + k];
                if ((cc & 0xC0) != 0x80) {
                    ok = false;
                    break;
                }
                cp = (cp << 6) | (cc & 0x3F);
            }
        }
        // Reject overlong forms, UTF-16 surrogates and values past U+10FFFF.
        if (ok && ((len == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) ||
                   (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)))) {
            ok = false;
        }
        if (!ok) {
            out += QChar(char16_t(0xDC00 + c));
            ++i;
            continue;
        }
        if (cp >= 0x10000) {
            out += QChar(QChar::highSurrogate(cp));
            out += QChar(QChar::lowSurrogate(cp));
        } else {
            out += QChar(char16_t(cp));
        }
        i += len;
    }
    return out;
}

inline QString liveUpdateNameFromBytes(const QByteArray& bytes)
{
    return liveUpdateNameFromBytes(bytes.constData(), bytes.size());
}

// True when liveUpdateNameFromBytes() escaped at least one invalid byte, i.e.
// the on-disk name is not valid UTF-8 and has no faithful plain-QString form.
inline bool liveUpdateNameHasEscapedBytes(QStringView name)
{
    for (const QChar c : name) {
        if (c.unicode() >= 0xDC80 && c.unicode() <= 0xDCFF) {
            return true;
        }
    }
    return false;
}

// Inverse of liveUpdateNameFromBytes(): the exact on-disk name bytes.
inline QByteArray liveUpdateNameBytes(const QString& name)
{
    if (!liveUpdateNameHasEscapedBytes(name)) {
        return name.toUtf8();
    }
    QByteArray out;
    out.reserve(name.size() * 3);
    for (qsizetype i = 0; i < name.size(); ++i) {
        const char16_t u = name[i].unicode();
        if (QChar::isHighSurrogate(u) && i + 1 < name.size() && QChar::isLowSurrogate(name[i + 1].unicode())) {
            out += QStringView(name).mid(i, 2).toUtf8();
            ++i;
        } else if (u >= 0xDC80 && u <= 0xDCFF) {
            out += char(u - 0xDC00);
        } else {
            out += QStringView(name).mid(i, 1).toUtf8();
        }
    }
    return out;
}

struct LiveUpdateEventInfo {
    QString infoType;

    // Stored as raw binary bytes internally. Convert to hex only for logging or
    // display/debug text.
    QByteArray fsid;
    QByteArray handle;

    qint32 handleType = 0;
    QString name; // liveUpdateNameFromBytes() text; see nameBytes()

    [[nodiscard]] QByteArray nameBytes() const { return liveUpdateNameBytes(name); }
};

struct LiveUpdateEvent {
    quint64 mask = 0;
    std::vector<LiveUpdateEventInfo> infos;
};

enum class LiveUpdateStatus : quint8 {
    Watching = 0,
    NotWatching,
    StaleNeedsRescan
};

inline QString liveUpdateStatusToString(LiveUpdateStatus status)
{
    switch (status) {
        case LiveUpdateStatus::Watching:
            return QStringLiteral("Watching");
        case LiveUpdateStatus::NotWatching:
            return QStringLiteral("NotWatching");
        case LiveUpdateStatus::StaleNeedsRescan:
            return QStringLiteral("StaleNeedsRescan");
        default:
            return QStringLiteral("Unknown");
    }
}

enum class LiveUpdateOperationKind : quint8 {
    Ignored = 0,
    MetadataChanged,
    Upsert,
    DeleteEntry,
    NeedsRescan
};

struct LiveUpdateOperation {
    LiveUpdateOperationKind kind = LiveUpdateOperationKind::Ignored;
    quint8 retryCount = 0; // Local missing-parent retry; not sent over IPC.

    /*
     * Filesystem namespace ids are 0 for ordinary filesystems.
     *
     * For Btrfs they contain the root/subvolume id. Btrfs inode/object ids
     * are only unique within a root, so live-update identity must use:
     *
     *   object: (fsNamespace, inode)
     *   entry:  (parentFsNamespace, parentInode, name)
     */
    quint64 fsNamespace = 0;
    quint64 parentFsNamespace = 0;

    quint64 inode = 0;
    quint64 parentInode = 0;

    // Entry name as liveUpdateNameFromBytes() text: lossless for non-UTF-8
    // names. Use nameBytes() for lookups, stat calls and the name pool.
    QString name;

    quint64 size = 0;
    qint64 modificationTime = 0;
    quint32 creationTime = 0;
    quint8 flags = 0; // FileRecord_* bits; hidden is entry-local
    quint8 flagsMask = 0; // Only these bits are known; preserve other existing bits
    bool isDirectory = false;
    bool isSymlink = false;

    QString reason;

    [[nodiscard]] QByteArray nameBytes() const { return liveUpdateNameBytes(name); }
};

inline QString liveUpdateOperationKindToString(LiveUpdateOperationKind kind)
{
    switch (kind) {
        case LiveUpdateOperationKind::Ignored:
            return QStringLiteral("Ignored");
        case LiveUpdateOperationKind::MetadataChanged:
            return QStringLiteral("MetadataChanged");
        case LiveUpdateOperationKind::Upsert:
            return QStringLiteral("Upsert");
        case LiveUpdateOperationKind::DeleteEntry:
            return QStringLiteral("DeleteEntry");
        case LiveUpdateOperationKind::NeedsRescan:
            return QStringLiteral("NeedsRescan");
        default:
            return QStringLiteral("Unknown");
    }
}

enum class NormalizedLiveUpdateKind : quint8 {
    Unknown = 0,
    Created,
    Deleted,
    MovedFrom,
    MovedTo,
    MetadataChanged,
    SelfDeletedOrMoved
};

struct NormalizedLiveUpdateEvent {
    NormalizedLiveUpdateKind kind = NormalizedLiveUpdateKind::Unknown;
    quint64 rawMask = 0;

    // From DFID_NAME / OLD_DFID_NAME / NEW_DFID_NAME where available.
    QByteArray fsid;
    QByteArray parentHandle;
    QString name; // liveUpdateNameFromBytes() text

    // From FID where available. Often present for CLOSE_WRITE/ATTRIB.
    QByteArray objectHandle;

    [[nodiscard]] QByteArray nameBytes() const { return liveUpdateNameBytes(name); }
};

inline QString normalizedLiveUpdateKindToString(NormalizedLiveUpdateKind kind)
{
    switch (kind) {
        case NormalizedLiveUpdateKind::Created:
            return QStringLiteral("Created");
        case NormalizedLiveUpdateKind::Deleted:
            return QStringLiteral("Deleted");
        case NormalizedLiveUpdateKind::MovedFrom:
            return QStringLiteral("MovedFrom");
        case NormalizedLiveUpdateKind::MovedTo:
            return QStringLiteral("MovedTo");
        case NormalizedLiveUpdateKind::MetadataChanged:
            return QStringLiteral("MetadataChanged");
        case NormalizedLiveUpdateKind::SelfDeletedOrMoved:
            return QStringLiteral("SelfDeletedOrMoved");
        case NormalizedLiveUpdateKind::Unknown:
        default:
            return QStringLiteral("Unknown");
    }
}

inline const LiveUpdateEventInfo* firstInfoOfType(
    const LiveUpdateEvent& event,
    const QString& infoType)
{
    for (const LiveUpdateEventInfo& info : event.infos) {
        if (info.infoType == infoType) {
            return &info;
        }
    }

    return nullptr;
}

inline const LiveUpdateEventInfo* firstDirectoryEntryInfo(const LiveUpdateEvent& event)
{
    if (const LiveUpdateEventInfo* info = firstInfoOfType(event, QStringLiteral("DFID_NAME"))) {
        return info;
    }

    if (const LiveUpdateEventInfo* info = firstInfoOfType(event, QStringLiteral("OLD_DFID_NAME"))) {
        return info;
    }

    if (const LiveUpdateEventInfo* info = firstInfoOfType(event, QStringLiteral("NEW_DFID_NAME"))) {
        return info;
    }

    return nullptr;
}

inline NormalizedLiveUpdateEvent normalizeLiveUpdateEvent(const LiveUpdateEvent& event)
{
    NormalizedLiveUpdateEvent normalized;
    normalized.rawMask = event.mask;

    if (event.mask & FAN_CREATE) {
        normalized.kind = NormalizedLiveUpdateKind::Created;
    }
    else if (event.mask & FAN_DELETE) {
        normalized.kind = NormalizedLiveUpdateKind::Deleted;
    }
    else if (event.mask & FAN_MOVED_FROM) {
        normalized.kind = NormalizedLiveUpdateKind::MovedFrom;
    }
    else if (event.mask & FAN_MOVED_TO) {
        normalized.kind = NormalizedLiveUpdateKind::MovedTo;
    }
    else if (event.mask & (FAN_CLOSE_WRITE | FAN_ATTRIB | FAN_MODIFY)) {
        normalized.kind = NormalizedLiveUpdateKind::MetadataChanged;
    }
    else if (event.mask & (FAN_DELETE_SELF | FAN_MOVE_SELF)) {
        normalized.kind = NormalizedLiveUpdateKind::SelfDeletedOrMoved;
    }
    else {
        normalized.kind = NormalizedLiveUpdateKind::Unknown;
    }

    if (const LiveUpdateEventInfo* entryInfo = firstDirectoryEntryInfo(event)) {
        normalized.fsid = entryInfo->fsid;
        normalized.parentHandle = entryInfo->handle;
        normalized.name = entryInfo->name;
    }

    if (const LiveUpdateEventInfo* objectInfo = firstInfoOfType(event, QStringLiteral("FID"))) {
        if (normalized.fsid.isEmpty()) {
            normalized.fsid = objectInfo->fsid;
        }

        normalized.objectHandle = objectInfo->handle;
    }

    return normalized;
}

#endif // KERYTHING_LIVEUPDATEEVENT_H