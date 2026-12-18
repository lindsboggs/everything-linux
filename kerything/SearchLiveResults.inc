// SPDX-License-Identifier: GPL-3.0-or-later
// Compare shared record pages, not every indexed entry. No retained change log.
namespace {
using LiveSearchRows = std::vector<std::pair<size_t, uint32_t>>;
std::optional<LiveSearchRows> changedSearchRows(const IC::SearchWorld &before, const IC::SearchWorld &after,
                                                bool paths) {
    constexpr size_t Limit = 4096;
    if (before.offsets != after.offsets || before.devices.size() != after.devices.size() ||
        !(before.policy == after.policy))
        return {};
    LiveSearchRows rows;
    for (size_t i = 0; i < after.devices.size(); ++i) {
        const auto &a = *before.devices[i], &b = *after.devices[i];
        if (a.indexId != b.indexId || a.generation != b.generation || a.isReady != b.isReady ||
            a.mounted != b.mounted || a.showOfflineResults != b.showOfflineResults ||
            a.mountPoints != b.mountPoints || a.primaryMountPoint != b.primaryMountPoint ||
            a.mounts.size() != b.mounts.size() || a.fileRecords.size() > b.fileRecords.size())
            return {};
        for (size_t m = 0; m < a.mounts.size(); ++m) {
            const auto &x = a.mounts[m], &y = b.mounts[m];
            if (x.mountPoint != y.mountPoint || x.root != y.root || x.btrfsRootId != y.btrfsRootId ||
                x.subvolPath != y.subvolPath || x.fsType != y.fsType)
                return {};
        }
        const auto &oldPages = a.fileRecords.values->pages();
        const auto &newPages = b.fileRecords.values->pages();
        std::unordered_set<uint32_t> changed;
        uint32_t first = 0;
        for (size_t p = 0; p < newPages.size(); ++p) {
            const auto &page = *newPages[p];
            if (p >= oldPages.size() || oldPages[p] != newPages[p]) {
                for (size_t offset = 0; offset < page.size(); ++offset) {
                    const auto row = first + offset;
                    const auto &r = page[offset];
                    bool different = row >= a.fileRecords.size();
                    if (!different) {
                        const auto &old = (*a.fileRecords.values)[row];
                        different = std::memcmp(&old, &r, sizeof(r)) != 0;
                        if (!different && a.fileRecords.wideValues.values != b.fileRecords.wideValues.values)
                            different =
                                a.fileRecords.modificationTimeAt(row) !=
                                    b.fileRecords.modificationTimeAt(row) ||
                                a.fileRecords.fsIndexAt(row) != b.fileRecords.fsIndexAt(row) ||
                                a.fileRecords.nameLengthAt(row) != b.fileRecords.nameLengthAt(row) ||
                                a.fileRecords.namespaceIndexAt(row) != b.fileRecords.namespaceIndexAt(row);
                    }
                    if (different)
                        changed.insert(row);
                    if (changed.size() + rows.size() > Limit)
                        return {};
                }
            }
            first += page.size();
        }
        // A policy-relevant directory change can hide/show unchanged descendants.
        if (!forEachChangedVisibilityRow(a, b, [&](uint32_t row) {
                changed.insert(row);
                return changed.size() + rows.size() <= Limit;
            })) return {};
        // A directory rename changes descendant paths even when their own
        // records do not change. Expand only for path-dependent queries/sorts.
        if (paths) {
            std::vector<uint32_t> directories;
            for (auto row : changed) {
                bool structural = row >= a.fileRecords.size();
                const auto &r = (*b.fileRecords.values)[row];
                if (!structural) {
                    const auto &old = (*a.fileRecords.values)[row];
                    structural = a.recordName(row) != b.recordName(row) || old.parentRecordIdx != r.parentRecordIdx ||
                                 ((old.flags ^ r.flags) & (InvalidFlag | FileRecord_IsDir));
                }
                if (structural &&
                    ((r.flags & FileRecord_IsDir) ||
                     (row < a.fileRecords.size() && ((*a.fileRecords.values)[row].flags & FileRecord_IsDir))))
                    directories.push_back(row);
            }
            std::unordered_set<uint32_t> visited;
            for (size_t n = 0; n < directories.size(); ++n) {
                const auto parent = directories[n];
                if (!visited.insert(parent).second)
                    continue;
                for (const auto *d : {&a, &b}) {
                    if (parent >= d->fileRecords.size())
                        continue;
                    if (d->entryOrder.empty())
                        return {};
                    const auto identity = std::pair(d->namespaceForRecord(parent).fsNamespace,
                                                    d->fileRecords.fsIndexAt(parent));
                    auto key = [&](uint32_t row) {
                        const auto ns = d->namespaceForRecord(row);
                        return std::pair(ns.parentFsNamespace, d->fileRecords[row].parentFsIndex);
                    };
                    auto it = std::lower_bound(d->entryOrder.begin(), d->entryOrder.end(), identity,
                                               [&](uint32_t row, auto value) { return key(row) < value; });
                    for (; it != d->entryOrder.end() && key(*it) == identity; ++it) {
                        const auto child = *it;
                        if (child == parent || d->isDeletedRecord(child) ||
                            ((*d->fileRecords.values)[child].flags & InvalidFlag))
                            continue;
                        changed.insert(child);
                        if (changed.size() + rows.size() > Limit)
                            return {};
                        if ((*d->fileRecords.values)[child].flags & FileRecord_IsDir)
                            directories.push_back(child);
                    }
                }
            }
        }
        for (auto row : changed)
            rows.emplace_back(i, row);
    }
    return rows;
}
} // namespace

