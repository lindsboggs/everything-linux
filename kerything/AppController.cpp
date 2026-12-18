// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.

#include "AppController.h"
#include "SystemTheme.h"

#include <algorithm>
#include <chrono>
#include <unistd.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include <exception>
#include <QDebug>
#include <iostream>
#include <QApplication>
#include <QAction>
#include <QDialog>
#include <QDialogButtonBox>
#include <QIcon>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QTimer>
#include <QWidget>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>

#include "BlockDeviceDisplayUtils.h"
#include "DaemonClient.h"
#include "DeviceCapabilities.h"
#include "DevicePickerDialog.h"
#include "FileRecord.h"
#include "LiveUpdateEvent.h"
#include "MainWindow.h"
#include "PreferencesDialog.h"
#include "SingleInstanceServer.h"

namespace {
    qint64 steadyClockMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    struct LiveUpdateBatchSummary {
        qsizetype created = 0;
        qsizetype deleted = 0;
        qsizetype movedFrom = 0;
        qsizetype movedTo = 0;
        qsizetype metadataChanged = 0;
        qsizetype selfDeletedOrMoved = 0;
        qsizetype unknown = 0;
    };

    LiveUpdateBatchSummary summarizeLiveUpdateBatch(const std::vector<LiveUpdateEvent>& events)
    {
        LiveUpdateBatchSummary summary;

        for (const LiveUpdateEvent& event : events) {
            const NormalizedLiveUpdateEvent normalized = normalizeLiveUpdateEvent(event);

            switch (normalized.kind) {
                case NormalizedLiveUpdateKind::Created:
                    ++summary.created;
                    break;
                case NormalizedLiveUpdateKind::Deleted:
                    ++summary.deleted;
                    break;
                case NormalizedLiveUpdateKind::MovedFrom:
                    ++summary.movedFrom;
                    break;
                case NormalizedLiveUpdateKind::MovedTo:
                    ++summary.movedTo;
                    break;
                case NormalizedLiveUpdateKind::MetadataChanged:
                    ++summary.metadataChanged;
                    break;
                case NormalizedLiveUpdateKind::SelfDeletedOrMoved:
                    ++summary.selfDeletedOrMoved;
                    break;
                case NormalizedLiveUpdateKind::Unknown:
                default:
                    ++summary.unknown;
                    break;
            }
        }

        return summary;
    }
}

AppController::AppController(QApplication& app, QObject* parent)
    : QObject(parent),
      app_(app) {
    indexMutationPool_.setMaxThreadCount(1);
    // Create the IPC/single-instance manager and make this controller its parent
    // so Qt cleans it up automatically with the controller.
    instanceServer_ = new SingleInstanceServer(QStringLiteral("everything.single_instance.%1").arg(::getuid()), this);

    // Debounce/rate-limit live update refreshes to avoid excessive full
    // search/sort refreshes when a busy filesystem such as "/" is watched.
    //
    // This is intentionally a leading-edge throttle rather than a pure
    // trailing-edge debounce: on a continuously busy OS drive, a pure debounce
    // could postpone visible live updates forever.
    liveUpdateRefreshTimer_.setSingleShot(true);
    liveUpdateRefreshTimer_.setInterval(1000);
    connect(&liveUpdateRefreshTimer_, &QTimer::timeout,
            this, &AppController::requestRefreshAllWindows);

    // Metadata-only live updates do not affect filename search membership.
    // They only need existing visible rows to refresh their displayed metadata
    // unless a window is currently sorted by size/date.
    liveMetadataRefreshTimer_.setSingleShot(true);
    liveMetadataRefreshTimer_.setInterval(1000);
    connect(&liveMetadataRefreshTimer_, &QTimer::timeout,
                this, &AppController::requestLiveMetadataRefreshAllWindows);

    // When another launch asks the primary instance to open a window, route that
    // request into application logic here.
    connect(instanceServer_, &SingleInstanceServer::requestOpenWindow,
            this, &AppController::onPrimaryRequestedOpenWindow);
    connect(instanceServer_, &SingleInstanceServer::requestOpenWindowWithSearch,
            this, &AppController::onPrimaryRequestedOpenWindowWithSearch);

    // Generic command hook for future extension of additional application features.
    connect(instanceServer_, &SingleInstanceServer::requestCommand,
            this, &AppController::onPrimaryRequestedCommand);
}

AppController::~AppController()
{
    for (const auto& window : windows_) if (window) window->stopSearches();
    indexMutationPool_.waitForDone();
    for (auto& future : indexBuildFutures_) future.waitForFinished();
    for (auto* watcher : indexSaveDeviceIdsByWatcher_.keys()) watcher->waitForFinished();
    for (auto* watcher : indexLoadDeviceIdsByWatcher_.keys()) watcher->waitForFinished();
}

/**
 * Starts the main application controller.
 *
 * This function initializes and manages the main components of the application, handling interactions
 * with the primary instance, creating services, and establishing connections for UI and backend updates.
 *
 * @return True if the application starts successfully, otherwise false if it's intended to exit due to
 *         being a secondary instance or other issues.
 *
 * Behavior:
 * - If the current process is not the primary instance, it tries to notify the primary instance. If
 *   successful, the function exits with false. If the notification fails, the process attempts to
 *   become the primary instance.
 * - Initializes the `IndexController` for managing device indexing and file-related operations.
 * - Establishes connections with `IndexController` to handle device removal and refresh the UI.
 * - Initializes the `DaemonClient` for handling backend operations and connects signals for:
 *     - Backend availability/unavailability updates.
 *     - Backend readiness and known device requests.
 *     - File scan initiation, progress, and completion events.
 * - Handles scan lifecycle events:
 *     - Tracks scan progress and updates the UI with status messages.
 *     - Logs file record and string pool data chunks received from the backend.
 *     - On scan completion, performs post-scan operations such as building indexes, updating preferences,
 *       and marking devices as indexed.
 *
 * Notes:
 * - UI refresh methods (`requestRefreshAllWindows`, `requestWindowStatusMessage`) are invoked to update
 *   visual components.
 * - Multiple connections and lambda functions are used to organize responses to backend signals for
 *   processing and indexing devices, as well as resolving scanning operations.
 * - Temporary demo code and sample request payloads are commented out but illustrate intended use cases
 *   for scanning devices.
 */
