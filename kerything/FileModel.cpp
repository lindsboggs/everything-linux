// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.

#include <execution>
#include <algorithm>
#include <iterator>
#include <string>
#include <unordered_map>
#include <QBuffer>
#include <QColor>
#include <QDir>
#include <QHash>
#include <QIcon>
#include <QMimeData>
#include <QMimeDatabase>
#include <QMimeType>
#include <QSet>
#include <QUrl>
#include "FileModel.h"

#include "AppController.h"
#include "GuiUtils.h"
#include "SearchResultColumns.h"

#include "IndexController.h"
#include "FilesystemConstants.h"
#include "LiveUpdateEvent.h"

namespace {
    // Lossless for non-UTF-8 names (matches live-update and file-operation names).
    QString recordNameString(std::string_view name) {
        return liveUpdateNameFromBytes(name.data(), qsizetype(name.size()));
    }

    constexpr uint8_t NoMountPoint = IndexController::RecordHandle::NoMountPoint;

    bool hasMountedPath(
        const IndexController::DeviceIndex& deviceIndex,
        const IndexController::RecordHandle& handle
    ) {
        return deviceIndex.mounted && handle.mountPointIdx != NoMountPoint &&
               handle.mountPointIdx < static_cast<uint8_t>(deviceIndex.mountPoints.size());
    }

    QString displayVolumeName(const IndexController::DeviceIndex& deviceIndex) {
        QString label = deviceIndex.label.trimmed();
        if (!label.isEmpty() && label != QStringLiteral("TODO")) {
            return label;
        }

        QString deviceId = deviceIndex.deviceId.trimmed();
        if (!deviceId.isEmpty()) {
            static constexpr qsizetype MaxDeviceIdDisplayLength = 24;

            if (deviceId.size() <= MaxDeviceIdDisplayLength) {
                return deviceId;
            }

            return deviceId.left(MaxDeviceIdDisplayLength - 1) + QStringLiteral("…");
        }

        QString devNode = deviceIndex.devNode.trimmed();
        if (!devNode.isEmpty()) {
            return devNode;
        }

        return QStringLiteral("Unmounted volume");
    }

    QString mountedPathForHandle(
        const IndexController::DeviceIndex& deviceIndex,
        const IndexController::RecordHandle& handle,
        const std::string& filesystemPath
    ) {
        const QString relativePath = QDir::cleanPath(QString::fromStdString(filesystemPath));

        if (!hasMountedPath(deviceIndex, handle)) {
            const QString volumeName = displayVolumeName(deviceIndex);

            if (relativePath == QStringLiteral("/")) {
                return volumeName + QStringLiteral(":/");
            }

            return volumeName + QStringLiteral(":") + relativePath;
        }

        return deviceIndex.mountedPathForMountPointIndex(
            static_cast<int>(handle.mountPointIdx),
            filesystemPath
        );
    }

    bool isMountedBtrfsNamespaceRootRecord(
        const IndexController::DeviceIndex& deviceIndex,
        const IndexController::RecordHandle& handle
    ) {
        if (!deviceIndex.isBtrfsNamespaceRootRecord(handle.recordIdx)) {
            return false;
        }

        const int mountInfoIndex = deviceIndex.mountInfoIndexForMountPointIndex(
            static_cast<int>(handle.mountPointIdx)
        );

        if (mountInfoIndex < 0 ||
            mountInfoIndex >= static_cast<int>(deviceIndex.mounts.size())) {
            return false;
        }

        const FileRecordNamespace namespaceEntry =
            deviceIndex.namespaceForRecord(handle.recordIdx);

        const BlockDeviceMountInfo& mount =
            deviceIndex.mounts[static_cast<std::size_t>(mountInfoIndex)];

        return mount.btrfsRootId != 0 &&
               mount.btrfsRootId == namespaceEntry.fsNamespace;
    }

    QString mountedFullPathForHandle(
        const IndexController::DeviceIndex& deviceIndex,
        const IndexController::RecordHandle& handle,
        const FileRecord& record
    ) {
        if (!hasMountedPath(deviceIndex, handle)) {
            return {};
        }

        if (record.nameOffset + record.nameLen > deviceIndex.namePoolSize()) {
            return {};
        }

        if (deviceIndex.isFilesystemRootRecord(handle.recordIdx)) {
            return QDir::cleanPath(deviceIndex.mountPoints.at(handle.mountPointIdx));
        }

        if (isMountedBtrfsNamespaceRootRecord(deviceIndex, handle)) {
            return QDir::cleanPath(deviceIndex.mountPoints.at(handle.mountPointIdx));
        }

        const QString fileName = QString::fromUtf8(
            deviceIndex.nameData(record.nameOffset),
            record.nameLen
        );

        const std::string parentPath = deviceIndex.getFullPath(record.parentRecordIdx);
        const QString mountedParentPath = mountedPathForHandle(deviceIndex, handle, parentPath);

        return QDir::cleanPath(mountedParentPath + QStringLiteral("/") + fileName);
    }

    const QLocale& displayLocale()
    {
        static const QLocale locale;
        return locale;
    }

    const QIcon& warningIcon()
    {
        static const QIcon icon = QIcon::fromTheme(
            QStringLiteral("dialog-warning"),
            QIcon::fromTheme(QStringLiteral("emblem-warning"))
        );

        return icon;
    }

    const QIcon& directoryIcon()
    {
        static const QIcon icon = QIcon::fromTheme(
            QStringLiteral("inode-directory"),
            QIcon::fromTheme(QStringLiteral("folder"))
        );

        return icon;
    }

    const QIcon& directorySymlinkIcon()
    {
        static const QIcon icon = QIcon::fromTheme(
            QStringLiteral("inode-directory-symlink"),
            QIcon::fromTheme(QStringLiteral("folder-remote"))
        );

        return icon;
    }

    const QIcon& symlinkIcon()
    {
        static const QIcon icon = QIcon::fromTheme(QStringLiteral("emblem-symbolic-link"));
        return icon;
    }

    const QIcon& fallbackFileIcon()
    {
        static const QIcon icon = QIcon::fromTheme(
            QStringLiteral("text-x-generic"),
            QIcon::fromTheme(QStringLiteral("document-new"))
        );

        return icon;
    }

    QString fileTypeText(const FileRecord& rec)
    {
        const bool isDirectory = (rec.flags & FileRecord_IsDir) != 0;
        const bool isSymlink = (rec.flags & FileRecord_IsSymlink) != 0;

        if (isDirectory && isSymlink) {
            return QStringLiteral("Folder symlink");
        }

        if (isDirectory) {
            return QStringLiteral("Folder");
        }

        if (isSymlink) {
            return QStringLiteral("File symlink");
        }

        return QStringLiteral("File");
    }

