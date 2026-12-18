// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.

#include "IndexPersistenceManager.h"

#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QStandardPaths>

namespace {
constexpr quint32 FormatMagic = 0x4B495831; // "KIX1"
constexpr quint32 FormatVersion = 4;        // packed compact records + persisted sort permutations

template <typename T> void writeVector(QDataStream &out, const std::vector<T> &vector) {
    out << static_cast<quint64>(vector.size());

    if (!vector.empty()) {
        out.writeRawData(reinterpret_cast<const char *>(vector.data()),
                         static_cast<qsizetype>(vector.size() * sizeof(T)));
    }
}

template <typename T> bool readVector(QDataStream &in, std::vector<T> &vector, quint64 maxItems) {
    quint64 size = 0;
    in >> size;

    if (in.status() != QDataStream::Ok || size > maxItems ||
        size > quint64(in.device()->bytesAvailable()) / sizeof(T)) {
        return false;
    }

    vector.resize(static_cast<std::size_t>(size));

    if (!vector.empty()) {
        const qsizetype bytes = static_cast<qsizetype>(vector.size() * sizeof(T));
        if (in.readRawData(reinterpret_cast<char *>(vector.data()), bytes) != bytes) {
            return false;
        }
    }

    return in.status() == QDataStream::Ok;
}

template<class T> void writeVector(QDataStream& out,const IndexPages<T>& data) {
    out<<quint64(data.size());for(auto& page:data.pages())out.writeRawData(reinterpret_cast<const char*>(page->data()),page->size()*sizeof(T));
}
template<class T> void writeVector(QDataStream& out,const IndexSequence<T>& data) {
    out<<quint64(data.size());for(auto& leaf:data.leaves())out.writeRawData(reinterpret_cast<const char*>(leaf->data()),leaf->size()*sizeof(T));
}
template<class T,template<class>class Container> bool readArray(QDataStream& in,Container<T>& data,quint64 max) {
    std::vector<T> raw;if(!readVector(in,raw,max))return false;data=Container<T>(std::move(raw));return true;
}
template<class T> bool readVector(QDataStream& in,IndexPages<T>& data,quint64 max){return readArray(in,data,max);}
template<class T> bool readVector(QDataStream& in,IndexSequence<T>& data,quint64 max){return readArray(in,data,max);}

void writeMounts(QDataStream &out, const std::vector<BlockDeviceMountInfo> &mounts) {
    out << static_cast<quint64>(mounts.size());

    for (const BlockDeviceMountInfo &mount : mounts) {
        out << mount.mountPoint;
        out << mount.fsType;
        out << mount.root;
        out << mount.subvolPath;
        out << mount.btrfsRootId;
    }
}

bool readMounts(QDataStream &in, std::vector<BlockDeviceMountInfo> &mounts) {
    quint64 size = 0;
    in >> size;

    if (in.status() != QDataStream::Ok || size > 4096) {
        return false;
    }

    mounts.clear();
    mounts.reserve(static_cast<std::size_t>(size));

    for (quint64 i = 0; i < size; ++i) {
        BlockDeviceMountInfo mount;
        in >> mount.mountPoint;
        in >> mount.fsType;
        in >> mount.root;
        in >> mount.subvolPath;
        in >> mount.btrfsRootId;

        if (in.status() != QDataStream::Ok) {
            return false;
        }

        mounts.push_back(std::move(mount));
    }

    return true;
}
} // namespace

IndexPersistenceManager::IndexPersistenceManager(QObject *parent) : QObject(parent) {}

QString IndexPersistenceManager::indexDirectory() const {
    const QString stateLocation = QStandardPaths::writableLocation(QStandardPaths::StateLocation);

    if (!stateLocation.trimmed().isEmpty()) {
        return QDir(stateLocation).filePath(QStringLiteral("indexes"));
    }

    const QString dataLocation = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    return QDir(dataLocation).filePath(QStringLiteral("indexes"));
}

QString IndexPersistenceManager::fileSafeDeviceId(const QString &deviceId) {
    const QByteArray hash = QCryptographicHash::hash(deviceId.toUtf8(), QCryptographicHash::Sha256).toHex();

    return QString::fromLatin1(hash);
}

QString IndexPersistenceManager::pathForDeviceId(const QString &deviceId) const {
    return QDir(indexDirectory()).filePath(fileSafeDeviceId(deviceId) + QStringLiteral(".kix"));
}