bool AppController::start(const QString& initialSearchQuery) {
    SystemTheme::install(app_);
    // If this process is not primary, try to notify the primary instance and exit.
    if (!instanceServer_->isPrimary()) {
        const QString command = initialSearchQuery.isEmpty()
            ? QStringLiteral("OPEN_WINDOW")
            : SingleInstanceServer::searchCommand(initialSearchQuery);
        if (instanceServer_->notifyPrimary(command)) {
            return false;
        }

        // If the primary instance cannot be reached, fall back to becoming primary.
    }

    // Closing the last search window goes through save-before-quit
    // (closeSearchWindow -> quitApplication); there is no tray.
    app_.setQuitOnLastWindowClosed(false);

    // Create index controller
    indexController_ = new IndexController(this);
    indexController_->setIndexPolicy(preferences_.indexPolicy());
    indexPersistenceManager_ = new IndexPersistenceManager(this);

    const QPointer<IndexPersistenceManager> persistenceManager = indexPersistenceManager_;

    indexController_->setSavedIndexInfoProvider([persistenceManager](const QString& deviceId) {
        if (!persistenceManager) {
            return IndexController::SavedIndexInfo{};
        }

        const IndexPersistenceManager::SavedIndexInfo savedInfo =
            persistenceManager->savedIndexInfo(deviceId);

        return IndexController::SavedIndexInfo{
            .available = savedInfo.available,
            .sizeBytes = savedInfo.sizeBytes,
            .modifiedAt = savedInfo.modifiedAt,
        };
    });

    loadSavedIndexes();

    connect(indexController_, &IndexController::deviceRemoved,
        this, [this](quint64 indexId) {
            Q_UNUSED(indexId);
            trimSortScratchAllWindows();
            updateOpenPreferencesDialog();
            Q_EMIT indexesChanged();
            requestRefreshAllWindows();
        });

    // Stale/updated marks queued behind a scan finalization landed after the
    // caller's own refresh: show them now (queued to this thread).
    connect(indexController_, &IndexController::deferredMetadataApplied,
        this, [this]() {
            updateOpenPreferencesDialog();
            Q_EMIT indexesChanged();
        });

    // Start the daemon client
    daemonClient_ = new DaemonClient(this, this);

    connect(daemonClient_, &DaemonClient::daemonAvailable,
            this, [this]() {
                // Update UI: daemon is connected, waiting for "ready" signal
                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::daemonReady,
            this, [this]() {
                syncLiveUpdateDevices();

                // Update UI: daemon is ready
                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::daemonUnavailable,
            this, [this]() {
                for (const QString& deviceId : liveUpdateIndexedDeviceIds_) {
                    markIndexLiveUpdatesNotContinuous(
                        deviceId,
                        IndexStaleReason::DaemonDisconnected
                    );
                }

                // Any in-flight daemon requests are no longer valid after disconnect.
                for (const quint32 requestId : scanRequestDeviceIds_.keys()) {
                    indexController_->removeDeviceByRequestId(requestId);
                }

                scanRequestDeviceIds_.clear();
                activeScanDeviceIds_.clear();
                manualRefreshKnownDeviceRequestIds_.clear();

                trimSortScratchAllWindows();

                // Update UI: backend not available
                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::connectedChanged,
            this, [this](bool connected) {
                // Use this for a status bar / indicator
                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::scanStarted,
            this, [this](
                quint32 requestId,
                const QString& deviceId,
                const QString& devNode,
                const QString& fsType,
                const QString& label,
                const QStringList& mountPoints,
                const QString& primaryMountPoint
            ) {
                const bool deviceIdMatches = validateScanDeviceId(requestId, deviceId, "scanStarted");

#ifdef KERYTHING_ENABLE_LOGGING
                if (!deviceIdMatches) {
                    std::cerr << "GUI: continuing scanStarted handling despite deviceId mismatch requestId="
                              << requestId
                              << "\n";
                }

                std::cout << "GUI: scan started requestId=" << requestId
                          << " deviceId=" << deviceId.toStdString()
                          << " devNode=" << devNode.toStdString()
                          << " fsType=" << fsType.toStdString()
                          << " label=" << label.toStdString()
                          << " primaryMountPoint=" << primaryMountPoint.toStdString()
                          << "\n";
#endif

                std::vector<BlockDeviceMountInfo> mounts;
                if (const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId)) {
                    mounts = blockDevice->mounts;
                }

                indexController_->addDevice(
                    deviceId,
                    devNode,
                    fsType,
                    label,
                    mountPoints,
                    primaryMountPoint,
                    mounts,
                    requestId
                );

                updateOpenPreferencesDialog();
                Q_EMIT indexesChanged();

                const auto preference = preferences_.indexedDevicePreference(deviceId);
                queueDeviceRuntimeState(
                    deviceId,
                    !mountPoints.isEmpty(),
                    !preference || preference->showOfflineResults,
                    mountPoints,
                    primaryMountPoint,
                    mounts
                );

                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::scanProgress,
            this, [this](quint32 requestId, const Protocol::ScanProgress& progress) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: scan progress requestId=" << requestId
                          << " phase=" << progress.phase.toStdString()
                          << " processed=" << progress.processed
                          << " total=" << progress.total
                          << " unit=" << progress.unit.toStdString()
                          << "\n";
#endif

                const QString deviceId = scanRequestDeviceIds_.value(requestId);
                QString deviceText = QStringLiteral("device");

                if (const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId)) {
                    const QString primaryMountPoint = blockDevice->primaryMountPoint.trimmed();
                    const QString label = blockDevice->label.trimmed();
                    const QString devNode = blockDevice->devNode.trimmed();

                    if (blockDevice->mounted && !primaryMountPoint.isEmpty()) {
                        deviceText = primaryMountPoint;
                    }
                    else if (!label.isEmpty()) {
                        deviceText = label;
                    }
                    else if (!devNode.isEmpty()) {
                        deviceText = devNode;
                    }
                    else if (!deviceId.isEmpty()) {
                        deviceText = deviceId;
                    }
                }
                else if (!deviceId.isEmpty()) {
                    deviceText = deviceId;
                }

                const QLocale locale;

                const QString phaseText = progress.phase.trimmed().isEmpty()
                    ? QStringLiteral("Indexing")
                    : progress.phase.trimmed();

                const QString unitText = progress.unit.trimmed().isEmpty()
                    ? QStringLiteral("items")
                    : progress.unit.trimmed();

                QString message;
                int timeoutMs = 0;

                if (progress.total > 0) {
                    const quint64 clampedProcessed = std::min(progress.processed, progress.total);

                    // Calculate percentage progress with rounding.
                    const quint64 pct64 = (clampedProcessed * 100 + progress.total / 2) / progress.total;
                    const quint8 pct = static_cast<quint8>(std::min<quint64>(pct64, 100));

                    message = QStringLiteral("%1 %2: %3 of %4 %5 (%6%)")
                        .arg(phaseText)
                        .arg(deviceText)
                        .arg(locale.toString(static_cast<qulonglong>(clampedProcessed)))
                        .arg(locale.toString(static_cast<qulonglong>(progress.total)))
                        .arg(unitText)
                        .arg(pct);

                    timeoutMs = clampedProcessed < progress.total ? 0 : 3000;
                }
                else {
                    message = QStringLiteral("%1 %2: %3 %4")
                        .arg(phaseText)
                        .arg(deviceText)
                        .arg(locale.toString(static_cast<qulonglong>(progress.processed)))
                        .arg(unitText);

                    timeoutMs = progress.processed > 0 ? 3000 : 0;
                }

                requestWindowStatusMessage(message, timeoutMs);
            });

    connect(daemonClient_, &DaemonClient::scanFileRecordChunkReceived,
            this, [this](quint32 requestId, const std::vector<FileRecord>& chunk) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: received scan file record chunk requestId=" << requestId
                          << " size=" << chunk.size() << "\n";
#endif

                indexController_->appendDeviceFileRecordsByRequestId(requestId, chunk);

                // requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::scanFileRecordNamespaceChunkReceived,
            this, [this](quint32 requestId, const std::vector<FileRecordNamespace>& chunk) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: received scan file record namespace chunk requestId=" << requestId
                          << " size=" << chunk.size() << "\n";
#endif

                indexController_->appendDeviceFileRecordNamespacesByRequestId(requestId, chunk);
            });

    connect(daemonClient_, &DaemonClient::scanStringPoolChunkReceived,
            this, [this](quint32 requestId, const QByteArray& chunk) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: received scan string pool chunk requestId=" << requestId
                          << " size=" << chunk.size() << "\n";
#endif

                indexController_->appendDeviceStringPoolByRequestId(
                    requestId,
                    QByteArrayView(chunk)
                );

                // requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::scanCompleted,
            this, [this](quint32 requestId, const QString& deviceId, const QString& devNode, const QString& fsType) {
                const bool deviceIdMatches = validateScanDeviceId(requestId, deviceId, "scanCompleted");

#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: scan completed successfully requestId=" << requestId
                          << " deviceId=" << deviceId.toStdString()
                          << " devNode=" << devNode.toStdString()
                          << " fsType=" << fsType.toStdString()
                          << "\n";
#endif

                // Validate scan sidecars
                QString sidecarError;
                if (!indexController_->validateScanSidecarsByRequestId(requestId, &sidecarError)) {
                    std::cerr << "GUI: scan sidecar validation failed requestId="
                              << requestId
                              << " deviceId=" << deviceId.toStdString()
                              << " error=" << sidecarError.toStdString()
                              << "\n";

                    takeTrackedScanDeviceId(requestId, deviceId);
                    indexController_->removeDeviceByRequestId(requestId);
                    requestRefreshAllWindows();
                    return;
                }

                auto* watcher = new QFutureWatcher<bool>(this);
                connect(watcher, &QFutureWatcher<bool>::finished, this,
                    [this, watcher, requestId, deviceId, deviceIdMatches] {
                        const bool published = watcher->result();
                        watcher->deleteLater();
                        takeTrackedScanDeviceId(requestId, deviceId);
                        indexController_->removeRequestId(requestId);
                        if (!published) {
                            requestWindowStatusMessage(QStringLiteral("Index refresh failed; previous index retained."), 5000);
                            return;
                        }
                        if (deviceIdMatches) {
                            preferences_.markDeviceIndexed(deviceId);
                            addLiveUpdateIndexedDevice(deviceId);
                            if (!liveUpdatesEnabledForDevice(deviceId)) {
                                markIndexLiveUpdatesNotContinuous(deviceId, IndexStaleReason::LiveUpdatesDisabled);
                            }
                        }
                        if (const auto blockDevice = knownDeviceById(deviceId)) {
                            updateIndexedDeviceRuntimeState(*blockDevice);
                        }
                        if (deviceIdMatches) {
                            markIndexDirtyForDevice(deviceId);
                            // Persist changed indexes on quit.
                        }
                        updateOpenPreferencesDialog();
                        Q_EMIT indexesChanged();
                        requestRefreshAllWindows();
                    });
                std::erase_if(indexBuildFutures_, [](const auto& future) { return future.isFinished(); });
                auto future = QtConcurrent::run(&indexMutationPool_, [this, requestId] {
                    try {
                        return indexController_->finalizeScan(requestId);
                    } catch (const std::exception& error) {
                        qWarning() << "Index refresh failed:" << error.what();
                        return false;
                    }
                });
                indexBuildFutures_.push_back(future);
                watcher->setFuture(future);
            });

    connect(daemonClient_, &DaemonClient::scanCancelled,
            this, [this](quint32 requestId, const QString& deviceId) {
                const bool deviceIdMatches = validateScanDeviceId(requestId, deviceId, "scanCancelled");

                if (!deviceIdMatches) {
                    std::cerr << "GUI: continuing scanCancelled cleanup despite deviceId mismatch requestId="
                              << requestId
                              << "\n";
                }

                takeTrackedScanDeviceId(requestId, deviceId);

                // Clean up the requestId and any device associated with it,
                // as the scan was cancelled.
                indexController_->removeDeviceByRequestId(requestId);

                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::scanFailed,
            this, [this](quint32 requestId, const QString& errorText) {
                const QString deviceId = takeTrackedScanDeviceId(requestId);

                std::cerr << "GUI: scan failed requestId=" << requestId
                          << " deviceId=" << deviceId.toStdString()
                          << " " << errorText.toStdString()
                          << "\n";

                // Clean up the requestId and any device associated with it,
                // as the scan failed.
                indexController_->removeDeviceByRequestId(requestId);

                requestRefreshAllWindows();
            });

    connect(daemonClient_, &DaemonClient::knownDevices,
            this, [this](quint32 requestId, const std::vector<BlockDevice>& blockDevices) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: received known devices requestId=" << requestId
                              << " size=" << blockDevices.size() << "\n";
#endif

                handleKnownDevicesUpdated(requestId, blockDevices);
            });

    connect(daemonClient_, &DaemonClient::liveUpdateBatchReceived,
            this, [this](
                const QString& deviceId,
                const QString& mountPoint,
                const std::vector<LiveUpdateEvent>& events
            ) {
#ifdef KERYTHING_ENABLE_LOGGING
                const LiveUpdateBatchSummary summary = summarizeLiveUpdateBatch(events);

                std::cout << "GUI: live update batch received"
                          << " deviceId=" << deviceId.toStdString()
                          << " mountPoint=" << mountPoint.toStdString()
                          << " count=" << events.size()
                          << " created=" << summary.created
                          << " deleted=" << summary.deleted
                          << " movedFrom=" << summary.movedFrom
                          << " movedTo=" << summary.movedTo
                          << " metadataChanged=" << summary.metadataChanged
                          << " selfDeletedOrMoved=" << summary.selfDeletedOrMoved
                          << " unknown=" << summary.unknown
                          << "\n";

                qsizetype logged = 0;
                for (const LiveUpdateEvent& event : events) {
                    if (logged >= 5) {
                        break;
                    }

                    const NormalizedLiveUpdateEvent normalized = normalizeLiveUpdateEvent(event);

                    std::cout << "  normalized kind="
                              << normalizedLiveUpdateKindToString(normalized.kind).toStdString()
                              << " name=" << normalized.name.toStdString()
                              << " fsid="
                              << QString::fromLatin1(normalized.fsid.toHex()).toStdString()
                              << " parentHandle="
                              << QString::fromLatin1(normalized.parentHandle.toHex()).toStdString()
                              << " objectHandle="
                              << QString::fromLatin1(normalized.objectHandle.toHex()).toStdString()
                              << "\n";

                    ++logged;
                }
#endif
                Q_UNUSED(deviceId);
                Q_UNUSED(mountPoint);
                Q_UNUSED(events);
            });

    connect(daemonClient_, &DaemonClient::liveUpdateStatusChanged,
            this, [this](
                const QString& deviceId,
                LiveUpdateStatus status,
                const QString& reason
            ) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: live update status changed"
                          << " deviceId=" << deviceId.toStdString()
                          << " status=" << liveUpdateStatusToString(status).toStdString()
                          << " reason=" << reason.toStdString()
                          << "\n";
#endif

                QString deviceText = deviceId;
                if (const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId)) {
                    if (blockDevice->mounted && !blockDevice->primaryMountPoint.isEmpty()) {
                        deviceText = blockDevice->primaryMountPoint;
                    }
                    else if (!blockDevice->label.isEmpty()) {
                        deviceText = blockDevice->label;
                    }
                    else if (!blockDevice->devNode.isEmpty()) {
                        deviceText = blockDevice->devNode;
                    }
                }

                if (status == LiveUpdateStatus::StaleNeedsRescan && reason == QStringLiteral("fanotify queue overflow")) {
                    if (activeScanDeviceIds_.contains(deviceId) || queuedScanDeviceIds_.contains(deviceId))
                        overflowRescanDeviceIds_.insert(deviceId);
                    else
                        requestOverflowRescan(deviceId);
                }
                switch (status) {
                    case LiveUpdateStatus::Watching:
                        requestWindowStatusMessage(
                            QStringLiteral("Live updates active for %1").arg(deviceText),
                            3000
                        );
                        break;

                    case LiveUpdateStatus::NotWatching:
                        requestWindowStatusMessage(
                            QStringLiteral("Live updates stopped for %1").arg(deviceText),
                            5000
                        );
                        break;

                    case LiveUpdateStatus::StaleNeedsRescan:
                        if (indexController_) {
                            markLiveUpdateFailure(deviceId);
                        }

                        requestWindowStatusMessage(
                            QStringLiteral("Index may be stale for %1: %2")
                                .arg(deviceText, reason),
                            10000
                        );
                        break;
                }
            });

    connect(daemonClient_, &DaemonClient::liveUpdateOperationBatchReceived,
            this, [this](
                const QString& deviceId,
                const QString& mountPoint,
                const std::vector<LiveUpdateOperation>& operations
            ) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: live update operation batch received"
                          << " deviceId=" << deviceId.toStdString()
                          << " mountPoint=" << mountPoint.toStdString()
                          << " count=" << operations.size()
                          << "\n";

                for (const LiveUpdateOperation& operation : operations) {
                    std::cout << "  operation kind="
                              << liveUpdateOperationKindToString(operation.kind).toStdString();

                    if (operation.fsNamespace != 0) {
                        std::cout << " fsNamespace=" << operation.fsNamespace;
                    }

                    if (operation.parentFsNamespace != 0) {
                        std::cout << " parentFsNamespace=" << operation.parentFsNamespace;
                    }

                    if (operation.inode != 0) {
                        std::cout << " inode=" << operation.inode;
                    }

                    if (operation.parentInode != 0) {
                        std::cout << " parentInode=" << operation.parentInode;
                    }

                    if (!operation.name.isEmpty()) {
                        std::cout << " name=" << operation.name.toStdString();
                    }

                    if (operation.kind == LiveUpdateOperationKind::MetadataChanged ||
                        operation.kind == LiveUpdateOperationKind::Upsert) {
                        std::cout << " size=" << operation.size
                                  << " mtime=" << operation.modificationTime
                                  << " isDirectory=" << (operation.isDirectory ? "true" : "false")
                                  << " isSymlink=" << (operation.isSymlink ? "true" : "false");
                    }

                    if (!operation.reason.isEmpty()) {
                        std::cout << " reason=" << operation.reason.toStdString();
                    }

                    std::cout << "\n";
                }
#else
                Q_UNUSED(mountPoint);
#endif

                if (!indexController_) {
                    return;
                }

                queueLiveOperations(deviceId, operations);
                applyPendingLiveOperations();
            });

    // Primary instance opens its first window on startup.
    if (initialSearchQuery.isEmpty()) {
        openNewWindow();
    } else {
        openWindowWithSearch(initialSearchQuery);
    }

    return true;
}