    QString fileSizeText(const FileRecord& rec)
    {
        if ((rec.flags & FileRecord_IsDir) != 0) {
            return QStringLiteral("—");
        }

        const QLocale& locale = displayLocale();
        QString readableSize = locale.formattedDataSize(
            static_cast<qint64>(rec.size),
            1,
            QLocale::DataSizeIecFormat
        );

        if (rec.size < 1024) {
            return readableSize;
        }

        const QString byteCount = locale.toString(static_cast<qulonglong>(rec.size));

        return QStringLiteral("%1 (%2 bytes)").arg(readableSize, byteCount);
    }

    QString modifiedTimeText(const FileRecord& rec)
    {
        if (rec.modificationTime == 0) {
            return QStringLiteral("Unknown");
        }

        return QString::fromStdString(GuiUtils::uint64ToFormattedTime(rec.modificationTime));
    }

    QString tooltipRow(const QString& label, const QString& value)
    {
        return QStringLiteral(
            "<tr>"
            "<td style='padding-right: 1em; white-space: nowrap; font-weight: 600;'>%1</td>"
            "<td style='white-space: nowrap;'>%2</td>"
            "</tr>"
        ).arg(
            label.toHtmlEscaped(),
            value.toHtmlEscaped()
        );
    }

    QString warningIconDataUri()
    {
        static const QString dataUri = []() {
            const QIcon& icon = warningIcon();

            if (icon.isNull()) {
                return QString();
            }

            const QPixmap pixmap = icon.pixmap(16, 16);
            if (pixmap.isNull()) {
                return QString();
            }

            QByteArray bytes;
            QBuffer buffer(&bytes);

            if (!buffer.open(QIODevice::WriteOnly)) {
                return QString();
            }

            if (!pixmap.save(&buffer, "PNG")) {
                return QString();
            }

            return QStringLiteral("data:image/png;base64,%1")
                .arg(QString::fromLatin1(bytes.toBase64()));
        }();

        return dataUri;
    }

    QString resultToolTip(
        const IndexController::DeviceIndex& deviceIndex,
        const IndexController::RecordHandle& handle,
        const FileRecord& rec,
        const std::string& parentFilesystemPath,
        const QString& fileName
    ) {
        const QString indexedParentPath = QDir::cleanPath(QString::fromStdString(parentFilesystemPath));
        const QString displayParentPath = mountedPathForHandle(deviceIndex, handle, parentFilesystemPath);
        const bool isDirectory = (rec.flags & FileRecord_IsDir) != 0;
        const bool mounted = hasMountedPath(deviceIndex, handle);

        QString rows;
        rows += tooltipRow(QStringLiteral("File name"), fileName);
        rows += tooltipRow(QStringLiteral("Type"), fileTypeText(rec));

        if (!isDirectory) {
            rows += tooltipRow(QStringLiteral("Size"), fileSizeText(rec));
        }

        rows += tooltipRow(QStringLiteral("Modified"), modifiedTimeText(rec));

        if (mounted) {
            rows += tooltipRow(
                deviceIndex.isFilesystemRootRecord(handle.recordIdx)
                    ? QStringLiteral("Path")
                    : QStringLiteral("Parent path"),
                deviceIndex.isFilesystemRootRecord(handle.recordIdx)
                    ? mountedFullPathForHandle(deviceIndex, handle, rec)
                    : displayParentPath
            );
        } else {
            rows += tooltipRow(QStringLiteral("Indexed parent path"), indexedParentPath);
            rows += tooltipRow(QStringLiteral("Display parent path"), displayParentPath);
        }

        rows += tooltipRow(QStringLiteral("Device"), deviceIndex.deviceId);

        if (mounted) {
            rows += tooltipRow(QStringLiteral("Device node"), deviceIndex.devNode);
        } else {
            rows += tooltipRow(QStringLiteral("Last known node"), deviceIndex.devNode);
        }

        const QString warningIcon = warningIconDataUri();
        const QString warningIconHtml = warningIcon.isEmpty()
            ? QStringLiteral("⚠️ ")
            : QStringLiteral(
                "<img src=\"%1\" width=\"16\" height=\"16\" "
                "style=\"vertical-align: middle; margin-right: 0.35em;\">"
            ).arg(warningIcon);

        const QString warning = mounted
            ? QString()
            : QStringLiteral(
                "<div style='margin-top: 0.6em;'>"
                "%1<b>This result is from an unmounted device.</b><br>"
                "Mount the device to open this item or perform file actions."
                "</div>"
            ).arg(warningIconHtml);

        return QStringLiteral(
            "<qt>"
            "<div style='white-space: nowrap;'>"
            "<table cellspacing='0' cellpadding='0'>%1</table>"
            "%2"
            "</div>"
            "</qt>"
        ).arg(
            rows,
            warning
        );
    }

    QIcon iconForFileName(const QString& fileName)
    {
        static QMimeDatabase mimeDatabase;

        auto cachedThemeIcon = [](const QString& iconName) -> QIcon {
            if (iconName.isEmpty()) {
                return {};
            }

            static QHash<QString, QIcon> cache;

            const auto it = cache.constFind(iconName);
            if (it != cache.constEnd()) {
                return it.value();
            }

            const QIcon icon = QIcon::fromTheme(iconName);
            cache.insert(iconName, icon);
            return icon;
        };

        const QMimeType mimeType = mimeDatabase.mimeTypeForFile(
            fileName,
            QMimeDatabase::MatchExtension
        );

        const QIcon icon = cachedThemeIcon(mimeType.iconName());
        if (!icon.isNull()) {
            return icon;
        }

        const QIcon genericIcon = cachedThemeIcon(mimeType.genericIconName());
        if (!genericIcon.isNull()) {
            return genericIcon;
        }

        return fallbackFileIcon();
    }

    QString formatModelBytes(quint64 bytes)
    {
        static constexpr double KiB = 1024.0;
        static constexpr double MiB = KiB * 1024.0;
        static constexpr double GiB = MiB * 1024.0;

        if (bytes >= static_cast<quint64>(GiB)) {
            return QStringLiteral("%1 GiB").arg(bytes / GiB, 0, 'f', 2);
        }

        if (bytes >= static_cast<quint64>(MiB)) {
            return QStringLiteral("%1 MiB").arg(bytes / MiB, 0, 'f', 2);
        }

        if (bytes >= static_cast<quint64>(KiB)) {
            return QStringLiteral("%1 KiB").arg(bytes / KiB, 0, 'f', 2);
        }

        return QStringLiteral("%1 B").arg(bytes);
    }

