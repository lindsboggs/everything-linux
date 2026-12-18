// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#include "Server.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <grp.h>
#include <iostream>
#include <optional>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include "BlockDeviceHelper.h"

#include <sys/stat.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>

namespace {

    bool mountInfoListsEqual(
        const std::vector<BlockDeviceMountInfo>& lhs,
        const std::vector<BlockDeviceMountInfo>& rhs)
    {
        if (lhs.size() != rhs.size()) {
            return false;
        }

        for (std::size_t i = 0; i < lhs.size(); ++i) {
            if (lhs[i].mountPoint != rhs[i].mountPoint ||
                lhs[i].fsType != rhs[i].fsType ||
                lhs[i].root != rhs[i].root ||
                lhs[i].subvolPath != rhs[i].subvolPath ||
                lhs[i].btrfsRootId != rhs[i].btrfsRootId) {
                return false;
            }
        }

        return true;
    }
}

Server::Server(QLocalSocket* appSocket, QObject* parent)
    : QObject(parent)
{
    knownDevicesRefreshTimer_.setSingleShot(true);
    knownDevicesRefreshTimer_.setInterval(1000);
    connect(&knownDevicesRefreshTimer_, &QTimer::timeout,
            this, &Server::refreshKnownDevices);

    lastKnownDevices_ = BlockDeviceHelper::listKnownDevices();

    liveUpdateManager_ = new LiveUpdateManager(this);

    connect(liveUpdateManager_, &LiveUpdateManager::liveUpdateStatusChanged,
            this, [this](
                const QString& deviceId,
                LiveUpdateStatus status,
                const QString& reason
            ) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "Live update status changed deviceId="
                          << deviceId.toStdString()
                          << " status="
                          << liveUpdateStatusToString(status).toStdString()
                          << " reason="
                          << reason.toStdString()
                          << "\n";
#endif

                broadcastLiveUpdateStatusChanged(deviceId, status, reason);
            });

    connect(liveUpdateManager_, &LiveUpdateManager::deviceNeedsRescan,
            this, [](const QString& deviceId, const QString& reason) {
                std::cerr << "Live update stream became unreliable deviceId="
                          << deviceId.toStdString()
                          << " reason="
                          << reason.toStdString()
                          << "\n";
            });

    connect(liveUpdateManager_, &LiveUpdateManager::eventsReady,
            this, [this](
                const QString& deviceId,
                const QString& mountPoint,
                const std::vector<LiveUpdateEvent>& events
            ) {
#ifdef KERYTHING_ENABLE_LOGGING
                broadcastLiveUpdateBatch(deviceId, mountPoint, events);
#else
                Q_UNUSED(deviceId);
                Q_UNUSED(mountPoint);
                Q_UNUSED(events);
#endif
            });

    connect(liveUpdateManager_, &LiveUpdateManager::operationsReady,
            this, [this](
                const QString& deviceId,
                const QString& mountPoint,
                const std::vector<LiveUpdateOperation>& operations
            ) {
                broadcastLiveUpdateOperationBatch(deviceId, mountPoint, operations);
            });

    updateLiveUpdateWatchers();

    deviceChangeMonitor_ = new DeviceChangeMonitor(this);

    // Not debounced: a private top-level Btrfs mount must not outlive the
    // host's last mount of that filesystem, or the drive stays busy.
    connect(deviceChangeMonitor_, &DeviceChangeMonitor::devicesMayHaveChanged,
            this, [this]() {
                if (liveUpdateManager_ &&
                    liveUpdateManager_->releaseOrphanedInternalBtrfsMounts()) {
                    // The device list may look unchanged by the time the
                    // refresh runs (quick remount), so re-evaluate watchers.
                    liveUpdateWatchersDirty_ = true;
                }
            });
    connect(deviceChangeMonitor_, &DeviceChangeMonitor::devicesMayHaveChanged,
            this, &Server::scheduleKnownDevicesRefresh);

    addClientConnection(appSocket);
}

bool Server::blockDeviceListsEqual(
    const std::vector<BlockDevice>& lhs,
    const std::vector<BlockDevice>& rhs)
{
    if (lhs.size() != rhs.size()) {
        return false;
    }

    auto sorted = [](std::vector<BlockDevice> devices) {
        std::sort(devices.begin(), devices.end(), [](const BlockDevice& a, const BlockDevice& b) {
            return a.deviceId < b.deviceId;
        });

        return devices;
    };

    const std::vector<BlockDevice> aDevices = sorted(lhs);
    const std::vector<BlockDevice> bDevices = sorted(rhs);

    for (std::size_t i = 0; i < aDevices.size(); ++i) {
        const BlockDevice& a = aDevices[i];
        const BlockDevice& b = bDevices[i];

        if (a.deviceId != b.deviceId ||
            a.devNode != b.devNode ||
            a.fsType != b.fsType ||
            a.uuid != b.uuid ||
            a.partuuid != b.partuuid ||
            a.label != b.label ||
            a.diskModel != b.diskModel ||
            a.mounted != b.mounted ||
            a.mountPoints != b.mountPoints ||
            a.primaryMountPoint != b.primaryMountPoint ||
            !mountInfoListsEqual(a.mounts, b.mounts)) {
            return false;
        }
    }

    return true;
}