bool AppController::liveOperationsWaitForScan(const QString& deviceId) const
{
    return activeScanDeviceIds_.contains(deviceId) || queuedScanDeviceIds_.contains(deviceId);
}

void AppController::queueLiveOperations(const QString& deviceId, const std::vector<LiveUpdateOperation>& operations)
{
    if (deviceId.isEmpty() || operations.empty()) return;
    auto& pending = pendingLiveOperations_[deviceId];
    if (!pendingLiveOperationOrder_.contains(deviceId)) pendingLiveOperationOrder_.push_back(deviceId);
    pending.insert(pending.end(), operations.begin(), operations.end());
    // Only a device waiting on its own scan accumulates without bound. That
    // scan reads the drive's current state, so past the cap the backlog is
    // dropped. A scan already running may have passed changed folders, so it
    // is followed by one more scan, and the index is flagged stale meanwhile.
    if (pending.size() <= MaxPendingLiveOperationsPerDevice || !liveOperationsWaitForScan(deviceId)) return;
    std::vector<LiveUpdateOperation>().swap(pending);
    pendingLiveOperations_.remove(deviceId);
    pendingLiveOperationOrder_.removeAll(deviceId);
    if (activeScanDeviceIds_.contains(deviceId)) {
        overflowRescanDeviceIds_.insert(deviceId);
        markLiveUpdateFailure(deviceId);
    }
}

void AppController::applyPendingLiveOperations()
{
    // Gate per device: a scan of one drive holds back only that drive's
    // events. Devices drain in arrival order (FIFO), so a busy drive whose
    // batches keep arriving cannot starve the others.
    if (quittingExplicitly_ || applyingLiveOperations_ || pendingLiveOperationOrder_.isEmpty()) return;
    QString deviceId;
    for (qsizetype i = 0; i < pendingLiveOperationOrder_.size();) {
        const QString candidate = pendingLiveOperationOrder_.at(i);
        const auto found = pendingLiveOperations_.find(candidate);
        if (found == pendingLiveOperations_.end() || found->empty()) {
            if (found != pendingLiveOperations_.end()) pendingLiveOperations_.erase(found);
            pendingLiveOperationOrder_.removeAt(i);
            continue;
        }
        if (liveOperationsWaitForScan(candidate)) {
            ++i;
            continue;
        }
        deviceId = candidate;
        pendingLiveOperationOrder_.removeAt(i);
        break;
    }
    if (deviceId.isEmpty()) return;
    auto operations = std::move(pendingLiveOperations_[deviceId]);
    pendingLiveOperations_.remove(deviceId);
    applyingLiveOperations_=true;
                auto* watcher = new QFutureWatcher<IndexController::LiveUpdateApplyResult>(this);
                connect(watcher, &QFutureWatcher<IndexController::LiveUpdateApplyResult>::finished, this,
                    [this, watcher, deviceId] {
                        const auto result = watcher->result();
                        watcher->deleteLater();
                        applyingLiveOperations_=false;
                        QTimer::singleShot(0,this,&AppController::applyPendingLiveOperations);

                const bool indexChanged =
                    result.upserted > 0 ||
                    result.deleted > 0 ||
                    result.metadataChanged > 0;

                // Dropped missing-parent entries mean silent drift from the
                // drive, so they flag the index stale too (never a rescan).
                const bool indexHealthChanged =
                    result.needsRescan > 0 ||
                    result.unsupported > 0 ||
                    result.droppedMissingParent > 0;

                if (indexChanged || indexHealthChanged) {
                    if (indexController_->markUpdatedByDeviceId(deviceId)) {
                        updateOpenPreferencesDialog();
                        Q_EMIT indexesChanged();
                    }
                }

                if (indexChanged) {
                    markIndexDirtyForDevice(deviceId);
                }

                if (result.upserted > 0 || result.deleted > 0) {
                    scheduleLiveUpdateRefresh();
                }
                else if (result.metadataChanged > 0) {
                    scheduleLiveMetadataRefresh();
                }

                if (indexHealthChanged) {
                    markLiveUpdateFailure(deviceId);

                    QString deviceText = deviceId;
                    if (const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId)) {
                        if (blockDevice->mounted && !blockDevice->primaryMountPoint.isEmpty()) {
                            deviceText = blockDevice->primaryMountPoint;
                        }
                        else if (!blockDevice->label.isEmpty()) {
                            deviceText = blockDevice->label;
                        }
                        else if (!blockDevice->devNode.isEmpty()) {
                            deviceText = blockDevice->devNode;
                        }
                    }

                    requestWindowStatusMessage(
                        QStringLiteral("Index may be stale for %1: live update could not be applied safely")
                            .arg(deviceText),
                        10000
                    );
                }

#ifdef KERYTHING_ENABLE_LOGGING
                if (result.metadataChanged > 0 ||
                    result.upserted > 0 ||
                    result.deleted > 0 ||
                    result.needsRescan > 0 ||
                    result.unsupported > 0 ||
                    result.missingDevice > 0 ||
                    result.missingInode > 0 ||
                    result.missingParent > 0 ||
                    result.missingEntry > 0 ||
                    result.ignoredUnindexedNamespace > 0) {
                    std::cout << "GUI: applied live update operation batch"
                              << " deviceId=" << deviceId.toStdString()
                              << " metadataChanged=" << result.metadataChanged
                              << " upserted=" << result.upserted
                              << " deleted=" << result.deleted
                              << " needsRescan=" << result.needsRescan
                              << " unsupported=" << result.unsupported
                              << " missingDevice=" << result.missingDevice
                              << " missingInode=" << result.missingInode
                              << " missingParent=" << result.missingParent
                              << " missingEntry=" << result.missingEntry
                              << " ignoredUnindexedNamespace=" << result.ignoredUnindexedNamespace
                              << "\n";
                }
#endif
                    });
                watcher->setFuture(QtConcurrent::run(&indexMutationPool_, [this, deviceId, operations] {
                    try {
                        auto result=indexController_->applyLiveUpdateOperations(deviceId, operations);
#if defined(__GLIBC__)
                        ::malloc_trim(0);
#endif
                        return result;
                    } catch (const std::exception& error) {
                        qWarning() << "Live index update failed:" << error.what();
                        IndexController::LiveUpdateApplyResult failed;
                        failed.needsRescan = 1;
                        return failed;
                    }
                }));
}

void AppController::queueDeviceRuntimeState(
    const QString& deviceId,
    bool mounted,
    bool showOfflineResults,
    const QStringList& mountPoints,
    const QString& primaryMountPoint,
    const std::vector<BlockDeviceMountInfo>& mounts,
    const QString& devNode,
    const QString& fsType,
    const QString& label)
{
    if (!indexController_ || deviceId.isEmpty()) return;
    // A runtime change can re-evaluate visibility and re-merge the result
    // orders under publicationMutex_. Run it on the (single-threaded, FIFO)
    // mutation pool, after any cache load or scan publication queued before
    // it, and tell windows once the burst of updates has been applied.
    ++pendingRuntimeStateUpdates_;
    auto* watcher = new QFutureWatcher<bool>(this);
    connect(watcher, &QFutureWatcher<bool>::finished, this, [this, watcher] {
        runtimeStateChanged_ = watcher->result() || runtimeStateChanged_;
        watcher->deleteLater();
        if (--pendingRuntimeStateUpdates_ > 0 || !std::exchange(runtimeStateChanged_, false)) return;
        updateOpenPreferencesDialog();
        Q_EMIT indexesChanged();
        requestRefreshAllWindows();
    });
    watcher->setFuture(QtConcurrent::run(&indexMutationPool_,
        [controller = indexController_, deviceId, mounted, showOfflineResults, mountPoints, primaryMountPoint,
         mounts, devNode, fsType, label] {
            try {
                const auto before = controller->worldSnapshot();
                controller->updateDeviceRuntimeStateByDeviceId(deviceId, mounted, showOfflineResults, mountPoints,
                    primaryMountPoint, mounts, devNode, fsType, label);
                return controller->worldSnapshot() != before;
            } catch (const std::exception& error) {
                qWarning() << "Device runtime state update failed:" << error.what();
                return false;
            }
        }));
}

void AppController::maybeQuitAfterLastWindowClosed()
{
    if (quittingExplicitly_) {
        return;
    }

    cleanupWindows();

    if (!windows_.isEmpty()) {
        return;
    }

    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (!widget ||
            !widget->isVisible() ||
            !widget->isWindow()) {
            continue;
        }

        return;
    }

    quitApplication();
}

bool AppController::closeSearchWindow(MainWindow* closingWindow)
{
    cleanupWindows();
    for (const auto& window : windows_)
        if (window && window != closingWindow && window->isVisible()) return false;
    if (quittingExplicitly_) return false;
    quitApplication(closingWindow);
    return true;
}

void AppController::quitApplication(MainWindow* lastWindow)
{
    if (quittingExplicitly_) {
        return;
    }

    quittingExplicitly_ = true;
    quitAfterPendingIndexSaves_ = true;


    cleanupWindows();

    // Save before hiding: Quit Everything does not send closeEvent to windows.
    // If several windows are open, the active window (or the last window
    // being closed) supplies the next startup. All windows share one batch,
    // so quitting rewrites the settings file at most once.
    auto* active = lastWindow ? lastWindow : qobject_cast<MainWindow*>(app_.activeWindow());
    {
        const Preferences::Batch batch(preferences_);
        for (auto& window : windows_) {
            if (window && window != active) window->saveWindowPreferences(preferences_);
        }
        if (active) active->saveWindowPreferences(preferences_);
    }
    for (auto& window : windows_) {
        if (window) window->hide();
    }

    saveDirtyIndexesNow();

    if (savingIndexDeviceIds_.isEmpty()) {
        finishQuitApplication();
        return;
    }

    showSavingBeforeQuitDialog();
}

void AppController::finishQuitApplication()
{
    quitAfterPendingIndexSaves_ = false;

    if (savingBeforeQuitDialog_) {
        savingBeforeQuitDialog_->close();
        savingBeforeQuitDialog_ = nullptr;
    }

    app_.setQuitOnLastWindowClosed(true);
    app_.quit();
}

