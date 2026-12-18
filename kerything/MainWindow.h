// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.

#ifndef KERYTHING_MAINWINDOW_H
#define KERYTHING_MAINWINDOW_H

#include <QMainWindow>
#include <QFuture>
#include <atomic>
#include <memory>
#include <QLabel>
#include <QLineEdit>
#include <QTableView>
#include <QString>
#include <QSize>
#include <QtGlobal>
#include <optional>
#include <vector>
#include <string>

#include "FileModel.h"
#include "SearchResultTableView.h"

class AppController;
class Preferences;
class ResultsGrid;
class QStackedWidget;
class QAction;
class QActionGroup;
class QCloseEvent;
class QComboBox;
class QSplitter;
class QToolButton;

/**
 * @brief The main application window for searching and viewing files.
 */
class MainWindow final : public QMainWindow {
    Q_OBJECT

public:
    struct NewWindowState {
        QString activeSearchFilterId;
        QString activeSearchFilterName;
        QString activeSearchFilter;
        QString searchText;
        QSize windowSize;
        std::vector<int> columnWidths;
        QByteArray columnState;
        int sortColumn = 0;
        Qt::SortOrder sortOrder = Qt::AscendingOrder;
        bool matchCaseEnabled = false;
        bool matchWholeWordEnabled = false;
        bool regexEnabled = false;
        bool matchPathEnabled = false;
        bool ignoreAccentsEnabled = false;
        QString kind;
        bool grid = false;
        int thumbnailSize = 128;
    };

    /**
     * @brief Constructs the MainWindow.
     */
    explicit MainWindow(
        AppController* controller,
        std::optional<NewWindowState> initialState = std::nullopt,
        QWidget* parent = nullptr
    );

    ~MainWindow() override;
    void stopSearches();
    void saveWindowPreferences() const;
    // Into a caller's Preferences, so several windows share one settings flush.
    void saveWindowPreferences(Preferences& preferences) const;
    quint64 fullSearchRuns() const { return fullSearchRuns_; }

    /**
     * @brief Updates the current database and UI.
     */
    // void setDatabase(IndexController::DeviceIndex&& database, QString mountPath, QString devicePath, const QString& fsType);

    [[nodiscard]] int hoveredRow() const;
    [[nodiscard]] int resultCount() const;
    [[nodiscard]] int preferredLiveRefreshIntervalMs() const;
    [[nodiscard]] bool shouldDeferLiveRefresh() const;
    [[nodiscard]] NewWindowState newWindowState() const;
    void applyNewWindowState(const NewWindowState& state);

    void refresh();
    void refreshLiveMetadata();
    void refreshSearchHighlighting();
    void markLiveStructuralRefreshDirty();
    void markLiveMetadataRefreshDirty();
    void trimSortScratch();
    void showTemporaryStatus(const QString& text, int timeoutMs);
    void setGridView(bool grid);
    void setKind(const QString& macro);
    void saveBookmark(const QString& name);
    void openBookmark(const QString& id);
    void renameBookmark(const QString& id, const QString& name);
    void deleteBookmark(const QString& id);

protected:
    /**
     * @brief Handles right-click events to show the file context menu.
     */
    void contextMenuEvent(QContextMenuEvent *event) override;

