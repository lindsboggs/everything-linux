// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#ifndef KERYTHING_PREFERENCES_H
#define KERYTHING_PREFERENCES_H

#include <QDateTime>
#include <QHash>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <Qt>
#include <vector>

#include "BlockDevice.h"
#include "IndexPolicy.h"

struct IndexedDevicePreference {
    QString deviceId;
    QString legacyDeviceId; // pre-filesystem-UUID snapshot key, for lazy migration
    bool enabled = false;

    QString displayName;
    QString fsType;
    QString uuid;
    QString partuuid;
    QString lastKnownDevNode;
    QString lastKnownPrimaryMountPoint;
    QStringList lastKnownMountPoints;

    bool scanWhenUnmounted = true;
    bool showOfflineResults = true;
    bool liveUpdatesEnabled = true;
    bool saveIndexToDisk = true;
    bool refreshOnStartup = true;

    QDateTime lastSeenAt;
    QDateTime lastIndexedAt;
};

struct SearchFilterPreference {
    QString id;
    QString name;
    QString macro;
    QString query;
};

struct BookmarkPreference {
    QString id, name, query, kind;
    int sortColumn = 0, sortOrder = 0;
    bool grid = false;
    int thumbnailSize = 128;
    QString filterId, filterName, filterQuery;
    // Added after the fields above so existing positional initializers keep
    // compiling; bookmarks saved before these existed read back the defaults.
    QString macro;          // short name that recalls the bookmark from the search box
    bool hasSearchOptions = false; // false: leave the window's current search options alone
    bool matchCase = false, matchPath = false, wholeWord = false, regex = false;
    bool ignoreAccents = false, searchContent = false;
    QByteArray columnState; // QHeaderView state; empty keeps the window's columns
};

struct WindowPreference {
    QByteArray geometry;
    QByteArray columns; // QHeaderView state: widths, order, visibility
    int sortColumn = 0;
    Qt::SortOrder sortOrder = Qt::AscendingOrder;
    bool grid = false;
    int thumbnailSize = 128;
};

class Preferences final {
public:
    Preferences();
    // For tests: preferences stored in an explicit INI file, never the user's config.
    explicit Preferences(const QString& iniFilePath);

    bool searchOption(const QString &name) const;
    void setSearchOption(const QString &name, bool value);
    IndexPolicy indexPolicy() const;
    void setIndexPolicy(const IndexPolicy &policy);

    // General
    [[nodiscard]] bool autoRefreshResultsForLiveUpdates() const;
    void setAutoRefreshResultsForLiveUpdates(bool enabled);

    // Windows
    [[nodiscard]] bool createNewWindowOnLaunch() const;
    void setCreateNewWindowOnLaunch(bool enabled);
    [[nodiscard]] bool carryFilterToNewWindows() const;
    void setCarryFilterToNewWindows(bool enabled);
    [[nodiscard]] bool carrySearchOptionsToNewWindows() const;
    void setCarrySearchOptionsToNewWindows(bool enabled);
    [[nodiscard]] bool carrySearchTextToNewWindows() const;
    void setCarrySearchTextToNewWindows(bool enabled);
    [[nodiscard]] bool carryResultSortingToNewWindows() const;
    void setCarryResultSortingToNewWindows(bool enabled);
    [[nodiscard]] bool carryWindowSizeAndColumnWidthsToNewWindows() const;
    void setCarryWindowSizeToNewWindows(bool enabled);

    WindowPreference windowState() const;
    void saveWindowState(const WindowPreference& state);