void AppController::showSavingBeforeQuitDialog()
{
    if (savingBeforeQuitDialog_) {
        updateSavingBeforeQuitDialog();
        savingBeforeQuitDialog_->show();
        savingBeforeQuitDialog_->raise();
        savingBeforeQuitDialog_->activateWindow();
        return;
    }

    auto* dialog = new QDialog(nullptr);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("Saving Indexes"));
    dialog->setModal(true);
    dialog->resize(420, 140);

    auto* layout = new QVBoxLayout(dialog);

    savingBeforeQuitLabel_ = new QLabel(dialog);
    savingBeforeQuitLabel_->setWordWrap(true);
    layout->addWidget(savingBeforeQuitLabel_);

    auto* progress = new QProgressBar(dialog);
    progress->setRange(0, 0);
    layout->addWidget(progress);

    auto* buttons = new QDialogButtonBox(dialog);
    savingBeforeQuitNowButton_ = buttons->addButton(
        QStringLiteral("Quit Now"),
        QDialogButtonBox::DestructiveRole
    );
    savingBeforeQuitNowButton_->setVisible(false);
    layout->addWidget(buttons);

    connect(savingBeforeQuitNowButton_, &QPushButton::clicked,
            this, &AppController::quitNowWithoutWaitingForIndexSaves);

    connect(dialog, &QObject::destroyed, this, [this]() {
        savingBeforeQuitDialog_ = nullptr;
        savingBeforeQuitLabel_ = nullptr;
        savingBeforeQuitNowButton_ = nullptr;
    });

    savingBeforeQuitDialog_ = dialog;
    updateSavingBeforeQuitDialog();

    QTimer::singleShot(15'000, this, [this]() {
        if (!savingBeforeQuitDialog_ || !savingBeforeQuitNowButton_) {
            return;
        }

        savingBeforeQuitNowButton_->setVisible(true);
        updateSavingBeforeQuitDialog();
    });

    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}

void AppController::updateSavingBeforeQuitDialog()
{
    if (!savingBeforeQuitLabel_) {
        return;
    }

    QString text = QStringLiteral(
        "<b>Saving indexes before quitting…</b><br>"
        "Everything is saving updated indexes so searches are available next time it starts."
    );

    if (savingBeforeQuitNowButton_ && savingBeforeQuitNowButton_->isVisible()) {
        text += QStringLiteral(
            "<br><br>"
            "<b>This is taking longer than expected.</b><br>"
            "You can quit now; Everything will use the previous saved indexes next time."
        );
    }

    savingBeforeQuitLabel_->setText(text);
}

void AppController::quitNowWithoutWaitingForIndexSaves()
{
    finishQuitApplication();
}

MainWindow* AppController::openNewWindow(MainWindow* sourceWindow) {
    // Clean up any stale pointers before adding a new one.
    cleanupWindows();

    std::optional<MainWindow::NewWindowState> stateToCarry;

    if (sourceWindow) {
        MainWindow::NewWindowState state = sourceWindow->newWindowState();

        if (!preferences_.carryFilterToNewWindows()) {
            state.activeSearchFilterId.clear();
            state.activeSearchFilterName.clear();
            state.activeSearchFilter.clear();
        }

        if (!preferences_.carrySearchOptionsToNewWindows()) {
            state.matchCaseEnabled = false;
            state.matchWholeWordEnabled = false;
            state.regexEnabled = preferences_.searchOption("regex");
            state.matchCaseEnabled = preferences_.searchOption("matchCase");
            state.matchWholeWordEnabled = preferences_.searchOption("wholeWord");
            state.matchPathEnabled = preferences_.searchOption("matchPath");
            state.ignoreAccentsEnabled = preferences_.searchOption("ignoreAccents");
        }

        if (!preferences_.carrySearchTextToNewWindows()) {
            state.searchText.clear();
        }

        if (!preferences_.carryResultSortingToNewWindows()) {
            state.sortColumn = preferences_.defaultSortColumn();
            state.sortOrder = preferences_.defaultSortOrder();
        }

        if (!preferences_.carryWindowSizeAndColumnWidthsToNewWindows()) {
            state.windowSize = QSize();
            state.columnWidths.clear();
            state.columnState.clear();
        }

        stateToCarry = std::move(state);
    }

    // Create a top-level window. The controller is passed in so the window can
    // request app-level actions, but the Qt parent remains null by design.
    auto* window = new MainWindow(this, std::move(stateToCarry));
    windows_.append(window);

    // When the window is destroyed, remove its pointer from the controller list.
    connect(window, &QObject::destroyed, this, [this, window]() {
        windows_.removeAll(window);

        QTimer::singleShot(0, this, [this]() {
            maybeQuitAfterLastWindowClosed();
        });
    });

    // Show the new window and bring it to the front.
    window->show();
    window->raise();
    window->activateWindow();

    return window;
}

MainWindow* AppController::openWindowWithSearch(const QString& query)
{
    auto* window = openNewWindow();

    // Same path as opening a bookmark: keep the window's restored state and
    // replace only the search text, which also starts the search.
    auto state = window->newWindowState();
    state.searchText = query;
    window->applyNewWindowState(state);
    return window;
}

void AppController::openWindowForLaunchRequest()
{
    if (preferences_.createNewWindowOnLaunch()) {
        openNewWindow();
        return;
    }

    presentExistingWindow();
}

void AppController::presentExistingWindow()
{
    cleanupWindows();

    MainWindow* windowToPresent = nullptr;

    if (auto* activeWindow = qobject_cast<MainWindow*>(app_.activeWindow())) {
        windowToPresent = activeWindow;
    }

    if (!windowToPresent) {
        for (auto it = windows_.crbegin(); it != windows_.crend(); ++it) {
            if (*it) {
                windowToPresent = it->data();
                break;
            }
        }
    }

    if (!windowToPresent) {
        openNewWindow();
        return;
    }

    if (windowToPresent->isMinimized()) {
        windowToPresent->showNormal();
    } else {
        windowToPresent->show();
    }

    windowToPresent->raise();
    windowToPresent->activateWindow();
}

void AppController::showPreferencesDialog(PreferencesDialogPage initialPage)
{
    if (preferencesDialog_) {
        preferencesDialog_->setKnownDevices(knownDevices_);
        preferencesDialog_->setCurrentPage(initialPage);
        preferencesDialog_->show();
        preferencesDialog_->raise();
        preferencesDialog_->activateWindow();
        return;
    }

    auto* dialog = new PreferencesDialog(preferences_, knownDevices_, indexSummaries(), nullptr);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setCurrentPage(initialPage);

    preferencesDialog_ = dialog;

    connect(dialog, &QObject::destroyed, this, [this]() {
        preferencesDialog_ = nullptr;
    });

    connect(dialog, &PreferencesDialog::indexPolicyApplied,this,[this] {
        applyIndexPolicy(preferences_.indexPolicy());
    });

    connect(dialog, &PreferencesDialog::preferencesApplied,
            this, &AppController::applyDevicePreferenceChanges);

    connect(dialog, &PreferencesDialog::refreshIndexRequested,
            this, &AppController::refreshIndex);

    connect(dialog, &PreferencesDialog::refreshStaleIndexesRequested,
            this, &AppController::refreshStaleIndexes);

    connect(dialog, &PreferencesDialog::forgetIndexRequested,
            this, &AppController::forgetIndex);

    connect(dialog, &PreferencesDialog::deleteSavedIndexRequested,
            this, &AppController::deleteSavedIndex);

    connect(dialog, &PreferencesDialog::searchFiltersApplied,
            this, [this]() {
                Q_EMIT searchFiltersChanged();
                requestRefreshAllWindows();
            });

    connect(dialog, &PreferencesDialog::autoRefreshResultsForLiveUpdatesApplied,
            this, &AppController::setAutoRefreshResultsForLiveUpdates);

    connect(dialog, &PreferencesDialog::showFiltersDropdownApplied,
            this, &AppController::setShowFiltersDropdown);


    connect(dialog, &PreferencesDialog::searchResultHighlightingApplied,
            this, [this](bool enabled) {
                requestSearchHighlightRepaintAllWindows();

                requestWindowStatusMessage(
                    enabled
                        ? QStringLiteral("Search term highlighting enabled")
                        : QStringLiteral("Search term highlighting disabled"),
                    3000
                );
            });

    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}

void AppController::refreshIndexes()
{
    if (!daemonClient_ || !daemonClient_->isReady()) {
        requestWindowStatusMessage(
            QStringLiteral("Cannot refresh indexes: daemon is not ready."),
            5000
        );
        return;
    }

    trimSortScratchAllWindows();

    quint32 requestId = 0;
    if (!requestKnownDevices(&requestId)) {
        requestWindowStatusMessage(
            QStringLiteral("Cannot refresh indexes: failed to request device list."),
            5000
        );
        return;
    }

    manualRefreshKnownDeviceRequestIds_.insert(requestId);

    requestWindowStatusMessage(
        QStringLiteral("Refreshing device list before indexing…"),
        3000
    );
}

void AppController::refreshStaleIndexes()
{
    if (!indexController_) {
        return;
    }

    const QStringList staleDeviceIds = indexController_->staleDeviceIds();

    if (staleDeviceIds.isEmpty()) {
        requestWindowStatusMessage(
            QStringLiteral("No stale indexes to refresh."),
            3000
        );
        return;
    }

    qsizetype scansStarted = 0;

    for (const QString& deviceId : staleDeviceIds) {
        if (requestScanForDeviceId(deviceId)) {
            ++scansStarted;
        }
    }

    if (scansStarted <= 0) {
        requestWindowStatusMessage(
            QStringLiteral("No stale indexes could be refreshed."),
            5000
        );
        return;
    }

    requestWindowStatusMessage(
        scansStarted == 1
            ? QStringLiteral("Refreshing 1 stale index…")
            : QStringLiteral("Refreshing %1 stale indexes…").arg(scansStarted),
        3000
    );
}

void AppController::refreshIndex(const QString& deviceId)
{
    if (requestScanForDeviceId(deviceId)) {
        requestWindowStatusMessage(
            QStringLiteral("Refreshing selected index…"),
            3000
        );
    }
}

void AppController::forgetIndex(const QString& deviceId)
{
    if (deviceId.isEmpty() || !indexController_) {
        return;
    }

    const auto preference = preferences_.indexedDevicePreference(deviceId);
    preferences_.forgetDevice(deviceId);
    dirtyIndexDeviceIds_.remove(deviceId);
    cancelActiveScansForDevice(deviceId, false);
    removeLiveUpdateIndexedDevice(deviceId);
    std::erase_if(pendingIndexLoads_, [&](const auto& s) { return s.deviceId == deviceId; });
    std::vector<QFuture<IndexSaveResult>> saves;
    for (auto it = indexSaveDeviceIdsByWatcher_.begin(); it != indexSaveDeviceIdsByWatcher_.end(); ++it)
        if (it.value() == deviceId) saves.push_back(it.key()->future());
    auto* watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher] {
        const auto error = watcher->result(); watcher->deleteLater();
        trimSortScratchAllWindows(); updateOpenPreferencesDialog(); Q_EMIT indexesChanged(); requestRefreshAllWindows();
        requestWindowStatusMessage(error.isEmpty() ? "Index forgotten; indexing disabled for this drive." : "Index forgotten; cache removal failed: " + error, 7000);
    });
    watcher->setFuture(QtConcurrent::run(&indexMutationPool_, [this, deviceId, preference, saves = std::move(saves)]() mutable {
        for (auto& save : saves) save.waitForFinished();
        indexController_->removeDeviceByDeviceId(deviceId);
        QString error;
        if (!indexPersistenceManager_->removeSavedIndex(deviceId, &error) && error.isEmpty()) error = "Could not remove saved index";
        if (preference && !preference->legacyDeviceId.isEmpty()) {
            QString legacyError; if (!indexPersistenceManager_->removeSavedIndex(preference->legacyDeviceId, &legacyError) && legacyError.isEmpty()) legacyError = "Could not remove legacy index";
            if (error.isEmpty()) error = legacyError;
        }
        return error;
    }));
}

void AppController::deleteSavedIndex(const QString& deviceId)
{
    if (deviceId.isEmpty() || !indexPersistenceManager_) {
        return;
    }

    QString errorText;
    if (!indexPersistenceManager_->removeSavedIndex(deviceId, &errorText)) {
        requestWindowStatusMessage(
            QStringLiteral("Could not delete saved index: %1").arg(errorText),
            7000
        );
        return;
    }

    requestWindowStatusMessage(
        QStringLiteral("Saved index deleted."),
        3000
    );

    updateOpenPreferencesDialog();
}

