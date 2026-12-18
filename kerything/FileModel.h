// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.

#ifndef KERYTHING_FILEMODEL_H
#define KERYTHING_FILEMODEL_H

#include <QAbstractTableModel>
#include <QItemSelection>
#include <QHash>
#include <vector>

#include "AppController.h"
#include "PreviewMetadata.h"

/**
 * @brief The FileModel class provides a custom table model for displaying NTFS search results.
 *
 * Rows resolve lazily through an immutable shared search result. Metadata and
 * ordering stay in the search core rather than being copied into GUI rows.
 */
class FileModel : public QAbstractTableModel {
    Q_OBJECT

public:
    static constexpr int HighlightTermsRole = Qt::UserRole + 100;
    static constexpr int HighlightMatchCaseRole = Qt::UserRole + 101;
    static constexpr int HighlightMatchWholeWordRole = Qt::UserRole + 102;
    static constexpr int HighlightUseRegexRole = Qt::UserRole + 103;

    explicit FileModel(AppController* controller, QObject *parent = nullptr);

    /**
     * @brief Configures the search highlight terms and their display options for the model.
     *
     * This method updates the internal state of the model with the provided search highlight terms,
     * whether highlighting is enabled, and whether the search is case-sensitive. If the new state
     * differs from the current state, it triggers the `dataChanged` signal to notify the view to refresh
     * the display of highlighted terms in the "Name" column.
     *
     * @param terms A list of search terms to highlight. Empty or duplicate terms are removed, and
     *              each term is stripped of surrounding whitespace.
     * @param enabled A boolean indicating whether highlighting of search terms is enabled or disabled.
     * @param matchCase A boolean indicating whether the search highlighting should be case-sensitive.
     * @param matchWholeWord A boolean indicating whether the search highlighting should match whole words only.
     */
    void setSearchHighlightTerms(
        QStringList terms,
        bool enabled,
        bool matchCase = false,
        bool matchWholeWord = false,
        bool useRegex = false
    );

    /**
     * @brief Updates the model with a new set of search results.
     * @param newResults A vector of record handles pointing into the database.
     */
    void setSearchResults(std::vector<IndexController::RecordHandle> newResults);
    void setSearchResultSet(IndexController::SearchResultPtr results, bool metadataOnly = false);
    bool refreshResultMetadata();
    IndexController::SearchResultPtr searchResultSet() const { return resultSet_; }
    struct RecordIdentity {
        IndexController::RecordHandle handle;
        QString deviceId,name,mount;
        quint64 inode=0,fsNamespace=0,parentInode=0,parentFsNamespace=0;
        // Captured by handleIdentityForRow(): no name/mount/parent, so it can
        // only be found again through its handle (not after a full rescan).
        bool handleOnly=false;
    };
    std::optional<RecordIdentity> recordIdentityForRow(int) const;
    // Cheap identity for huge selections: handle, inode and namespace only.
    std::optional<RecordIdentity> handleIdentityForRow(int) const;
    int rowForIdentity(const RecordIdentity&) const;
    // rowForIdentity() for many identities in O(identities + rows): the O(1)
    // handle fast path first, then one scan for identities whose handles moved
    // to a new index generation (rescan). Same result as calling rowForIdentity()
    // on each; -1 where nothing matches. Above LargeSelectionRows identities the
    // handle lookups are one pass over the rows instead of one ordered binary
    // search each (identical result); handleOnly identities whose handle is gone
    // resolve to -1.
    std::vector<int> rowsForIdentities(const std::vector<RecordIdentity>&) const;
    // A selection larger than this is captured with handleIdentityForRow(),
    // so a live refresh never builds name/path strings for every selected row.
    // Live updates keep handles, so such a selection is still restored exactly;
    // only a full rescan of its drive (new index generation) drops it.
    static constexpr std::size_t LargeSelectionRows = 4096;

    /**
     * @brief Compatibility helper for callers supplying explicit handles.
     * Normal GUI searches install a shared result through setSearchResultSet().
     */
    void setSortedSearchResults(
        std::vector<IndexController::RecordHandle> newResults,
        int column,
        Qt::SortOrder order = Qt::AscendingOrder
    );

    /**
     * @brief Notifies the view that the data in the specified rows has changed.
     *
     * This method emits the `dataChanged` signal for the given range of rows,
     * ensuring the view updates the display for those rows. The method also
     * ensures that the range indices are clamped to valid bounds and that
     * notifications are only sent for meaningful ranges.
     *
     * @param firstRow The index of the first row to mark as changed.
     * @param lastRow The index of the last row to mark as changed.
     */
    void notifyRowsDataChanged(int firstRow, int lastRow);

    /**
     * @brief Releases reusable sort scratch buffers retained for large result sets.
     *
     * Useful after rescans or device removals, where the maximum possible result
     * count may have permanently decreased.
     */
    void trimSortScratch();

    /**
     * @brief Returns debug memory statistics for currently retained model buffers.
     */
    [[nodiscard]] QString memoryStatsText() const;

    /**
     * @brief Requests a new off-thread query in the specified sort order.
     * The model does not sort or materialize its shared rows on the GUI thread.
     */
    void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override;

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override;

    /**
     * @brief Returns the labels for the table headers.
     */
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;

    /**
     * @brief Provides data for the view, including text display and file/folder icons.
     */
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    bool setData(const QModelIndex& index, const QVariant& value, int role) override;

