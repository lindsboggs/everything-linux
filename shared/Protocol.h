#include "IndexPolicy.h"
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.

#ifndef KERYTHING_PROTOCOL_H
#define KERYTHING_PROTOCOL_H

#include <QtCore/QByteArray>
#include <QtCore/QDataStream>
#include <QtCore/QtEndian>
#include <QtCore/QString>
#include <QtCore/QStringList>

#include <optional>
#include <tuple>
#include <vector>

#include "BlockDevice.h"
#include "LiveUpdateEvent.h"

namespace Protocol {

static constexpr quint32 Magic = 0x4B455259; // 'KERY'
static constexpr quint16 Version = 5;
static constexpr int HeaderSize = 16;
static const QString ServerName = "/run/kerythingd/kerythingd.sock";

enum class MessageType : quint16 {
    Ready = 1,
    ScanDevice = 2,
    CancelRequest = 3,
    ScanStarted = 4,
    ScanProgress = 5,
    ScanIndexResultFileRecordChunk = 6,
    ScanIndexResultStringPoolChunk = 7,
    ScanCompleted = 8,
    ScanCancelled = 9,
    ListKnownDevices = 10,
    KnownDevices = 11,
    LiveUpdateBatch = 12,
    LiveUpdateStatusChanged = 13,
    LiveUpdateOperationBatch = 14,
    SetLiveUpdateDevices = 15,
    ScanIndexResultFileRecordNamespaceChunk = 16,
    Error = 99
};

struct MessageHeader {
    quint32 magic = Magic;
    quint16 version = Version;
    quint16 type = 0;
    quint32 requestId = 0;
    quint32 payloadSize = 0;
};

struct MessageFrame {
    MessageHeader header;
    QByteArray payload;
};

enum ScanIndexResultChunkType : quint8 {
    FileRecord = 1,
    StringPool = 2
};

static constexpr qsizetype ScanFileRecordWireSize =
    sizeof(quint64) + // fsIndex
    sizeof(quint64) + // parentFsIndex
    sizeof(quint32) + // parentRecordIdx
    sizeof(quint64) + // size
    sizeof(quint64) + // modificationTime
    sizeof(quint32) + // creationTime
    sizeof(quint32) + // nameOffset
    sizeof(quint16) + // nameLen
    sizeof(quint8);   // flags

static constexpr qsizetype ScanFileRecordNamespaceWireSize =
    sizeof(quint64) + // fsNamespace
    sizeof(quint64);  // parentFsNamespace

struct ScanProgress {
    QString phase;
    QString unit;
    quint64 processed = 0;
    quint64 total = 0;