    template <typename Vector>
    quint64 modelVectorCapacityBytes(const Vector& vector)
    {
        using ValueType = typename Vector::value_type;
        return static_cast<quint64>(vector.capacity()) * sizeof(ValueType);
    }

    QString formatModelBytesPerItem(quint64 bytes, std::size_t count)
    {
        if (count == 0) {
            return QStringLiteral("n/a");
        }

        const double bytesPerItem =
            static_cast<double>(bytes) / static_cast<double>(count);

        return QStringLiteral("%1 B").arg(bytesPerItem, 0, 'f', 2);
    }
}

FileModel::FileModel(AppController* controller, QObject *parent)
    : QAbstractTableModel(parent),
      controller_(controller) {}

void FileModel::setSearchHighlightTerms(
    QStringList terms,
    bool enabled,
    bool matchCase,
    bool matchWholeWord,
    bool useRegex
) {
    terms.removeAll(QString());

    terms.removeDuplicates();

    if (searchHighlightTerms_ == terms &&
        searchHighlightTermsEnabled_ == enabled &&
        searchHighlightMatchCase_ == matchCase &&
        searchHighlightMatchWholeWord_ == matchWholeWord &&
        searchHighlightUseRegex_ == useRegex) {
        return;
    }

    searchHighlightTerms_ = std::move(terms);
    searchHighlightTermsEnabled_ = enabled;
    searchHighlightMatchCase_ = matchCase;
    searchHighlightMatchWholeWord_ = matchWholeWord;
    searchHighlightUseRegex_ = useRegex;

    if (rowCount() > 0) {
        Q_EMIT dataChanged(
            index(0, SearchResultColumn::Name),
            index(rowCount() - 1, SearchResultColumn::Name),
            {
                HighlightTermsRole,
                HighlightMatchCaseRole,
                HighlightMatchWholeWordRole,
                HighlightUseRegexRole
            }
        );
    }
}

void FileModel::trimSearchResultsOverCapacity()
{
    // Keep enough capacity for a broad search over the current index, not just
    // for the current query. During interactive typing, the current result count
    // can swing from millions to thousands and back again.
    static constexpr std::size_t RetainedResultSlackBytes = 4 * 1024 * 1024;
    static constexpr std::size_t MinExcessResultCapacityBytesToTrim = 4 * 1024 * 1024;

    const std::size_t resultSize = searchResults_.size();
    const std::size_t resultCapacity = searchResults_.capacity();

    const std::size_t retainedSlackHandles =
        RetainedResultSlackBytes / sizeof(IndexController::RecordHandle);

    const std::size_t minExcessHandlesToTrim =
        MinExcessResultCapacityBytesToTrim / sizeof(IndexController::RecordHandle);

    if (resultSize == 0 && resultCapacity == 0) {
        return;
    }

    /*
     * Common interactive-search fast path:
     * if capacity is only slightly above the current result size, there is no
     * chance we will trim, so avoid asking IndexController for the broad-search
     * capacity floor on every keystroke.
     */
    if (resultCapacity <= resultSize + retainedSlackHandles + minExcessHandlesToTrim) {
        return;
    }

    std::size_t indexResultCapacityFloor = 0;

    if (controller_ && controller_->indexController()) {
        indexResultCapacityFloor = controller_->indexController()->maxSearchResultCount();
    }

    if (resultSize == 0 && indexResultCapacityFloor == 0) {
        if (resultCapacity > 0) {
            std::vector<IndexController::RecordHandle>{}.swap(searchResults_);
        }

        return;
    }

    const std::size_t retainedCapacity =
        std::max(resultSize, indexResultCapacityFloor) + retainedSlackHandles;

    if (resultCapacity <= retainedCapacity + minExcessHandlesToTrim) {
        return;
    }

    std::vector<IndexController::RecordHandle> trimmed;
    trimmed.reserve(retainedCapacity);
    trimmed.assign(
        std::make_move_iterator(searchResults_.begin()),
        std::make_move_iterator(searchResults_.end())
    );

    searchResults_.swap(trimmed);
}

void FileModel::setSearchResults(std::vector<IndexController::RecordHandle> newResults)
{
    beginResetModel();
    resultSet_.reset();
    searchResults_ = std::move(newResults);
    trimSearchResultsOverCapacity();
    endResetModel();
}

void FileModel::setSortedSearchResults(
    std::vector<IndexController::RecordHandle> newResults,
    int column,
    Qt::SortOrder order
) {
    if (controller_ && controller_->indexController() && !newResults.empty()) {
        newResults = controller_->indexController()->sortSearchResults(
            std::move(newResults),
            column,
            order,
            sortScratch_
        );
    }

    beginResetModel();
    resultSet_.reset();
    searchResults_ = std::move(newResults);
    trimSearchResultsOverCapacity();
    endResetModel();
}

void FileModel::setSearchResultSet(IndexController::SearchResultPtr results, bool metadataOnly)
{
    if(resultSet_&&results&&resultSet_->sameRows(*results)) {
        resultSet_=std::move(results);
        if(rowCount())Q_EMIT dataChanged(index(0,0),index(rowCount()-1,columnCount()-1));
        if(!metadataOnly)Q_EMIT resultsPublished();return;
    }
    beginResetModel();
    resultSet_ = std::move(results);
    std::vector<IndexController::RecordHandle>{}.swap(searchResults_);
    sortScratch_.clearAndRelease();
    endResetModel();
    if(!metadataOnly)Q_EMIT resultsPublished();
}

