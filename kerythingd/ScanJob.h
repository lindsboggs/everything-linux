// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#ifndef KERYTHINGD_SCANJOB_H
#define KERYTHINGD_SCANJOB_H

#include <atomic>
#include "IndexPolicy.h"
#include <memory>
#include <QString>
#include <QThread>

class ClientConnection;

struct ScanJob {
    IndexPolicy policy;
    quint32 requestId = 0;
    QString deviceId;
    QString devNode;
    QString fsType;
    QString label;
    QStringList mountPoints;
    QString primaryMountPoint;
    std::atomic_bool cancelled{false};
    // Set by ClientConnection when a scan data frame could not be delivered.
    // The worker stops the scan and reports an error instead of completing.
    std::atomic_bool sendFailed{false};
};

#endif // KERYTHINGD_SCANJOB_H