bool IndexPersistenceManager::saveCoreSnapshot(const IndexController::CoreSnapshot &snapshot,
                                               QString *errorText) const {
    if (snapshot.deviceId.isEmpty()) {
        if (errorText) {
            *errorText = QStringLiteral("Device ID is empty.");
        }

        return false;
    }

    QDir dir(indexDirectory());
    if (!dir.exists() && !dir.mkpath(QStringLiteral("."))) {
        if (errorText) {
            *errorText = QStringLiteral("Could not create index directory: %1").arg(dir.absolutePath());
        }

        return false;
    }

    QSaveFile file(pathForDeviceId(snapshot.deviceId));
    if (!file.open(QIODevice::WriteOnly)) {
        if (errorText) {
            *errorText = file.errorString();
        }

        return false;
    }

    QDataStream out(&file);
    out.setVersion(QDataStream::Qt_6_0);
    out.setByteOrder(QDataStream::LittleEndian);

    out << FormatMagic;
    out << FormatVersion;

    out << snapshot.deviceId;
    out << snapshot.devNode;
    out << snapshot.fsType;
    out << snapshot.label;
    // An unmounted device saves where it was last mounted. Mount paths are
    // only hints on load, but its exclusions stay mount-relative.
    const bool offline = snapshot.usesLastKnownMounts();
    out << (offline ? snapshot.lastKnownMountPoints : snapshot.mountPoints);
    out << (offline ? snapshot.lastKnownPrimaryMountPoint : snapshot.primaryMountPoint);
    writeMounts(out, offline ? snapshot.lastKnownMounts : snapshot.mounts);
    out << snapshot.mounted;
    out << snapshot.showOfflineResults;
    out << snapshot.lastIndexedTime;
    out << snapshot.lastUpdatedTime;

    writeVector(out, *snapshot.fileRecords.values);
    writeVector(out, *snapshot.fileRecords.wideValues.values);
    writeVector(out, snapshot.indexedFsNamespaces);
    out<<quint64(snapshot.namePoolSize());
    out.writeRawData(snapshot.stringPool.data(),snapshot.stringPool.size());
    out.writeRawData(snapshot.nameTail.data(),snapshot.nameTail.size());
    writeVector(out, *snapshot.sizeOrder.values);
    writeVector(out, *snapshot.modifiedOrder.values);
    writeVector(out, snapshot.deletedRecordBits);
    writeVector(out, *snapshot.nameOrder.values);

    if (out.status() != QDataStream::Ok) {
        if (errorText) {
            *errorText = QStringLiteral("Failed while writing index data.");
        }

        return false;
    }

    if (!file.commit()) {
        if (errorText) {
            *errorText = file.errorString();
        }

        return false;
    }

    return true;
}