std::optional<FileModel::RecordIdentity> FileModel::recordIdentityForRow(int row) const {
    const auto h=recordHandleForRow(row);if(!h)return {};
    return withResultDevice(*h,[&](const IndexController::DeviceIndex* d)->std::optional<RecordIdentity>{
        if(!d||h->recordIdx>=d->fileRecords.size())return {};
        const auto r=d->fileRecords[h->recordIdx];const auto ns=d->namespaceForRecord(h->recordIdx);
        return RecordIdentity{*h,d->deviceId,recordNameString(d->recordName(h->recordIdx)),
            h->mountPointIdx<d->mountPoints.size()?d->mountPoints[h->mountPointIdx]:QString(),
            r.fsIndex,ns.fsNamespace,r.parentFsIndex,ns.parentFsNamespace};
    });
}
int FileModel::rowForIdentity(const RecordIdentity& identity) const {
    const auto fast=rowForRecordHandle(identity.handle);
    if(fast>=0)if(auto current=recordIdentityForRow(fast);current&&current->inode==identity.inode&&current->fsNamespace==identity.fsNamespace)return fast;
    if(withResultDevice(identity.handle,[](const IndexController::DeviceIndex* d){return d!=nullptr;}))return -1;
    // Only a full rescan changes coordinates/generation. Resolve the handful of
    // selected/anchor identities in that new immutable result, never a stale row.
    for(int row=0;row<rowCount();++row) {
        const auto h=recordHandleForRow(row);if(!h||h->indexId!=identity.handle.indexId)continue;
        bool same=withResultDevice(*h,[&](const IndexController::DeviceIndex* d){
            if(!d||d->deviceId!=identity.deviceId||d->fileRecords.fsIndexAt(h->recordIdx)!=identity.inode)return false;
            const auto ns=d->namespaceForRecord(h->recordIdx);const auto r=d->fileRecords[h->recordIdx];
            return ns.fsNamespace==identity.fsNamespace&&r.parentFsIndex==identity.parentInode&&ns.parentFsNamespace==identity.parentFsNamespace&&
                recordNameString(d->recordName(h->recordIdx))==identity.name&&
                (h->mountPointIdx<d->mountPoints.size()?d->mountPoints[h->mountPointIdx]:QString())==identity.mount;
        });if(same)return row;
    }
    return -1;
}
std::optional<FileModel::RecordIdentity> FileModel::handleIdentityForRow(int row) const {
    const auto h=recordHandleForRow(row);if(!h)return {};
    return withResultDevice(*h,[&](const IndexController::DeviceIndex* d)->std::optional<RecordIdentity>{
        if(!d||h->recordIdx>=d->fileRecords.size())return {};
        RecordIdentity identity;
        identity.handle=*h;
        identity.inode=d->fileRecords.fsIndexAt(h->recordIdx);
        identity.fsNamespace=d->namespaceForRecord(h->recordIdx).fsNamespace;
        identity.handleOnly=true;
        return identity;
    });
}
std::vector<int> FileModel::rowsForIdentities(const std::vector<RecordIdentity>& identities) const {
    if (identities.size() <= LargeSelectionRows) return rowsForIdentitiesBySearch(identities);
    // One pass over the rows with a handle hash, instead of an ordered binary
    // search per identity (string/path comparisons on a name or path sort).
    struct Key {
        quint64 recordAndGeneration, indexAndMount;
        bool operator==(const Key&) const = default;
    };
    struct KeyHash {
        std::size_t operator()(const Key& k) const noexcept {
            return std::size_t(k.recordAndGeneration * 0x9e3779b97f4a7c15ULL) ^ std::size_t(k.indexAndMount);
        }
    };
    const auto keyFor = [](const IndexController::RecordHandle& h) {
        return Key{quint64(h.recordIdx) | (quint64(h.generation) << 32), quint64(h.indexId) | (quint64(h.mountPointIdx) << 16)};
    };
    std::vector<int> rows(identities.size(), -1);
    std::unordered_multimap<Key, std::size_t, KeyHash> wanted;
    wanted.reserve(identities.size());
    for (std::size_t i = 0; i < identities.size(); ++i) wanted.emplace(keyFor(identities[i].handle), i);
    for (int row = 0, count = rowCount(); row < count && !wanted.empty(); ++row) {
        const auto handle = resultAt(std::size_t(row));
        const auto [first, last] = wanted.equal_range(keyFor(handle));
        if (first == last) continue;
        // Same check as the rowForIdentity() fast path: the row still holds that inode.
        const auto current = withResultDevice(handle, [&](const IndexController::DeviceIndex* d) -> std::optional<std::pair<quint64, quint64>> {
            if (!d || handle.recordIdx >= d->fileRecords.size()) return {};
            return std::pair(quint64(d->fileRecords.fsIndexAt(handle.recordIdx)), quint64(d->namespaceForRecord(handle.recordIdx).fsNamespace));
        });
        for (auto it = first; it != last; ++it)
            if (current && identities[it->second].inode == current->first && identities[it->second].fsNamespace == current->second)
                rows[it->second] = row;
        wanted.erase(first, last);
    }
    // Handles gone from this result: full identities may have moved to a new
    // index generation (rescan), so search for them as rowForIdentity() would.
    std::vector<std::size_t> rest;
    std::vector<RecordIdentity> restIdentities;
    for (std::size_t i = 0; i < identities.size(); ++i)
        if (rows[i] < 0 && !identities[i].handleOnly) { rest.push_back(i); restIdentities.push_back(identities[i]); }
    if (!rest.empty()) {
        const auto found = rowsForIdentitiesBySearch(restIdentities);
        for (std::size_t i = 0; i < rest.size(); ++i) rows[rest[i]] = found[i];
    }
    return rows;
}
std::vector<int> FileModel::rowsForIdentitiesBySearch(const std::vector<RecordIdentity>& identities) const {
    constexpr std::size_t BulkThreshold = 64;
    std::vector<int> rows(identities.size(), -1);
    if (identities.size() <= BulkThreshold) {
        for (std::size_t i = 0; i < identities.size(); ++i) rows[i] = rowForIdentity(identities[i]);
        return rows;
    }
    const auto sameIdentity = [](const RecordIdentity& a, const RecordIdentity& b) {
        return a.handle.indexId == b.handle.indexId && a.inode == b.inode && a.fsNamespace == b.fsNamespace &&
            a.parentInode == b.parentInode && a.parentFsNamespace == b.parentFsNamespace &&
            a.deviceId == b.deviceId && a.name == b.name && a.mount == b.mount;
    };
    QMultiHash<quint64, std::size_t> unresolved; // inode -> identity index
    QSet<uint16_t> indexIds;
    for (std::size_t i = 0; i < identities.size(); ++i) {
        const auto& identity = identities[i];
        const int fast = rowForRecordHandle(identity.handle);
        if (fast >= 0) {
            const auto current = recordIdentityForRow(fast);
            if (current && current->inode == identity.inode && current->fsNamespace == identity.fsNamespace) { rows[i] = fast; continue; }
        }
        // Same as rowForIdentity(): while the handle's index generation is still
        // present, the fast path already checked the only row it could be.
        if (withResultDevice(identity.handle, [](const IndexController::DeviceIndex* d) { return d != nullptr; })) continue;
        unresolved.insert(identity.inode, i); indexIds.insert(identity.handle.indexId);
    }
    for (int row = 0, count = rowCount(); row < count && !unresolved.isEmpty(); ++row) {
        const auto handle = recordHandleForRow(row);
        if (!handle || !indexIds.contains(handle->indexId)) continue;
        // Cheap inode filter before building names/mount strings for the row.
        const bool candidate = withResultDevice(*handle, [&](const IndexController::DeviceIndex* d) {
            return d && handle->recordIdx < d->fileRecords.size() &&
                unresolved.contains(d->fileRecords.fsIndexAt(handle->recordIdx));
        });
        if (!candidate) continue;
        const auto current = recordIdentityForRow(row);
        if (!current) continue;
        for (auto it = unresolved.find(current->inode); it != unresolved.end() && it.key() == current->inode;) {
            if (sameIdentity(identities[it.value()], *current)) { rows[it.value()] = row; it = unresolved.erase(it); }
            else ++it;
        }
    }
    return rows;
}
bool FileModel::refreshResultMetadata() {
    if(!controller_||!controller_->indexController()||!resultSet_)return false;
    auto updated=controller_->indexController()->refreshResultMetadata(resultSet_);
    if(!updated)return false;setSearchResultSet(std::move(updated),true);return true;
}
std::size_t FileModel::resultSize() const
{
    return resultSet_ ? resultSet_->size() : searchResults_.size();
}