void AppController::requestWindowStatusMessage(const QString& message, const int timeoutMs) {
    // Remove dead entries first so iteration is safe and clean.
    cleanupWindows();

    // Send message to every live window. QPointer becomes null automatically if a window
    // has already been destroyed.
    for (auto& window : windows_) {
        if (window) {
            window->showTemporaryStatus(message, timeoutMs);
        }
    }
}

void AppController::requestRefreshAllWindows() {
    // Remove dead entries first so iteration is safe and clean.
    cleanupWindows();

    // Refresh every live, visible, non-minimized window. Minimized windows are
    // marked dirty and refreshed once when restored.
    for (auto& window : windows_) {
        if (!window) {
            continue;
        }

        if (window->shouldDeferLiveRefresh()) {
            window->markLiveStructuralRefreshDirty();
        } else {
            window->refresh();
        }
    }
}

void AppController::requestSearchHighlightRepaintAllWindows()
{
    cleanupWindows();

    for (auto& window : windows_) {
        if (window) {
            window->refreshSearchHighlighting();
        }
    }
}

void AppController::requestLiveMetadataRefreshAllWindows()
{
    cleanupWindows();

    for (auto& window : windows_) {
        if (!window) {
            continue;
        }

        if (window->shouldDeferLiveRefresh()) {
            window->markLiveMetadataRefreshDirty();
        } else {
            window->refreshLiveMetadata();
        }
    }
}

int AppController::liveRefreshIntervalMs() const
{
    int intervalMs = 1000;

    for (const auto& window : windows_) {
        if (!window || window->shouldDeferLiveRefresh()) {
            continue;
        }

        intervalMs = std::max(intervalMs, window->preferredLiveRefreshIntervalMs());
    }

    return intervalMs;
}

bool AppController::hasLiveRefreshEligibleWindow() const
{
    for (const auto& window : windows_) {
        if (window && !window->shouldDeferLiveRefresh()) {
            return true;
        }
    }

    return false;
}

void AppController::scheduleLiveUpdateRefresh()
{
    if (!preferences_.autoRefreshResultsForLiveUpdates()) {
        liveUpdateRefreshPausedDirty_ = true;
        return;
    }

    // A structural refresh supersedes any metadata-only refresh.
    // Avoid doing both if metadata and structural live updates arrive close together.
    if (liveMetadataRefreshTimer_.isActive()) {
        liveMetadataRefreshTimer_.stop();
    }

    if (!hasLiveRefreshEligibleWindow()) {
        requestRefreshAllWindows();
        return;
    }

    if (!liveUpdateRefreshTimer_.isActive()) {
        liveUpdateRefreshTimer_.start(liveRefreshIntervalMs());
    }
}

void AppController::scheduleLiveMetadataRefresh()
{
    if (!preferences_.autoRefreshResultsForLiveUpdates()) {
        liveUpdateRefreshPausedDirty_ = true;
        return;
    }

    // If a full structural refresh is already pending, the metadata refresh would
    // be redundant because the full refresh will update the result set and display.
    if (liveUpdateRefreshTimer_.isActive()) {
        return;
    }

    if (!hasLiveRefreshEligibleWindow()) {
        requestLiveMetadataRefreshAllWindows();
        return;
    }

    if (!liveMetadataRefreshTimer_.isActive()) {
        liveMetadataRefreshTimer_.start(liveRefreshIntervalMs());
    }
}

bool AppController::isDaemonConnected() const noexcept {
    if (!daemonClient_) {
        return false;
    }

    return daemonClient_->isConnected();
}

bool AppController::isDaemonReady() const noexcept {
    if (!daemonClient_) {
        return false;
    }

    return daemonClient_->isReady();
}

std::vector<SearchFilterPreference> AppController::searchFilters() const
{
    return preferences_.searchFilters();
}

void AppController::addSearchFilter(const SearchFilterPreference& filter)
{
    std::vector<SearchFilterPreference> filters = preferences_.searchFilters();
    filters.push_back(filter);
    preferences_.saveSearchFilters(filters);

    if (preferencesDialog_) {
        preferencesDialog_->appendSearchFilter(filter);
    }

    Q_EMIT searchFiltersChanged();
    requestRefreshAllWindows();
}

bool AppController::autoRefreshResultsForLiveUpdates() const
{
    return preferences_.autoRefreshResultsForLiveUpdates();
}

void AppController::setAutoRefreshResultsForLiveUpdates(bool enabled)
{
    const bool wasEnabled = preferences_.autoRefreshResultsForLiveUpdates();

    if (wasEnabled == enabled) {
        return;
    }

    preferences_.setAutoRefreshResultsForLiveUpdates(enabled);
    Q_EMIT autoRefreshResultsForLiveUpdatesChanged(enabled);

    if (preferencesDialog_) {
        preferencesDialog_->setAutoRefreshResultsForLiveUpdates(enabled);
    }

    if (!enabled) {
        liveUpdateRefreshTimer_.stop();
        liveMetadataRefreshTimer_.stop();
    }
    else if (liveUpdateRefreshPausedDirty_) {
        liveUpdateRefreshPausedDirty_ = false;
        requestRefreshAllWindows();
    }

    requestWindowStatusMessage(
        enabled
            ? QStringLiteral("Automatic result updates resumed")
            : QStringLiteral("Automatic result updates paused"),
        4000
    );
}

int AppController::defaultSortColumn() const
{
    return preferences_.defaultSortColumn();
}

Qt::SortOrder AppController::defaultSortOrder() const
{
    return preferences_.defaultSortOrder();
}

bool AppController::sortDateDescendingFirst() const
{
    return preferences_.sortDateDescendingFirst();
}

bool AppController::sortSizeDescendingFirst() const
{
    return preferences_.sortSizeDescendingFirst();
}

bool AppController::showInFileManagerOnPathDoubleClick() const
{
    return preferences_.showInFileManagerOnPathDoubleClick();
}

bool AppController::showHighlightedSearchTerms() const
{
    return preferences_.showHighlightedSearchTerms();
}

bool AppController::showFiltersDropdown() const
{
    return preferences_.showFiltersDropdown();
}

bool AppController::carryFilterToNewWindows() const
{
    return preferences_.carryFilterToNewWindows();
}

bool AppController::carrySearchOptionsToNewWindows() const
{
    return preferences_.carrySearchOptionsToNewWindows();
}

bool AppController::carrySearchTextToNewWindows() const
{
    return preferences_.carrySearchTextToNewWindows();
}

bool AppController::carryResultSortingToNewWindows() const
{
    return preferences_.carryResultSortingToNewWindows();
}

bool AppController::carryWindowSizeAndColumnWidthsToNewWindows() const
{
    return preferences_.carryWindowSizeAndColumnWidthsToNewWindows();
}

std::vector<IndexSummary> AppController::indexSummaries() const
{
    return indexController_ ? indexController_->indexSummaries() : std::vector<IndexSummary>{};
}

bool AppController::hasStaleIndexes() const
{
    return indexController_ && indexController_->hasStaleIndexes();
}

std::vector<IndexSummary> AppController::refreshableIndexSummaries() const
{
    std::vector<IndexSummary> out;
    QHash<QString, IndexSummary> summaryByDeviceId;
    QHash<QString, qsizetype> summaryOrderByDeviceId;

    const std::vector<IndexSummary> summaries = indexSummaries();

    qsizetype summaryOrder = 0;
    for (const IndexSummary& summary : summaries) {
        if (summary.deviceId.isEmpty()) {
            continue;
        }

        summaryByDeviceId.insert(summary.deviceId, summary);
        summaryOrderByDeviceId.insert(summary.deviceId, summaryOrder);
        ++summaryOrder;
    }

    out.reserve(knownDevices_.size());

    for (const BlockDevice& blockDevice : knownDevices_) {
        if (blockDevice.deviceId.isEmpty()) {
            continue;
        }

        if (!preferences_.isDeviceEnabled(blockDevice.deviceId)) {
            continue;
        }

        IndexSummary summary = summaryByDeviceId.value(blockDevice.deviceId);

        if (summary.deviceId.isEmpty()) {
            summary.deviceId = blockDevice.deviceId;
        }

        summary.displayName = BlockDeviceDisplayUtils::displayNameForBlockDevice(blockDevice);
        summary.label = blockDevice.label;
        summary.devNode = blockDevice.devNode;
        summary.fsType = blockDevice.fsType;
        summary.primaryMountPoint = blockDevice.primaryMountPoint;
        summary.mountPoints = blockDevice.mountPoints;
        summary.mounted = blockDevice.mounted;

        out.push_back(std::move(summary));
    }

    std::ranges::sort(
        out,
        [&summaryOrderByDeviceId](const IndexSummary& lhs, const IndexSummary& rhs) {
            const bool lhsHasIndex = summaryOrderByDeviceId.contains(lhs.deviceId);
            const bool rhsHasIndex = summaryOrderByDeviceId.contains(rhs.deviceId);

            if (lhsHasIndex != rhsHasIndex) {
                return lhsHasIndex;
            }

            if (lhsHasIndex && rhsHasIndex) {
                return summaryOrderByDeviceId.value(lhs.deviceId) <
                       summaryOrderByDeviceId.value(rhs.deviceId);
            }

            const int nameCompare = lhs.displayName.localeAwareCompare(rhs.displayName);
            if (nameCompare != 0) {
                return nameCompare < 0;
            }

            return lhs.deviceId.localeAwareCompare(rhs.deviceId) < 0;
        }
    );

    return out;
}

void AppController::applyIndexPolicy(const IndexPolicy& policy)
{
    // The mutation pool is single-threaded, so policies apply in the order requested.
    auto *watcher=new QFutureWatcher<bool>(this);
    connect(watcher,&QFutureWatcher<bool>::finished,this,[this,watcher] {
        watcher->deleteLater(); Q_EMIT indexesChanged(); requestRefreshAllWindows();
    });
    auto future=QtConcurrent::run(&indexMutationPool_,[this,policy] {indexController_->setIndexPolicy(policy); return true;});
    indexBuildFutures_.push_back(future);watcher->setFuture(future);
}

void AppController::setIndexVisibility(bool includeHidden, bool includeSystem)
{
    IndexPolicy policy = preferences_.indexPolicy();

    if (policy.includeHidden == includeHidden && policy.includeSystem == includeSystem) {
        return;
    }

    policy.includeHidden = includeHidden;
    policy.includeSystem = includeSystem;
    preferences_.setIndexPolicy(policy);

    if (preferencesDialog_) {
        preferencesDialog_->setIndexVisibility(includeHidden, includeSystem);
    }

    applyIndexPolicy(policy);
}

void AppController::setShowFiltersDropdown(bool enabled)
{
    const bool wasEnabled = preferences_.showFiltersDropdown();

    if (wasEnabled == enabled) {
        return;
    }

    preferences_.setShowFiltersDropdown(enabled);
    Q_EMIT showFiltersDropdownChanged(enabled);

    if (preferencesDialog_) {
        preferencesDialog_->setShowFiltersDropdown(enabled);
    }

    requestWindowStatusMessage(
        enabled
            ? QStringLiteral("Filter dropdown shown")
            : QStringLiteral("Filter dropdown hidden"),
        3000
    );
}

IndexController* AppController::indexController() const noexcept {
    return indexController_;
}

void AppController::onPrimaryRequestedOpenWindow() {
    // IPC request from another process: follow the user's launch behavior preference.
    openWindowForLaunchRequest();
}

void AppController::onPrimaryRequestedOpenWindowWithSearch(const QString& query) {
    // A launch with -s/--path always gets its own window, so it never replaces
    // the search in a window the user is working in.
    if (query.isEmpty()) {
        openWindowForLaunchRequest();
    } else {
        openWindowWithSearch(query);
    }
}

void AppController::onPrimaryRequestedCommand(const QString& command) {
    // Very small command router for future extensibility.
    if (command == QStringLiteral("OPEN_WINDOW")) {
        openWindowForLaunchRequest();
    }
}