std::optional<IndexController::CoreSnapshot>
IndexPersistenceManager::loadCoreSnapshot(const QString &deviceId, QString *errorText) const {
    QFile file(pathForDeviceId(deviceId));
    if (!file.open(QIODevice::ReadOnly)) {
        if (errorText) {
            *errorText = file.errorString();
        }

        return std::nullopt;
    }

    QDataStream in(&file);
    in.setVersion(QDataStream::Qt_6_0);
    in.setByteOrder(QDataStream::LittleEndian);

    quint32 magic = 0;
    quint32 version = 0;

    in >> magic;
    in >> version;

    if (magic != FormatMagic || (version != 2 && version != 3 && version != FormatVersion)) {
        if (errorText) {
            *errorText = QStringLiteral("Saved index uses an old or unsupported format; refresh required.");
        }

        return std::nullopt;
    }

    IndexController::CoreSnapshot snapshot;

    in >> snapshot.deviceId;
    in >> snapshot.devNode;
    in >> snapshot.fsType;
    in >> snapshot.label;
    in >> snapshot.mountPoints;
    in >> snapshot.primaryMountPoint;

    if (!readMounts(in, snapshot.mounts)) {
        if (errorText) {
            *errorText = QStringLiteral("Could not read mount metadata.");
        }

        return std::nullopt;
    }

    snapshot.rememberMountGeometry();

    in >> snapshot.mounted;
    // Saved while unplugged: the stored mount points are last-known geometry.
    snapshot.moveMountGeometryToLastKnownIfOffline();
    in >> snapshot.showOfflineResults;
    in >> snapshot.lastIndexedTime;
    in >> snapshot.lastUpdatedTime;

    static constexpr quint64 MaxRecords = 16'777'215;
    static constexpr quint64 MaxStringBytes = 0xffffffffull;
    static constexpr quint64 MaxDeletedWords = (MaxRecords + 63) / 64;

    bool recordsRead = false;
    if (version == 2) {
#pragma pack(push, 1)
        struct LegacyCompactRecord {
            quint64 fsIndex, size, modificationTime;
            quint32 parentRecordIdx, nameOffset, creationTime;
            quint16 nameLen, namespaceIndex;
            quint8 flags;
        };
#pragma pack(pop)
        static_assert(sizeof(LegacyCompactRecord) == 41);
        std::vector<LegacyCompactRecord> legacy;
        recordsRead = readVector(in, legacy, MaxRecords);
        if (recordsRead) {
            std::vector<IndexController::CompactRecord> compact(legacy.size());
            std::vector<IndexController::WideRecordValues> wide;
            for (quint32 row = 0; row < legacy.size(); ++row) {
                const auto &r = legacy[row];
                auto &c = compact[row];
                if (r.parentRecordIdx != 0xffffffff && r.parentRecordIdx >= legacy.size()) {
                    recordsRead = false;
                    break;
                }
                c.size = r.size;
                c.fsIndex = std::min<quint64>(r.fsIndex, UINT32_MAX);
                c.modificationTime = std::min<quint64>(r.modificationTime, UINT32_MAX);
                c.nameOffset = r.nameOffset;
                c.creationTime = r.creationTime;
                c.parentRecordIdx = r.parentRecordIdx;
                c.nameLen = std::min<quint16>(r.nameLen, 255);
                c.namespaceIndex = std::min<quint16>(r.namespaceIndex, 255);
                c.flags = r.flags;
                if (r.fsIndex >= UINT32_MAX || r.modificationTime >= UINT32_MAX || r.nameLen >= 255 ||
                    r.namespaceIndex >= 255)
                    wide.push_back({row, r.fsIndex, r.modificationTime, r.nameLen, r.namespaceIndex});
            }
            snapshot.fileRecords = std::move(compact);
            snapshot.fileRecords.wideValues = std::move(wide);
        }
    } else {
        recordsRead = readVector(in, *snapshot.fileRecords.values, MaxRecords) &&
                      readVector(in, *snapshot.fileRecords.wideValues.values, MaxRecords);
    }
    if (!recordsRead || !readVector(in, snapshot.indexedFsNamespaces, 65536) ||
        !readVector(in, *snapshot.stringPool.values, MaxStringBytes) ||
        !readVector(in, *snapshot.sizeOrder.values, MaxRecords) ||
        !readVector(in, *snapshot.modifiedOrder.values, MaxRecords) ||
        !readVector(in, snapshot.deletedRecordBits, MaxDeletedWords)) {
        if (errorText) {
            *errorText = QStringLiteral("Saved index is incomplete or invalid.");
        }

        return std::nullopt;
    }

    if (snapshot.deviceId != deviceId) {
        if (errorText) {
            *errorText = QStringLiteral("Saved index belongs to a different device.");
        }

        return std::nullopt;
    }

    if (version >= 4 && !readVector(in, *snapshot.nameOrder.values, MaxRecords)) {
        if (errorText) *errorText = QStringLiteral("Saved name order is incomplete.");
        return std::nullopt;
    }
    const auto n = snapshot.fileRecords.size();
    auto invalid = [&]() -> std::optional<IndexController::CoreSnapshot> {
        if (errorText)
            *errorText = QStringLiteral("Saved compact records or sort orders are invalid.");
        return std::nullopt;
    };
    if (snapshot.sizeOrder.size() != n || snapshot.modifiedOrder.size() != n ||
        snapshot.indexedFsNamespaces.empty() || !file.atEnd())
        return invalid();
    quint32 previousWide = 0;
    bool firstWide = true;
    for (const auto &w : snapshot.fileRecords.wideValues) {
        if (w.row >= n || (!firstWide && w.row <= previousWide))
            return invalid();
        const auto &c = (*snapshot.fileRecords.values)[w.row];
        if (c.fsIndex != std::min<quint64>(w.fsIndex, UINT32_MAX) ||
            c.modificationTime != std::min<quint64>(w.modificationTime, UINT32_MAX) ||
            c.nameLen != std::min<quint16>(w.nameLen, 255) ||
            c.namespaceIndex != std::min<quint16>(w.namespaceIndex, 255))
            return invalid();
        firstWide = false;
        previousWide = w.row;
    }
    for (quint32 row = 0; row < n; ++row) {
        const auto &r = (*snapshot.fileRecords.values)[row];
        auto length = snapshot.fileRecords.nameLengthAt(row);
        auto ns = snapshot.fileRecords.namespaceIndexAt(row);
        if ((r.fsIndex == UINT32_MAX || r.modificationTime == UINT32_MAX || r.nameLen == 255 ||
             r.namespaceIndex == 255) &&
            !snapshot.fileRecords.wide(row))
            return invalid();
        if (quint64(r.nameOffset) + length >= snapshot.stringPool.size() ||
            snapshot.stringPool[r.nameOffset + length] != '\0' ||
            (quint32(r.parentRecordIdx) != 0xffffffff && quint32(r.parentRecordIdx) >= n) ||
            ns >= snapshot.indexedFsNamespaces.size())
            return invalid();
    }
    // Parent links: a top-level row must be a filesystem root, a mount
    // anchor or invalid, and roots/anchors have no parent. Valid rows must
    // not form a parent cycle (walks stop at invalid rows, so a cycle through
    // one is harmless; the scanner itself marks unreachable cycles invalid).
    {
        constexpr quint8 RootFlag = 0x80, InvalidFlag = 0x40, AnchorFlag = 0x20;
        for (quint32 row = 0; row < n; ++row) {
            const auto &r = (*snapshot.fileRecords.values)[row];
            const bool topLevel = quint32(r.parentRecordIdx) == 0xffffffff;
            if ((r.flags & (RootFlag | AnchorFlag)) && !topLevel) return invalid();
            if (topLevel && !(r.flags & (RootFlag | AnchorFlag | InvalidFlag))) return invalid();
            if ((r.flags & RootFlag) && (r.flags & AnchorFlag)) return invalid();
        }
        // 0 = unvisited, 1 = on the current walk, 2 = known acyclic.
        std::vector<quint8> state(n);
        std::vector<quint32> walk;
        for (quint32 row = 0; row < n; ++row) {
            walk.clear();
            quint32 cur = row;
            while (cur < n && state[cur] == 0) {
                const auto &r = (*snapshot.fileRecords.values)[cur];
                if (r.flags & InvalidFlag) break;
                state[cur] = 1;
                walk.push_back(cur);
                cur = quint32(r.parentRecordIdx);
            }
            if (cur < n && state[cur] == 1) return invalid();
            for (auto visited : walk) state[visited] = 2;
        }
    }
    if (!snapshot.nameOrder.empty()) {
        if (snapshot.nameOrder.size() != n) return invalid();
        std::vector<bool> seen(n);
        auto lower = [](unsigned char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
        auto name = [&](quint32 row) -> std::string_view {
            const auto &r = (*snapshot.fileRecords.values)[row];
            return {snapshot.stringPool.data() + r.nameOffset, snapshot.fileRecords.nameLengthAt(row)};
        };
        // Same order as the index: ASCII case-folded name, then row.
        auto compare = [&](std::string_view a, std::string_view b) {
            const auto common = std::min(a.size(), b.size());
            for (std::size_t i = 0; i < common; ++i) {
                const auto x = lower(a[i]), y = lower(b[i]);
                if (x != y) return x < y ? -1 : 1;
            }
            return a.size() < b.size() ? -1 : a.size() > b.size() ? 1 : 0;
        };
        bool first = true;
        quint32 previous = 0;
        for (auto row : snapshot.nameOrder) {
            if (row >= n || seen[row]) return invalid();
            seen[row] = true;
            if (!first) {
                const int c = compare(name(previous), name(row));
                if (c > 0 || (c == 0 && previous >= row)) return invalid();
            }
            first = false;
            previous = row;
        }
    }
    // Validate permutations before any query can dereference a persisted row id.
    for (const auto *order : {&snapshot.sizeOrder, &snapshot.modifiedOrder}) {
        std::vector<uint64_t> seen((n + 63) / 64);
        quint64 previous = 0;
        for (auto row : *order) {
            if (row >= n || (seen[row / 64] & (1ull << (row % 64))))
                return invalid();
            seen[row / 64] |= 1ull << (row % 64);
            const auto &r = (*snapshot.fileRecords.values)[row];
            auto key = order == &snapshot.sizeOrder ? r.size : snapshot.fileRecords.modificationTimeAt(row);
            if (key < previous)
                return invalid();
            previous = key;
        }
    }
    return snapshot;
}

bool IndexPersistenceManager::removeSavedIndex(const QString &deviceId, QString *errorText) const {
    QFile file(pathForDeviceId(deviceId));

    if (!file.exists()) {
        return true;
    }

    if (!file.remove()) {
        if (errorText) {
            *errorText = file.errorString();
        }

        return false;
    }

    return true;
}

bool IndexPersistenceManager::hasSavedIndex(const QString &deviceId) const {
    return QFile::exists(pathForDeviceId(deviceId));
}

IndexPersistenceManager::SavedIndexInfo
IndexPersistenceManager::savedIndexInfo(const QString &deviceId) const {
    const QFileInfo fileInfo(pathForDeviceId(deviceId));

    if (!fileInfo.exists() || !fileInfo.isFile()) {
        return {};
    }

    return SavedIndexInfo{
        .available = true,
        .sizeBytes = fileInfo.size(),
        .modifiedAt = fileInfo.lastModified(),
    };
}