// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.

#ifndef KERYTHING_APPCONTROLLER_H
#define KERYTHING_APPCONTROLLER_H

#include <QObject>
#include <QPointer>
#include <QList>
#include <QHash>
#include <QSet>
#include <QTimer>
#include <QFutureWatcher>
#include <QThreadPool>

#include "DaemonClient.h"
#include "FileOperations.h"
#include "DevicePreferenceChange.h"
#include "IndexController.h"
#include "IndexPersistenceManager.h"
#include "IndexSummary.h"
#include "OverflowRescanBackoff.h"
#include "Preferences.h"
#include "PreferencesDialogPage.h"

class QApplication;
class MainWindow;
class PreferencesDialog;
class SingleInstanceServer;
class QAction;
class QMenu;
class QDialog;
class QLabel;
class QPushButton;

class AppController final : public QObject {
    Q_OBJECT

public:
    explicit AppController(QApplication& app, QObject* parent = nullptr);

    ~AppController() override;
    // initialSearchQuery (from -s/--path) is sent to an already-running
    // instance, or applied to this instance's first window.
    bool start(const QString& initialSearchQuery = {});
    [[nodiscard]] bool hasPendingIndexWork() const {
        return !activeScanDeviceIds_.empty() || !queuedScanDeviceIds_.empty() ||
            !loadingIndexDeviceIds_.empty() || !savingIndexDeviceIds_.empty();
    }
    MainWindow* openNewWindow(MainWindow* sourceWindow = nullptr);
    void openWindowForLaunchRequest();
    // Opens a new window (default options, like a fresh launch) searching for query.
    MainWindow* openWindowWithSearch(const QString& query);
    void presentExistingWindow();
    void showPreferencesDialog(PreferencesDialogPage initialPage = PreferencesDialogPage::Devices);
    void refreshIndexes();
    void refreshStaleIndexes();
    void refreshIndex(const QString& deviceId);
    void performFileOperations(std::vector<FileOperationRequest> requests);
    void forgetIndex(const QString& deviceId);
    void deleteSavedIndex(const QString& deviceId);
    void requestRefreshAllWindows();
    void requestSearchHighlightRepaintAllWindows();
    void requestWindowStatusMessage(const QString& message, int timeoutMs);
    [[nodiscard]] bool isDaemonConnected() const noexcept;
    [[nodiscard]] bool isDaemonReady() const noexcept;
    [[nodiscard]] std::vector<SearchFilterPreference> searchFilters() const;
    void addSearchFilter(const SearchFilterPreference& filter);
    [[nodiscard]] bool autoRefreshResultsForLiveUpdates() const;
    void setAutoRefreshResultsForLiveUpdates(bool enabled);
    // True when this was the last window: the app quits and the quit already
    // saved closingWindow's preferences.
    bool closeSearchWindow(MainWindow* closingWindow);
    // lastWindow (closing the last window) is saved last, so its state wins.
    void quitApplication(MainWindow* lastWindow = nullptr);
    void finishQuitApplication();
    void showSavingBeforeQuitDialog();
    void updateSavingBeforeQuitDialog();
    void quitNowWithoutWaitingForIndexSaves();
    [[nodiscard]] int defaultSortColumn() const;
    [[nodiscard]] Qt::SortOrder defaultSortOrder() const;
    [[nodiscard]] bool sortDateDescendingFirst() const;
    [[nodiscard]] bool sortSizeDescendingFirst() const;
    [[nodiscard]] bool showInFileManagerOnPathDoubleClick() const;
    [[nodiscard]] bool showHighlightedSearchTerms() const;
    [[nodiscard]] bool showFiltersDropdown() const;
    [[nodiscard]] bool carryFilterToNewWindows() const;
    [[nodiscard]] bool carrySearchOptionsToNewWindows() const;
    [[nodiscard]] bool carrySearchTextToNewWindows() const;
    [[nodiscard]] bool carryResultSortingToNewWindows() const;
    [[nodiscard]] bool carryWindowSizeAndColumnWidthsToNewWindows() const;
    [[nodiscard]] std::vector<IndexSummary> indexSummaries() const;
    [[nodiscard]] bool hasStaleIndexes() const;
    [[nodiscard]] std::vector<IndexSummary> refreshableIndexSummaries() const;
    void setShowFiltersDropdown(bool enabled);
    // Search > Show Hidden/System Files: saves the two policy flags (other exclusions
    // are kept) and applies them view-only to every window; no rescan.
    void setIndexVisibility(bool includeHidden, bool includeSystem);
    IndexController* indexController() const noexcept;

Q_SIGNALS:
    void fileOperationsFinished(int completed, const QStringList& errors);
    void searchFiltersChanged();
    void indexesChanged();
    void autoRefreshResultsForLiveUpdatesChanged(bool enabled);
    void showFiltersDropdownChanged(bool enabled);

private Q_SLOTS:
    void onPrimaryRequestedOpenWindow();
    void onPrimaryRequestedOpenWindowWithSearch(const QString& query);
    void onPrimaryRequestedCommand(const QString& command);

private:
    void cleanupWindows();
    void applyIndexPolicy(const IndexPolicy& policy);
    void trimSortScratchAllWindows();
    void updateOpenPreferencesDialog();
    void maybeQuitAfterLastWindowClosed();
    bool requestKnownDevices(quint32* requestIdOut = nullptr);
    void handleKnownDevicesUpdated(quint32 requestId, const std::vector<BlockDevice>& blockDevices);
    [[nodiscard]] std::vector<BlockDevice> devicesNeedingScanAfterKnownDeviceUpdate(
        const std::vector<BlockDevice>& oldDevices,
        const std::vector<BlockDevice>& newDevices
    ) const;
    qsizetype scanEnabledKnownDevices(
        const std::vector<BlockDevice>& blockDevices,
        bool respectRefreshOnStartupPreference
    );
    void applyDevicePreferenceChanges(const QList<DevicePreferenceChange>& changes);
    void cancelActiveScansForDevice(const QString& deviceId, bool removeDeviceIndex);
    void updateIndexedDeviceRuntimeState(const BlockDevice& blockDevice);
    void updateIndexedDeviceRuntimeStates(const std::vector<BlockDevice>& blockDevices);
    [[nodiscard]] std::optional<BlockDevice> knownDeviceById(const QString& deviceId) const;
    [[nodiscard]] bool isKnownDeviceMounted(const QString& deviceId) const;
    [[nodiscard]] bool deviceSupportsLiveUpdates(const QString& deviceId) const;
    void maybeShowFirstRunDevicePicker(const std::vector<BlockDevice>& blockDevices);
    [[nodiscard]] bool validateScanDeviceId(quint32 requestId, const QString& actualDeviceId, const char* eventName) const;
    QString takeTrackedScanDeviceId(quint32 requestId, const QString& fallbackDeviceId = {});
    [[nodiscard]] int liveRefreshIntervalMs() const;
    [[nodiscard]] bool hasLiveRefreshEligibleWindow() const;
    void scheduleLiveUpdateRefresh();
    void scheduleLiveMetadataRefresh();
    void requestLiveMetadataRefreshAllWindows();
    void addLiveUpdateIndexedDevice(const QString& deviceId);
    void removeLiveUpdateIndexedDevice(const QString& deviceId);
    void addReadyLoadedIndexesToLiveUpdates();
    void markIndexLiveUpdatesNotContinuous(const QString& deviceId, IndexStaleReason reason);
    void markLiveUpdateFailure(const QString& deviceId);
    [[nodiscard]] bool liveUpdatesEnabledForDevice(const QString& deviceId) const;
    bool requestScanForDeviceId(const QString& deviceId);
    void syncLiveUpdateDevices();
    void applyPendingLiveOperations();
    void queueLiveOperations(const QString& deviceId, const std::vector<LiveUpdateOperation>& operations);
    [[nodiscard]] bool liveOperationsWaitForScan(const QString& deviceId) const;
    void queueDeviceRuntimeState(
        const QString& deviceId,
        bool mounted,
        bool showOfflineResults,
        const QStringList& mountPoints = {},
        const QString& primaryMountPoint = {},
        const std::vector<BlockDeviceMountInfo>& mounts = {},
        const QString& devNode = {},
        const QString& fsType = {},
        const QString& label = {}
    );
    static constexpr std::size_t MaxPendingLiveOperationsPerDevice = 200000;
    QHash<QString, std::vector<LiveUpdateOperation>> pendingLiveOperations_;
    // Devices with pending operations, in arrival order.
    QStringList pendingLiveOperationOrder_;
    int pendingRuntimeStateUpdates_ = 0;
    bool runtimeStateChanged_ = false;
    bool applyingLiveOperations_ = false;
    void loadSavedIndexes();
    void startAsyncIndexLoad(const QString& deviceId);
    void onAsyncIndexLoadFinished();
    void maybeSaveIndexForDevice(const QString& deviceId);
    void startAsyncIndexSave(const QString& deviceId, IndexController::CoreSnapshot snapshot);
    void onAsyncIndexSaveFinished();
    void markIndexDirtyForDevice(const QString& deviceId);
    void saveDirtyIndexesNow();