void AppController::cleanupWindows() {
    // Remove null QPointer entries from the list.
    for (auto it = windows_.begin(); it != windows_.end(); ) {
        if (it->isNull()) {
            it = windows_.erase(it);
        } else {
            ++it;
        }
    }
}

void AppController::trimSortScratchAllWindows()
{
    cleanupWindows();

    for (auto& window : windows_) {
        if (window) {
            window->trimSortScratch();
        }
    }
}

void AppController::updateOpenPreferencesDialog()
{
    if (preferencesDialog_) {
        preferencesDialog_->setKnownDevices(knownDevices_);
        preferencesDialog_->setIndexSummaries(indexSummaries());
    }
}

void AppController::loadSavedIndexes()
{
    if (!indexController_ || !indexPersistenceManager_) {
        return;
    }

    for (const IndexedDevicePreference& preference : preferences_.indexedDevicePreferences()) {
        if (!preference.enabled || !preference.saveIndexToDisk) {
            continue;
        }

        startAsyncIndexLoad(preference.deviceId);
    }
}

void AppController::startAsyncIndexLoad(const QString& deviceId)
{
    if (!indexPersistenceManager_ ||
        deviceId.isEmpty() ||
        loadingIndexDeviceIds_.contains(deviceId)) {
        return;
    }

    QString savedId = deviceId;
    if (!indexPersistenceManager_->hasSavedIndex(savedId)) {
        const auto preference = preferences_.indexedDevicePreference(deviceId);
        if (!preference || preference->legacyDeviceId.isEmpty() ||
            !indexPersistenceManager_->hasSavedIndex(preference->legacyDeviceId)) return;
        savedId = preference->legacyDeviceId;
    }

    loadingIndexDeviceIds_.insert(deviceId);

    auto* watcher = new QFutureWatcher<IndexLoadResult>(this);
    indexLoadDeviceIdsByWatcher_.insert(watcher, deviceId);

    connect(
        watcher,
        &QFutureWatcher<IndexLoadResult>::finished,
        this,
        &AppController::onAsyncIndexLoadFinished
    );

    IndexPersistenceManager* persistenceManager = indexPersistenceManager_;

    watcher->setFuture(QtConcurrent::run([persistenceManager, deviceId, savedId]() {
        IndexLoadResult result;
        result.deviceId = deviceId;

        QString errorText;
        result.snapshot = persistenceManager->loadCoreSnapshot(savedId, &errorText);
        if (result.snapshot) result.snapshot->deviceId = deviceId;
        result.success = result.snapshot.has_value();
        result.errorText = errorText;

        return result;
    }));
}

void AppController::onAsyncIndexLoadFinished()
{
    QObject* senderObject = sender();
    if (!qobject_cast<QFutureWatcherBase*>(senderObject)) {
        return;
    }

    auto* watcher = static_cast<QFutureWatcher<IndexLoadResult>*>(senderObject);

    const QString trackedDeviceId = indexLoadDeviceIdsByWatcher_.take(watcher);
    loadingIndexDeviceIds_.remove(trackedDeviceId);

    IndexLoadResult result = watcher->result();
    watcher->deleteLater();

    const auto loadPreference = preferences_.indexedDevicePreference(result.deviceId);
    if (result.success && result.snapshot && loadPreference && loadPreference->enabled) {
        // Saved mount paths are hints, never evidence that a drive is present.
        result.snapshot->mounted = false;
        // Retain last-known mount geometry for cached result ordering only.
        // FileModel gates every local URL on mounted, never on these hints.
        if (const auto preference = preferences_.indexedDevicePreference(result.deviceId)) {
            result.snapshot->showOfflineResults = preference->showOfflineResults;
        }
        if (const auto device = knownDeviceById(result.deviceId)) {
            result.snapshot->mounted = device->mounted;
            result.snapshot->mountPoints = device->mountPoints;
            result.snapshot->primaryMountPoint = device->primaryMountPoint;
            result.snapshot->mounts = device->mounts;
        }
        pendingIndexLoads_.push_back(std::move(*result.snapshot));
    }
    if (!loadingIndexDeviceIds_.isEmpty() || pendingIndexLoads_.empty()) return;

    // Merge the saved device sort orders once, on the mutation worker, rather
    // than rebuilding all three world orders for every completed file read.
    auto snapshots = std::move(pendingIndexLoads_);
    pendingIndexLoads_.clear();
    QStringList deviceIds;
    for (const auto& snapshot : snapshots) deviceIds.push_back(snapshot.deviceId);
    auto* install = new QFutureWatcher<bool>(this);
    connect(install, &QFutureWatcher<bool>::finished, this, [this, install, deviceIds] {
        const bool loaded = install->result();
        install->deleteLater();
        if (!loaded) return;
        for (const auto& deviceId : deviceIds) {
            if (const auto device = knownDeviceById(deviceId)) updateIndexedDeviceRuntimeState(*device);
            addLiveUpdateIndexedDevice(deviceId);
            const auto pref = preferences_.indexedDevicePreference(deviceId);
            if (pref && !pref->legacyDeviceId.isEmpty() && !indexPersistenceManager_->hasSavedIndex(deviceId)) maybeSaveIndexForDevice(deviceId);
        }
        updateOpenPreferencesDialog();
        Q_EMIT indexesChanged();
        requestRefreshAllWindows();
        requestWindowStatusMessage(QStringLiteral("Loaded saved indexes."), 3000);
    });
    auto future = QtConcurrent::run(&indexMutationPool_, [this, snapshots = std::move(snapshots)]() mutable {
        try {
            return indexController_->addDevicesFromCoreSnapshots(std::move(snapshots));
        } catch (const std::exception& error) {
            qWarning() << "Saved index installation failed:" << error.what();
            return false;
        }
    });
    std::erase_if(indexBuildFutures_, [](const auto& future) { return future.isFinished(); });
    indexBuildFutures_.push_back(future);
    install->setFuture(future);
}

void AppController::maybeSaveIndexForDevice(const QString& deviceId)
{
    if (deviceId.isEmpty() || !indexController_ || !indexPersistenceManager_) {
        return;
    }

    if (savingIndexDeviceIds_.contains(deviceId)) {
#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: skipping index save because a save is already in progress"
                  << " deviceId=" << deviceId.toStdString()
                  << "\n";
#endif
        dirtyIndexDeviceIds_.insert(deviceId);
        return;
    }

    const std::optional<IndexedDevicePreference> preference =
        preferences_.indexedDevicePreference(deviceId);

    if (!preference || !preference->enabled || !preference->saveIndexToDisk) {
        return;
    }

    std::optional<IndexController::CoreSnapshot> snapshot =
        indexController_->coreSnapshotForDeviceId(deviceId);

    if (!snapshot) {
        return;
    }

    startAsyncIndexSave(deviceId, std::move(*snapshot));
}

void AppController::startAsyncIndexSave(
    const QString& deviceId,
    IndexController::CoreSnapshot snapshot
) {
    if (!indexPersistenceManager_ || deviceId.isEmpty()) {
        return;
    }

    savingIndexDeviceIds_.insert(deviceId);

    auto* watcher = new QFutureWatcher<IndexSaveResult>(this);
    indexSaveDeviceIdsByWatcher_.insert(watcher, deviceId);

    connect(
        watcher,
        &QFutureWatcher<IndexSaveResult>::finished,
        this,
        &AppController::onAsyncIndexSaveFinished
    );

    IndexPersistenceManager* persistenceManager = indexPersistenceManager_;

    watcher->setFuture(QtConcurrent::run(
        [persistenceManager, snapshot = std::move(snapshot)]() mutable {
            IndexSaveResult result;
            result.deviceId = snapshot.deviceId;
            result.recordCount = static_cast<qsizetype>(snapshot.fileRecords.size());
            result.stringPoolBytes = static_cast<qsizetype>(snapshot.namePoolSize());
            result.contentRevision=snapshot.contentRevision;

            QString errorText;
            result.success = persistenceManager->saveCoreSnapshot(snapshot, &errorText);
            result.errorText = errorText;

            return result;
        }
    ));
}