IndexController::RecordHandle FileModel::resultAt(std::size_t row) const
{
    return resultSet_ ? resultSet_->at(row) : searchResults_[row];
}

void FileModel::notifyRowsDataChanged(int firstRow, int lastRow)
{
    if (resultSize() == 0) {
        return;
    }

    if (firstRow > lastRow) {
        return;
    }

    firstRow = std::max(firstRow, 0);
    lastRow = std::min(lastRow, rowCount() - 1);

    if (firstRow > lastRow) {
        return;
    }

    Q_EMIT dataChanged(
        index(firstRow, 0),
        index(lastRow, columnCount() - 1),
        {
            Qt::DisplayRole,
            Qt::DecorationRole,
            Qt::ToolTipRole,
            Qt::ForegroundRole
        }
    );
}

void FileModel::trimSortScratch()
{
    sortScratch_.clearAndRelease();
}

QString FileModel::memoryStatsText() const
{
    return QStringLiteral("FileModel:\n  rows: %1\n  shared result snapshot: %2\n  legacy handle capacity bytes: %3\n")
        .arg(resultSize()).arg(resultSet_ ? QStringLiteral("yes") : QStringLiteral("no"))
        .arg(searchResults_.capacity() * sizeof(IndexController::RecordHandle));
}

void FileModel::sort(int column, Qt::SortOrder order) {
    // Sorting selects an index-time order and re-runs the query off-thread.
    Q_EMIT searchSortRequested(column, order);
}

int FileModel::rowCount(const QModelIndex &parent) const {
    if (parent.isValid()) return 0;
    return static_cast<int>(resultSize());
}

int FileModel::columnCount(const QModelIndex &parent) const {
    Q_UNUSED(parent);
    return SearchResultColumn::Count;
}

QVariant FileModel::headerData(int section, Qt::Orientation orientation, int role) const {
    if (role != Qt::DisplayRole || orientation != Qt::Horizontal) return {};
    switch (section) {
        case SearchResultColumn::Name: return "Name";
        case SearchResultColumn::Path: return "Folder";
        case SearchResultColumn::Size: return "Size";
        case SearchResultColumn::DateModified: return "Date Modified";
        case SearchResultColumn::DateCreated: return "Date Created";
        case SearchResultColumn::Attributes: return "Attributes";
        case SearchResultColumn::Extension: return "Extension";
        case SearchResultColumn::Type: return "Type";
        default: return {};
    }
}

