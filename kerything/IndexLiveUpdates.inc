// SPDX-License-Identifier: GPL-3.0-or-later
// Stable-row, copy-on-write live publication. Never scanner staging or a drive scan.
namespace {
std::vector<uint32_t> updateLivePolicyVisibility(IC::DeviceIndex &d, const IC::DeviceIndex &old,
                                                const IndexPolicy &policy,
                                                const std::vector<uint32_t> &touched,
                                                const std::unordered_set<uint32_t> &touchedSet) {
    std::vector<uint32_t> changed;
    if (!policy.active()) return changed;
    using Mask = PreparedVisibilityPolicy::Mask;
    const PreparedVisibilityPolicy prepared(d, policy);
    const int mounts = prepared.perMount() ? prepared.mountCount() : 0;
    // Bitsets are shared with the previous publication: copy a container
    // (not its pages) before the first edit in this batch.
    bool copiedRecordBits = false;
    std::vector<bool> copiedMountBits(mounts);
    auto bitAt = [](const IndexSharedArray<uint64_t, IndexPages> &bits, uint32_t row) {
        return row / 64 < bits.size() && (bits[row / 64] >> (row % 64) & 1);
    };
    auto editBit = [](IndexSharedArray<uint64_t, IndexPages> &bits, bool &copied, uint32_t row, bool value) {
        if (!copied) {
            bits.values = std::make_shared<IndexPages<uint64_t>>(*bits.values);
            copied = true;
        }
        const auto word = row / 64;
        while (bits.size() <= word) bits.values->push_back(0);
        auto &w = bits.values->edit(word);
        const auto mask = 1ull << (row % 64);
        if (value) w |= mask;
        else w &= ~mask;
    };
    auto setRow = [&](uint32_t row, Mask mask) {
        bool any = false;
        const bool hidden = prepared.recordHidden(d, row, mask);
        if (d.isHiddenRecord(row) != hidden) {
            editBit(d.hiddenRecordBits, copiedRecordBits, row, hidden);
            any = true;
        }
        if (mounts && d.mountHiddenBits.empty() && prepared.partial(d, row, mask)) {
            // First partially visible row: per-mount bits start as copies of
            // the record-level bits, which are exact for every other row.
            d.mountHiddenBits.resize(mounts);
            for (int m = 0; m < mounts; ++m) {
                d.mountHiddenBits[m].values = std::make_shared<IndexPages<uint64_t>>(*d.hiddenRecordBits.values);
                copiedMountBits[m] = true;
            }
        }
        if (std::size_t(mounts) == d.mountHiddenBits.size())
            for (int m = 0; m < mounts; ++m) {
                const bool value = mask >> m & 1;
                if (bitAt(d.mountHiddenBits[m], row) == value) continue;
                bool copied = copiedMountBits[m];
                editBit(d.mountHiddenBits[m], copied, row, value);
                copiedMountBits[m] = copied;
                any = true;
            }
        if (any) changed.push_back(row);
    };
    struct State {
        Mask children = 0;
        bool inheritanceChanged = false, pathChanged = false;
    };
    std::unordered_map<uint32_t, State> checked;
    std::vector<uint32_t> trail, directories;
    std::unordered_set<uint32_t> onTrail;
    const auto visible = [&](uint32_t row) { return ~prepared.exposed(d, row) & prepared.full(); };
    auto ensure = [&](uint32_t row) {
        trail.clear();
        onTrail.clear();
        auto cur = row;
        // Resolve ancestors first, even when a child appeared earlier in the
        // batch than its moved/renamed ancestor. Unchanged ancestors reuse bits.
        // A parent cycle ends the walk; its rows are then hidden below.
        while (cur < d.fileRecords.size() && !checked.contains(cur) && onTrail.insert(cur).second) {
            trail.push_back(cur);
            const auto &r = (*d.fileRecords.values)[cur];
            if (r.flags & (RootFlag | AnchorFlag)) break;
            cur = r.parentRecordIdx;
        }
        for (auto it = trail.rbegin(); it != trail.rend(); ++it) {
            const auto id = *it;
            const auto &r = (*d.fileRecords.values)[id];
            const Mask prior = id < old.fileRecords.size() ? prepared.storedChildrenMask(old, id) : visible(id);
            State state;
            if ((r.flags & InvalidFlag) || d.isDeletedRecord(id)) {
                // Deletion already removes its subtree from orders. Leave bits.
                state.children = prepared.full();
                state.inheritanceChanged = state.children != prior;
                checked.emplace(id, state);
                continue;
            }
            State parent;
            Mask inherited = 0;
            const auto parentRow = uint32_t(r.parentRecordIdx);
            if (!(r.flags & (RootFlag | AnchorFlag)) && parentRow < d.fileRecords.size()) {
                if (auto found = checked.find(parentRow); found != checked.end()) {
                    parent = found->second;
                    inherited = prepared.inheritedFrom(d, parentRow, parent.children);
                } else {
                    // Only a parent cycle leaves an unresolved parent here.
                    parent.inheritanceChanged = true;
                    inherited = prepared.full();
                }
            }
            bool ownPathChanged = false;
            if (touchedSet.contains(id)) {
                ownPathChanged = id >= old.fileRecords.size();
                if (!ownPathChanged) {
                    const auto &before = (*old.fileRecords.values)[id];
                    ownPathChanged = before.parentRecordIdx != r.parentRecordIdx ||
                        old.recordName(id) != d.recordName(id) ||
                        old.fileRecords.namespaceIndexAt(id) != d.fileRecords.namespaceIndexAt(id) ||
                        ((before.flags ^ r.flags) & (RootFlag | AnchorFlag));
                }
            }
            state.pathChanged = ownPathChanged || parent.pathChanged;
            state.children = prior;
            if (touchedSet.contains(id) || parent.inheritanceChanged || state.pathChanged) {
                state.children = prepared.childrenMask(d, id, inherited);
                setRow(id, prepared.rowMask(d, id, state.children));
            }
            state.inheritanceChanged = state.children != prior;
            checked.emplace(id, state);
            // A moved/renamed folder only needs its descendants revisited when
            // its inherited visibility changed, or when an exclusion root lies
            // inside its old or new path. Otherwise descendants keep their bits.
            if ((r.flags & FileRecord_IsDir) &&
                (state.inheritanceChanged ||
                 (state.pathChanged && (prepared.rulesWithin(old, id) || prepared.rulesWithin(d, id)))))
                directories.push_back(id);
        }
    };
    for (auto row : touched) ensure(row);
    // entryOrder is current for this batch. Its parent-identity range gives
    // only this directory's children, with no device-wide descendant scan.
    for (size_t i = 0; i < directories.size(); ++i) {
        const auto parent = directories[i];
        const auto identity = std::pair(d.namespaceForRecord(parent).fsNamespace, d.fileRecords.fsIndexAt(parent));
        auto parentKey = [&](uint32_t row) {
            const auto ns = d.namespaceForRecord(row);
            return std::pair(ns.parentFsNamespace, d.fileRecords[row].parentFsIndex);
        };
        auto it = std::lower_bound(d.entryOrder.begin(), d.entryOrder.end(), identity,
                                   [&](uint32_t row, auto key) { return parentKey(row) < key; });
        for (; it != d.entryOrder.end() && parentKey(*it) == identity; ++it) {
            const auto child = *it;
            if (child == parent || uint32_t((*d.fileRecords.values)[child].parentRecordIdx) != parent ||
                d.isDeletedRecord(child) || ((*d.fileRecords.values)[child].flags & InvalidFlag)) continue;
            ensure(child);
        }
    }
    return changed;
}
} // namespace
IndexController::LiveUpdateApplyResult
IndexController::applyLiveUpdateOperations(const QString &id,
                                           const std::vector<LiveUpdateOperation> &incoming, bool native) {
    PublicationLock publication(*this);
    if (native) {
        std::lock_guard replay(replayMutex_);
        if (auto it = nativeScanReplay_.find(id); it != nativeScanReplay_.end())
            it->second.insert(it->second.end(), incoming.begin(), incoming.end());
    }
    auto operations = std::move(parentRetries_[id]);
    parentRetries_.erase(id);
    operations.insert(operations.end(), incoming.begin(), incoming.end());
    return applyLiveUpdateOperationsLocked(id, operations);
}
IndexController::LiveUpdateApplyResult
IndexController::applyLiveUpdateOperationsLocked(const QString &id,
                                                 const std::vector<LiveUpdateOperation> &operations) {
    LiveUpdateApplyResult result;
    std::shared_ptr<const SearchWorld> before;
    {
        std::shared_lock lock(indexMutex_);
        before = world_;
    }
    size_t device = 0;
    while (device < before->devices.size() && before->devices[device]->deviceId != id)
        ++device;
    if (device == before->devices.size()) {
        result.missingDevice = operations.size();
        return result;
    }
    const auto &old = *before->devices[device];
    auto next = std::make_shared<DeviceIndex>(old);
    auto &d = *next;
    const uint32_t originalSize = old.fileRecords.size();
    std::vector<uint32_t> touched;
    std::unordered_set<uint32_t> touchedSet;
    bool copiedRows = false, copiedNames = false, copiedWide = false;
    std::map<std::pair<quint64, quint64>, std::vector<uint32_t>> changedInodes;
    using EntryKey = std::tuple<quint64, quint64, std::string>;
    std::map<EntryKey, uint32_t> changedEntries;
    auto touch = [&](uint32_t row) {
        if (!copiedRows) {
            d.fileRecords.values = std::make_shared<IndexPages<CompactRecord>>(*old.fileRecords.values);
            copiedRows = true;
        }
        if (touchedSet.insert(row).second)
            touched.push_back(row);
    };
    auto nsAt = [&](uint32_t row) { return d.indexedFsNamespaces[d.fileRecords.namespaceIndexAt(row)]; };
    auto identity = [&](uint32_t row) { return std::pair(nsAt(row), d.fileRecords.fsIndexAt(row)); };
    auto inodeLess = [&](uint32_t a, uint32_t b) {
        auto x = identity(a), y = identity(b);
        return x != y ? x < y : a < b;
    };
    if (d.inodeOrder.empty()) {
        std::vector<uint32_t> rows(originalSize);
        std::iota(rows.begin(), rows.end(), 0);
        tbb::parallel_sort(rows.begin(), rows.end(), inodeLess);
        d.inodeOrder = std::move(rows);
    }
    auto entryKeyOf = [](const DeviceIndex &device, uint32_t row) {
        auto r = device.fileRecords[row];
        auto ns = device.namespaceForRecord(row);
        return std::tuple(ns.parentFsNamespace, r.parentFsIndex, device.recordName(row));
    };
    auto entryLess = [&](uint32_t a, uint32_t b) {
        auto x = entryKeyOf(d, a), y = entryKeyOf(d, b);
        return x != y ? x < y : a < b;
    };
    auto oldEntryLess = [&](uint32_t a, uint32_t b) {
        auto x = entryKeyOf(old, a), y = entryKeyOf(old, b);
        return x != y ? x < y : a < b;
    };
    if (d.entryOrder.empty()) {
        std::vector<uint32_t> rows(originalSize);
        std::iota(rows.begin(), rows.end(), 0);
        tbb::parallel_sort(rows.begin(), rows.end(), oldEntryLess);
        d.entryOrder = std::move(rows);
    }
    // Original rows keep their identity throughout a batch; touched/new rows
    // are checked first, then the sorted immutable inode lookup.
    auto inodeRows = [&](quint64 ns, quint64 inode) {
        std::vector<uint32_t> rows;
        if (auto it = changedInodes.find({ns, inode}); it != changedInodes.end())
            for (auto row : it->second)
                if (!((*d.fileRecords.values)[row].flags & InvalidFlag) &&
                    identity(row) == std::pair(ns, inode))
                    rows.push_back(row);
        const auto &order = d.inodeOrder;
        auto it =
            std::lower_bound(order.begin(), order.end(), std::pair(ns, inode), [&](uint32_t row, auto key) {
                return std::pair(old.indexedFsNamespaces[old.fileRecords.namespaceIndexAt(row)],
                                 old.fileRecords.fsIndexAt(row)) < key;
            });
        for (; it != order.end(); ++it) {
            auto row = *it;
            if (std::pair(old.indexedFsNamespaces[old.fileRecords.namespaceIndexAt(row)],
                          old.fileRecords.fsIndexAt(row)) != std::pair(ns, inode))
                break;
            if (!touchedSet.contains(row) && !((*d.fileRecords.values)[row].flags & InvalidFlag))
                rows.push_back(row);
        }
        return rows;
    };
    auto entryRow = [&](const LiveUpdateOperation &op) {
        const auto bytes = op.nameBytes();
        const std::string_view name(bytes.data(), bytes.size());
        auto matches = [&](uint32_t row) {
            if ((*d.fileRecords.values)[row].flags & InvalidFlag)
                return false;
            auto r = d.fileRecords[row];
            auto ns = d.namespaceForRecord(row);
            return r.parentFsIndex == op.parentInode &&
                   (!op.parentFsNamespace || ns.parentFsNamespace == op.parentFsNamespace) &&
                   d.recordName(row) == name;
        };
        auto changed = changedEntries.find({op.parentFsNamespace, op.parentInode, std::string(name)});
        if (changed != changedEntries.end() && matches(changed->second))
            return changed->second;
        const auto key = std::tuple(op.parentFsNamespace, op.parentInode, name);
        auto it = std::lower_bound(d.entryOrder.begin(), d.entryOrder.end(), key,
                                   [&](uint32_t row, auto key) { return entryKeyOf(old, row) < key; });
        for (; it != d.entryOrder.end() && entryKeyOf(old, *it) == key; ++it)
            if (!touchedSet.contains(*it) && matches(*it))
                return *it;
        return NoParent;
    };
    auto store = [&](uint32_t row, const FileRecord &r, quint64 ns) {
        touch(row);
        const auto nsi =
            uint16_t(std::lower_bound(d.indexedFsNamespaces.begin(), d.indexedFsNamespaces.end(), ns) -
                     d.indexedFsNamespaces.begin());
        auto &c = d.fileRecords.values->edit(row);
        c.size = r.size;
        c.fsIndex = std::min<quint64>(r.fsIndex, UINT32_MAX);
        c.modificationTime = std::min<quint64>(r.modificationTime, UINT32_MAX);
        c.creationTime = r.creationTime;
        c.nameOffset = r.nameOffset;
        c.nameLen = std::min<quint16>(r.nameLen, 255);
        c.namespaceIndex = std::min<quint16>(nsi, 255);
        c.parentRecordIdx = r.parentRecordIdx;
        c.flags = r.flags;
        auto &identities = changedInodes[{ns, r.fsIndex}];
        if (std::find(identities.begin(), identities.end(), row) == identities.end())
            identities.push_back(row);
        auto parentNs = r.parentRecordIdx < d.fileRecords.size() ? nsAt(r.parentRecordIdx) : ns;
        changedEntries[{parentNs, r.parentFsIndex, std::string(d.nameData(r.nameOffset), r.nameLen)}] = row;
        if (r.fsIndex >= UINT32_MAX || r.modificationTime >= UINT32_MAX || r.nameLen >= 255 || nsi >= 255 ||
            d.fileRecords.wide(row)) {
            if (!copiedWide) {
                d.fileRecords.wideValues = std::vector<WideRecordValues>(*old.fileRecords.wideValues.values);
                copiedWide = true;
            }
            auto &wide = *d.fileRecords.wideValues.values;
            auto it = std::lower_bound(wide.begin(), wide.end(), row,
                                       [](auto &value, uint32_t row) { return value.row < row; });
            WideRecordValues value{row, r.fsIndex, r.modificationTime, r.nameLen, nsi};
            if (it != wide.end() && it->row == row)
                *it = value;
            else
                wide.insert(it, value);
        }
    };
    auto eraseTree = [&](uint32_t row) {
        if (row >= d.fileRecords.size() || ((*d.fileRecords.values)[row].flags & InvalidFlag))
            return;
        ++result.deleted;
        touch(row);
        d.fileRecords.values->edit(row).flags |= InvalidFlag;
        if (!((*d.fileRecords.values)[row].flags & FileRecord_IsDir))
            return;
        std::vector<uint32_t> parents{row};
        while (!parents.empty()) {
            const auto parent = parents.back();
            parents.pop_back();
            const auto parentIdentity = identity(parent);
            auto remove = [&](uint32_t child) {
                const auto &c = (*d.fileRecords.values)[child];
                if ((c.flags & InvalidFlag) || quint32(c.parentRecordIdx) != parent)
                    return;
                touch(child);
                d.fileRecords.values->edit(child).flags |= InvalidFlag;
                if (c.flags & FileRecord_IsDir)
                    parents.push_back(child);
            };
            const auto key = std::tuple(parentIdentity.first, parentIdentity.second, std::string_view());
            auto it =
                std::lower_bound(d.entryOrder.begin(), d.entryOrder.end(), key,
                                 [&](uint32_t child, auto key) { return entryKeyOf(old, child) < key; });
            for (; it != d.entryOrder.end(); ++it) {
                auto k = entryKeyOf(old, *it);
                if (std::pair(std::get<0>(k), std::get<1>(k)) != parentIdentity)
                    break;
                remove(*it);
            }
            auto changed = changedEntries.lower_bound({parentIdentity.first, parentIdentity.second, {}});
            for (; changed != changedEntries.end() &&
                   std::pair(std::get<0>(changed->first), std::get<1>(changed->first)) == parentIdentity;
                 ++changed)
                remove(changed->second);
        }
    };
    struct MoveSource {
        uint32_t row;
        LiveUpdateOperation entry;
    };
    std::unordered_map<size_t, MoveSource> moves;
    auto rejectMove = [&](size_t destination) {
        auto it = moves.find(destination);
        if (it == moves.end())
            return;
        const auto &source = it->second.entry;
        auto row = entryRow(source);
        if (row != NoParent && identity(row) == std::pair(source.fsNamespace, source.inode))
            eraseTree(row);
        moves.erase(it);
    };
    std::map<std::pair<quint64, quint64>, std::vector<size_t>> destinations;
    for (size_t i = 0; i < operations.size(); ++i)
        if (operations[i].kind == LiveUpdateOperationKind::Upsert)
            destinations[{operations[i].fsNamespace, operations[i].inode}].push_back(i);
    std::vector<size_t> pending(operations.size());
    std::iota(pending.begin(), pending.end(), 0);
    while (!pending.empty()) {
        const auto beforePass = touched.size();
        std::vector<size_t> retry;
        for (size_t oi : pending) {
            const auto &op = operations[oi];
            if (op.kind == LiveUpdateOperationKind::Ignored)
                continue;
            if (op.kind == LiveUpdateOperationKind::NeedsRescan) {
                ++result.needsRescan;
                continue;
            }
            if (d.isBtrfs() && !d.hasIndexedFsNamespace(op.fsNamespace)) {
                ++result.ignoredUnindexedNamespace;
                continue;
            }
            if (op.kind == LiveUpdateOperationKind::MetadataChanged) {
                auto rows = inodeRows(op.fsNamespace, op.inode);
                if (rows.empty())
                    ++result.missingInode;
                for (auto row : rows) {
                    if ((*d.fileRecords.values)[row].flags & InvalidFlag)
                        continue;
                    auto r = d.fileRecords[row];
                    auto mask = quint8(op.flagsMask & 0x1f);
                    auto flags = quint8((r.flags & ~mask) | (op.flags & mask));
                    auto mtime = quint64(std::max<qint64>(0, op.modificationTime));
                    if (r.size == op.size && r.modificationTime == mtime &&
                        (!op.creationTime || r.creationTime == op.creationTime) && r.flags == flags)
                        continue;
                    r.size = op.size;
                    r.modificationTime = mtime;
                    r.flags = flags;
                    if (op.creationTime)
                        r.creationTime = op.creationTime;
                    // Preserve internal root/anchor bits, which FileRecord omits.
                    r.flags |= (*d.fileRecords.values)[row].flags & ~quint8(0x1f);
                    store(row, r, nsAt(row));
                    ++result.metadataChanged;
                }
                continue;
            }
            auto target = entryRow(op);
            if (op.kind == LiveUpdateOperationKind::DeleteEntry) {
                if (target == NoParent || (op.inode && d.fileRecords.fsIndexAt(target) != op.inode) ||
                    (op.fsNamespace && nsAt(target) != op.fsNamespace)) {
                    ++result.missingEntry;
                    continue;
                }
                bool paired = false;
                auto &candidates = destinations[{nsAt(target), d.fileRecords.fsIndexAt(target)}];
                for (auto j : candidates)
                    if (j > oi && !moves.contains(j)) {
                        auto source = op;
                        source.inode = d.fileRecords.fsIndexAt(target);
                        source.fsNamespace = nsAt(target);
                        source.parentInode = d.fileRecords[target].parentFsIndex;
                        source.parentFsNamespace = d.namespaceForRecord(target).parentFsNamespace;
                        moves[j] = {target, std::move(source)};
                        paired = true;
                        break;
                    }
                if (!paired)
                    eraseTree(target);
                continue;
            }
            if (op.kind != LiveUpdateOperationKind::Upsert) {
                ++result.unsupported;
                continue;
            }
            uint32_t parent = NoParent;
            for (auto row : inodeRows(op.parentFsNamespace, op.parentInode))
                if ((*d.fileRecords.values)[row].flags & FileRecord_IsDir) {
                    parent = row;
                    break;
                }
            if (parent == NoParent &&
                !(d.isBtrfs() && op.parentInode == 256 && d.hasIndexedFsNamespace(op.parentFsNamespace))) {
                // A missing parent cannot resolve an entry path. Never scan a
                // whole drive in response to an ordinary event or a resolution race.
                retry.push_back(oi);
                continue;
            }
            const auto bytes = op.nameBytes();
            if (bytes.size() > UINT16_MAX || uint64_t(d.namePoolSize()) + bytes.size() + 1 > UINT32_MAX) {
                ++result.unsupported;
                rejectMove(oi);
                continue;
            }
            uint32_t row = moves.contains(oi) ? moves.at(oi).row : target;
            if (row < d.fileRecords.size() && !moves.contains(oi) &&
                (d.fileRecords.fsIndexAt(row) != op.inode || nsAt(row) != op.fsNamespace)) {
                eraseTree(row);
                row = NoParent;
            }
            if (row == NoParent) {
                // Close-write after create can carry the same entry, but an actual
                // hard link must remain a separate row.
                if (d.fileRecords.size() >= RecordMask) {
                    rejectMove(oi);
                    ++result.unsupported;
                    continue;
                }
                row = d.fileRecords.size();
            }
            if (row < d.fileRecords.size() && parent != NoParent) {
                // Placing a row below itself or one of its descendants would
                // form a parent cycle (an inconsistent or reordered event
                // stream). Keep the current tree and flag the device stale.
                bool cycle = false;
                ParentWalkGuard guard(parent, d.fileRecords.size());
                for (auto cur = parent; cur < d.fileRecords.size();) {
                    if (cur == row) {
                        cycle = true;
                        break;
                    }
                    const auto &ancestor = (*d.fileRecords.values)[cur];
                    if (ancestor.flags & (RootFlag | AnchorFlag | InvalidFlag))
                        break;
                    cur = ancestor.parentRecordIdx;
                    if (cur < d.fileRecords.size() && !guard.advance(cur)) {
                        cycle = true;
                        break;
                    }
                }
                if (cycle) {
                    ++result.needsRescan;
                    moves.erase(oi);
                    continue;
                }
            }
            FileRecord r{};
            r.fsIndex = op.inode;
            r.parentFsIndex = op.parentInode;
            r.parentRecordIdx = parent;
            r.size = op.size;
            r.modificationTime = std::max<qint64>(0, op.modificationTime);
            r.creationTime = op.creationTime;
            r.flags = op.flags | (op.isDirectory ? FileRecord_IsDir : 0) |
                      (op.isSymlink ? FileRecord_IsSymlink : 0);
            if (parent == NoParent)
                r.flags |= AnchorFlag;
            if (row < d.fileRecords.size() && d.fileRecords.fsIndexAt(row) == op.inode) {
                const auto previous = d.fileRecords[row];
                auto mask = quint8(op.flagsMask & 0x1f);
                r.flags = (previous.flags & ~mask) | (r.flags & mask) | (r.flags & AnchorFlag);
                if (!r.creationTime)
                    r.creationTime = previous.creationTime;
            }
            if (row < d.fileRecords.size() && target != NoParent && target != row)
                eraseTree(target);
            if (row < d.fileRecords.size()) {
                const auto previous = d.fileRecords[row];
                if (previous.fsIndex == r.fsIndex && previous.parentRecordIdx == r.parentRecordIdx &&
                    d.recordName(row) == std::string_view(bytes.data(), bytes.size()) &&
                    previous.size == r.size && previous.modificationTime == r.modificationTime &&
                    previous.creationTime == r.creationTime && previous.flags == (r.flags & 0x1f) &&
                    !((*d.fileRecords.values)[row].flags & InvalidFlag)) {
                    moves.erase(oi);
                    continue;
                }
            }
            const std::string_view newName(bytes.data(), bytes.size());
            if (row < d.fileRecords.size() && !bytes.isEmpty() && d.recordName(row) == newName) {
                // Same entry name (e.g. a close-write upsert): reuse the bytes
                // already in the immutable pool. Only new names copy nameTail.
                r.nameOffset = (*d.fileRecords.values)[row].nameOffset;
                r.nameLen = bytes.size();
            } else {
                if (!copiedNames) {
                    d.nameTail = std::vector<char>(*old.nameTail.values);
                    copiedNames = true;
                }
                r.nameOffset = d.namePoolSize();
                r.nameLen = bytes.size();
                d.nameTail.values->insert(d.nameTail.values->end(), bytes.begin(), bytes.end());
                d.nameTail.values->push_back(0);
            }
            if (row == d.fileRecords.size()) {
                if (!copiedRows) {
                    d.fileRecords.values =
                        std::make_shared<IndexPages<CompactRecord>>(*old.fileRecords.values);
                    copiedRows = true;
                }
                d.fileRecords.values->push_back({});
            }
            store(row, r, op.fsNamespace);
            ++result.upserted;
            if (moves.erase(oi))
                ++result.deleted;
        }
        if (retry.empty())
            break;
        if (touched.size() == beforePass) {
            // Bound unresolved races; missing/unmounted parents do not start scans.
            auto &saved = parentRetries_[id];
            for (auto oi : retry) {
                const auto move = moves.find(oi);
                const size_t slots = move == moves.end() ? 1 : 2;
                if (saved.size() + slots <= 50000 && operations[oi].retryCount < 4) {
                    auto op = operations[oi];
                    ++op.retryCount;
                    if (move != moves.end()) {
                        auto source = move->second.entry;
                        source.retryCount = op.retryCount;
                        saved.push_back(std::move(source));
                        moves.erase(move);
                    }
                    saved.push_back(std::move(op));
                } else {
                    rejectMove(oi);
                    ++result.droppedMissingParent;
                }
            }
            result.missingParent += retry.size();
            break;
        }
        pending = std::move(retry);
    }
    if (touched.empty()) {
        // Cache the lookup even when the first batch had only no-op metadata.
        if (old.inodeOrder.empty() || old.entryOrder.empty()) {
            auto world = std::make_shared<SearchWorld>(*before);
            world->devices[device] = next;
            std::unique_lock lock(indexMutex_);
            world_ = std::move(world);
        }
        return result;
    }
    ++d.contentRevision;
    // A row keeps its coordinate for all live changes. Full launch/manual scans
    // still get a new generation and can compact tombstones and old name bytes.
    auto changedFor = [&](int column) {
        std::vector<uint32_t> rows;
        for (auto row : touched) {
            if (row >= originalSize) {
                rows.push_back(row);
                continue;
            }
            const auto &a = (*old.fileRecords.values)[row];
            const auto &b = (*d.fileRecords.values)[row];
            bool changed =
                column == 0   ? old.recordName(row) != d.recordName(row)
                : column == 1 ? a.size != b.size
                : column == 2
                    ? old.fileRecords.modificationTimeAt(row) != d.fileRecords.modificationTimeAt(row)
                    : std::pair(old.indexedFsNamespaces[old.fileRecords.namespaceIndexAt(row)],
                                old.fileRecords.fsIndexAt(row)) != identity(row);
            if (changed || ((a.flags ^ b.flags) & InvalidFlag) ||
                a.parentRecordIdx != quint32(b.parentRecordIdx))
                rows.push_back(row);
        }
        return rows;
    };
    auto mergeTouched = [&](const auto &input, const auto &rows, auto less, auto oldLess) {
        auto output = std::make_shared<IndexSequence<uint32_t>>(input);
        std::vector<uint32_t> existing;
        for (auto row : rows)
            if (row < originalSize)
                existing.push_back(row);
        output->eraseSorted(existing, oldLess);
        output->insertSorted(rows, less);
        IndexSharedArray<uint32_t, IndexSequence> result;
        result.values = output;
        return result;
    };
    auto nameLess = [&](uint32_t a, uint32_t b) {
        auto c = compareNames(d.recordName(a), d.recordName(b));
        return c ? c < 0 : a < b;
    };
    auto oldNameLess = [&](uint32_t a, uint32_t b) {
        auto c = compareNames(old.recordName(a), old.recordName(b));
        return c ? c < 0 : a < b;
    };
    auto oldInodeLess = [&](uint32_t a, uint32_t b) {
        auto key = [&](uint32_t row) {
            return std::tuple(old.indexedFsNamespaces[old.fileRecords.namespaceIndexAt(row)],
                              old.fileRecords.fsIndexAt(row), row);
        };
        return key(a) < key(b);
    };
    const auto nameRows = changedFor(0), sizeRows = changedFor(1), modifiedRows = changedFor(2),
               inodeChanged = changedFor(3);
    if (!nameRows.empty()) {
        std::vector<uint32_t> implicit;
        if (old.nameOrder.empty()) {
            implicit.resize(originalSize);
            std::iota(implicit.begin(), implicit.end(), 0);
        }
        d.nameOrder =
            old.nameOrder.empty()
                ? mergeTouched(IndexSequence<uint32_t>(std::move(implicit)), nameRows, nameLess, oldNameLess)
                : mergeTouched(*old.nameOrder.values, nameRows, nameLess, oldNameLess);
    }
    std::vector<uint32_t> entryRows;
    for (auto row : touched)
        if (row >= originalSize || entryKeyOf(old, row) != entryKeyOf(d, row))
            entryRows.push_back(row);
    if (!entryRows.empty())
        d.entryOrder = mergeTouched(*d.entryOrder.values, entryRows, entryLess, oldEntryLess);
    if (!inodeChanged.empty())
        d.inodeOrder = mergeTouched(*d.inodeOrder.values, inodeChanged, inodeLess, oldInodeLess);
    if (!sizeRows.empty())
        d.sizeOrder = mergeTouched(
            *old.sizeOrder.values, sizeRows,
            [&](uint32_t a, uint32_t b) {
                auto x = (*d.fileRecords.values)[a].size, y = (*d.fileRecords.values)[b].size;
                return x != y ? x < y : a < b;
            },
            [&](uint32_t a, uint32_t b) {
                auto x = (*old.fileRecords.values)[a].size, y = (*old.fileRecords.values)[b].size;
                return x != y ? x < y : a < b;
            });
    if (!modifiedRows.empty())
        d.modifiedOrder = mergeTouched(
            *old.modifiedOrder.values, modifiedRows,
            [&](uint32_t a, uint32_t b) {
                auto x = d.fileRecords.modificationTimeAt(a), y = d.fileRecords.modificationTimeAt(b);
                return x != y ? x < y : a < b;
            },
            [&](uint32_t a, uint32_t b) {
                auto x = old.fileRecords.modificationTimeAt(a), y = old.fileRecords.modificationTimeAt(b);
                return x != y ? x < y : a < b;
            });
    const auto visibilityRows = updateLivePolicyVisibility(d, old, before->policy, touched, touchedSet);
    auto world = std::make_shared<SearchWorld>(*before);
    world->devices[device] = next;
    const size_t end = world->offsets[device] + d.fileRecords.size();
    if (end > RecordMask + 1ull || (device + 1 < world->devices.size() && end > world->offsets[device + 1])) {
        // Capacity growth is rare; re-merge orders, never rescan a drive.
        auto rebuilt = buildWorld(world->devices, world->policy);
        std::unique_lock lock(indexMutex_);
        world_ = std::move(rebuilt);
        return result;
    }
    auto keyCompare = [&](const SearchWorld &source, int column, uint32_t a, uint32_t b) {
        uint32_t ar, br;
        const auto *ad = source.decode(a, ar);
        const auto *bd = source.decode(b, br);
        if (column == 0) {
            auto c = compareNames(ad->recordName(ar), bd->recordName(br));
            if (c)
                return c < 0;
        } else {
            auto x =
                column == 1 ? (*ad->fileRecords.values)[ar].size : ad->fileRecords.modificationTimeAt(ar);
            auto y =
                column == 1 ? (*bd->fileRecords.values)[br].size : bd->fileRecords.modificationTimeAt(br);
            if (x != y)
                return x < y;
        }
        auto ai = std::upper_bound(source.offsets.begin(), source.offsets.end(), a & RecordMask) -
                  source.offsets.begin();
        auto bi = std::upper_bound(source.offsets.begin(), source.offsets.end(), b & RecordMask) -
                  source.offsets.begin();
        return std::tuple(ai, ar, uint8_t(a >> 24)) < std::tuple(bi, br, uint8_t(b >> 24));
    };
    for (int column = 0; column < 3; ++column) {
        auto rows = column == 0 ? nameRows : column == 1 ? sizeRows : modifiedRows;
        rows.insert(rows.end(), visibilityRows.begin(), visibilityRows.end());
        std::sort(rows.begin(), rows.end());
        rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
        if (rows.empty())
            continue;
        std::vector<uint32_t> changedKeys;
        for (auto row : rows)
            if (!((*d.fileRecords.values)[row].flags & InvalidFlag) && d.isSearchable())
                d.forEachResultMountForRecord(row, [&](int mount) {
                    changedKeys.push_back((uint32_t(uint8_t(mount)) << 24) | (world->offsets[device] + row));
                });
        const auto &input = *before->orders[column];
        auto oldLess = [&](uint32_t a, uint32_t b) { return keyCompare(*before, column, a, b); };
        auto less = [&](uint32_t a, uint32_t b) { return keyCompare(*world, column, a, b); };
        auto output = std::make_shared<IndexSequence<uint32_t>>(input);
        std::vector<uint32_t> removed;
        for (auto row : rows)
            if (row < originalSize)
                old.forEachResultMountForRecord(row, [&](int mount) {
                    removed.push_back((uint32_t(uint8_t(mount)) << 24) | (before->offsets[device] + row));
                });
        output->eraseSorted(removed, oldLess);
        output->insertSorted(changedKeys, less);
        world->orders[column] = std::move(output);
    }
    {
        std::unique_lock lock(indexMutex_);
        world_ = std::move(world);
    }
    return result;
}
