// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#ifndef KERYTHINGD_SERVER_H
#define KERYTHINGD_SERVER_H

#include <QLocalServer>
#include <QObject>
#include <QSet>
#include <QSocketNotifier>
#include <QTimer>

#include "BlockDevice.h"
#include "ClientConnection.h"
#include "DeviceChangeMonitor.h"
#include "LiveUpdateManager.h"

class Server : public QObject {
    Q_OBJECT

public:
    explicit Server(QLocalSocket* appSocket, QObject* parent = nullptr);

private:
    static bool blockDeviceListsEqual(
        const std::vector<BlockDevice>& lhs,
        const std::vector<BlockDevice>& rhs
    );
    void addClientConnection(QLocalSocket* socket);

private Q_SLOTS:
    void onClientDisconnected(ClientConnection* connection);
    void scheduleKnownDevicesRefresh();
    void refreshKnownDevices();

private:
    void broadcastKnownDevices(const std::vector<BlockDevice>& devices);
    void broadcastLiveUpdateBatch(
        const QString& deviceId,
        const QString& mountPoint,
        const std::vector<LiveUpdateEvent>& events
    );
    void broadcastLiveUpdateStatusChanged(
        const QString& deviceId,
        LiveUpdateStatus status,
        const QString& reason
    );
    void broadcastLiveUpdateOperationBatch(
        const QString& deviceId,
        const QString& mountPoint,
        const std::vector<LiveUpdateOperation>& operations
    );
    void updateLiveUpdateWatchers();
    [[nodiscard]] QSet<QString> requestedLiveUpdateDeviceIds() const;
    [[nodiscard]] std::vector<BlockDevice> liveUpdateRequestedKnownDevices() const;

    std::vector<ClientConnection*> clients_;

    DeviceChangeMonitor* deviceChangeMonitor_ = nullptr;
    LiveUpdateManager* liveUpdateManager_ = nullptr;
    QTimer knownDevicesRefreshTimer_;
    std::vector<BlockDevice> lastKnownDevices_;
    bool liveUpdateWatchersDirty_ = false;
};

#endif //KERYTHINGD_SERVER_H