    struct IndexSaveResult {
        QString deviceId;
        bool success = false;
        QString errorText;
        qsizetype recordCount = 0;
        qsizetype stringPoolBytes = 0;
        quint64 contentRevision = 0;
    };

    struct IndexLoadResult {
        QString deviceId;
        bool success = false;
        QString errorText;
        std::optional<IndexController::CoreSnapshot> snapshot;
    };

    std::vector<IndexController::CoreSnapshot> pendingIndexLoads_;
    QThreadPool indexMutationPool_;
    std::vector<QFuture<bool>> indexBuildFutures_;
    QApplication& app_;
    SingleInstanceServer* instanceServer_ = nullptr;
    DaemonClient* daemonClient_ = nullptr;
    IndexController* indexController_ = nullptr;
    IndexPersistenceManager* indexPersistenceManager_ = nullptr;
    Preferences preferences_;

    QSet<QString> savingIndexDeviceIds_;
    QSet<QString> loadingIndexDeviceIds_;
    QSet<QString> dirtyIndexDeviceIds_;
    QHash<QFutureWatcher<IndexSaveResult>*, QString> indexSaveDeviceIdsByWatcher_;
    QHash<QFutureWatcher<IndexLoadResult>*, QString> indexLoadDeviceIdsByWatcher_;