    [[nodiscard]] bool hasKnownTotal() const noexcept
    {
        return total > 0;
    }
};

inline QByteArray packMessage(MessageType type, quint32 requestId, const QByteArray& payload)
{
    QByteArray out;
    QDataStream stream(&out, QIODeviceBase::WriteOnly);
    stream.setByteOrder(QDataStream::BigEndian);
    stream.setVersion(QDataStream::Qt_6_0);

    const quint32 magic = Magic;
    const quint16 version = Version;
    const quint16 msgType = static_cast<quint16>(type);
    const quint32 payloadSize = static_cast<quint32>(payload.size());

    stream << magic
           << version
           << msgType
           << requestId
           << payloadSize;

    out.append(payload);
    return out;
}

// Upper bound for one frame's payload. Scan chunks target 4 MiB; anything far
// beyond that is a corrupt or hostile header, not a frame to wait for.
static constexpr quint32 MaxPayloadSize = 256u * 1024u * 1024u;

enum class FrameParseResult {
    Incomplete, // need more bytes
    Frame,      // one frame parsed into `frame`, offset advanced past it
    Malformed   // bad magic/version or oversized payload: the stream is unusable
};

/*
 * Parse one frame starting at `offset` without copying or mutating `buffer`.
 * Callers drain several frames by advancing `offset` and then drop the
 * consumed prefix once, which keeps a burst of frames linear.
 */
inline FrameParseResult parseFrameAt(
    const QByteArray& buffer,
    qsizetype& offset,
    MessageFrame& frame,
    quint32 maxPayloadSize = MaxPayloadSize)
{
    if (offset < 0 || offset > buffer.size()) {
        return FrameParseResult::Malformed;
    }

    const qsizetype available = buffer.size() - offset;
    if (available < HeaderSize) {
        return FrameParseResult::Incomplete;
    }

    const uchar* p = reinterpret_cast<const uchar*>(buffer.constData() + offset);

    MessageHeader header;
    header.magic = qFromBigEndian<quint32>(p);
    header.version = qFromBigEndian<quint16>(p + 4);
    header.type = qFromBigEndian<quint16>(p + 6);
    header.requestId = qFromBigEndian<quint32>(p + 8);
    header.payloadSize = qFromBigEndian<quint32>(p + 12);

    if (header.magic != Magic ||
        header.version != Version ||
        header.payloadSize > maxPayloadSize) {
        return FrameParseResult::Malformed;
    }

    const quint64 totalSize = static_cast<quint64>(HeaderSize) + header.payloadSize;
    if (static_cast<quint64>(available) < totalSize) {
        return FrameParseResult::Incomplete;
    }

    frame.header = header;
    frame.payload = QByteArray(
        buffer.constData() + offset + HeaderSize,
        static_cast<qsizetype>(header.payloadSize)
    );
    offset += static_cast<qsizetype>(totalSize);
    return FrameParseResult::Frame;
}

// Compatibility wrapper: returns false both for "need more data" and for a
// malformed header. Use parseFrameAt() to tell the two apart.
inline bool tryParseFrame(QByteArray& buffer, MessageFrame& frame)
{
    qsizetype offset = 0;
    if (parseFrameAt(buffer, offset, frame) != FrameParseResult::Frame) {
        return false;
    }

    buffer.remove(0, offset);
    return true;
}

inline QByteArray makeKnownDevicesPayload(const std::vector<BlockDevice>& devices)
{
    QByteArray payload;
    QDataStream out(&payload, QIODeviceBase::WriteOnly);
    out.setByteOrder(QDataStream::BigEndian);
    out.setVersion(QDataStream::Qt_6_0);

    out << static_cast<quint32>(devices.size());

    for (const BlockDevice& device : devices) {
        out << device.deviceId
            << device.devNode
            << device.fsType
            << device.mountedFsType
            << device.uuid
            << device.partuuid
            << device.label
            << device.diskModel
            << device.mounted
            << device.mountPoints
            << device.primaryMountPoint
            << static_cast<quint32>(device.mounts.size());

        for (const BlockDeviceMountInfo& mount : device.mounts) {
            out << mount.mountPoint
                << mount.fsType
                << mount.root
                << mount.subvolPath
                << mount.btrfsRootId;
        }
    }

    return payload;
}

inline std::optional<std::vector<BlockDevice>> parseKnownDevicesPayload(const QByteArray& payload)
{
    QDataStream in(payload);
    in.setByteOrder(QDataStream::BigEndian);
    in.setVersion(QDataStream::Qt_6_0);

    quint32 count = 0;
    in >> count;

    if (in.status() != QDataStream::Ok) {
        return std::nullopt;
    }

    std::vector<BlockDevice> devices;
    devices.reserve(count);

    for (quint32 i = 0; i < count; ++i) {
        BlockDevice device;
        quint32 mountInfoCount = 0;

        in >> device.deviceId
           >> device.devNode
           >> device.fsType
           >> device.mountedFsType
           >> device.uuid
           >> device.partuuid
           >> device.label
           >> device.diskModel
           >> device.mounted
           >> device.mountPoints
           >> device.primaryMountPoint
           >> mountInfoCount;

        if (in.status() != QDataStream::Ok) {
            return std::nullopt;
        }

        device.mounts.reserve(mountInfoCount);

        for (quint32 mountInfoIndex = 0; mountInfoIndex < mountInfoCount; ++mountInfoIndex) {
            BlockDeviceMountInfo mount;

            in >> mount.mountPoint
               >> mount.fsType
               >> mount.root
               >> mount.subvolPath
               >> mount.btrfsRootId;

            if (in.status() != QDataStream::Ok) {
                return std::nullopt;
            }

            device.mounts.push_back(std::move(mount));
        }

        devices.emplace_back(std::move(device));
    }

    return devices;
}

inline QByteArray makeScanDevicePayload(const QString& deviceId, const IndexPolicy &policy = {})
{
    QByteArray payload;
    QDataStream out(&payload, QIODeviceBase::WriteOnly);
    out.setByteOrder(QDataStream::BigEndian);
    out.setVersion(QDataStream::Qt_6_0);
    out << deviceId << policy.includeHidden << policy.includeSystem << policy.excludedFolders << policy.systemFolders;
    return payload;
}

inline QByteArray makeSetLiveUpdateDevicesPayload(const QStringList& deviceIds)
{
    QByteArray payload;
    QDataStream out(&payload, QIODeviceBase::WriteOnly);
    out.setByteOrder(QDataStream::BigEndian);
    out.setVersion(QDataStream::Qt_6_0);

    out << deviceIds;
    return payload;
}

inline std::optional<QStringList> parseSetLiveUpdateDevicesPayload(const QByteArray& payload)
{
    QDataStream in(payload);
    in.setByteOrder(QDataStream::BigEndian);
    in.setVersion(QDataStream::Qt_6_0);

    QStringList deviceIds;
    in >> deviceIds;

    if (in.status() != QDataStream::Ok) {
        return std::nullopt;
    }

    deviceIds.removeDuplicates();
    deviceIds.removeAll(QString{});

    return deviceIds;
}

inline QByteArray makeLiveUpdateBatchPayload(
    const QString& deviceId,
    const QString& mountPoint,
    const std::vector<LiveUpdateEvent>& events)
{
    QByteArray payload;
    QDataStream out(&payload, QIODeviceBase::WriteOnly);
    out.setByteOrder(QDataStream::BigEndian);
    out.setVersion(QDataStream::Qt_6_0);

    out << deviceId
        << mountPoint
        << static_cast<quint32>(events.size());

    for (const LiveUpdateEvent& event : events) {
        out << event.mask
            << static_cast<quint32>(event.infos.size());

        for (const LiveUpdateEventInfo& info : event.infos) {
            out << info.infoType
                << info.fsid
                << info.handle
                << info.handleType
                << info.name;
        }
    }

    return payload;
}

inline std::optional<std::tuple<QString, QString, std::vector<LiveUpdateEvent>>>
parseLiveUpdateBatchPayload(const QByteArray& payload)
{
    QDataStream in(payload);
    in.setByteOrder(QDataStream::BigEndian);
    in.setVersion(QDataStream::Qt_6_0);

    QString deviceId;
    QString mountPoint;
    quint32 eventCount = 0;

    in >> deviceId
       >> mountPoint
       >> eventCount;

    if (in.status() != QDataStream::Ok) {
        return std::nullopt;
    }

    std::vector<LiveUpdateEvent> events;
    events.reserve(eventCount);

    for (quint32 i = 0; i < eventCount; ++i) {
        LiveUpdateEvent event;
        quint32 infoCount = 0;

        in >> event.mask
           >> infoCount;

        if (in.status() != QDataStream::Ok) {
            return std::nullopt;
        }

        event.infos.reserve(infoCount);

        for (quint32 j = 0; j < infoCount; ++j) {
            LiveUpdateEventInfo info;

            in >> info.infoType
               >> info.fsid
               >> info.handle
               >> info.handleType
               >> info.name;

            if (in.status() != QDataStream::Ok) {
                return std::nullopt;
            }

            event.infos.push_back(std::move(info));
        }

        events.push_back(std::move(event));
    }

    return std::make_tuple(std::move(deviceId), std::move(mountPoint), std::move(events));
}

inline QByteArray makeLiveUpdateStatusChangedPayload(
    const QString& deviceId,
    LiveUpdateStatus status,
    const QString& reason)
{
    QByteArray payload;
    QDataStream out(&payload, QIODeviceBase::WriteOnly);
    out.setByteOrder(QDataStream::BigEndian);
    out.setVersion(QDataStream::Qt_6_0);

    out << deviceId
        << static_cast<quint8>(status)
        << reason;

    return payload;
}

inline std::optional<std::tuple<QString, LiveUpdateStatus, QString>>
parseLiveUpdateStatusChangedPayload(const QByteArray& payload)
{
    QDataStream in(payload);
    in.setByteOrder(QDataStream::BigEndian);
    in.setVersion(QDataStream::Qt_6_0);

    QString deviceId;
    quint8 rawStatus = 0;
    QString reason;

    in >> deviceId
       >> rawStatus
       >> reason;

    if (in.status() != QDataStream::Ok) {
        return std::nullopt;
    }

    if (rawStatus > static_cast<quint8>(LiveUpdateStatus::StaleNeedsRescan)) {
        return std::nullopt;
    }

    return std::make_tuple(
        std::move(deviceId),
        static_cast<LiveUpdateStatus>(rawStatus),
        std::move(reason)
    );
}

inline QByteArray makeLiveUpdateOperationBatchPayload(
    const QString& deviceId,
    const QString& mountPoint,
    const std::vector<LiveUpdateOperation>& operations)
{
    QByteArray payload;
    QDataStream out(&payload, QIODeviceBase::WriteOnly);
    out.setByteOrder(QDataStream::BigEndian);
    out.setVersion(QDataStream::Qt_6_0);

    out << deviceId
        << mountPoint
        << static_cast<quint32>(operations.size());

    for (const LiveUpdateOperation& operation : operations) {
        out << static_cast<quint8>(operation.kind)
            << operation.fsNamespace
            << operation.parentFsNamespace
            << operation.inode
            << operation.parentInode
            << operation.name
            << operation.size
            << operation.modificationTime
            << operation.creationTime
            << operation.flags
            << operation.flagsMask
            << operation.isDirectory
            << operation.isSymlink
            << operation.reason;
    }

    return payload;
}

inline std::optional<std::tuple<QString, QString, std::vector<LiveUpdateOperation>>>
parseLiveUpdateOperationBatchPayload(const QByteArray& payload)
{
    QDataStream in(payload);
    in.setByteOrder(QDataStream::BigEndian);
    in.setVersion(QDataStream::Qt_6_0);

    QString deviceId;
    QString mountPoint;
    quint32 operationCount = 0;

    in >> deviceId
       >> mountPoint
       >> operationCount;

    if (in.status() != QDataStream::Ok) {
        return std::nullopt;
    }

    std::vector<LiveUpdateOperation> operations;
    operations.reserve(operationCount);

    for (quint32 i = 0; i < operationCount; ++i) {
        LiveUpdateOperation operation;
        quint8 rawKind = 0;

        in >> rawKind
           >> operation.fsNamespace
           >> operation.parentFsNamespace
           >> operation.inode
           >> operation.parentInode
           >> operation.name
           >> operation.size
           >> operation.modificationTime
           >> operation.creationTime
           >> operation.flags
           >> operation.flagsMask
           >> operation.isDirectory
           >> operation.isSymlink
           >> operation.reason;

        if (in.status() != QDataStream::Ok) {
            return std::nullopt;
        }

        if (rawKind > static_cast<quint8>(LiveUpdateOperationKind::NeedsRescan)) {
            return std::nullopt;
        }

        operation.kind = static_cast<LiveUpdateOperationKind>(rawKind);
        operations.push_back(std::move(operation));
    }

    return std::make_tuple(
        std::move(deviceId),
        std::move(mountPoint),
        std::move(operations)
    );
}

inline QByteArray makeScanProgressPayload(const ScanProgress& progress)
{
    QByteArray payload;
    QDataStream out(&payload, QIODeviceBase::WriteOnly);
    out.setByteOrder(QDataStream::BigEndian);
    out.setVersion(QDataStream::Qt_6_0);

    out << progress.phase
        << progress.unit
        << progress.processed
        << progress.total;

    return payload;
}

inline std::optional<ScanProgress> parseScanProgressPayload(const QByteArray& payload)
{
    QDataStream in(payload);
    in.setByteOrder(QDataStream::BigEndian);
    in.setVersion(QDataStream::Qt_6_0);

    ScanProgress progress;
    in >> progress.phase
       >> progress.unit
       >> progress.processed
       >> progress.total;

    if (in.status() != QDataStream::Ok) {
        return std::nullopt;
    }

    return progress;
}

} // namespace Protocol

#endif //KERYTHING_PROTOCOL_H