    /**
     * @brief Resolves a model row to a local file URL if the result is currently mounted.
     */
    [[nodiscard]] std::optional<QUrl> localUrlForRow(int row) const;

    /**
     * @brief Returns true if the row currently resolves to a mounted local path.
     */
    [[nodiscard]] bool isMountedRow(int row) const;

    /**
     * @brief Counts how many of the given rows currently resolve to mounted local paths.
     */
    [[nodiscard]] qsizetype mountedRowCount(const QModelIndexList& rows) const;

    /**
     * @brief Returns indexed metadata for the selected row for use by the preview pane.
     */
    [[nodiscard]] std::optional<PreviewMetadata> previewMetadataForRow(int row) const;

    /**
     * @brief Raw indexed metadata for one row, for exporters and status text.
     *
     * Dates are Unix seconds; creationTime is 0 when the filesystem has none.
     * folder is the mounted parent path, or "Volume:/path" for an offline row.
     */
    struct RowInfo {
        QString name;
        QString folder;
        QString fullPath;
        quint64 size = 0;
        quint64 modificationTime = 0;
        quint64 creationTime = 0;
        bool isDirectory = false;
        bool isSymlink = false;
        bool isHidden = false;
        bool isSystem = false;
        bool isReadOnly = false;
        bool mounted = false;
    };
    [[nodiscard]] std::optional<RowInfo> rowInfo(int row) const;

    /**
     * @brief Counts and sizes for a selection (status bar). Rows are deduplicated,
     * so a QModelIndexList holding several columns per row counts each row once.
     * totalFileBytes sums regular files only; folders have no indexed size.
     */
    struct SelectionStats {
        qsizetype files = 0;
        qsizetype folders = 0;
        quint64 totalFileBytes = 0;
    };
    [[nodiscard]] SelectionStats selectionStats(const QModelIndexList& indexes) const;
    [[nodiscard]] SelectionStats selectionStats(const std::vector<int>& rows) const;
    // Straight from selection ranges, for huge selections: no per-row list is built.
    [[nodiscard]] SelectionStats selectionStats(const QItemSelection& selection) const;

    /**
     * @brief Text for the Extension column: the lowercase suffix after the last
     * dot. Empty for folders, dotfiles such as ".bashrc", and names ending in a dot.
     */
    [[nodiscard]] static QString extensionForName(QStringView name, bool isDirectory);

    /**
     * @brief Text for the Type column: the MIME comment for the name's extension
     * (extension glob only; the file is never opened). "Folder" for folders,
     * "File" for names with no extension, "XYZ File" for an unknown extension.
     * Results are cached per extension, so repeated rows cost one hash lookup.
     */
    [[nodiscard]] QString typeForName(QStringView name, bool isDirectory) const;

    /**
     * @brief Returns the stable search-result handle for a model row.
     */
    [[nodiscard]] std::optional<IndexController::RecordHandle> recordHandleForRow(int row) const;

    /**
     * @brief Finds the current row for a previously captured search-result handle.
     */
    [[nodiscard]] int rowForRecordHandle(const IndexController::RecordHandle& handle) const;

    /**
     * @brief Returns the raw database index for a given model row.
     * Useful for looking up full file details when an item is clicked/opened.
     */
    uint32_t getRecordIndex(int row) const;

    /**
     * @brief Returns the item flags for a given index.
     * In addition to default flags, we enable Drag support for valid items.
     */
    Qt::ItemFlags flags(const QModelIndex &index) const override;

    /**
     * @brief Returns the MIME types supported by this model for drag-and-drop.
     * We use text/uri-list which is the standard format for file transfers on Linux.
     */
    QStringList mimeTypes() const override;

    /**
     * @brief Packages the data for the selected rows into a QMimeData object.
     * This is called by the view when a drag operation begins.
     */
    QMimeData *mimeData(const QModelIndexList &indexes) const override;

Q_SIGNALS:
    void renameRequested(int row, QString name);
    void resultsPublished();
    void searchSortRequested(int column, Qt::SortOrder order);

private:
    friend class FileOperations;
    [[nodiscard]] std::size_t resultSize() const;
    [[nodiscard]] IndexController::RecordHandle resultAt(std::size_t row) const;
    void trimSearchResultsOverCapacity();
    void accumulateSelectionStats(SelectionStats& stats, int row) const;
    // rowsForIdentities() without the large-selection pass.
    std::vector<int> rowsForIdentitiesBySearch(const std::vector<RecordIdentity>&) const;
    template<typename Fn>
    auto withResultDevice(const IndexController::RecordHandle& handle, Fn&& fn) const
        -> std::invoke_result_t<Fn, const IndexController::DeviceIndex*> {
        if (resultSet_) return resultSet_->withDeviceIndex(handle, std::forward<Fn>(fn));
        return controller_->indexController()->withDeviceIndexRead(handle.indexId, std::forward<Fn>(fn));
    }

    AppController* controller_ = nullptr;
    std::vector<IndexController::RecordHandle> searchResults_; // compatibility for callers supplying handles
    IndexController::SearchResultPtr resultSet_;
    IndexController::SortScratch sortScratch_;
    QStringList searchHighlightTerms_;
    bool searchHighlightTermsEnabled_ = true;
    bool searchHighlightMatchCase_ = false;
    bool searchHighlightMatchWholeWord_ = false;
    bool searchHighlightUseRegex_ = false;
    // Extension (lowercase, up to two dotted parts) -> Type column text.
    mutable QHash<QString, QString> typeTextCache_;
};

#endif //KERYTHING_FILEMODEL_H