QVariant FileModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid()) {
        return {};
    }

    if (index.row() < 0 || index.row() >= static_cast<int>(resultSize())) {
        return {};
    }

    const bool supportedRole =
        role == Qt::DisplayRole ||
        role == Qt::EditRole ||
        role == Qt::ToolTipRole ||
        role == Qt::ForegroundRole ||
        role == Qt::DecorationRole ||
        role == HighlightTermsRole ||
        role == HighlightMatchCaseRole ||
        role == HighlightMatchWholeWordRole ||
        role == HighlightUseRegexRole;

    if (!supportedRole) {
        return {};
    }

    if (role == HighlightTermsRole) {
        if (!searchHighlightTermsEnabled_ ||
            index.column() != SearchResultColumn::Name ||
            searchHighlightTerms_.isEmpty()) {
            return {};
        }

        return searchHighlightTerms_;
    }

    if (role == HighlightMatchCaseRole) {
        if (!searchHighlightTermsEnabled_ ||
            index.column() != SearchResultColumn::Name ||
            searchHighlightTerms_.isEmpty()) {
            return {};
        }

        return searchHighlightMatchCase_;
    }

    if (role == HighlightMatchWholeWordRole) {
        if (!searchHighlightTermsEnabled_ ||
            index.column() != SearchResultColumn::Name ||
            searchHighlightTerms_.isEmpty()) {
            return {};
        }

        return searchHighlightMatchWholeWord_;
    }

    if (role == HighlightUseRegexRole) {
        if (!searchHighlightTermsEnabled_ ||
            index.column() != SearchResultColumn::Name ||
            searchHighlightTerms_.isEmpty()) {
            return {};
        }

        return searchHighlightUseRegex_;
    }

    // A published result set carries its own index snapshot.
    if (!resultSet_ && (!controller_ || !controller_->indexController())) {
        return {};
    }

    const auto handle = resultAt(index.row());

    return withResultDevice(
        handle,
        [&](const IndexController::DeviceIndex* deviceIndex) -> QVariant {
            if (!deviceIndex) {
                return {};
            }

            if (static_cast<uint32_t>(deviceIndex->generation) != handle.generation) {
                return {};
            }

            if (!deviceIndex->isReady) {
                return {};
            }

            if (handle.recordIdx >= deviceIndex->fileRecords.size()) {
                return {};
            }

            const FileRecord &rec = deviceIndex->fileRecords[handle.recordIdx];

            if (rec.nameOffset + rec.nameLen > deviceIndex->namePoolSize()) {
                return {};
            }

            const bool mounted = hasMountedPath(*deviceIndex, handle);

            if (role == Qt::ForegroundRole && !mounted) {
                return QColor(Qt::gray);
            }

            if (role == Qt::ToolTipRole) {
                const QString fileName = QString::fromUtf8(
                    deviceIndex->nameData(rec.nameOffset),
                    rec.nameLen
                );

                const std::string parentPath = deviceIndex->getFullPath(rec.parentRecordIdx);
                return resultToolTip(*deviceIndex, handle, rec, parentPath, fileName);
            }

            // DecorationRole provides the icon shown next to the filename/path.
            // This is used to differentiate Files vs Folders and mark unmounted results.
            if (role == Qt::DecorationRole) {
                if (index.column() == SearchResultColumn::Path && !mounted) {
                    return warningIcon();
                }

                if (index.column() != SearchResultColumn::Name) {
                    return {};
                }

                const QString fileName = QString::fromUtf8(
                    deviceIndex->nameData(rec.nameOffset),
                    rec.nameLen
                );

                // Using standard KDE/Freedesktop theme names for icons
                if ((rec.flags & FileRecord_IsDir) != 0) {
                    return (rec.flags & FileRecord_IsSymlink) != 0
                        ? directorySymlinkIcon()
                        : directoryIcon();
                }

                if ((rec.flags & FileRecord_IsSymlink) != 0) {
                    const QIcon& icon = symlinkIcon();
                    if (!icon.isNull()) {
                        return icon;
                    }
                }

                return iconForFileName(fileName);
            }

            switch (index.column()) {
                case SearchResultColumn::Name: // Name: Extracted directly from the string pool
                    return QString::fromUtf8(deviceIndex->nameData(rec.nameOffset), rec.nameLen);

                case SearchResultColumn::Path: { // Path: Resolved from the directory map and current mount/virtual volume
                    const std::string parentPath = deviceIndex->getFullPath(rec.parentRecordIdx);
                    return mountedPathForHandle(*deviceIndex, handle, parentPath) + (mounted ? QString() : QStringLiteral(" [offline]"));
                }

                case SearchResultColumn::Size: // Size: Formatted according to the user's locale
                    if ((rec.flags & FileRecord_IsDir) != 0) {
                        return QStringLiteral("<DIR>");
                    }

                    return displayLocale().formattedDataSize(
                        static_cast<qint64>(rec.size), 2, QLocale::DataSizeTraditionalFormat);

                case SearchResultColumn::DateModified: // Date: Formatted from unix seconds to local time
                    return QString::fromStdString(GuiUtils::uint64ToFormattedTime(rec.modificationTime));

                case SearchResultColumn::DateCreated:
                    return rec.creationTime ? QString::fromStdString(GuiUtils::uint64ToFormattedTime(rec.creationTime)) : QVariant{};
                case SearchResultColumn::Attributes: {
                    QString attributes;
                    if (rec.flags & FileRecord_IsHidden) attributes += QLatin1Char('H');
                    if (rec.flags & FileRecord_IsSystem) attributes += QLatin1Char('S');
                    if (rec.flags & FileRecord_IsReadOnly) attributes += QLatin1Char('R');
                    return attributes;
                }
                case SearchResultColumn::Extension:
                    return extensionForName(
                        QString::fromUtf8(deviceIndex->nameData(rec.nameOffset), rec.nameLen),
                        (rec.flags & FileRecord_IsDir) != 0);
                case SearchResultColumn::Type:
                    // Evaluated only for rows the view asks about; extension glob only.
                    return typeForName(
                        QString::fromUtf8(deviceIndex->nameData(rec.nameOffset), rec.nameLen),
                        (rec.flags & FileRecord_IsDir) != 0);
                default:
                    return {};
            }
        }
    );
}

std::optional<QUrl> FileModel::localUrlForRow(const int row) const {
    if (row < 0 || row >= static_cast<int>(resultSize())) {
        return std::nullopt;
    }

    // A published result set carries its own device indexes (withResultDevice).
    if (!resultSet_ && (!controller_ || !controller_->indexController())) {
        return std::nullopt;
    }

    const auto handle = resultAt(row);

    return withResultDevice(
        handle,
        [&](const IndexController::DeviceIndex* deviceIndex) -> std::optional<QUrl> {
            if (!deviceIndex) {
                return std::nullopt;
            }

            if (static_cast<uint32_t>(deviceIndex->generation) != handle.generation) {
                return std::nullopt;
            }

            if (!deviceIndex->isReady) {
                return std::nullopt;
            }

            if (handle.recordIdx >= deviceIndex->fileRecords.size()) {
                return std::nullopt;
            }

            if (!hasMountedPath(*deviceIndex, handle)) {
                return std::nullopt;
            }

            const FileRecord& rec = deviceIndex->fileRecords[handle.recordIdx];

            const QString fullPath = mountedFullPathForHandle(
                *deviceIndex,
                handle,
                rec
            );

            if (fullPath.isEmpty()) {
                return std::nullopt;
            }

            return QUrl::fromLocalFile(fullPath);
        }
    );
}

bool FileModel::isMountedRow(const int row) const
{
    if (row < 0 || row >= static_cast<int>(resultSize())) {
        return false;
    }

    if (!controller_ || !controller_->indexController()) {
        return false;
    }

    const auto handle = resultAt(row);

    return withResultDevice(
        handle,
        [&](const IndexController::DeviceIndex* deviceIndex) -> bool {
            if (!deviceIndex) {
                return false;
            }

            if (static_cast<uint32_t>(deviceIndex->generation) != handle.generation) {
                return false;
            }

            if (!deviceIndex->isReady) {
                return false;
            }

            if (handle.recordIdx >= deviceIndex->fileRecords.size()) {
                return false;
            }

            return hasMountedPath(*deviceIndex, handle);
        }
    );
}

qsizetype FileModel::mountedRowCount(const QModelIndexList& rows) const
{
    qsizetype count = 0;

    for (const QModelIndex& index : rows) {
        if (index.isValid() && isMountedRow(index.row())) {
            ++count;
        }
    }

    return count;
}