void Server::addClientConnection(QLocalSocket* socket)
{
    std::cout << "Client connected\n";

    auto* connection = new ClientConnection(socket, this);
    connect(connection, &ClientConnection::disconnected,
            this, &Server::onClientDisconnected);

    connect(connection, &ClientConnection::liveUpdateDevicesChanged,
            this, &Server::updateLiveUpdateWatchers);

    connection->sendReady();
    connection->sendKnownDevices(0, lastKnownDevices_);

    if (liveUpdateManager_) {
        for (const LiveUpdateStatusSnapshot& snapshot : liveUpdateManager_->currentStatusSnapshots()) {
            connection->sendLiveUpdateStatusChanged(
                snapshot.deviceId,
                snapshot.status,
                snapshot.reason
            );
        }
    }

    clients_.push_back(connection);
}

void Server::onClientDisconnected(ClientConnection* connection)
{
    clients_.erase(
        std::remove(clients_.begin(), clients_.end(), connection),
        clients_.end());

    std::cout << "Client disconnected\n";

    // The one authenticated app owns this helper's lifetime. No idle daemon.
    ::_exit(0);
}

void Server::scheduleKnownDevicesRefresh()
{
    knownDevicesRefreshTimer_.start();
}

void Server::refreshKnownDevices()
{
    const std::vector<BlockDevice> devices = BlockDeviceHelper::listKnownDevices();

    if (blockDeviceListsEqual(lastKnownDevices_, devices)) {
        if (liveUpdateWatchersDirty_) {
            liveUpdateWatchersDirty_ = false;
            updateLiveUpdateWatchers();
        }
        return;
    }

    lastKnownDevices_ = devices;

    liveUpdateWatchersDirty_ = false;
    updateLiveUpdateWatchers();

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "Known devices changed; broadcasting count="
              << devices.size()
              << "\n";
#endif

    broadcastKnownDevices(devices);
}

void Server::broadcastKnownDevices(const std::vector<BlockDevice>& devices)
{
    for (ClientConnection* client : clients_) {
        if (client) {
            client->sendKnownDevices(0, devices);
        }
    }
}

void Server::broadcastLiveUpdateBatch(
    const QString& deviceId,
    const QString& mountPoint,
    const std::vector<LiveUpdateEvent>& events)
{
    if (events.empty()) {
        return;
    }

    for (ClientConnection* client : clients_) {
        if (client) {
            client->sendLiveUpdateBatch(deviceId, mountPoint, events);
        }
    }
}

void Server::broadcastLiveUpdateStatusChanged(
    const QString& deviceId,
    LiveUpdateStatus status,
    const QString& reason)
{
    if (deviceId.isEmpty()) {
        return;
    }

    for (ClientConnection* client : clients_) {
        if (client) {
            client->sendLiveUpdateStatusChanged(deviceId, status, reason);
        }
    }
}

void Server::broadcastLiveUpdateOperationBatch(
    const QString& deviceId,
    const QString& mountPoint,
    const std::vector<LiveUpdateOperation>& operations)
{
    if (operations.empty()) {
        return;
    }

    for (ClientConnection* client : clients_) {
        if (client) {
            client->sendLiveUpdateOperationBatch(deviceId, mountPoint, operations);
        }
    }
}

QSet<QString> Server::requestedLiveUpdateDeviceIds() const
{
    QSet<QString> requested;

    for (const ClientConnection* client : clients_) {
        if (!client) {
            continue;
        }

        for (const QString& deviceId : client->liveUpdateDeviceIds()) {
            if (!deviceId.isEmpty()) {
                requested.insert(deviceId);
            }
        }
    }

    return requested;
}

std::vector<BlockDevice> Server::liveUpdateRequestedKnownDevices() const
{
    const QSet<QString> requested = requestedLiveUpdateDeviceIds();

    std::vector<BlockDevice> devices;
    devices.reserve(lastKnownDevices_.size());

    for (const BlockDevice& device : lastKnownDevices_) {
        if (requested.contains(device.deviceId)) {
            devices.push_back(device);
        }
    }

    return devices;
}

void Server::updateLiveUpdateWatchers()
{
    if (!liveUpdateManager_) {
        return;
    }

    liveUpdateManager_->setKnownDevices(liveUpdateRequestedKnownDevices());
}
