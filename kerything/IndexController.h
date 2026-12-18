// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.
#ifndef KERYTHING_INDEXCONTROLLER_H
#define KERYTHING_INDEXCONTROLLER_H
#include "BlockDevice.h"
#include "IndexArrays.h"
#include "FileRecord.h"
#include "IndexPolicy.h"
#include "FilesystemConstants.h"
#include "IndexSummary.h"
#include "LiveUpdateEvent.h"
#include <QDateTime>
#include <QDir>
#include <QObject>
#include <QStringList>
#include <algorithm>
#include <atomic>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Copying a snapshot shares these immutable arrays, not millions of rows.
template <class T> class IndexSharedVector {
  public:
    std::shared_ptr<std::vector<T>> values = std::make_shared<std::vector<T>>();
    std::size_t size() const { return values->size(); }
    std::size_t capacity() const { return values->capacity(); }
    bool empty() const { return values->empty(); }
    const T *data() const { return values->data(); }
    const T &operator[](std::size_t i) const { return (*values)[i]; }
    auto begin() const { return values->cbegin(); }
    auto end() const { return values->cend(); }
    IndexSharedVector &operator=(std::vector<T> &&v) {
        values = std::make_shared<std::vector<T>>(std::move(v));
        return *this;
    }
};

class IndexController final : public QObject {
    Q_OBJECT
  public:
    explicit IndexController(QObject *parent = nullptr);
    struct SavedIndexInfo {
        bool available = false;
        qint64 sizeBytes = 0;
        QDateTime modifiedAt;
    };
    using SavedIndexInfoProvider = std::function<SavedIndexInfo(const QString &)>;
    void setSavedIndexInfoProvider(SavedIndexInfoProvider);
    void setIndexPolicy(const IndexPolicy &);
    struct TransparentStringHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
        std::size_t operator()(const std::string &s) const noexcept {
            return operator()(std::string_view(s));
        }
        std::size_t operator()(const char *s) const noexcept { return operator()(std::string_view(s)); }
    };
    struct TransparentStringEqual {
        using is_transparent = void;
        bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
    };
    using ExtensionSet = std::unordered_set<std::string, TransparentStringHash, TransparentStringEqual>;
#pragma pack(push, 1)
    // 30 bytes. Wide/long metadata uses sparse full-value exceptions; no
    // precision is lost. Parent indices are 24-bit with an all-ones root sentinel.
    struct ParentIndex24 {
        quint8 bytes[3] = {255, 255, 255};
        ParentIndex24 &operator=(quint32 v) {
            bytes[0] = v;
            bytes[1] = v >> 8;
            bytes[2] = v >> 16;
            return *this;
        }
        operator quint32() const {
            quint32 v = bytes[0] | (quint32(bytes[1]) << 8) | (quint32(bytes[2]) << 16);
            return v == 0xffffff ? 0xffffffff : v;
        }
    };
    struct CompactRecord {
        quint64 size = 0;
        quint32 fsIndex = 0, modificationTime = 0, nameOffset = 0, creationTime = 0;
        ParentIndex24 parentRecordIdx;
        quint8 nameLen = 0, namespaceIndex = 0, flags = 0;
    };
    struct WideRecordValues {
        quint32 row = 0;
        quint64 fsIndex = 0, modificationTime = 0;
        quint16 nameLen = 0, namespaceIndex = 0;
    };