std::optional<PreviewMetadata> FileModel::previewMetadataForRow(const int row) const
{
    if (row < 0 || row >= static_cast<int>(resultSize())) {
        return std::nullopt;
    }

    if (!controller_ || !controller_->indexController()) {
        return std::nullopt;
    }

    const auto handle = resultAt(row);

    return withResultDevice(
        handle,
        [&](const IndexController::DeviceIndex* deviceIndex) -> std::optional<PreviewMetadata> {
            if (!deviceIndex) {
                return std::nullopt;
            }

            if (static_cast<uint32_t>(deviceIndex->generation) != handle.generation) {
                return std::nullopt;
            }

            if (!deviceIndex->isReady) {
                return std::nullopt;
            }

            if (handle.recordIdx >= deviceIndex->fileRecords.size()) {
                return std::nullopt;
            }

            const FileRecord& rec = deviceIndex->fileRecords[handle.recordIdx];

            if (rec.nameOffset + rec.nameLen > deviceIndex->namePoolSize()) {
                return std::nullopt;
            }

            const QString fileName = QString::fromUtf8(
                deviceIndex->nameData(rec.nameOffset),
                rec.nameLen
            );

            QString displayPath;

            if (hasMountedPath(*deviceIndex, handle)) {
                displayPath = mountedFullPathForHandle(*deviceIndex, handle, rec);
            }

            if (displayPath.isEmpty()) {
                const std::string indexedPath = deviceIndex->getFullPath(handle.recordIdx);
                displayPath = mountedPathForHandle(*deviceIndex, handle, indexedPath);
            }

            return PreviewMetadata{
                .fileName = fileName,
                .displayPath = displayPath,
                .size = rec.size,
                .modificationTime = rec.modificationTime,
                .isDirectory = (rec.flags & FileRecord_IsDir) != 0,
                .isSymlink = (rec.flags & FileRecord_IsSymlink) != 0,
            };
        }
    );
}

std::optional<FileModel::RowInfo> FileModel::rowInfo(const int row) const
{
    if (row < 0 || row >= static_cast<int>(resultSize())) {
        return std::nullopt;
    }

    if (!resultSet_ && (!controller_ || !controller_->indexController())) {
        return std::nullopt;
    }

    const auto handle = resultAt(row);

    return withResultDevice(
        handle,
        [&](const IndexController::DeviceIndex* deviceIndex) -> std::optional<RowInfo> {
            if (!deviceIndex ||
                static_cast<uint32_t>(deviceIndex->generation) != handle.generation ||
                !deviceIndex->isReady ||
                handle.recordIdx >= deviceIndex->fileRecords.size()) {
                return std::nullopt;
            }

            const FileRecord& rec = deviceIndex->fileRecords[handle.recordIdx];

            if (rec.nameOffset + rec.nameLen > deviceIndex->namePoolSize()) {
                return std::nullopt;
            }

            RowInfo info;
            info.name = QString::fromUtf8(deviceIndex->nameData(rec.nameOffset), rec.nameLen);
            info.mounted = hasMountedPath(*deviceIndex, handle);
            info.folder = mountedPathForHandle(
                *deviceIndex, handle, deviceIndex->getFullPath(rec.parentRecordIdx));

            if (info.mounted) {
                info.fullPath = mountedFullPathForHandle(*deviceIndex, handle, rec);
            }

            if (info.fullPath.isEmpty()) {
                info.fullPath = mountedPathForHandle(
                    *deviceIndex, handle, deviceIndex->getFullPath(handle.recordIdx));
            }

            info.size = rec.size;
            info.modificationTime = rec.modificationTime;
            info.creationTime = rec.creationTime;
            info.isDirectory = (rec.flags & FileRecord_IsDir) != 0;
            info.isSymlink = (rec.flags & FileRecord_IsSymlink) != 0;
            info.isHidden = (rec.flags & FileRecord_IsHidden) != 0;
            info.isSystem = (rec.flags & FileRecord_IsSystem) != 0;
            info.isReadOnly = (rec.flags & FileRecord_IsReadOnly) != 0;
            return info;
        }
    );
}

FileModel::SelectionStats FileModel::selectionStats(const QModelIndexList& indexes) const
{
    std::vector<int> rows;
    rows.reserve(static_cast<std::size_t>(indexes.size()));

    for (const QModelIndex& index : indexes) {
        if (index.isValid()) {
            rows.push_back(index.row());
        }
    }

    return selectionStats(rows);
}

FileModel::SelectionStats FileModel::selectionStats(const std::vector<int>& rows) const
{
    std::vector<int> unique = rows;
    std::sort(unique.begin(), unique.end());
    unique.erase(std::unique(unique.begin(), unique.end()), unique.end());

    SelectionStats stats;
    for (const int row : unique) {
        accumulateSelectionStats(stats, row);
    }
    return stats;
}

FileModel::SelectionStats FileModel::selectionStats(const QItemSelection& selection) const
{
    // Work on row spans, not rows: sorting/merging costs O(ranges log ranges), so
    // selecting millions of rows (Ctrl+A) never copies or sorts a row list. Ranges
    // can overlap (several column ranges of one row, toggled selections); merging
    // the spans counts each row once.
    const int count = static_cast<int>(resultSize());
    std::vector<std::pair<int, int>> spans;
    spans.reserve(static_cast<std::size_t>(selection.size()));
    for (const QItemSelectionRange& range : selection) {
        if (!range.isValid() || range.model() != this || range.parent().isValid()) {
            continue;
        }
        const int top = std::max(0, range.top());
        const int bottom = std::min(count - 1, range.bottom());
        if (top <= bottom) {
            spans.emplace_back(top, bottom);
        }
    }
    std::sort(spans.begin(), spans.end());

    SelectionStats stats;
    int next = 0; // first row not yet counted
    for (const auto& [top, bottom] : spans) {
        for (int row = std::max(top, next); row <= bottom; ++row) {
            accumulateSelectionStats(stats, row);
        }
        next = std::max(next, bottom + 1);
    }
    return stats;
}

void FileModel::accumulateSelectionStats(SelectionStats& stats, const int row) const
{
    if (row < 0 || row >= static_cast<int>(resultSize())) {
        return;
    }

    const auto handle = resultAt(static_cast<std::size_t>(row));
    withResultDevice(handle, [&](const IndexController::DeviceIndex* deviceIndex) {
        if (!deviceIndex ||
            static_cast<uint32_t>(deviceIndex->generation) != handle.generation ||
            handle.recordIdx >= deviceIndex->fileRecords.size()) {
            return 0;
        }

        const FileRecord& rec = deviceIndex->fileRecords[handle.recordIdx];

        if ((rec.flags & FileRecord_IsDir) != 0) {
            ++stats.folders;
        } else {
            ++stats.files;
            stats.totalFileBytes += rec.size;
        }

        return 0;
    });
}

QString FileModel::extensionForName(QStringView name, bool isDirectory)
{
    if (isDirectory) {
        return {};
    }

    const qsizetype dot = name.lastIndexOf(u'.');

    // dot == 0 is a dotfile (".bashrc"), not an extension.
    if (dot <= 0 || dot == name.size() - 1) {
        return {};
    }

    return name.mid(dot + 1).toString().toLower();
}