IndexController::SearchResultPtr
IndexController::patchLiveResults(std::shared_ptr<SearchResultSet> result, const SearchResultPtr &previous,
                                  const std::vector<std::pair<size_t, uint32_t>> &rows,
                                  const std::function<bool(uint32_t)> &accepted) const {
    result->incremental = true;
    result->changedEntriesChecked = rows.size();
    // The unfiltered all-results view already has incrementally maintained orders.
    if (!previous->selected_)
        return result;
    result->selected_ = previous->selected_;
    result->selectedSize_ = previous->selectedSize_;
    const auto &before = *previous->world_, &after = *result->world_;
    const auto column = result->column_;
    auto compare = [&](const SearchWorld &xw, uint32_t x, const SearchWorld &yw, uint32_t y) {
        uint32_t xr, yr;
        auto xd = xw.decode(x, xr), yd = yw.decode(y, yr);
        const auto &a = (*xd->fileRecords.values)[xr], &b = (*yd->fileRecords.values)[yr];
        if (column == SearchResultColumn::Name) {
            auto c = compareNames(xd->recordName(xr), yd->recordName(yr));
            if (c)
                return c;
        } else if (column == SearchResultColumn::Path) {
            auto aPath =
                xd->mountedPathForMountPointIndex(x >> 24, xd->getFullPath(a.parentRecordIdx)).toStdString();
            auto bPath =
                yd->mountedPathForMountPointIndex(y >> 24, yd->getFullPath(b.parentRecordIdx)).toStdString();
            auto c = compareNames(aPath, bPath);
            if (!c)
                c = compareNames(xd->recordName(xr), yd->recordName(yr));
            if (c)
                return c;
        } else {
            auto value = [&](const DeviceIndex *d, uint32_t r, const CompactRecord &c) -> quint64 {
                if (column == SearchResultColumn::Size)
                    return c.size;
                if (column == SearchResultColumn::DateModified)
                    return d->fileRecords.modificationTimeAt(r);
                if (column == SearchResultColumn::DateCreated)
                    return c.creationTime;
                return c.flags & 0x1c;
            };
            auto av = value(xd, xr, a), bv = value(yd, yr, b);
            if (av != bv)
                return av < bv ? -1 : 1;
        }
        if (column == SearchResultColumn::Path || column == SearchResultColumn::DateCreated ||
            column == SearchResultColumn::Attributes)
            return x < y ? -1 : x > y ? 1 : 0;
        auto aKey = std::pair(x & RecordMask, x >> 24), bKey = std::pair(y & RecordMask, y >> 24);
        return aKey < bKey ? -1 : aKey > bKey ? 1 : 0;
    };
    std::unordered_set<uint32_t> remove;
    std::vector<uint32_t> add;
    for (auto [device, row] : rows) {
        const auto &old = *before.devices[device], &now = *after.devices[device];
        std::unordered_set<uint32_t> members;
        auto keys = [&](const DeviceIndex &d, auto fn) {
            if (row >= d.fileRecords.size() || !d.isReady || !d.isSearchable() ||
                ((*d.fileRecords.values)[row].flags & InvalidFlag))
                return;
            d.forEachResultMountForRecord(row, [&](int mount) {
                fn((uint32_t(uint8_t(mount)) << 24) | (after.offsets[device] + row));
            });
        };
        keys(old, [&](uint32_t key) {
            if (previous->rowForHandle(before.handle(key)) >= 0)
                members.insert(key);
        });
        keys(now, [&](uint32_t key) {
            if (!accepted(key))
                return;
            if (members.contains(key) && compare(before, key, after, key) == 0)
                members.erase(key);
            else
                add.push_back(key);
        });
        remove.insert(members.begin(), members.end());
    }
    if (remove.empty() && add.empty())
        return result;
    auto less = [&](uint32_t a, uint32_t b) { return compare(after, a, after, b) < 0; };
    std::sort(add.begin(), add.end(), less);
    result->selectedSize_ = previous->selectedSize_ - remove.size() + add.size();
    result->selected_ = queryArray<uint32_t>(result->selectedSize_);
    auto dest = result->selected_.get();
    auto next = add.begin();
    for (size_t i = 0; i < previous->selectedSize_; ++i) {
        auto key = previous->selected_[i];
        if (remove.contains(key))
            continue;
        while (next != add.end() && less(*next, key))
            *dest++ = *next++;
        *dest++ = key;
    }
    std::copy(next, add.end(), dest);
    return result;
}