#pragma pack(pop)
    static_assert(sizeof(CompactRecord) == 30);
    static_assert(sizeof(WideRecordValues) == 24);
    struct CompactRecordStore : IndexSharedArray<CompactRecord,IndexPages> {
        using IndexSharedArray<CompactRecord,IndexPages>::operator=;
        IndexSharedVector<WideRecordValues> wideValues;
        const WideRecordValues *wide(std::size_t row) const {
            auto it = std::lower_bound(wideValues.begin(), wideValues.end(), row,
                                       [](const auto &v, std::size_t i) { return v.row < i; });
            return it != wideValues.end() && it->row == row ? &*it : nullptr;
        }
        quint64 fsIndexAt(std::size_t row) const {
            auto v = (*values)[row].fsIndex;
            if (v != 0xffffffff)
                return v;
            auto w = wide(row);
            return w ? w->fsIndex : v;
        }
        quint64 modificationTimeAt(std::size_t row) const {
            auto v = (*values)[row].modificationTime;
            if (v != 0xffffffff)
                return v;
            auto w = wide(row);
            return w ? w->modificationTime : v;
        }
        quint16 nameLengthAt(std::size_t row) const {
            auto v = (*values)[row].nameLen;
            if (v != 255)
                return v;
            auto w = wide(row);
            return w ? w->nameLen : v;
        }
        quint16 namespaceIndexAt(std::size_t row) const {
            auto v = (*values)[row].namespaceIndex;
            if (v != 255)
                return v;
            auto w = wide(row);
            return w ? w->namespaceIndex : v;
        }
        FileRecord operator[](std::size_t i) const {
            const auto &c = (*values)[i];
            FileRecord f{};
            f.fsIndex = fsIndexAt(i);
            f.parentRecordIdx = c.parentRecordIdx;
            f.parentFsIndex = c.parentRecordIdx < size() ? fsIndexAt(c.parentRecordIdx)
                                                         : (c.flags & 0x20 ? 256 : f.fsIndex);
            f.size = c.size;
            f.modificationTime = modificationTimeAt(i);
            f.creationTime = c.creationTime;
            f.nameOffset = c.nameOffset;
            f.nameLen = nameLengthAt(i);
            f.flags = c.flags & 0x1f;
            return f;
        }
        struct Iterator {
            const CompactRecordStore *store;
            std::size_t i;
            FileRecord operator*() const { return (*store)[i]; }
            Iterator &operator++() {
                ++i;
                return *this;
            }
            bool operator!=(const Iterator &b) const { return i != b.i; }
        };
        Iterator begin() const { return {this, 0}; }
        Iterator end() const { return {this, size()}; }
    };
    static constexpr uint8_t RecordHandleNoMountPoint = std::numeric_limits<uint8_t>::max();
    struct DeviceIndex {
        quint64 indexId = 0, generation = 0, contentRevision = 0;
        QString deviceId, devNode, fsType, label;
        bool isReady = false, mounted = false, showOfflineResults = true;
        IndexStaleReason staleReasons = IndexStaleReason::None;
        QStringList mountPoints;
        QString primaryMountPoint;
        std::vector<BlockDeviceMountInfo> mounts;
        // Most recent non-empty mount geometry. Exclusions and NTFS system
        // folders are mount-relative, so an unplugged drive keeps evaluating
        // them against where it was last mounted, not against bare
        // filesystem-relative paths (where "/tmp" would match the drive's own /tmp).
        QStringList lastKnownMountPoints;
        QString lastKnownPrimaryMountPoint;
        std::vector<BlockDeviceMountInfo> lastKnownMounts;
        qint64 lastIndexedTime = 0, lastUpdatedTime = 0;
        CompactRecordStore fileRecords;
        IndexSharedVector<char> stringPool;
        IndexSharedArray<uint32_t,IndexSequence> nameOrder, inodeOrder, entryOrder, sizeOrder, modifiedOrder;
        IndexSharedVector<char> nameTail;
        size_t namePoolSize() const { return stringPool.size()+nameTail.size(); }
        const char* nameData(size_t offset) const { return offset<stringPool.size()?stringPool.data()+offset:nameTail.data()+offset-stringPool.size(); }
        std::vector<quint64> indexedFsNamespaces;
        // Legacy fields left empty; namespaces are dictionary-coded in records.
        std::vector<FileRecordNamespace> fileRecordNamespaces;
        std::vector<uint64_t> deletedRecordBits;
        // View-only state, shared by immutable publications and never persisted.
        IndexSharedArray<uint64_t, IndexPages> hiddenRecordBits;
        // Only present when one record is visible through some mount points but
        // not others (bind mounts, multi-mounted filesystems). Index = policy
        // mount point index; a set bit hides that (record, mount) result.
        std::vector<IndexSharedArray<uint64_t, IndexPages>> mountHiddenBits;
        bool usesLastKnownMounts() const { return mountPoints.isEmpty() && !lastKnownMountPoints.isEmpty(); }
        const QStringList &policyMountPoints() const {
            return usesLastKnownMounts() ? lastKnownMountPoints : mountPoints;
        }
        const QString &policyPrimaryMountPoint() const {
            return usesLastKnownMounts() ? lastKnownPrimaryMountPoint : primaryMountPoint;
        }
        const std::vector<BlockDeviceMountInfo> &policyMounts() const {
            return usesLastKnownMounts() ? lastKnownMounts : mounts;
        }
        void rememberMountGeometry() {
            if (mountPoints.isEmpty())
                return;
            lastKnownMountPoints = mountPoints;
            lastKnownPrimaryMountPoint = primaryMountPoint;
            lastKnownMounts = mounts;
        }
        // An unmounted device has no current mount points, only last-known
        // ones: results show one offline row per record (never one per former
        // mount point) while exclusions keep matching where it was mounted.
        void moveMountGeometryToLastKnownIfOffline() {
            if (mounted)
                return;
            rememberMountGeometry();
            mountPoints.clear();
            primaryMountPoint.clear();
            mounts.clear();
        }
        bool policyMountCanExposeRecord(uint32_t r, int policyMountIndex) const;
        QString policyMountedPath(int policyMountIndex, const std::string &relativePath) const;
        template <class Fn> void forEachPolicyMountPointForRecord(uint32_t r, Fn &&fn) const {
            const auto count = std::min<int>(policyMountPoints().size(), 255);
            for (int i = 0; i < count; ++i)
                if (!usesNamespaceAwareMountExpansion() || policyMountCanExposeRecord(r, i))
                    fn(i);
        }
        bool isSearchable() const { return mounted || showOfflineResults; }
        bool isBtrfs() const { return fsType.compare(QStringLiteral("btrfs"), Qt::CaseInsensitive) == 0; }
        bool hasFileRecordNamespaces() const { return indexedFsNamespaces.size() > 1; }
        bool usesNamespaceAwareMountExpansion() const { return isBtrfs() && hasFileRecordNamespaces(); }
        bool hasIndexedFsNamespace(quint64 ns) const {
            return std::find(indexedFsNamespaces.begin(), indexedFsNamespaces.end(), ns) !=
                   indexedFsNamespaces.end();
        }
        FileRecordNamespace namespaceForRecord(uint32_t i) const;
        bool isDeletedRecord(uint32_t i) const {
            return i >= fileRecords.size() ||
                   (i / 64 < deletedRecordBits.size() && (deletedRecordBits[i / 64] & (1ull << (i % 64))));
        }
        bool isHiddenRecord(uint32_t i) const {
            return i / 64 < hiddenRecordBits.size() && (hiddenRecordBits[i / 64] & (1ull << (i % 64)));
        }
        // Visibility of one result coordinate. Mount indexes outside the
        // per-mount bitsets (including NoMountPoint) use the record-level bit.
        bool isHiddenOnMount(uint32_t i, int mount) const {
            if (isHiddenRecord(i))
                return true;
            if (mount < 0 || std::size_t(mount) >= mountHiddenBits.size() || mountPoints.isEmpty())
                return false;
            const auto &bits = mountHiddenBits[std::size_t(mount)];
            return i / 64 < bits.size() && (bits[i / 64] & (1ull << (i % 64)));
        }
        bool isFilesystemRootRecord(uint32_t i) const;
        bool isBtrfsNamespaceRootRecord(uint32_t i) const { return isBtrfs() && isFilesystemRootRecord(i); }
        std::string_view recordName(uint32_t i) const;
        std::string lowercaseRecordName(uint32_t i) const;
        std::string getFullPath(uint32_t i) const;
        int mountInfoIndexForMountPointIndex(int i) const;
        bool mountCanExposeRecord(uint32_t r, int m) const;
        QString mountedPathForMountPointIndex(int i, const std::string &p) const;
        template <class Fn> void forEachVisibleMountPointForRecord(uint32_t r, Fn &&fn) const {
            for (int i = 0; i < std::min<int>(mountPoints.size(), 255); ++i)
                if (!usesNamespaceAwareMountExpansion() ||
                    mountCanExposeRecord(r, mountInfoIndexForMountPointIndex(i)))
                    fn(i);
        }
        // Result coordinates for one valid record: the mount indexes that both
        // expose it and do not hide it by policy (NoMountPoint when unmounted).
        template <class Fn> void forEachResultMountForRecord(uint32_t r, Fn &&fn) const {
            if (isDeletedRecord(r) || isHiddenRecord(r))
                return;
            if (mountPoints.empty()) {
                fn(int(RecordHandleNoMountPoint));
                return;
            }
            forEachVisibleMountPointForRecord(r, [&](int m) {
                if (!isHiddenOnMount(r, m))
                    fn(m);
            });
        }
        std::size_t mountedResultMultiplicity(uint32_t r) const {
            std::size_t n = 0;
            forEachResultMountForRecord(r, [&](int) { ++n; });
            return n;
        }
        // Compatibility builders: scanners are staged; setReadyState builds the compact core.
        void buildLowercaseStringPool() {}
        void sortByNameAscendingParallel() {}
        void resolveParentPointers() {}
        void buildTrigramIndexParallel() {}
        void buildBigramIndexParallel() {}
        void buildExtensionIndex() {}
    };
    struct RecordHandle {
        static constexpr uint16_t MaxIndexId = std::numeric_limits<uint16_t>::max();
        static constexpr uint8_t NoMountPoint = RecordHandleNoMountPoint;
        static constexpr uint8_t MaxMountPointIdx = NoMountPoint - 1;

        uint32_t recordIdx = 0;
        uint16_t indexId = 0;
        uint32_t generation = 0; // Live rows keep their identity; only full scans advance it.

        // Index into DeviceIndex::mountPoints.
        // NoMountPoint means no current mount point is available.
        uint8_t mountPointIdx = NoMountPoint;
    };

    static_assert(sizeof(RecordHandle) == 16);

    struct SortScratch {
        std::vector<uint32_t> resultsOrder;
        std::vector<RecordHandle> sortedResults;
        std::vector<quint64> numericKeys;

        void clearAndRelease() {
            std::vector<uint32_t>{}.swap(resultsOrder);
            std::vector<RecordHandle>{}.swap(sortedResults);
            std::vector<quint64>{}.swap(numericKeys);
        }
    };

    struct ParsedSearchQuery {
        std::vector<std::string> keywords;
        std::vector<std::string> phrases;
        ExtensionSet extensions;

        struct UInt64Range {
            std::optional<quint64> min;
            std::optional<quint64> max;
        };

        struct Int64HalfOpenRange {
            std::optional<qint64> minInclusive;
            std::optional<qint64> maxExclusive;
        };

        std::vector<UInt64Range> sizeFilters;
        std::vector<Int64HalfOpenRange> modifiedTimeFilters;

        bool invalidStructuredFilter = false;
        bool foldersOnly = false;
        bool filesOnly = false;
    };

    enum class SearchQueryParseMode : uint8_t { Normal, Regex };

    struct SearchOptions {
        bool matchCase = false;
        bool matchWholeWord = false;
        bool useRegex = false;
        bool matchPath = false;
        bool ignoreAccents = false;
        bool searchContent = false;
        bool includeHidden = true;
        bool includeSystem = true;
        QStringList excludedFolders;
        QStringList systemFolders;
        std::unordered_map<std::string, std::string> macros;
        bool operator==(const SearchOptions &) const = default;
    };

    struct SearchDiagnostics {
        std::size_t devicesSearched = 0;

        std::size_t bigramSourcesUsed = 0;
        std::size_t trigramSourcesUsed = 0;

        bool hasExtensionFilter = false;
        std::size_t extensionSourcesUsed = 0;
        std::size_t extensionSourcesSkipped = 0;

        std::size_t extensionSourceRawCandidateCount = 0;
        std::size_t extensionSourceSkippedRawCandidateCount = 0;
        std::size_t extensionSourceDedupCandidateCount = 0;

        std::size_t candidateCountBeforeRefine = 0;
        std::size_t refinementChecks = 0;
        std::size_t resultCount = 0;
        std::size_t linearScanDevices = 0;
        std::size_t emptyPostingListSkips = 0;
    };

    struct RegexSearchResult {
        std::vector<RecordHandle> records;
        std::optional<QString> errorText;
    };

    struct LiveUpdateApplyResult {
        qsizetype metadataChanged = 0;
        qsizetype upserted = 0;
        qsizetype deleted = 0;
        qsizetype needsRescan = 0;
        qsizetype unsupported = 0;
        qsizetype missingDevice = 0;
        qsizetype missingInode = 0;
        qsizetype missingParent = 0;
        // Missing-parent entries given up on (retry limit or retry cap reached):
        // the index no longer matches the drive for them.
        qsizetype droppedMissingParent = 0;
        qsizetype missingEntry = 0;
        qsizetype ignoredUnindexedNamespace = 0;
    };

    struct SearchWorld;
    class SearchResultSet {
      public:
        std::size_t size() const { return selected_ ? selectedSize_ : (order_ ? order_->size() : 0); }
        bool empty() const { return size() == 0; }
        RecordHandle at(std::size_t row) const;
        RecordHandle operator[](std::size_t row) const { return at(row); }
        int rowForHandle(const RecordHandle &) const;
        bool sameRows(const SearchResultSet&) const;
        bool cancelled = false;
        bool incremental = false;
        size_t changedEntriesChecked = 0;
        std::optional<QString> errorText;
        template <class Fn>
        auto withDeviceIndex(const RecordHandle &h, Fn &&fn) const
            -> std::invoke_result_t<Fn, const DeviceIndex *> {
            auto d = deviceForHandle(h);
            if (!d)
                return std::invoke_result_t<Fn, const DeviceIndex *>{};
            return std::forward<Fn>(fn)(d);
        }

      private:
        friend class IndexController;
        const DeviceIndex *deviceForHandle(const RecordHandle &) const;
        std::shared_ptr<const SearchWorld> world_;
        std::shared_ptr<const IndexSequence<uint32_t>> order_;
        std::shared_ptr<uint32_t[]> selected_;
        std::size_t selectedSize_ = 0;
        bool descending_ = false;
        bool limited_ = false; // count:N truncated this result
        int column_ = 0;
        std::string query_;
        SearchOptions options_;
        std::vector<std::pair<std::optional<qint64>,std::optional<qint64>>> dateRanges_;
    };
    using SearchResultPtr = std::shared_ptr<const SearchResultSet>;
    SearchResultPtr searchSortedSimple(const std::string &, const SearchOptions &, int, Qt::SortOrder,
                                      std::shared_ptr<std::atomic_bool>) const;
    SearchResultPtr searchSorted(const std::string &, const SearchOptions &, int column, Qt::SortOrder,
                                 std::shared_ptr<std::atomic_bool> cancelled = {},
                                 SearchResultPtr previous = {}) const;
    SearchResultPtr patchLiveResults(std::shared_ptr<SearchResultSet>, const SearchResultPtr &,
        const std::vector<std::pair<size_t,uint32_t>> &, const std::function<bool(uint32_t)> &) const;
    // One call for a worker to build + publish staging; compatibility builder sequence works too.
    bool finalizeScan(quint32 requestId);
    struct CoreSnapshot : DeviceIndex {};
    const DeviceIndex *deviceIndex(quint64 indexId) const;

    quint64 addDevice(const QString &deviceId, const QString &devNode, const QString &fsType,
                      const QString &label, const QStringList &mountPoints, const QString &primaryMountPoint,
                      const std::vector<BlockDeviceMountInfo> &mounts, quint32 requestId);
    void removeDeviceByIndexId(quint64 indexId);
    bool removeDeviceByDeviceId(const QString &deviceId);
    bool removeDeviceByRequestId(quint32 requestId);
    void appendDeviceFileRecordsByRequestId(quint32 requestId, const std::vector<FileRecord> &records);
    void appendDeviceFileRecordNamespacesByRequestId(quint32 requestId,
                                                     const std::vector<FileRecordNamespace> &namespaces);
    void appendDeviceStringPoolByRequestId(quint32 requestId, QByteArrayView stringPool);
    bool validateScanSidecarsByRequestId(quint32 requestId, QString *errorText = nullptr);
    bool removeRequestId(quint32 requestId);
    bool updateDeviceRuntimeStateByDeviceId(const QString &deviceId, bool mounted, bool showOfflineResults,
                                            const QStringList &mountPoints = {},
                                            const QString &primaryMountPoint = {},
                                            const std::vector<BlockDeviceMountInfo> &mounts = {},
                                            const QString &devNode = {}, const QString &fsType = {},
                                            const QString &label = {});
    std::vector<RecordHandle> performTrigramSearch(const std::string &query, SearchOptions options,
                                                   SearchDiagnostics *diagnostics = nullptr);
    RegexSearchResult performRegexSearchWithError(const std::string &query, SearchOptions options,
                                                  SearchDiagnostics *diagnostics = nullptr);
    [[nodiscard]] std::optional<QString> validateRegexSearchQuery(const std::string &query,
                                                                  SearchOptions options) const;
    std::vector<RecordHandle> sortSearchResults(std::vector<RecordHandle> results, int column,
                                                Qt::SortOrder sortOrder) const;
    std::vector<RecordHandle> sortSearchResults(std::vector<RecordHandle> results, int column,
                                                Qt::SortOrder sortOrder, SortScratch &scratch) const;
    void resolveParentPointersByRequestId(quint32 requestId);
    void buildLowercaseStringPoolByRequestId(quint32 requestId);
    void sortByNameAscendingParallelByRequestId(quint32 requestId);
    void buildTrigramIndexParallelByRequestId(quint32 requestId);
    void buildBigramIndexParallelByRequestId(quint32 requestId);
    void buildExtensionIndexByRequestId(quint32 requestId);
    void setReadyState(quint32 requestId, bool isReady);
    bool setStaleReasonsByDeviceId(const QString &deviceId, IndexStaleReason reasons);
    bool addStaleReasonByDeviceId(const QString &deviceId, IndexStaleReason reason);
    bool clearStaleReasonByDeviceId(const QString &deviceId, IndexStaleReason reason);
    bool markStaleByDeviceId(const QString &deviceId, bool stale = true);
    bool markUpdatedByDeviceId(const QString &deviceId, qint64 updateTime = 0);
    [[nodiscard]] bool hasStaleIndexes() const;
    [[nodiscard]] QStringList staleDeviceIds() const;
    [[nodiscard]] std::optional<CoreSnapshot> coreSnapshotForDeviceId(const QString &deviceId) const;
    bool addDeviceFromCoreSnapshot(CoreSnapshot snapshot);
    bool addDevicesFromCoreSnapshots(std::vector<CoreSnapshot> snapshots);
    SearchResultPtr refreshResultMetadata(const SearchResultPtr&) const;
    [[nodiscard]] QString memoryStatsText() const;
    [[nodiscard]] std::vector<IndexSummary> indexSummaries() const;
    LiveUpdateApplyResult applyLiveUpdateOperations(const QString &deviceId,
                                                    const std::vector<LiveUpdateOperation> &operations, bool native = false);

    template <typename Fn>
    auto withDeviceIndexRead(quint64 id, Fn &&fn) const -> std::invoke_result_t<Fn, const DeviceIndex *> {
        auto device = sharedDeviceIndex(id);
        if (!device)
            return std::invoke_result_t<Fn, const DeviceIndex *>{};
        return std::forward<Fn>(fn)(device.get());
    }
    static bool contains(std::string_view haystack, std::string_view needle);
    static ParsedSearchQuery parseSearchQuery(std::string_view query,
                                              SearchQueryParseMode mode = SearchQueryParseMode::Normal);
    static std::string normalizeExtensionToken(std::string_view extension);
    static std::string_view finalExtension(std::string_view name);
    static bool matchesFileExtensionFilter(const FileRecord &, std::string_view, const ExtensionSet &);
    std::size_t maxSearchResultCount() const;
    // Opaque identity of the current publication; compare two to detect a change.
    std::shared_ptr<const void> worldSnapshot() const;
  Q_SIGNALS:
    void deviceRemoved(quint64 indexId);
    // Stale-reason or last-updated edits that arrived while a long publication
    // held the lock have now been applied (emitted from the publishing thread).
    void deferredMetadataApplied();

  private:
    // Small per-device metadata edits (stale reasons, last-updated time) from
    // the GUI thread never wait behind a long publication: when the lock is
    // busy they are queued and the holder applies them, in order, before it
    // releases the lock. Same result as blocking until the holder finishes.
    struct MetadataEdit {
        QString deviceId;
        quint32 setReasons = 0;
        quint32 clearReasons = 0;
        std::optional<qint64> lastUpdatedTime;
    };
    // Holds publicationMutex_; on release it applies queued metadata edits.
    class PublicationLock {
      public:
        explicit PublicationLock(IndexController &controller) : controller_(controller) {
            controller_.publicationMutex_.lock();
        }
        ~PublicationLock() { controller_.releasePublication(true); }
        PublicationLock(const PublicationLock &) = delete;
        PublicationLock &operator=(const PublicationLock &) = delete;

      private:
        IndexController &controller_;
    };
    bool editDeviceMetadata(MetadataEdit edit);
    // Caller holds publicationMutex_. Returns the number of edits drained.
    std::size_t applyPendingMetadataEditsLocked();
    // Drains queued edits, then unlocks publicationMutex_.
    void releasePublication(bool notifyDeferred);
    std::mutex metadataEditMutex_;
    std::vector<MetadataEdit> pendingMetadataEdits_;

    struct Staging;
    std::shared_ptr<Staging> stagingForRequest(quint32) const;
    std::shared_ptr<const DeviceIndex> sharedDeviceIndex(quint64) const;
    bool publishDevice(std::shared_ptr<const DeviceIndex>, const std::shared_ptr<const DeviceIndex> &expected,
                       bool runtimeOnly = false);
    static std::shared_ptr<const SearchWorld> buildWorld(std::vector<std::shared_ptr<const DeviceIndex>>,
                                                        const IndexPolicy & = {});
    IndexPolicy currentIndexPolicy() const;
    static void buildCompact(Staging &);
    static void buildLiveLookups(DeviceIndex&);
    static void updatePolicyVisibility(DeviceIndex &, const IndexPolicy &);
    LiveUpdateApplyResult applyLiveUpdateOperationsLocked(const QString&,const std::vector<LiveUpdateOperation>&);
    // Guarded by replayMutex_, so scan start (GUI thread) never waits for a
    // long publication that holds publicationMutex_.
    std::unordered_map<QString,std::vector<LiveUpdateOperation>> nativeScanReplay_;
    mutable std::mutex replayMutex_;
    // Identities handed to saved indexes that are still being installed, so a
    // scan starting meanwhile reuses them instead of allocating a duplicate.
    std::unordered_map<QString, std::pair<quint64, quint64>> loadingIndexIds_;
    std::unordered_map<QString,std::vector<LiveUpdateOperation>> parentRetries_;
    IndexPolicy indexPolicy_;
    mutable std::shared_mutex indexMutex_;
    mutable std::mutex publicationMutex_;
    std::unordered_map<quint32, std::shared_ptr<Staging>> staging_;
    std::shared_ptr<const SearchWorld> world_;
    quint64 nextIndexId_ = 1;
    SavedIndexInfoProvider savedIndexInfoProvider_;
};
#endif