    // UI
    [[nodiscard]] bool showFiltersDropdown() const;
    void setShowFiltersDropdown(bool enabled);
    [[nodiscard]] int defaultSortColumn() const;
    void setDefaultSortColumn(int column);
    [[nodiscard]] Qt::SortOrder defaultSortOrder() const;
    void setDefaultSortOrder(Qt::SortOrder order);
    [[nodiscard]] bool sortDateDescendingFirst() const;
    void setSortDateDescendingFirst(bool enabled);
    [[nodiscard]] bool sortSizeDescendingFirst() const;
    void setSortSizeDescendingFirst(bool enabled);
    [[nodiscard]] bool showInFileManagerOnPathDoubleClick() const;
    void setShowInFileManagerOnPathDoubleClick(bool enabled);
    [[nodiscard]] bool showHighlightedSearchTerms() const;
    void setShowHighlightedSearchTerms(bool enabled);

    // Devices
    [[nodiscard]] bool hasAnyIndexedDevicePreferences() const;
    [[nodiscard]] bool isDeviceEnabled(const QString& deviceId) const;
    [[nodiscard]] std::vector<IndexedDevicePreference> indexedDevicePreferences() const;
    [[nodiscard]] std::optional<IndexedDevicePreference> indexedDevicePreference(const QString& deviceId) const;
    [[nodiscard]] bool initialDeviceSelectionCompleted() const;
    void setInitialDeviceSelectionCompleted(bool completed);

    void forgetDevice(const QString& deviceId);
    void setDeviceEnabled(const BlockDevice& blockDevice, bool enabled);
    void saveIndexedDevicePreference(const IndexedDevicePreference& preference);
    void updateKnownDevices(const std::vector<BlockDevice>& blockDevices);
    void markDeviceIndexed(const QString& deviceId);

    std::vector<BookmarkPreference> bookmarks() const;
    void saveBookmarks(const std::vector<BookmarkPreference>& bookmarks);

    // Search history (opt-in, off by default). Newest first, no duplicates.
    static constexpr qsizetype MaxSearchHistoryEntries = 50;
    [[nodiscard]] bool searchHistoryEnabled() const;
    void setSearchHistoryEnabled(bool enabled);
    [[nodiscard]] QStringList searchHistory() const;
    // Records a trimmed query; ignored while history is disabled or for empty text.
    // Returns true when the history changed.
    bool addSearchHistoryEntry(const QString& query);
    void clearSearchHistory();

    // Filters
    [[nodiscard]] std::vector<SearchFilterPreference> searchFilters() const;
    void saveSearchFilters(const std::vector<SearchFilterPreference>& filters);
    void restoreDefaultSearchFilters();
    static std::vector<SearchFilterPreference> defaultSearchFilters();

    // Each QSettings::sync() that has pending changes rewrites the whole file
    // (temp file + rename). Writes made while a Batch is open on this object
    // reach the file in one rewrite when the outermost Batch closes, and an
    // unchanged value is never written at all, so a no-op save writes nothing.
    class Batch {
    public:
        explicit Batch(Preferences& preferences) : preferences_(preferences) { ++preferences_.batchDepth_; }
        ~Batch() {
            if (--preferences_.batchDepth_ == 0) preferences_.commit();
        }
        Batch(const Batch&) = delete;
        Batch& operator=(const Batch&) = delete;

    private:
        Preferences& preferences_;
    };

private:
    // setValue() unless the stored value already reads back as `value`.
    void writeValue(const QString& key, const QVariant& value);
    void removeValue(const QString& key);
    // sync() pending changes, unless a Batch is open.
    void commit();
    int batchDepth_ = 0;
    bool dirty_ = false;

    void initialize();

    // Devices
    static QString displayNameForBlockDevice(const BlockDevice& blockDevice);
    static QString devicePreferenceKey(const QString& deviceId, const QString& key);

    [[nodiscard]] QStringList deviceIds() const;
    void setDeviceIds(const QStringList& ids);

    [[nodiscard]] IndexedDevicePreference loadDevicePreference(const QString& deviceId) const;
    void saveDevicePreference(const IndexedDevicePreference& preference);

    // Filters
    static QString searchFilterKey(const QString& filterId, const QString& key);

    void ensureDefaultSearchFilters();
    void migrateDefaultSearchFilters();

    QSettings settings_;
};

#endif // KERYTHING_PREFERENCES_H