    QPointer<QDialog> savingBeforeQuitDialog_;
    QLabel* savingBeforeQuitLabel_ = nullptr;
    QPushButton* savingBeforeQuitNowButton_ = nullptr;
    bool quitAfterPendingIndexSaves_ = false;

    // requestId -> stable deviceId
    QHash<quint32, QString> scanRequestDeviceIds_;

    // stable deviceIds currently queued/scanning
    QSet<QString> activeScanDeviceIds_;
    QStringList queuedScanDeviceIds_;

    QSet<quint32> manualRefreshKnownDeviceRequestIds_;
    QSet<QString> liveUpdateIndexedDeviceIds_;
    // Devices whose live stream was lost while their scan ran (another scan
    // is owed once it finishes).
    QSet<QString> overflowRescanDeviceIds_;
    OverflowRescanBackoff overflowRescanBackoff_;
    void requestOverflowRescan(const QString& deviceId);
    QHash<QString,quint64> savedContentRevisions_;

    std::vector<BlockDevice> knownDevices_;
    bool hasReceivedKnownDevices_ = false;

    QPointer<PreferencesDialog> preferencesDialog_;
    QList<QPointer<MainWindow>> windows_;
    QTimer liveUpdateRefreshTimer_;
    QTimer liveMetadataRefreshTimer_;
    bool liveUpdateRefreshPausedDirty_ = false;

    bool quittingExplicitly_ = false;
};

#endif // KERYTHING_APPCONTROLLER_H