    bool event(QEvent* event) override;
    void changeEvent(QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;

    /**
     * @brief Filters events for specific objects in the application.
     *
     * This method intercepts and handles events for the given watched object
     * and applies custom behavior. If the event is not explicitly handled,
     * it delegates the processing to the base class implementation.
     *
     * @param watched The QObject that this method is filtering events for.
     * @param event The QEvent being intercepted for this object.
     * @return True if the event is handled and should not propagate further;
     *         otherwise returns false to pass the event to the base class or default handlers.
     */
    // bool eventFilter(QObject* watched, QEvent* event) override;

private Q_SLOTS:
    /**
     * @brief Tracks which row is currently hovered so we can paint a full-row hover highlight.
     */
    // void onTableHovered(const QModelIndex& index);

    /**
     * @brief Tracks when the empty area of the table is hovered (below the last item in the list)
     */
    // void onTableViewportHovered();

    /**
     * @brief Starts a cancellable off-thread search when the text or sort order changes.
     */
    void updateSearch(const QString &text, bool live = false);

    /**
     * @brief Shows a placeholder for the change partition logic.
     */
    // void changePartition();

    /**
     * @brief Shows a placeholder for the rescan partition logic.
     */
    // void rescanPartition();

    /**
     * @brief Shows the About dialog using KAboutData.
     */
    void showAbout();
    // Help > Search Syntax & Shortcuts; built on first use, never at startup.
    void showSearchSyntaxHelp();

#ifdef KERYTHING_ENABLE_MEMORY_STATS
    /**
     * @brief Shows debug memory statistics for the GUI index/model.
     */
    void showMemoryStats();

    /**
     * @brief Runs a fixed search-only benchmark suite and displays timing statistics.
     */
    void showSearchBenchmark();
#endif

    /**
     * @brief Opens the selected file or folder using system defaults.
     */
    void openFile(const QModelIndex &index);

    /**
     * @brief Opens all currently selected files in the table.
     */
    void openSelectedFiles();

    /**
     * @brief Opens the folder containing the currently selected file.
     */
    void openSelectedLocation();

    /**
     * @brief Copies the names of the selected items to the clipboard.
     */
    void copyFileNames();

    /**
     * @brief Copies the full paths of selected items to the clipboard.
     */
    void copyPaths();

    /**
     * @brief Copies the parent paths of selected items to the clipboard.
     */
    void copyParentPaths();

    /**
     * @brief Copies the selected files themselves to the clipboard (for pasting in Dolphin).
     */
    void copyFiles();

private:
    void showUnavailableSelectionStatus(qsizetype selectedCount, qsizetype mountedCount, const QString& actionText);
    void showSkippedUnmountedStatus(qsizetype attemptedCount, qsizetype completedCount, const QString& actionText);
    // "N objects found in X ms", plus the selected count and file size when rows are selected.
    void updateResultStatus();
    // Full path for copying: the mounted path, or the indexed display path when offline.
    [[nodiscard]] QString fullPathForRow(int row) const;
    [[nodiscard]] QStringList fullPathsForRows(const QModelIndexList& rows) const;
    void copyShellQuotedPaths();
    void copyAllResultPaths();
    void exportResults();
    void searchInFolder(const QString& folderPath);
    void addOpenWithMenu(QMenu& menu, const QString& filePath);
    void recordSearchHistory();
    void showSearchHistoryMenu();
    void setIndexVisibility(bool includeHidden, bool includeSystem);
    void syncIndexVisibilityActions();
    // Restores a saved header state; columns the state predates (or all, for an
    // empty/invalid state) get their default visibility.
    void restoreColumnState(const QByteArray& state);
    void applyDefaultColumnWidths();
    void saveColumnState() const;
    void ensureSortableSortColumn();
    void promptAddBookmark();
    QString actionTextForOpenableCount(
        const QString& singularText,
        const QString& singularCountedText,
        const QString& pluralCountedText,
        qsizetype selectedCount,
        qsizetype openableCount
    );
    [[nodiscard]] std::vector<FileModel::RecordIdentity> captureSelectedRecordHandles() const;
    [[nodiscard]] std::optional<FileModel::RecordIdentity> captureCurrentRecordHandle() const;
    void restoreSelectedRecordHandles(
        const std::vector<FileModel::RecordIdentity>& selectedHandles,
        const std::optional<FileModel::RecordIdentity>& currentHandle
    );
    QModelIndexList contextRows_;
    std::function<void()> updateActionStates_;
    QModelIndexList actionRows() const { return contextRows_.isEmpty() ? tableView_->selectionModel()->selectedRows() : contextRows_; }
    void rebuildBookmarksMenu();
    void deleteSelected(bool permanent);
    void rebuildFilterMenu();
    void rebuildFilterDropdown();
    void setFiltersDropdownVisible(bool visible);
    void syncFilterDropdownSelection();
    void applySearchFilter(const QString& filterId, const QString& filterName, const QString& queryFragment);
    void updateSearchLineFilterHint();
    void updateFilterChip();
    void updateFilterMenuTitle();
    void updateSearchOptionChips();
    void updateSearchMenuTitle();
    void updateChipSpacing();
    void refreshDirtyLiveUpdatesIfNeeded();
    void handleSortSectionClicked(int section);
    void setMatchCaseEnabled(bool enabled);
    void setMatchWholeWordEnabled(bool enabled);
    void setRegexEnabled(bool enabled);
    void resetSearchStateAndFocus();
    void openNewWindowFromThisWindow();
    [[nodiscard]] Qt::SortOrder initialSortOrderForColumn(int column) const;
    void applySortColumnFromMenu(int column);
    void applySortOrderFromMenu(Qt::SortOrder order);
    void syncSortMenuActions();
    void rebuildIndexMenu();
    static QString refreshIndexMenuText(const IndexSummary& summary);

    std::shared_ptr<std::atomic_bool> searchCancelled_;
    std::vector<QFuture<IndexController::SearchResultPtr>> searchFutures_;
    quint64 searchGeneration_ = 0;
    quint64 fullSearchRuns_ = 0;
    AppController* controller_ = nullptr;
    QLineEdit *searchLine_ = nullptr;
    QComboBox* filterDropdown_ = nullptr;
    QToolButton* filterChip_ = nullptr;
    QToolButton* matchCaseChip_ = nullptr;
    QToolButton* matchWholeWordChip_ = nullptr;
    QToolButton* regexChip_ = nullptr;
    QToolButton* matchPathChip_ = nullptr;
    QToolButton* ignoreAccentsChip_ = nullptr;
    QToolButton* searchContentChip_ = nullptr;
    QToolButton* kindChip_ = nullptr;
    QWidget* chipContainer_ = nullptr;
    SearchResultTableView *tableView_ = nullptr;
    FileModel *model_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    quint64 statusMessageId_ = 0;
    QMenu* filterMenu_ = nullptr;
    QMenu* searchMenu_ = nullptr;
    QMenu* indexMenu_ = nullptr;
    QMenu* refreshIndexMenu_ = nullptr;
    QAction* refreshStaleIndexesAct_ = nullptr;
    QAction* autoRefreshLiveUpdatesAct_ = nullptr;
    QAction* saveSearchFilterAction_ = nullptr;
    QAction* showFiltersDropdownAct_ = nullptr;
    QAction* matchPathAct_ = nullptr;
    QAction* ignoreAccentsAct_ = nullptr;
    QAction* searchContentAct_ = nullptr;
    // Read once and dropped on AppController::indexesChanged (also emitted after a policy
    // change is applied), so typing doesn't construct Preferences on every keystroke.
    std::optional<IndexPolicy> indexPolicy_;
    QAction* matchCaseAct_ = nullptr;
    QAction* matchWholeWordAct_ = nullptr;
    QAction* regexAct_ = nullptr;
    QAction* gridAct_ = nullptr;
    QAction* zoomInAct_ = nullptr;
    QAction* zoomOutAct_ = nullptr;
    QAction* resetZoomAct_ = nullptr;
    QAction* showHiddenAct_ = nullptr;
    QAction* showSystemAct_ = nullptr;
    QAction* addBookmarkAct_ = nullptr;
    QAction* organizeBookmarksAct_ = nullptr;
    QMenu* columnsMenu_ = nullptr;
    QMenu* bookmarksMenu_ = nullptr;
    QString activeKind_;
    QList<QToolButton*> kindButtons_;
    QStackedWidget* resultsStack_ = nullptr;
    ResultsGrid* gridView_ = nullptr;
    QAction* sortByNameAct_ = nullptr;
    QAction* sortByPathAct_ = nullptr;
    QAction* sortBySizeAct_ = nullptr;
    QAction* sortByDateModifiedAct_ = nullptr;
    QAction* sortAscendingAct_ = nullptr;
    QAction* sortDescendingAct_ = nullptr;
    QActionGroup* sortColumnActionGroup_ = nullptr;
    QActionGroup* sortOrderActionGroup_ = nullptr;

    QString activeSearchFilterId_;
    QString activeSearchFilterName_;
    QString activeSearchFilter_;
    bool liveStructuralRefreshDirty_ = false;
    bool liveMetadataRefreshDirty_ = false;
    bool matchPathEnabled_ = false;
    bool ignoreAccentsEnabled_ = false;
    bool matchCaseEnabled_ = false;
    bool matchWholeWordEnabled_ = false;
    bool regexEnabled_ = false;
    int lastSortSection_ = 0;
    // The last index-sortable sort indicator, restored when Extension/Type is clicked.
    int previousSortSection_ = 0;
    Qt::SortOrder previousSortOrder_ = Qt::AscendingOrder;
    // Last completed search, for the status bar (resultStatusValid_ is false after an error).
    bool resultStatusValid_ = false;
    double lastSearchElapsedMs_ = 0.0;

    int hoveredRow_ = -1;
};

#endif // KERYTHING_MAINWINDOW_H