void AppController::onAsyncIndexSaveFinished()
{
    QObject* senderObject = sender();
    if (!qobject_cast<QFutureWatcherBase*>(senderObject)) {
        return;
    }

    auto* watcher = static_cast<QFutureWatcher<IndexSaveResult>*>(senderObject);

    const QString trackedDeviceId = indexSaveDeviceIdsByWatcher_.take(watcher);
    savingIndexDeviceIds_.remove(trackedDeviceId);

    const IndexSaveResult result = watcher->result();
    if(result.success)savedContentRevisions_[result.deviceId]=result.contentRevision;
    watcher->deleteLater();

    if (!result.success) {
        std::cerr << "GUI: failed to save index"
                  << " deviceId=" << result.deviceId.toStdString()
                  << " error=" << result.errorText.toStdString()
                  << "\n";
        dirtyIndexDeviceIds_.insert(result.deviceId);
        if(quitAfterPendingIndexSaves_) {
            showSavingBeforeQuitDialog();
            if(savingBeforeQuitLabel_)savingBeforeQuitLabel_->setText(QStringLiteral("Index save failed: %1<br>The previous saved index is intact.").arg(result.errorText.toHtmlEscaped()));
            if(savingBeforeQuitNowButton_)savingBeforeQuitNowButton_->setVisible(true);
        }
        return;
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "GUI: saved index"
                  << " deviceId=" << result.deviceId.toStdString()
                  << " records=" << result.recordCount
                  << " stringPoolBytes=" << result.stringPoolBytes
                  << "\n";
#endif

#if defined(__GLIBC__)
    QTimer::singleShot(0, this, [] { ::malloc_trim(0); });
#endif
    updateOpenPreferencesDialog();

    if (quitAfterPendingIndexSaves_) {
        if (savingIndexDeviceIds_.isEmpty()) {
            finishQuitApplication();
        } else {
            updateSavingBeforeQuitDialog();
        }
    }
}

void AppController::markIndexDirtyForDevice(const QString& deviceId)
{
    if (deviceId.isEmpty()) {
        return;
    }

    const std::optional<IndexedDevicePreference> preference =
        preferences_.indexedDevicePreference(deviceId);

    if (!preference || !preference->enabled || !preference->saveIndexToDisk) {
        return;
    }

    const auto snapshot=indexController_->coreSnapshotForDeviceId(deviceId);
    if(snapshot&&snapshot->contentRevision==savedContentRevisions_.value(deviceId)&&indexPersistenceManager_->hasSavedIndex(deviceId))return;
    // The index is persisted on exit, not rewritten while live events arrive.
    dirtyIndexDeviceIds_.insert(deviceId);
}

void AppController::saveDirtyIndexesNow()
{

    const QSet<QString> dirtyDeviceIds = dirtyIndexDeviceIds_;
    dirtyIndexDeviceIds_.clear();

    for (const QString& deviceId : dirtyDeviceIds) {
        maybeSaveIndexForDevice(deviceId);
    }
}

bool AppController::requestKnownDevices(quint32* requestIdOut) {
    if (!daemonClient_ || !daemonClient_->isReady()) {
        return false;
    }

    quint32 requestId = 0;
    if (!daemonClient_->sendRequest(Protocol::MessageType::ListKnownDevices, QByteArray{}, &requestId)) {
        std::cerr << "GUI: failed to send ListKnownDevices request\n";
        return false;
    }

    if (requestIdOut) {
        *requestIdOut = requestId;
    }

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "GUI: ListKnownDevices request sent requestId=" << requestId << "\n";
#endif
    return true;
}

void AppController::handleKnownDevicesUpdated(quint32 requestId, const std::vector<BlockDevice>& blockDevices)
{
    const bool manualRefresh = manualRefreshKnownDeviceRequestIds_.remove(requestId) > 0;
    const bool firstSnapshot = !hasReceivedKnownDevices_;
    const std::vector<BlockDevice> previousKnownDevices = knownDevices_;

    knownDevices_ = blockDevices;
    hasReceivedKnownDevices_ = true;

    // The first run device picket dialog should be shown before preferences are updated with known devices,
    // otherwise the dialog can't tell the difference between devices with existing preferences and new devices.
    maybeShowFirstRunDevicePicker(blockDevices);
    preferences_.updateKnownDevices(blockDevices);
    updateIndexedDeviceRuntimeStates(blockDevices);
    addReadyLoadedIndexesToLiveUpdates();

    for (const BlockDevice& previousDevice : previousKnownDevices) {
        if (previousDevice.deviceId.isEmpty()) {
            continue;
        }

        const bool stillKnown = std::ranges::any_of(
            blockDevices,
            [&previousDevice](const BlockDevice& currentDevice) {
                return currentDevice.deviceId == previousDevice.deviceId;
            }
        );

        if (stillKnown) {
            continue;
        }

        const auto preference = preferences_.indexedDevicePreference(previousDevice.deviceId);

        queueDeviceRuntimeState(
            previousDevice.deviceId,
            false,
            !preference || preference->showOfflineResults
        );

#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: marked missing known device as unmounted"
                  << " deviceId=" << previousDevice.deviceId.toStdString()
                  << " previousMountPoint=" << previousDevice.primaryMountPoint.toStdString()
                  << "\n";
#endif
    }

    syncLiveUpdateDevices();
    updateOpenPreferencesDialog();
    Q_EMIT indexesChanged();

#ifdef KERYTHING_ENABLE_LOGGING
    for (const auto& blockDevice : blockDevices) {
        std::cout << "GUI: received known device devNode=" << blockDevice.devNode.toStdString()
                  << " fsType=" << blockDevice.fsType.toStdString()
                  << " label=" << blockDevice.label.toStdString()
                  << " diskModel=" << blockDevice.diskModel.toStdString()
                  << " uuid=" << blockDevice.uuid.toStdString()
                  << " partuuid=" << blockDevice.partuuid.toStdString()
                  << " deviceId=" << blockDevice.deviceId.toStdString()
                  << " mounted=" << (blockDevice.mounted ? "true" : "false")
                  << " primaryMountPoint=" << blockDevice.primaryMountPoint.toStdString()
                  << " enabled=" << (preferences_.isDeviceEnabled(blockDevice.deviceId) ? "true" : "false")
                  << "\n";
    }
#endif

    if (manualRefresh) {
        const qsizetype scansStarted = scanEnabledKnownDevices(blockDevices, false);

        if (scansStarted == 0) {
            requestWindowStatusMessage(
                QStringLiteral("No indexes needed refreshing."),
                5000
            );
        } else {
            requestWindowStatusMessage(
                scansStarted == 1
                    ? QStringLiteral("Refreshing index for 1 device…")
                    : QStringLiteral("Refreshing indexes for %1 devices…").arg(scansStarted),
                3000
            );
        }
    } else if (firstSnapshot) {
        /*
         * Initial startup behavior: scan enabled devices that are currently eligible.
         */
        scanEnabledKnownDevices(blockDevices, true);
    } else {
        /*
         * Later daemon-pushed updates: scan only important transitions.
         */
        scanEnabledKnownDevices(
            devicesNeedingScanAfterKnownDeviceUpdate(previousKnownDevices, blockDevices),
            false
        );
    }

    requestRefreshAllWindows();
}

void AppController::maybeShowFirstRunDevicePicker(const std::vector<BlockDevice>& blockDevices) {
    if (preferences_.initialDeviceSelectionCompleted()) {
        return;
    }

    if (blockDevices.empty()) {
#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: no supported devices found during first-run selection\n";
#endif
        // preferences_.setInitialDeviceSelectionCompleted(true);
        return;
    }

    DevicePickerDialog dialog(
        blockDevices,
        preferences_,
        windows_.isEmpty() ? nullptr : windows_.first().data()
    );
    const int result = dialog.exec();

    if (result != QDialog::Accepted) {
#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: first-run device selection skipped by user\n";
#endif
        preferences_.setInitialDeviceSelectionCompleted(true);
        return;
    }

    const QStringList selectedDeviceIds = dialog.selectedDeviceIds();

    for (const BlockDevice& blockDevice : blockDevices) {
        const bool enabled = selectedDeviceIds.contains(blockDevice.deviceId);
        preferences_.setDeviceEnabled(blockDevice, enabled);

#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: first-run device selection deviceId="
                  << blockDevice.deviceId.toStdString()
                  << " enabled=" << (enabled ? "true" : "false")
                  << "\n";
#endif
    }

    preferences_.setInitialDeviceSelectionCompleted(true);
}

qsizetype AppController::scanEnabledKnownDevices(
    const std::vector<BlockDevice>& blockDevices,
    bool respectRefreshOnStartupPreference
) {
    if (!daemonClient_ || !daemonClient_->isReady()) {
        return 0;
    }

    qsizetype scansStarted = 0;

    for (const BlockDevice& blockDevice : blockDevices) {
        if (!blockDevice.mounted) continue;
        if (!preferences_.isDeviceEnabled(blockDevice.deviceId)) {
            continue;
        }

        if (activeScanDeviceIds_.contains(blockDevice.deviceId)) {
#ifdef KERYTHING_ENABLE_LOGGING
            std::cout << "GUI: skipping scan because device is already queued/scanning deviceId="
                      << blockDevice.deviceId.toStdString()
                      << "\n";
#endif
            continue;
        }

        const auto preference = preferences_.indexedDevicePreference(blockDevice.deviceId);

        if (respectRefreshOnStartupPreference &&
            preference &&
            !preference->refreshOnStartup &&
            preference->saveIndexToDisk &&
            indexPersistenceManager_ &&
            (indexPersistenceManager_->hasSavedIndex(blockDevice.deviceId) ||
             (!preference->legacyDeviceId.isEmpty() && indexPersistenceManager_->hasSavedIndex(preference->legacyDeviceId)))) {
#ifdef KERYTHING_ENABLE_LOGGING
            std::cout << "GUI: skipping startup scan because saved index is available and refreshOnStartup=false"
                      << " deviceId=" << blockDevice.deviceId.toStdString()
                      << "\n";
#endif
            continue;
        }

        if (!blockDevice.mounted) {
            const bool canScanUnmounted = DeviceCapabilities::deviceSupportsUnmountedScanning(blockDevice);
            const bool scanWhenUnmounted =
                canScanUnmounted && preference && preference->scanWhenUnmounted;

            if (!scanWhenUnmounted) {
#ifdef KERYTHING_ENABLE_LOGGING
                std::cout << "GUI: skipping enabled device because it cannot currently be scanned deviceId="
                          << blockDevice.deviceId.toStdString()
                          << " mounted=false"
                          << " fsType=" << blockDevice.fsType.toStdString()
                          << " canScanUnmounted=" << (canScanUnmounted ? "true" : "false")
                          << "\n";
#endif
                continue;
            }
        }

        if (requestScanForDeviceId(blockDevice.deviceId)) ++scansStarted;
    }

    return scansStarted;
}

void AppController::applyDevicePreferenceChanges(const QList<DevicePreferenceChange>& changes) {
    QStringList disabledDeviceIds;
    QStringList deviceIdsToScan;
    QStringList unmountedScanDisabledDeviceIds;

    for (const DevicePreferenceChange& change : changes) {
        if (change.becameDisabled()) {
            disabledDeviceIds << change.deviceId;
            continue;
        }

        if (change.becameEnabled()) {
            deviceIdsToScan << change.deviceId;
        }

        if (change.enabled && change.scanWhenUnmountedChanged()) {
            if (change.scanWhenUnmounted) {
                deviceIdsToScan << change.deviceId;
            } else if (!isKnownDeviceMounted(change.deviceId)) {
                unmountedScanDisabledDeviceIds << change.deviceId;
            }
        }

        if (change.enabled && change.showOfflineResultsChanged()) {
            if (const std::optional<BlockDevice> blockDevice = knownDeviceById(change.deviceId)) {
                updateIndexedDeviceRuntimeState(*blockDevice);
            } else {
                queueDeviceRuntimeState(
                    change.deviceId,
                    false,
                    change.showOfflineResults
                );
            }
        }

        if (change.enabled && change.liveUpdatesEnabledChanged()) {
            if (!change.liveUpdatesEnabled) {
                removeLiveUpdateIndexedDevice(change.deviceId);
                markIndexLiveUpdatesNotContinuous(
                    change.deviceId,
                    IndexStaleReason::LiveUpdatesDisabled
                );
            }
            else if (deviceSupportsLiveUpdates(change.deviceId)) {
                if (change.refreshIndexBeforeEnablingLiveUpdates) {
                    if (requestScanForDeviceId(change.deviceId)) {
                        requestWindowStatusMessage(
                            QStringLiteral("Refreshing index before enabling live updates…"),
                            3000
                        );
                    } else {
                        syncLiveUpdateDevices();
                    }
                } else {
                    bool hasReadyIndex = false;

                    for (const IndexSummary& summary : indexSummaries()) {
                        if (summary.deviceId == change.deviceId && summary.ready) {
                            hasReadyIndex = true;
                            break;
                        }
                    }

                    if (hasReadyIndex) {
                        addLiveUpdateIndexedDevice(change.deviceId);
                    } else {
                        syncLiveUpdateDevices();
                    }
                }
            }
        }
    }

    disabledDeviceIds.removeDuplicates();
    deviceIdsToScan.removeDuplicates();
    unmountedScanDisabledDeviceIds.removeDuplicates();

    for (const QString& disabledDeviceId : disabledDeviceIds) {
        cancelActiveScansForDevice(disabledDeviceId, true);
        removeLiveUpdateIndexedDevice(disabledDeviceId);

#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: disabled indexed device deviceId="
                  << disabledDeviceId.toStdString()
                  << "\n";
#endif
    }

    for (const QString& deviceId : unmountedScanDisabledDeviceIds) {
        cancelActiveScansForDevice(deviceId, false);

        if (const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId)) {
            updateIndexedDeviceRuntimeState(*blockDevice);
        }

#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: cancelled unmounted scan because scanWhenUnmounted was disabled deviceId="
                  << deviceId.toStdString()
                  << "\n";
#endif
    }

    std::vector<BlockDevice> devicesToScan;

    for (const BlockDevice& blockDevice : knownDevices_) {
        if (deviceIdsToScan.contains(blockDevice.deviceId)) {
            updateIndexedDeviceRuntimeState(blockDevice);
            devicesToScan.push_back(blockDevice);
        }
    }

    scanEnabledKnownDevices(devicesToScan, false);
    requestRefreshAllWindows();
}

void AppController::cancelActiveScansForDevice(const QString& deviceId, bool removeDeviceIndex)
{
    if (deviceId.isEmpty()) {
        return;
    }

    QList<quint32> requestIdsToCancel;

    for (auto it = scanRequestDeviceIds_.cbegin(); it != scanRequestDeviceIds_.cend(); ++it) {
        if (it.value() == deviceId) {
            requestIdsToCancel << it.key();
        }
    }

    for (const quint32 requestId : requestIdsToCancel) {
        if (daemonClient_) {
            daemonClient_->cancelRequest(requestId);
        }

        takeTrackedScanDeviceId(requestId, deviceId);
        indexController_->removeDeviceByRequestId(requestId);
    }

    activeScanDeviceIds_.remove(deviceId);

    if (removeDeviceIndex) {
        indexController_->removeDeviceByDeviceId(deviceId);
        removeLiveUpdateIndexedDevice(deviceId);
    }
}

std::optional<BlockDevice> AppController::knownDeviceById(const QString& deviceId) const
{
    if (deviceId.isEmpty()) {
        return std::nullopt;
    }

    for (const BlockDevice& blockDevice : knownDevices_) {
        if (blockDevice.deviceId == deviceId) {
            return blockDevice;
        }
    }

    return std::nullopt;
}