QString FileModel::typeForName(QStringView name, bool isDirectory) const
{
    if (isDirectory) {
        return QStringLiteral("Folder");
    }

    const QString extension = extensionForName(name, false);

    if (extension.isEmpty()) {
        return QStringLiteral("File");
    }

    // Multi-part globs ("*.tar.gz") need the part before the extension too, but
    // only a short alphabetic one: "IMG.0001.jpg" must not create a key per file.
    QString key = extension;
    const qsizetype dot = name.lastIndexOf(u'.');
    const qsizetype previousDot = dot > 0 ? name.lastIndexOf(u'.', dot - 1) : -1;

    if (previousDot > 0) {
        const QStringView middle = name.mid(previousDot + 1, dot - previousDot - 1);
        const bool shortWord = !middle.isEmpty() && middle.size() <= 4 &&
            std::all_of(middle.begin(), middle.end(), [](QChar c) { return c.isLetter(); });

        if (shortWord) {
            key = middle.toString().toLower() + u'.' + extension;
        }
    }

    if (const auto it = typeTextCache_.constFind(key); it != typeTextCache_.cend()) {
        return it.value();
    }

    // Bound the cache against pathological result sets of unique extensions.
    static constexpr qsizetype MaxCachedTypes = 4096;

    if (typeTextCache_.size() >= MaxCachedTypes) {
        typeTextCache_.clear();
    }

    const QMimeDatabase mimeDatabase;
    const QMimeType mimeType = mimeDatabase.mimeTypeForFile(
        QStringLiteral("x.") + key,
        QMimeDatabase::MatchExtension
    );

    QString text;

    if (!mimeType.isValid() || mimeType.isDefault()) {
        text = extension.toUpper() + QStringLiteral(" File");
    } else {
        text = mimeType.comment();

        if (text.isEmpty()) {
            text = mimeType.name();
        }
    }

    typeTextCache_.insert(key, text);
    return text;
}

std::optional<IndexController::RecordHandle> FileModel::recordHandleForRow(const int row) const
{
    if (row < 0 || row >= static_cast<int>(resultSize())) {
        return std::nullopt;
    }

    return resultAt(row);
}

int FileModel::rowForRecordHandle(const IndexController::RecordHandle& handle) const
{
    if (resultSet_) return resultSet_->rowForHandle(handle);
    for (std::size_t row = 0; row < searchResults_.size(); ++row) {
        const auto& candidate = searchResults_[row];
        if (candidate.indexId == handle.indexId && candidate.generation == handle.generation &&
            candidate.recordIdx == handle.recordIdx && candidate.mountPointIdx == handle.mountPointIdx)
            return static_cast<int>(row);
    }
    return -1;
}

uint32_t FileModel::getRecordIndex(int row) const {
    if (row < 0 || row >= static_cast<int>(resultSize())) {
        return 0;
    }

    return resultAt(row).recordIdx;
}

Qt::ItemFlags FileModel::flags(const QModelIndex &index) const {
    Qt::ItemFlags defaultFlags = QAbstractTableModel::flags(index);

    if (!index.isValid()) {
        return defaultFlags;
    }

    if (index.row() < 0 || index.row() >= static_cast<int>(resultSize())) {
        return defaultFlags;
    }

    if (!controller_ || !controller_->indexController()) {
        return defaultFlags;
    }

    const auto handle = resultAt(index.row());

    const bool mounted = withResultDevice(
        handle,
        [&](const IndexController::DeviceIndex* deviceIndex) -> bool {
            if (!deviceIndex) {
                return false;
            }

            if (static_cast<uint32_t>(deviceIndex->generation) != handle.generation) {
                return false;
            }

            if (!deviceIndex->isReady) {
                return false;
            }

            if (handle.recordIdx >= deviceIndex->fileRecords.size()) {
                return false;
            }

            return hasMountedPath(*deviceIndex, handle);
        }
    );

    if (!mounted) {
        return defaultFlags;
    }

    // Qt::ItemIsDragEnabled is required for QAbstractItemView to initiate a drag.
    // Only mounted results can be dragged because only those have real local paths.
    return index.column() == SearchResultColumn::Name ? (Qt::ItemIsEditable | defaultFlags) : defaultFlags;
}

QStringList FileModel::mimeTypes() const {
    return {"text/uri-list"};
}

QMimeData *FileModel::mimeData(const QModelIndexList &indexes) const {
    if (!controller_ || !controller_->indexController()) {
        return nullptr;
    }

    QList<QUrl> urls;

    // Since selection behavior is SelectRows, 'indexes' contains one entry per column
    // for every selected row. We only process column 0 to ensure each file is added once.
    for (const QModelIndex &index : indexes) {
        if (!index.isValid()) {
            continue;
        }

        if (index.column() != SearchResultColumn::Name) {
            continue;
        }

        if (index.row() < 0 || index.row() >= static_cast<int>(resultSize())) {
            continue;
        }

        const auto handle = resultAt(index.row());

        const std::optional<QUrl> url =
            withResultDevice(
        handle,
                [&](const IndexController::DeviceIndex* deviceIndex) -> std::optional<QUrl> {
                    if (!deviceIndex) {
                        return std::nullopt;
                    }

                    if (static_cast<uint32_t>(deviceIndex->generation) != handle.generation) {
                        return std::nullopt;
                    }

                    if (!deviceIndex->isReady) {
                        return std::nullopt;
                    }

                    if (handle.recordIdx >= deviceIndex->fileRecords.size()) {
                        return std::nullopt;
                    }

                    if (!hasMountedPath(*deviceIndex, handle)) {
                        return std::nullopt;
                    }

                    const FileRecord& rec = deviceIndex->fileRecords[handle.recordIdx];

                    const QString fullPath = mountedFullPathForHandle(
                        *deviceIndex,
                        handle,
                        rec
                    );

                    if (fullPath.isEmpty()) {
                        return std::nullopt;
                    }

                    return QUrl::fromLocalFile(fullPath);
                }
            );

        if (url) {
            urls.append(*url);
        }
    }

    if (urls.isEmpty()) {
        return nullptr;
    }

    auto *mimeData = new QMimeData();
    mimeData->setUrls(urls);

    return mimeData;
}
bool FileModel::setData(const QModelIndex& index, const QVariant& value, int role) {
    if (role != Qt::EditRole || index.column() != 0 || !isMountedRow(index.row())) return false;
    const auto name = value.toString();
    if (name.isEmpty() || name == "." || name == ".." || name.contains('/') || name.contains(QChar(0))) return false;
    Q_EMIT renameRequested(index.row(), name);
    return true;
}
