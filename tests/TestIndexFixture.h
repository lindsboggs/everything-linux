// SPDX-License-Identifier: GPL-3.0-or-later
// Builds small synthetic indexes through the same public path a daemon scan
// uses (addDevice -> append records/names -> finalizeScan). No daemon, drive,
// root helper or user file is involved.
#pragma once
#include "IndexController.h"
#include "SearchResultColumns.h"

#include <QByteArray>
#include <QSet>
#include <QStringList>
#include <QtTest>

#include <utility>
#include <vector>

namespace TestIndex {

using IC = IndexController;

// Internal compact-record flags (IndexController.cpp).
constexpr quint8 RootFlag = 0x80, InvalidFlag = 0x40, AnchorFlag = 0x20;

struct Node {
    QString name;
    quint64 inode = 0;
    quint64 parent = 0;
    bool dir = false;
    quint64 size = 0;
    qint64 mtime = 1'700'000'000;
    quint8 flags = 0;
    quint32 ctime = 0;
    QByteArray rawName; // when set: the exact on-disk name bytes (may be invalid UTF-8)
};

inline Node dir(const QString &name, quint64 inode, quint64 parent, quint8 flags = 0) {
    Node n;
    n.name = name;
    n.inode = inode;
    n.parent = parent;
    n.dir = true;
    n.flags = flags;
    return n;
}
inline Node file(const QString &name, quint64 inode, quint64 parent, quint64 size = 1, qint64 mtime = 1'700'000'000,
                 quint8 flags = 0) {
    Node n;
    n.name = name;
    n.inode = inode;
    n.parent = parent;
    n.size = size;
    n.mtime = mtime;
    n.flags = flags;
    return n;
}

// The filesystem root is its own parent, as scanners report it.
inline std::vector<Node> withRoot(std::vector<Node> nodes, quint64 rootInode = 2) {
    nodes.insert(nodes.begin(), dir(QString(), rootInode, rootInode));
    return nodes;
}

inline quint64 installDevice(IC &index, const QString &deviceId, const QString &fsType, const QStringList &mounts,
                             const std::vector<Node> &nodes, quint32 requestId) {
    std::vector<BlockDeviceMountInfo> infos;
    for (const auto &mount : mounts) {
        BlockDeviceMountInfo info;
        info.mountPoint = mount;
        info.fsType = fsType;
        info.root = QStringLiteral("/");
        infos.push_back(info);
    }
    const auto indexId = index.addDevice(deviceId, QStringLiteral("/dev/test-%1").arg(deviceId), fsType, deviceId,
                                         mounts, mounts.value(0), infos, requestId);
    std::vector<FileRecord> records;
    QByteArray names;
    for (const auto &node : nodes) {
        const auto bytes = node.rawName.isNull() ? node.name.toUtf8() : node.rawName;
        FileRecord r{};
        r.fsIndex = node.inode;
        r.parentFsIndex = node.parent;
        r.parentRecordIdx = 0;
        r.size = node.size;
        r.modificationTime = quint64(node.mtime);
        r.creationTime = node.ctime;
        r.nameOffset = quint32(names.size());
        r.nameLen = quint16(bytes.size());
        r.flags = node.flags | (node.dir ? FileRecord_IsDir : 0);
        names += bytes;
        records.push_back(r);
    }
    index.appendDeviceFileRecordsByRequestId(requestId, records);
    index.appendDeviceStringPoolByRequestId(requestId, QByteArrayView(names));
    if (!index.finalizeScan(requestId))
        qFatal("finalizeScan failed for synthetic device");
    return indexId;
}

inline QString pathOf(const IC::SearchResultSet &result, const IC::RecordHandle &h) {
    return result.withDeviceIndex(h, [&](const IC::DeviceIndex *d) {
        return d->mountedPathForMountPointIndex(h.mountPointIdx, d->getFullPath(h.recordIdx));
    });
}
inline QString nameOf(const IC::SearchResultSet &result, const IC::RecordHandle &h) {
    return result.withDeviceIndex(h, [&](const IC::DeviceIndex *d) {
        const auto name = d->recordName(h.recordIdx);
        return QString::fromUtf8(name.data(), qsizetype(name.size()));
    });
}
inline QStringList paths(const IC::SearchResultPtr &result) {
    QStringList out;
    for (std::size_t i = 0; i < result->size(); ++i)
        out << pathOf(*result, result->at(i));
    return out;
}
inline QStringList names(const IC::SearchResultPtr &result) {
    QStringList out;
    for (std::size_t i = 0; i < result->size(); ++i)
        out << nameOf(*result, result->at(i));
    return out;
}
inline QStringList sorted(QStringList list) {
    list.sort();
    return list;
}
inline IC::SearchResultPtr search(const IC &index, const std::string &query, const IC::SearchOptions &options = {},
                                  int column = SearchResultColumn::Name, Qt::SortOrder order = Qt::AscendingOrder) {
    return index.searchSorted(query, options, column, order);
}
inline IC::SearchOptions optionsFor(const IndexPolicy &policy) {
    IC::SearchOptions o;
    o.includeHidden = policy.includeHidden;
    o.includeSystem = policy.includeSystem;
    o.excludedFolders = policy.excludedFolders;
    o.systemFolders = policy.systemFolders;
    return o;
}
inline uint32_t rowNamed(const IC::DeviceIndex &d, std::string_view name) {
    for (uint32_t row = 0; row < d.fileRecords.size(); ++row)
        if (d.recordName(row) == name)
            return row;
    return 0xffffffff;
}
inline LiveUpdateOperation upsert(quint64 inode, quint64 parent, const QString &name, bool isDirectory = false,
                                  quint64 size = 1) {
    LiveUpdateOperation op;
    op.kind = LiveUpdateOperationKind::Upsert;
    op.inode = inode;
    op.parentInode = parent;
    op.name = name;
    op.isDirectory = isDirectory;
    op.size = size;
    op.modificationTime = 1'700'000'100;
    op.flagsMask = 0x1f;
    return op;
}
inline LiveUpdateOperation deleteEntry(quint64 inode, quint64 parent, const QString &name) {
    LiveUpdateOperation op;
    op.kind = LiveUpdateOperationKind::DeleteEntry;
    op.inode = inode;
    op.parentInode = parent;
    op.name = name;
    return op;
}

} // namespace TestIndex