void AppController::updateIndexedDeviceRuntimeState(const BlockDevice& blockDevice)
{
    const auto preference = preferences_.indexedDevicePreference(blockDevice.deviceId);

    queueDeviceRuntimeState(
        blockDevice.deviceId,
        blockDevice.mounted,
        !preference || preference->showOfflineResults,
        blockDevice.mountPoints,
        blockDevice.primaryMountPoint,
        blockDevice.mounts, blockDevice.devNode, blockDevice.fsType, blockDevice.label
    );
}

void AppController::updateIndexedDeviceRuntimeStates(const std::vector<BlockDevice>& blockDevices)
{
    for (const BlockDevice& blockDevice : blockDevices) {
        updateIndexedDeviceRuntimeState(blockDevice);
    }
    for (const auto& summary : indexController_->indexSummaries()) {
        if (std::ranges::none_of(blockDevices, [&](const auto& d) { return d.deviceId == summary.deviceId; })) {
            const auto pref = preferences_.indexedDevicePreference(summary.deviceId);
            queueDeviceRuntimeState(summary.deviceId, false, !pref || pref->showOfflineResults);
        }
    }

}

std::vector<BlockDevice> AppController::devicesNeedingScanAfterKnownDeviceUpdate(
    const std::vector<BlockDevice>& oldDevices,
    const std::vector<BlockDevice>& newDevices) const
{
    QHash<QString, BlockDevice> oldByDeviceId;

    for (const BlockDevice& oldDevice : oldDevices) {
        if (!oldDevice.deviceId.isEmpty()) {
            oldByDeviceId.insert(oldDevice.deviceId, oldDevice);
        }
    }

    std::vector<BlockDevice> out;

    for (const BlockDevice& newDevice : newDevices) {
        if (newDevice.deviceId.isEmpty()) {
            continue;
        }

        if (!preferences_.isDeviceEnabled(newDevice.deviceId)) {
            continue;
        }

        const bool wasKnown = oldByDeviceId.contains(newDevice.deviceId);
        const bool wasMounted = wasKnown && oldByDeviceId.value(newDevice.deviceId).mounted;
        const bool becameMounted = newDevice.mounted && !wasMounted;
        const bool appearedMounted = !wasKnown && newDevice.mounted;

        if (becameMounted || appearedMounted) {
            out.push_back(newDevice);

#ifdef KERYTHING_ENABLE_LOGGING
            std::cout << "GUI: scheduling scan for device transition deviceId="
                      << newDevice.deviceId.toStdString()
                      << " becameMounted=" << (becameMounted ? "true" : "false")
                      << " appearedMounted=" << (appearedMounted ? "true" : "false")
                      << "\n";
#endif
        }
    }

    return out;
}

bool AppController::isKnownDeviceMounted(const QString& deviceId) const
{
    const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId);
    return blockDevice && blockDevice->mounted;
}

bool AppController::deviceSupportsLiveUpdates(const QString& deviceId) const
{
    const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId);

    if (blockDevice) {
        return DeviceCapabilities::deviceSupportsLiveUpdates(*blockDevice);
    }

    const std::optional<IndexedDevicePreference> preference =
        preferences_.indexedDevicePreference(deviceId);

    return preference && DeviceCapabilities::preferenceSupportsLiveUpdates(*preference);
}

bool AppController::requestScanForDeviceId(const QString& deviceId)
{
    if (deviceId.isEmpty()) {
        return false;
    }

    if (!daemonClient_ || !daemonClient_->isReady()) {
        requestWindowStatusMessage(
            QStringLiteral("Cannot refresh index: daemon is not ready."),
            5000
        );
        return false;
    }

    if (activeScanDeviceIds_.contains(deviceId)) {
#ifdef KERYTHING_ENABLE_LOGGING
        std::cout << "GUI: skipping requested scan because device is already queued/scanning deviceId="
                  << deviceId.toStdString()
                  << "\n";
#endif
        return true;
    }

    const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId);
    if (!blockDevice) {
        requestWindowStatusMessage(
            QStringLiteral("Cannot refresh index: device is no longer known."),
            5000
        );
        return false;
    }

    if (!preferences_.isDeviceEnabled(deviceId)) {
        return false;
    }

    const std::optional<IndexedDevicePreference> preference =
        preferences_.indexedDevicePreference(deviceId);

    if (!blockDevice->mounted) {
        requestWindowStatusMessage("Cannot refresh index: drive is offline.", 5000);
        return false;
    }

    if (!activeScanDeviceIds_.empty()) {
        if (!queuedScanDeviceIds_.contains(deviceId)) queuedScanDeviceIds_.append(deviceId);
        return true;
    }

    // Index everything; exclusions affect only the GUI's published result view.
    const QByteArray payload = Protocol::makeScanDevicePayload(deviceId, IndexPolicy{});

    quint32 requestId = 0;
    if (!daemonClient_->sendRequest(Protocol::MessageType::ScanDevice, payload, &requestId)) {
        std::cerr << "GUI: failed to send ScanDevice request for deviceId="
                  << deviceId.toStdString()
                  << "\n";
        return false;
    }

    scanRequestDeviceIds_.insert(requestId, deviceId);
    activeScanDeviceIds_.insert(deviceId);
    overflowRescanBackoff_.noteScanStarted(deviceId);

#ifdef KERYTHING_ENABLE_LOGGING
    std::cout << "GUI: ScanDevice request sent requestId=" << requestId
              << " deviceId=" << deviceId.toStdString()
              << " fsType=" << blockDevice->fsType.toStdString()
              << "\n";
#endif

    return true;
}

bool AppController::validateScanDeviceId(quint32 requestId, const QString& actualDeviceId, const char* eventName) const {
    const QString expectedDeviceId = scanRequestDeviceIds_.value(requestId);

    if (expectedDeviceId.isEmpty()) {
        std::cerr << "GUI: " << eventName
                  << " for unknown scan requestId=" << requestId
                  << " actualDeviceId=" << actualDeviceId.toStdString()
                  << "\n";
        return false;
    }

    if (expectedDeviceId != actualDeviceId) {
        std::cerr << "GUI: " << eventName
                  << " deviceId mismatch for requestId=" << requestId
                  << " expectedDeviceId=" << expectedDeviceId.toStdString()
                  << " actualDeviceId=" << actualDeviceId.toStdString()
                  << "\n";
        return false;
    }

    return true;
}

QString AppController::takeTrackedScanDeviceId(quint32 requestId, const QString& fallbackDeviceId) {
    QString deviceId = scanRequestDeviceIds_.take(requestId);

    if (deviceId.isEmpty()) {
        deviceId = fallbackDeviceId;
    }

    if (!deviceId.isEmpty()) {
        activeScanDeviceIds_.remove(deviceId);
        // A stream lost during the scan means it may have missed changes: one
        // more scan is owed, spaced by the overflow cooldown so heavy writes
        // cannot chain full rescans back to back.
        const bool overflowedDuringScan = overflowRescanDeviceIds_.remove(deviceId);
        overflowRescanBackoff_.noteScanFinished(deviceId, steadyClockMs(), overflowedDuringScan);
        if (overflowedDuringScan && !queuedScanDeviceIds_.contains(deviceId))
            requestOverflowRescan(deviceId);
    }

    QTimer::singleShot(0, this, [this] {
        while (activeScanDeviceIds_.empty() && !queuedScanDeviceIds_.empty())
            requestScanForDeviceId(queuedScanDeviceIds_.takeFirst());
        applyPendingLiveOperations();
    });
    return deviceId;
}

void AppController::requestOverflowRescan(const QString& deviceId)
{
    const auto decision = overflowRescanBackoff_.requestRescan(deviceId, steadyClockMs());
    switch (decision.action) {
        case OverflowRescanBackoff::Action::RescanNow:
            requestScanForDeviceId(deviceId);
            break;
        case OverflowRescanBackoff::Action::AlreadyDeferred:
            break;
        case OverflowRescanBackoff::Action::Deferred:
            // The index stays flagged stale meanwhile. A manual or mount scan
            // started before this fires cancels it (takeDeferred() is false).
            QTimer::singleShot(std::chrono::milliseconds(decision.delayMs), this, [this, deviceId] {
                if (quittingExplicitly_ || !overflowRescanBackoff_.takeDeferred(deviceId)) return;
                requestScanForDeviceId(deviceId);
            });
            break;
    }
}

void AppController::addLiveUpdateIndexedDevice(const QString& deviceId)
{
    if (deviceId.isEmpty()) {
        return;
    }

    if (!liveUpdatesEnabledForDevice(deviceId)) {
        return;
    }

    if (liveUpdateIndexedDeviceIds_.contains(deviceId)) {
        return;
    }

    liveUpdateIndexedDeviceIds_.insert(deviceId);
    syncLiveUpdateDevices();
}

void AppController::removeLiveUpdateIndexedDevice(const QString& deviceId)
{
    if (deviceId.isEmpty()) {
        return;
    }

    if (liveUpdateIndexedDeviceIds_.remove(deviceId) == 0) {
        return;
    }

    syncLiveUpdateDevices();
}

void AppController::addReadyLoadedIndexesToLiveUpdates()
{
    if (!indexController_) {
        return;
    }

    for (const IndexSummary& summary : indexSummaries()) {
        if (!summary.ready || summary.deviceId.isEmpty()) {
            continue;
        }

        addLiveUpdateIndexedDevice(summary.deviceId);
    }
}

void AppController::markIndexLiveUpdatesNotContinuous(
    const QString& deviceId,
    IndexStaleReason reason
) {
    if (!indexController_ || deviceId.isEmpty()) {
        return;
    }

    if (indexController_->addStaleReasonByDeviceId(deviceId, reason)) {
        updateOpenPreferencesDialog();
        Q_EMIT indexesChanged();
    }
}

void AppController::markLiveUpdateFailure(const QString& deviceId)
{
    markIndexLiveUpdatesNotContinuous(
        deviceId,
        IndexStaleReason::LiveUpdateFailure
    );
}

bool AppController::liveUpdatesEnabledForDevice(const QString& deviceId) const
{
    if (deviceId.isEmpty()) {
        return false;
    }

    const std::optional<BlockDevice> blockDevice = knownDeviceById(deviceId);
    if (!blockDevice || !blockDevice->mounted) {
        return false;
    }

    if (!DeviceCapabilities::deviceSupportsLiveUpdates(*blockDevice)) {
        return false;
    }

    const std::optional<IndexedDevicePreference> preference =
        preferences_.indexedDevicePreference(deviceId);

    return !preference || preference->liveUpdatesEnabled;
}

void AppController::syncLiveUpdateDevices()
{
    if (!daemonClient_ || !daemonClient_->isReady()) {
        return;
    }

    QStringList deviceIds;

    for(const auto& device:knownDevices_)
        if(device.mounted&&preferences_.isDeviceEnabled(device.deviceId)&&liveUpdatesEnabledForDevice(device.deviceId))deviceIds<<device.deviceId;

    deviceIds.removeDuplicates();
    deviceIds.removeAll(QString{});

    if (!daemonClient_->setLiveUpdateDevices(deviceIds)) {
        std::cerr << "GUI: failed to send live update device subscription\n";
    }
}

void AppController::performFileOperations(std::vector<FileOperationRequest> requests) {
    if (requests.empty()) return;
    auto* watcher = new QFutureWatcher<FileOperationResult>(this);
    connect(watcher, &QFutureWatcher<FileOperationResult>::finished, this, [this, watcher] {
        const auto result = watcher->result(); watcher->deleteLater();
        for (const auto& id : result.changedDevices) markIndexDirtyForDevice(id);
        requestRefreshAllWindows(); updateOpenPreferencesDialog(); Q_EMIT indexesChanged();
        requestWindowStatusMessage(result.errors.isEmpty() ? QString("%1 file operation(s) completed").arg(result.completed) : result.errors.join("\n"), 10000);
        Q_EMIT fileOperationsFinished(result.completed, result.errors);
    });
    watcher->setFuture(QtConcurrent::run(&indexMutationPool_, [this, requests = std::move(requests)] {
        return FileOperations::run(*indexController_, requests);
    }));
}
