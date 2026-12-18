// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.
#include "IndexController.h"
#include "SearchResultColumns.h"
#include "IndexPolicy.h"
#include <map>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#include <QDate>
#include <QFile>
#include <QDir>
#include <span>
#include <QTextStream>
#include <QProcess>
#include <QStandardPaths>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <numeric>
#include <queue>
#include <re2/re2.h>
#include <stdexcept>
#include <sys/mman.h>
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_invoke.h>
#include <tbb/parallel_sort.h>
#include <tbb/task_arena.h>
#include <tbb/task_group.h>
#include <thread>
#include <tuple>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace {
using IC = IndexController;
constexpr uint32_t NoParent = 0xffffffff, RecordMask = 0x00ffffff;
constexpr uint8_t RootFlag = 0x80, InvalidFlag = 0x40, AnchorFlag = 0x20;
// Brent cycle detection for parent-pointer walks: O(1) memory and bounded by
// the record count, so a corrupt or racing parent cycle cannot hang a walk.
class ParentWalkGuard {
    uint32_t tortoise_;
    std::size_t power_ = 1, lambda_ = 0, steps_ = 0, limit_;

  public:
    ParentWalkGuard(uint32_t start, std::size_t records) : tortoise_(start), limit_(records + 1) {}
    // False once the walk revisits a row or takes more steps than there are rows.
    bool advance(uint32_t next) {
        if (++steps_ > limit_ || next == tortoise_)
            return false;
        if (++lambda_ == power_) {
            tortoise_ = next;
            power_ <<= 1;
            lambda_ = 0;
        }
        return true;
    }
};
bool nativeDosFilesystem(const QString &fsType) {
    const auto fs = fsType.toLower();
    return fs == "ntfs" || fs == "ntfs3" || fs == "vfat" || fs == "fat" || fs == "msdos";
}
// Prepare roots once for a publication/batch, rather than cleaning every root
// for every directory. The scanner's IndexPolicy remains wire-compatible.
//
// Visibility is a mask of mount points on which a row is hidden. With one
// mount point (or more than MaxMaskMounts) the mask is a single bit with the
// historical "visible through any mount" meaning. With 2..MaxMaskMounts mount
// points each bit is one mount point, so excluding /srv/a hides rows there
// while a bind mount at /mnt/a stays visible. Bits of mount points that do not
// expose a row are set; FallbackBit stands for "exposed by no mount point".
// Offline devices are evaluated against their last-known mount geometry.
class PreparedVisibilityPolicy {
  public:
    using Mask = uint64_t;
    static constexpr int MaxMaskMounts = 63;
    static constexpr Mask FallbackBit = 1ull << 63;

  private:
    struct Root {
        QString path, prefix;
        explicit Root(const QString &entry) : path(QDir::cleanPath(entry)),
            prefix(path == "/" ? path : path + '/') {}
    };
    using Roots = std::vector<Root>;
    quint8 excludedAttributes_ = 0;
    Qt::CaseSensitivity sensitivity_;
    std::vector<Roots> mountedRoots_;
    Roots fallbackRoots_;
    int mountCount_ = 0;
    bool perMount_ = false;
    Mask mountBits_ = 0;
    std::vector<Mask> namespaceExposure_;

    bool pathAllowed(const QString &path, const Roots &roots) const {
        for (const auto &root : roots) {
            if (path.size() < root.path.size()) continue;
            if (path.compare(root.path, sensitivity_) == 0 || path.startsWith(root.prefix, sensitivity_))
                return false;
        }
        return true;
    }
    bool directlyAllowedAny(const IC::DeviceIndex &d, uint32_t row) const {
        bool allowed = false, exposed = false;
        std::optional<std::string> relative;
        auto check = [&](int mount, const Roots &roots) {
            if (allowed) return;
            // No relevant roots on this mount: avoid even constructing the path.
            if (roots.empty()) { allowed = true; return; }
            if (!relative) relative = d.getFullPath(row);
            allowed = pathAllowed(d.policyMountedPath(mount, *relative), roots);
        };
        d.forEachPolicyMountPointForRecord(row, [&](int mount) {
            exposed = true;
            if (std::size_t(mount) < mountedRoots_.size()) check(mount, mountedRoots_[mount]);
        });
        if (!exposed) check(IC::RecordHandle::NoMountPoint, fallbackRoots_);
        return allowed;
    }

  public:
    PreparedVisibilityPolicy(const IC::DeviceIndex &d, const IndexPolicy &policy) {
        const bool native = nativeDosFilesystem(d.fsType);
        sensitivity_ = native ? Qt::CaseInsensitive : Qt::CaseSensitive;
        if (!policy.includeHidden) excludedAttributes_ |= FileRecord_IsHidden;
        if (!policy.includeSystem) excludedAttributes_ |= FileRecord_IsSystem;
        Roots common;
        QStringList relativeSystem;
        for (const auto &entry : policy.excludedFolders)
            if (!entry.isEmpty()) common.emplace_back(entry);
        if (!policy.includeSystem)
            for (const auto &entry : policy.systemFolders) {
                if (entry.isEmpty()) continue;
                if (QDir::isAbsolutePath(entry)) {
                    if (!native) common.emplace_back(entry);
                } else if (native) relativeSystem.push_back(entry);
            }
        auto forMount = [&](const QString &mount) {
            auto roots = common;
            for (const auto &entry : relativeSystem)
                roots.emplace_back(QDir(mount).filePath(entry));
            return roots;
        };
        const auto &points = d.policyMountPoints();
        for (const auto &mount : points) mountedRoots_.push_back(forMount(mount));
        fallbackRoots_ = forMount(d.policyPrimaryMountPoint());
        mountCount_ = std::min<int>(points.size(), 255);
        perMount_ = mountCount_ >= 2 && mountCount_ <= MaxMaskMounts;
        if (!perMount_) return;
        mountBits_ = (1ull << mountCount_) - 1;
        // Exposure depends only on a record's namespace: precompute it.
        const auto &infos = d.policyMounts();
        std::vector<int> info(mountCount_, -1);
        for (int m = 0; m < mountCount_; ++m)
            for (std::size_t j = 0; j < infos.size(); ++j)
                if (infos[j].mountPoint == points[m]) { info[m] = int(j); break; }
        namespaceExposure_.assign(std::max<std::size_t>(1, d.indexedFsNamespaces.size()), 0);
        for (std::size_t ns = 0; ns < namespaceExposure_.size(); ++ns)
            for (int m = 0; m < mountCount_; ++m) {
                const bool exposes = !d.usesNamespaceAwareMountExpansion() ||
                    (info[m] >= 0 && infos[info[m]].btrfsRootId && ns < d.indexedFsNamespaces.size() &&
                     infos[info[m]].btrfsRootId == d.indexedFsNamespaces[ns]);
                if (exposes) namespaceExposure_[ns] |= 1ull << m;
            }
    }
    bool perMount() const { return perMount_; }
    int mountCount() const { return mountCount_; }
    Mask full() const { return perMount_ ? (mountBits_ | FallbackBit) : 1; }
    Mask exposed(const IC::DeviceIndex &d, uint32_t row) const {
        if (!perMount_) return 1;
        const auto ns = d.fileRecords.namespaceIndexAt(row);
        const Mask m = ns < namespaceExposure_.size() ? namespaceExposure_[ns] : mountBits_;
        return m ? m : FallbackBit;
    }
    bool attributesAllowed(quint8 flags) const { return !(flags & excludedAttributes_); }
    // Mounts on which this row's own attributes or path exclude it. A
    // filesystem root's attributes affect its row, not its descendants.
    Mask directHidden(const IC::DeviceIndex &d, uint32_t row) const {
        const auto flags = (*d.fileRecords.values)[row].flags;
        if (!(flags & RootFlag) && !attributesAllowed(flags)) return full();
        if (!(flags & (FileRecord_IsDir | FileRecord_IsSymlink | AnchorFlag))) return 0;
        if (!perMount_) return directlyAllowedAny(d, row) ? 0 : 1;
        Mask hidden = 0;
        std::optional<std::string> relative;
        auto check = [&](const Roots &roots, int mount, Mask bit) {
            if (roots.empty()) return;
            if (!relative) relative = d.getFullPath(row);
            if (!pathAllowed(d.policyMountedPath(mount, *relative), roots)) hidden |= bit;
        };
        for (int m = 0; m < mountCount_; ++m) check(mountedRoots_[m], m, 1ull << m);
        check(fallbackRoots_, IC::RecordHandle::NoMountPoint, FallbackBit);
        return hidden;
    }
    // The mask a row passes to its children, given what it inherited.
    Mask childrenMask(const IC::DeviceIndex &d, uint32_t row, Mask inherited) const {
        if (((*d.fileRecords.values)[row].flags & InvalidFlag) || d.isDeletedRecord(row)) return full();
        return (inherited | directHidden(d, row) | ~exposed(d, row)) & full();
    }
    // A child inherits only through mount points that expose its parent.
    Mask inheritedFrom(const IC::DeviceIndex &d, uint32_t parent, Mask parentChildren) const {
        return parentChildren & exposed(d, parent);
    }
    Mask rowMask(const IC::DeviceIndex &d, uint32_t row, Mask children) const {
        const auto flags = (*d.fileRecords.values)[row].flags;
        return (flags & RootFlag) && !attributesAllowed(flags) ? full() : children;
    }
    bool recordHidden(const IC::DeviceIndex &d, uint32_t row, Mask mask) const {
        const auto e = exposed(d, row);
        return (mask & e) == e;
    }
    // Visible on some exposing mount points but hidden on others.
    bool partial(const IC::DeviceIndex &d, uint32_t row, Mask mask) const {
        if (!perMount_) return false;
        const auto e = exposed(d, row) & mountBits_;
        return (mask & e) && (mask & e) != e;
    }
    // Reconstruct the row mask of a published index from its stored bits.
    Mask storedRowMask(const IC::DeviceIndex &d, uint32_t row) const {
        if (!perMount_) return d.isHiddenRecord(row) ? 1 : 0;
        if (d.isHiddenRecord(row)) return full();
        const auto e = exposed(d, row);
        Mask mask = full() & ~e;
        for (int m = 0; m < mountCount_ && std::size_t(m) < d.mountHiddenBits.size(); ++m) {
            const auto &bits = d.mountHiddenBits[m];
            if ((e >> m & 1) && row / 64 < bits.size() && (bits[row / 64] >> (row % 64) & 1)) mask |= 1ull << m;
        }
        return mask;
    }
    // The mask a published row passed to its children.
    Mask storedChildrenMask(const IC::DeviceIndex &d, uint32_t row) const {
        const auto flags = (*d.fileRecords.values)[row].flags;
        if ((flags & InvalidFlag) || d.isDeletedRecord(row)) return full();
        if ((flags & RootFlag) && !attributesAllowed(flags)) return childrenMask(d, row, 0);
        return storedRowMask(d, row);
    }
    // Whether any exclusion root lies at or below this row's path on some mount.
    // If none does, renaming/moving the row cannot change descendants' visibility.
    bool rulesWithin(const IC::DeviceIndex &d, uint32_t row) const {
        if (row >= d.fileRecords.size()) return false;
        const auto relative = d.getFullPath(row);
        if (relative.empty()) return true; // unknown path: stay conservative
        auto test = [&](const Roots &roots, int mount) {
            if (roots.empty()) return false;
            const auto path = d.policyMountedPath(mount, relative);
            const auto prefix = path == "/" ? path : path + '/';
            for (const auto &root : roots)
                if (root.path.compare(path, sensitivity_) == 0 || root.path.startsWith(prefix, sensitivity_))
                    return true;
            return false;
        };
        for (std::size_t m = 0; m < mountedRoots_.size(); ++m)
            if (test(mountedRoots_[m], int(m))) return true;
        return test(fallbackRoots_, IC::RecordHandle::NoMountPoint);
    }
};
// Visibility bits use the same shared-page representation as records. Compare
// only changed pages; ordinary metadata batches retain the entire bitset pointer.
template <class Fn>
bool forEachChangedBit(const IndexPages<uint64_t> *oldBits, const IndexPages<uint64_t> *newBits, Fn &fn) {
    if (oldBits == newBits) return true;
    static const IndexPages<uint64_t> empty;
    const auto &oldPages = (oldBits ? *oldBits : empty).pages();
    const auto &newPages = (newBits ? *newBits : empty).pages();
    size_t firstWord = 0;
    for (size_t p = 0; p < std::max(oldPages.size(), newPages.size()); ++p) {
        const auto *old = p < oldPages.size() ? oldPages[p].get() : nullptr;
        const auto *now = p < newPages.size() ? newPages[p].get() : nullptr;
        const auto words = std::max(old ? old->size() : 0, now ? now->size() : 0);
        if (old != now)
            for (size_t w = 0; w < words; ++w) {
                auto bits = (old && w < old->size() ? (*old)[w] : 0) ^
                            (now && w < now->size() ? (*now)[w] : 0);
                while (bits) {
                    if (!fn(uint32_t((firstWord + w) * 64 + std::countr_zero(bits)))) return false;
                    bits &= bits - 1;
                }
            }
        firstWord += words;
    }
    return true;
}
// Rows whose record-level or per-mount visibility differs. A missing
// per-mount bitset means "same as the record-level bits". May repeat rows.
template <class Fn>
bool forEachChangedVisibilityRow(const IC::DeviceIndex &a, const IC::DeviceIndex &b, Fn fn) {
    if (!forEachChangedBit(a.hiddenRecordBits.values.get(), b.hiddenRecordBits.values.get(), fn)) return false;
    for (size_t m = 0; m < std::max(a.mountHiddenBits.size(), b.mountHiddenBits.size()); ++m) {
        const auto *x = (m < a.mountHiddenBits.size() ? a.mountHiddenBits[m] : a.hiddenRecordBits).values.get();
        const auto *y = (m < b.mountHiddenBits.size() ? b.mountHiddenBits[m] : b.hiddenRecordBits).values.get();
        if (!forEachChangedBit(x, y, fn)) return false;
    }
    return true;
}
bool samePolicyVisibility(const IC::DeviceIndex &a, const IC::DeviceIndex &b) {
    return forEachChangedVisibilityRow(a, b, [](uint32_t) { return false; });
}
unsigned char lower(unsigned char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }
std::string folded(std::string_view s) {
    std::string out(s);
    for (char &c : out)
        c = char(lower((unsigned char)c));
    return out;
}
int compareNames(std::string_view a, std::string_view b) {
    auto n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) {
        auto x = lower(a[i]), y = lower(b[i]);
        if (x != y)
            return x < y ? -1 : 1;
    }
    return a.size() < b.size() ? -1 : a.size() > b.size() ? 1 : 0;
}
bool word(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
struct TextMatchOptions {
    bool matchCase,matchWholeWord;
    TextMatchOptions(bool sensitive,bool whole):matchCase(sensitive),matchWholeWord(whole) {}
    TextMatchOptions(const IC::SearchOptions &o):matchCase(o.matchCase),matchWholeWord(o.matchWholeWord) {}
};
bool textMatch(std::string_view name, const std::string &term, const TextMatchOptions &options) {
    if (term.empty())
        return true;
    if (options.matchWholeWord && std::any_of(name.begin(),name.end(),[](unsigned char c){return c>=128;})) {
        auto subject=QString::fromUtf8(name.data(),name.size()), needle=QString::fromStdString(term);
        auto sensitivity=options.matchCase?Qt::CaseSensitive:Qt::CaseInsensitive;
        qsizetype pos=0;
        auto isWord=[](QChar c){return c.isLetterOrNumber()||c=='_';};
        while((pos=subject.indexOf(needle,pos,sensitivity))>=0) {
            auto end=pos+needle.size();
            if((pos==0||!isWord(subject[pos-1]))&&(end==subject.size()||!isWord(subject[end])))return true;
            ++pos;
        }
        return false;
    }
#if defined(__SSE2__)
    if (term.size() == 1 && !options.matchWholeWord) {
        auto needle = static_cast<unsigned char>(term[0]);
        bool fold = !options.matchCase && lower(needle) >= 'a' && lower(needle) <= 'z';
        if (fold)
            needle = lower(needle);
        auto target = _mm_set1_epi8(char(needle));
        auto mask = _mm_set1_epi8(0x20);
        std::size_t pos = 0;
        for (; pos + 16 <= name.size(); pos += 16) {
            auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i *>(name.data() + pos));
            if (fold)
                bytes = _mm_or_si128(bytes, mask);
            if (_mm_movemask_epi8(_mm_cmpeq_epi8(bytes, target)))
                return true;
        }
        for (; pos < name.size(); ++pos)
            if ((fold ? lower(name[pos]) : static_cast<unsigned char>(name[pos])) == needle)
                return true;
        return false;
    }
#endif
    for (std::size_t start = 0; start <= name.size();) {
        const char *hit = options.matchCase
                              ? static_cast<const char *>(::memmem(name.data() + start, name.size() - start,
                                                                   term.data(), term.size()))
                              : ::strcasestr(name.data() + start, term.c_str());
        if (!hit)
            return false;
        auto pos = std::size_t(hit - name.data());
        if (pos + term.size() > name.size())
            return false;
        if (!options.matchWholeWord || ((!pos || !word(name[pos - 1])) &&
                                        (pos + term.size() == name.size() || !word(name[pos + term.size()]))))
            return true;
        start = pos + 1;
    }
    return false;
}
// Large query buffers bypass libc's adaptive mmap threshold. Releasing a
// result/cache releases its pages, rather than retaining tens of MB per arena.
template <class T> std::shared_ptr<T[]> queryArray(std::size_t n) {
    if (!n)
        return std::shared_ptr<T[]>(new T[0]);
    auto bytes = n * sizeof(T);
    auto memory = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED)
        throw std::bad_alloc();
#ifdef MADV_HUGEPAGE
    ::madvise(memory, bytes, MADV_HUGEPAGE);
#endif
    return std::shared_ptr<T[]>(static_cast<T *>(memory), [bytes](T *p) { ::munmap(p, bytes); });
}
template <class T> struct QueryArray {
    std::shared_ptr<T[]> memory;
    std::size_t count;
    explicit QueryArray(std::size_t n, T value = T{}) : memory(queryArray<T>(n)), count(n) {
        if (value != T{})
            std::fill(memory.get(), memory.get() + n, value);
    }
    T &operator[](std::size_t i) { return memory[i]; }
    const T &operator[](std::size_t i) const { return memory[i]; }
};
struct NameTerm {
    std::string text;
    bool fold, whole, foldFirst;
    unsigned char first;
#if defined(__SSE2__)
    __m128i target;
#endif
    NameTerm(const std::string &t, const IC::SearchOptions &o)
        : text(t), fold(!o.matchCase), whole(o.matchWholeWord),
          first(t.empty() ? 0 : static_cast<unsigned char>(t[0])) {
        foldFirst = fold && lower(first) >= 'a' && lower(first) <= 'z';
        if (foldFirst)
            first = lower(first);
#if defined(__SSE2__)
        target = _mm_set1_epi8(char(first));
#endif
    }
    [[gnu::always_inline]] bool matches(std::string_view name) const {
        if (text.empty())
            return true;
        if (name.size() < text.size())
            return false;
        if (whole)
            return textMatch(name, text, {!fold, true});
        auto verify = [&](std::size_t pos) {
            if (pos + text.size() > name.size())
                return false;
            for (std::size_t j = 1; j < text.size(); ++j)
                if ((fold ? lower(name[pos + j]) : static_cast<unsigned char>(name[pos + j])) !=
                    static_cast<unsigned char>(text[j]))
                    return false;
            return true;
        };
#if defined(__SSE2__)
        auto check = [&](__m128i bytes, std::size_t pos, unsigned valid) {
            if (foldFirst)
                bytes = _mm_or_si128(bytes, _mm_set1_epi8(0x20));
            unsigned bits = unsigned(_mm_movemask_epi8(_mm_cmpeq_epi8(bytes, target))) & valid;
            while (bits) {
                auto bit = std::countr_zero(bits);
                if (verify(pos + bit))
                    return true;
                bits &= bits - 1;
            }
            return false;
        };
        std::size_t pos = 0;
        for (; pos + 16 <= name.size(); pos += 16)
            if (check(_mm_loadu_si128(reinterpret_cast<const __m128i *>(name.data() + pos)), pos, 0xffff))
                return true;
        if (name.size() >= 16) {
            if (pos < name.size())
                return check(
                    _mm_loadu_si128(reinterpret_cast<const __m128i *>(name.data() + name.size() - 16)),
                    name.size() - 16, 0xffff);
            return false;
        }
        if (name.size() >= 8) {
            if (check(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(name.data())), 0, 0xff))
                return true;
            if (name.size() > 8)
                return check(
                    _mm_loadl_epi64(reinterpret_cast<const __m128i *>(name.data() + name.size() - 8)),
                    name.size() - 8, 0xff);
            return false;
        }
#endif
        for (std::size_t i = 0; i + text.size() <= name.size(); ++i)
            if ((foldFirst ? lower(name[i]) : static_cast<unsigned char>(name[i])) == first && verify(i))
                return true;
        return false;
    }
};
tbb::task_arena &searchArena() {
    static tbb::task_arena arena(std::max(1, std::min(16, int(std::thread::hardware_concurrency()))));
    return arena;
}
} // namespace
struct IndexController::Staging {
    std::mutex mutex;
    std::shared_ptr<DeviceIndex> device = std::make_shared<DeviceIndex>();
    std::shared_ptr<const DeviceIndex> previous;
    std::vector<FileRecord> records;
    std::vector<FileRecordNamespace> namespaces;
    std::vector<char> names;
    // Raw scans stay in RAM. No cache files, mmap writeback or SSD staging.
    QString error;
    bool built = false;
};
struct IndexController::SearchWorld {
    IndexPolicy policy;
    std::vector<std::shared_ptr<const DeviceIndex>> devices;
    std::vector<uint32_t> offsets;
    std::array<std::shared_ptr<const IndexSequence<uint32_t>>, 3> orders;
    const DeviceIndex *decode(uint32_t key, uint32_t &row) const {
        auto record = key & RecordMask;
        auto p = std::upper_bound(offsets.begin(), offsets.end(), record);
        if (p == offsets.begin())
            return nullptr;
        auto i = std::size_t(p - offsets.begin() - 1);
        if (i >= devices.size())
            return nullptr;
        row = record - offsets[i];
        return devices[i].get();
    }
    RecordHandle handle(uint32_t key) const {
        uint32_t r = 0;
        auto d = decode(key, r);
        if (!d)
            return {};
        return {r, uint16_t(d->indexId), uint32_t(d->generation), uint8_t(key >> 24)};
    }
};
IndexController::IndexController(QObject *parent) : QObject(parent), world_(buildWorld({})) {}
void IndexController::updatePolicyVisibility(DeviceIndex &d, const IndexPolicy &policy) {
    d.hiddenRecordBits = std::vector<uint64_t>{};
    d.mountHiddenBits.clear();
    if (!policy.active() || d.fileRecords.empty()) return;
    using Mask = PreparedVisibilityPolicy::Mask;
    const uint32_t n = d.fileRecords.size();
    auto &records = *d.fileRecords.values;
    const PreparedVisibilityPolicy prepared(d, policy);
    // 0 = unvisited, 3 = on the current trail, 2 = resolved.
    std::vector<uint8_t> state(n);
    // One byte per row for the common single-mask case; full masks only
    // for multi-mount devices that track visibility per mount point.
    std::vector<uint8_t> narrow;
    std::vector<Mask> wide;
    if (prepared.perMount()) wide.resize(n);
    else narrow.resize(n);
    auto children = [&](uint32_t r) -> Mask { return wide.empty() ? narrow[r] : wide[r]; };
    auto setChildren = [&](uint32_t r, Mask m) {
        if (wide.empty()) narrow[r] = uint8_t(m);
        else wide[r] = m;
    };
    std::vector<uint32_t> trail;
    for (uint32_t row = 0; row < n; ++row) {
        if (state[row]) continue;
        trail.clear();
        auto cur = row;
        while (cur < n && !state[cur]) {
            state[cur] = 3;
            trail.push_back(cur);
            if (records[cur].flags & (RootFlag | AnchorFlag | InvalidFlag)) { cur = NoParent; break; }
            cur = records[cur].parentRecordIdx;
        }
        // Reaching a row of the current trail is a parent cycle: hide it.
        Mask inherited = 0;
        if (cur < n)
            inherited = state[cur] == 2 ? prepared.inheritedFrom(d, cur, children(cur)) : prepared.full();
        // Parent first: excluded subtrees need no per-descendant path building
        // unless a mount point still exposes them.
        for (auto it = trail.rbegin(); it != trail.rend(); ++it) {
            const auto id = *it;
            // Hidden on every mount point that exposes it: no path to build.
            const auto exposure = prepared.exposed(d, id);
            const auto own = (inherited & exposure) == exposure ? prepared.full()
                                                                 : prepared.childrenMask(d, id, inherited);
            setChildren(id, own);
            state[id] = 2;
            inherited = prepared.inheritedFrom(d, id, own);
        }
    }
    const auto words = (std::size_t(n) + 63) / 64;
    std::vector<uint64_t> hidden(words);
    const int mounts = prepared.perMount() ? prepared.mountCount() : 0;
    std::vector<std::vector<uint64_t>> perMount(mounts, std::vector<uint64_t>(mounts ? words : 0));
    bool partial = false;
    for (uint32_t row = 0; row < n; ++row) {
        // Root attributes hide the root row, but are not inherited by children.
        const auto mask = prepared.rowMask(d, row, children(row));
        const auto bit = 1ull << (row % 64);
        if (prepared.recordHidden(d, row, mask)) hidden[row / 64] |= bit;
        if (mounts) {
            for (int m = 0; m < mounts; ++m)
                if (mask >> m & 1) perMount[m][row / 64] |= bit;
            partial = partial || prepared.partial(d, row, mask);
        }
    }
    d.hiddenRecordBits = std::move(hidden);
    if (partial)
        for (auto &bits : perMount) {
            d.mountHiddenBits.emplace_back();
            d.mountHiddenBits.back() = std::move(bits);
        }
}
IndexPolicy IndexController::currentIndexPolicy() const {
    std::shared_lock lock(indexMutex_);return indexPolicy_;
}
void IndexController::setIndexPolicy(const IndexPolicy &policy) {
    PublicationLock publication(*this);
    std::vector<std::shared_ptr<const DeviceIndex>> devices;
    {
        std::unique_lock lock(indexMutex_); indexPolicy_=policy; devices=world_->devices;
    }
    for (auto &old:devices) {
        auto next=std::make_shared<DeviceIndex>(*old); updatePolicyVisibility(*next,policy); old=std::move(next);
    }
    auto world=buildWorld(std::move(devices),currentIndexPolicy());
    std::unique_lock lock(indexMutex_);world_=std::move(world);
}
void IndexController::setSavedIndexInfoProvider(SavedIndexInfoProvider p) {
    std::unique_lock lock(indexMutex_);
    savedIndexInfoProvider_ = std::move(p);
}
std::shared_ptr<const IndexController::DeviceIndex> IndexController::sharedDeviceIndex(quint64 id) const {
    std::shared_lock lock(indexMutex_);
    for (auto &d : world_->devices)
        if (d->indexId == id)
            return d;
    return {};
}
const IndexController::DeviceIndex *IndexController::deviceIndex(quint64 id) const {
    return sharedDeviceIndex(id).get();
}
std::shared_ptr<IndexController::Staging> IndexController::stagingForRequest(quint32 id) const {
    std::shared_lock lock(indexMutex_);
    auto it = staging_.find(id);
    return it == staging_.end() ? nullptr : it->second;
}
quint64 IndexController::addDevice(const QString &id, const QString &node, const QString &fs,
                                   const QString &label, const QStringList &points, const QString &primary,
                                   const std::vector<BlockDeviceMountInfo> &mounts, quint32 request) {
    // Runs on the GUI thread when a scan starts. It never takes
    // publicationMutex_, so a long cache load or world merge cannot block it;
    // identity allocation is serialized by indexMutex_ alone.
    {
        std::lock_guard replay(replayMutex_);
        nativeScanReplay_[id].clear();
    }
    auto s = std::make_shared<Staging>();
    auto &d = *s->device;
    std::unique_lock lock(indexMutex_);
    for (auto &old : world_->devices)
        if (old->deviceId == id) {
            s->previous = old;
            d.indexId = old->indexId;
            d.generation = old->generation + 1;
            d.showOfflineResults = old->showOfflineResults;
            d.lastKnownMountPoints = old->lastKnownMountPoints;
            d.lastKnownPrimaryMountPoint = old->lastKnownPrimaryMountPoint;
            d.lastKnownMounts = old->lastKnownMounts;
            break;
        }
    if (!d.indexId)
        for (auto &[r, pending] : staging_)
            if (pending->device->deviceId == id) {
                d.indexId = pending->device->indexId;
                d.generation = pending->device->generation + 1;
                d.lastKnownMountPoints = pending->device->lastKnownMountPoints;
                d.lastKnownPrimaryMountPoint = pending->device->lastKnownPrimaryMountPoint;
                d.lastKnownMounts = pending->device->lastKnownMounts;
                break;
            }
    // A saved index being installed for this device reserved its identity.
    if (!d.indexId)
        if (auto reserved = loadingIndexIds_.find(id); reserved != loadingIndexIds_.end()) {
            d.indexId = reserved->second.first;
            d.generation = reserved->second.second + 1;
        }
    for (auto it = staging_.begin(); it != staging_.end();)
        if (it->second->device->deviceId == id)
            it = staging_.erase(it);
        else
            ++it;
    if (!d.indexId) {
        if (nextIndexId_ > RecordHandle::MaxIndexId)
            throw std::length_error("Too many indexed devices");
        d.indexId = nextIndexId_++;
    }
    d.deviceId = id;
    d.devNode = node;
    d.fsType = fs;
    d.label = label;
    d.mountPoints = points;
    d.primaryMountPoint = primary;
    d.mounts = mounts;
    d.mounted = !points.empty();
    d.rememberMountGeometry();
    staging_[request] = s;
    return d.indexId;
}
void IndexController::appendDeviceFileRecordsByRequestId(quint32 id, const std::vector<FileRecord> &v) {
    if (auto s = stagingForRequest(id)) {
        std::lock_guard lock(s->mutex);
        if (!s->built) {
            s->records.insert(s->records.end(),v.begin(),v.end());
        }
    }
}
void IndexController::appendDeviceFileRecordNamespacesByRequestId(quint32 id,
                                                                  const std::vector<FileRecordNamespace> &v) {
    if (auto s = stagingForRequest(id)) {
        std::lock_guard lock(s->mutex);
        if (!s->built) {
            s->namespaces.insert(s->namespaces.end(),v.begin(),v.end());
        }
    }
}
void IndexController::appendDeviceStringPoolByRequestId(quint32 id, QByteArrayView v) {
    if (auto s = stagingForRequest(id)) {
        std::lock_guard lock(s->mutex);
        if (!s->built)
            s->names.insert(s->names.end(), v.begin(), v.end());
    }
}
bool IndexController::validateScanSidecarsByRequestId(quint32 id, QString *error) {
    auto s = stagingForRequest(id);
    if (!s) {
        if (error)
            *error = QStringLiteral("Scan was cancelled.");
        return false;
    }
    std::lock_guard lock(s->mutex);
    if (!s->error.isEmpty()) { if (error) *error=s->error; return false; }
    const auto n = s->records.size();
    const auto spaces = s->namespaces.size();
    if (spaces && spaces != n) {
        if (error) *error = QStringLiteral("Namespace count does not match records.");
        return false;
    }
    // Name-span validation belongs to the worker's mapping pass, not the GUI.
    return true;
}
void IndexController::buildCompact(Staging &s) {
    if (s.built)
        return;
    auto &d = *s.device;
    // The streaming vector grows geometrically. Release that spare capacity
    // before building the replacement core, not after it overlaps the old core.
    s.names.shrink_to_fit();
    auto input = std::span<FileRecord>(s.records);
    auto spaces = std::span<const FileRecordNamespace>(s.namespaces);
    auto n = input.size();
    if (n > RecordMask)
        throw std::length_error("Compact search world exceeds 16,777,216 records");
    if (!spaces.empty() && spaces.size() != n)
        throw std::runtime_error("Invalid namespace sidecar");
    auto ns = [&](uint32_t i) { return spaces.empty() ? FileRecordNamespace{} : spaces[i]; };
    // Repack names before allocating compact rows. Persistence expects a NUL
    // after each span; raw scanners omit it. Keep just one pool during the
    // expensive old/new-core overlap, including when live rows were deleted.
    {
        std::size_t bytes=0;
        for (uint32_t i=0;i<n;++i) {
            bytes+=std::size_t(input[i].nameLen)+1;
        }
        if (bytes>UINT32_MAX) throw std::length_error("Name pool exceeds 4 GiB");
        std::vector<char> padded; padded.reserve(bytes);
        for (uint32_t i=0;i<n;++i) {
            auto& r=input[i];
            if (uint64_t(r.nameOffset)+r.nameLen>s.names.size()) throw std::runtime_error("Invalid name span");
            const auto start=s.names.data()+r.nameOffset;
            const auto offset=padded.size();
            padded.insert(padded.end(),start,start+r.nameLen); padded.push_back(0);
            r.nameOffset=offset;
        }
        s.names=std::move(padded);
#if defined(__GLIBC__)
        ::malloc_trim(0);
#endif
    }
    auto name = [&](uint32_t i) -> std::string_view {
        auto &r = input[i];
        if (uint64_t(r.nameOffset) + r.nameLen > s.names.size())
            throw std::runtime_error("Invalid name span");
        return {s.names.data() + r.nameOffset, r.nameLen};
    };
    struct Dir {
        uint64_t ns, inode;
        uint32_t row;
    };
    std::vector<Dir> dirs;
    for (uint32_t i = 0; i < n; ++i) {
        if (input[i].flags & FileRecord_IsDir)
            dirs.push_back({ns(i).fsNamespace, input[i].fsIndex, i});
    }
    auto less = [](const Dir &a, const Dir &b) {
        return std::tie(a.ns, a.inode, a.row) < std::tie(b.ns, b.inode, b.row);
    };
    tbb::parallel_sort(dirs.begin(), dirs.end(), less);
    // Resolve parents with transient directory identities, before name reordering.
    for (uint32_t i = 0; i < n; ++i) {
        auto &r = input[i];
        auto space = ns(i);
        r.parentRecordIdx = NoParent;
        if (r.fsIndex == r.parentFsIndex && space.fsNamespace == space.parentFsNamespace) {
            r.flags |= RootFlag;
            continue;
        }
        auto it = std::lower_bound(dirs.begin(), dirs.end(), Dir{space.parentFsNamespace, r.parentFsIndex, 0},
                                   less);
        if (it != dirs.end() && it->ns == space.parentFsNamespace && it->inode == r.parentFsIndex)
            r.parentRecordIdx = it->row;
        else if (d.isBtrfs() && r.parentFsIndex == 256 && space.fsNamespace == space.parentFsNamespace &&
                 std::any_of(d.mounts.begin(), d.mounts.end(),
                             [&](const auto &m) { return m.btrfsRootId == space.fsNamespace; }))
            r.flags |= AnchorFlag;
        else
            r.flags |= InvalidFlag;
    }
    dirs.clear();
    dirs.shrink_to_fit();
    // Missing ancestors/cycles are invalid, never fabricated mount-root paths.
    std::vector<uint8_t> state(n, 0);
    std::vector<uint32_t> chain;
    for (uint32_t i = 0; i < n; ++i) {
        if (state[i])
            continue;
        chain.clear();
        uint32_t cur = i;
        while (cur < n && !state[cur] && !(input[cur].flags & (RootFlag | InvalidFlag | AnchorFlag))) {
            state[cur] = 1;
            chain.push_back(cur);
            cur = input[cur].parentRecordIdx;
        }
        bool valid = cur < n && ((input[cur].flags & (RootFlag | AnchorFlag)) || state[cur] == 2) &&
                     !(input[cur].flags & InvalidFlag);
        if (cur < n && (input[cur].flags & (RootFlag | AnchorFlag)))
            state[cur] = 2;
        for (auto r : chain) {
            state[r] = valid ? 2 : 3;
            if (!valid)
                input[r].flags |= InvalidFlag;
        }
        if (input[i].flags & InvalidFlag)
            state[i] = 3;
    }
    // Sorting reads tiny name references rather than faulting all raw records.
    struct NameRef { uint32_t offset; uint16_t length; };
    std::vector<NameRef> refs(n);
    for (uint32_t i=0;i<n;++i) {
        name(i); // validate before exposing offsets
        refs[i]={input[i].nameOffset,input[i].nameLen};
    }
    std::vector<uint32_t> permutation(n);
    std::iota(permutation.begin(), permutation.end(), 0);
    tbb::parallel_sort(permutation.begin(), permutation.end(), [&](auto a, auto b) {
        int c = compareNames({s.names.data()+refs[a].offset,refs[a].length},
                             {s.names.data()+refs[b].offset,refs[b].length});
        return c ? c < 0 : a < b;
    });
    std::vector<NameRef>().swap(refs);
    std::vector<uint32_t> inverse(n);
    for (uint32_t i = 0; i < n; ++i)
        inverse[permutation[i]] = i;
    // An unchanged volume needs neither a second compact core nor new saved
    // orders. Compare every field and parent/name, not a probabilistic digest.
    if (s.previous && s.previous->fileRecords.size() == n && s.previous->deletedRecordBits.empty()) {
        const auto &previous = *s.previous;
        bool identical = true;
        for (uint32_t old=0;old<n && identical;++old) {
            const auto row = inverse[old];
            const auto &r = input[old];
            const auto before = previous.fileRecords[row];
            const auto parent = r.parentRecordIdx<n ? inverse[r.parentRecordIdx] : NoParent;
            const auto space = ns(old);
            const auto beforeSpace = previous.namespaceForRecord(row);
            identical = r.fsIndex==before.fsIndex && r.size==before.size &&
                r.modificationTime==before.modificationTime && r.creationTime==before.creationTime &&
                r.flags==(*previous.fileRecords.values)[row].flags && parent==before.parentRecordIdx &&
                space.fsNamespace==beforeSpace.fsNamespace &&
                name(old)==previous.recordName(row);
        }
        if (identical) {
            d.fileRecords=previous.fileRecords; d.stringPool=previous.stringPool;
            d.sizeOrder=previous.sizeOrder; d.modifiedOrder=previous.modifiedOrder;
            d.nameOrder=previous.nameOrder;d.inodeOrder=previous.inodeOrder;d.entryOrder=previous.entryOrder;d.nameTail=previous.nameTail;
            d.indexedFsNamespaces=previous.indexedFsNamespaces;
            d.generation=previous.generation; d.contentRevision=previous.contentRevision;
            d.isReady=true; d.staleReasons=IndexStaleReason::None;
            d.lastUpdatedTime=d.lastIndexedTime=QDateTime::currentSecsSinceEpoch();
            std::vector<char>().swap(s.names);
            s.built=true;
            return;
        }
    }
    d.indexedFsNamespaces = {0};
    for (uint32_t i = 0; i < n; ++i) {
        auto space = ns(i).fsNamespace;
        if (space)
            d.indexedFsNamespaces.push_back(space);
    }
    std::sort(d.indexedFsNamespaces.begin(), d.indexedFsNamespaces.end());
    d.indexedFsNamespaces.erase(std::unique(d.indexedFsNamespaces.begin(), d.indexedFsNamespaces.end()),
                                d.indexedFsNamespaces.end());
    d.indexedFsNamespaces.shrink_to_fit();
    if (d.indexedFsNamespaces.size() > 65536)
        throw std::length_error("Too many filesystem namespaces");
    std::vector<CompactRecord> compact(n);
    std::vector<WideRecordValues> wide;
    // Keep the scanner's name pool once. Record ordering does not require a
    // second, reordered copy of every filename.
    for (uint32_t old = 0; old < n; ++old) {
        auto i = inverse[old];
        auto &r = input[old];
        auto &c = compact[i];
        c.fsIndex = r.fsIndex >= UINT32_MAX ? UINT32_MAX : quint32(r.fsIndex);
        c.size = r.size;
        c.modificationTime = r.modificationTime >= UINT32_MAX ? UINT32_MAX : quint32(r.modificationTime);
        c.creationTime = r.creationTime;
        c.parentRecordIdx = r.parentRecordIdx < n ? inverse[r.parentRecordIdx] : NoParent;
        auto namespaceIndex = uint16_t(std::lower_bound(d.indexedFsNamespaces.begin(),
                                                        d.indexedFsNamespaces.end(), ns(old).fsNamespace) -
                                       d.indexedFsNamespaces.begin());
        c.nameOffset = r.nameOffset;
        c.nameLen = std::min<quint16>(r.nameLen, 255);
        c.flags = r.flags;
        c.namespaceIndex = std::min<quint16>(namespaceIndex, 255);
        if (r.fsIndex >= UINT32_MAX || r.modificationTime >= UINT32_MAX || r.nameLen >= 255 ||
            namespaceIndex >= 255)
            wide.push_back({i, r.fsIndex, r.modificationTime, r.nameLen, namespaceIndex});
    }
    std::sort(wide.begin(),wide.end(),[](const auto& a,const auto& b){return a.row<b.row;});
    std::vector<uint32_t>().swap(permutation);
    std::vector<uint32_t>().swap(inverse);
    std::vector<uint8_t>().swap(state);
#if defined(__GLIBC__)
    ::malloc_trim(0);
#endif
    d.nameOrder = std::vector<uint32_t>{}; d.inodeOrder = std::vector<uint32_t>{};
    d.fileRecords = std::move(compact);
    d.fileRecords.wideValues = std::move(wide);
    d.stringPool = std::move(s.names);
    std::vector<FileRecord>().swap(s.records);
    std::vector<FileRecordNamespace>().swap(s.namespaces);
    std::vector<char>().swap(s.names);
    std::vector<uint32_t> sizes(n), modified(n);
    std::iota(sizes.begin(), sizes.end(), 0);
    std::iota(modified.begin(), modified.end(), 0);
    auto &records = *d.fileRecords.values;
    tbb::parallel_invoke(
        [&] {
            tbb::parallel_sort(sizes.begin(), sizes.end(), [&](auto a, auto b) {
                auto x = records[a].size, y = records[b].size;
                return x != y ? x < y : a < b;
            });
        },
        [&] {
            tbb::parallel_sort(modified.begin(), modified.end(), [&](auto a, auto b) {
                auto x = d.fileRecords.modificationTimeAt(a), y = d.fileRecords.modificationTimeAt(b);
                return x != y ? x < y : a < b;
            });
        });
    d.sizeOrder = std::move(sizes);
    d.modifiedOrder = std::move(modified);
    d.contentRevision=s.previous?s.previous->contentRevision+1:1;
    d.isReady = true;
    d.staleReasons = IndexStaleReason::None;
    d.lastUpdatedTime = d.lastIndexedTime = QDateTime::currentSecsSinceEpoch();
    buildLiveLookups(d);
    s.built = true;
}
void IndexController::buildLiveLookups(DeviceIndex& d) {
    const auto n=d.fileRecords.size();
    if(d.nameOrder.empty()){std::vector<uint32_t> rows(n);std::iota(rows.begin(),rows.end(),0);d.nameOrder=std::move(rows);}
    auto inode=[&](uint32_t row){return std::tuple(d.namespaceForRecord(row).fsNamespace,d.fileRecords.fsIndexAt(row),row);};
    auto entry=[&](uint32_t row){const auto r=d.fileRecords[row];return std::tuple(d.namespaceForRecord(row).parentFsNamespace,r.parentFsIndex,d.recordName(row),row);};
    tbb::parallel_invoke([&]{if(d.inodeOrder.empty()){std::vector<uint32_t> rows(n);std::iota(rows.begin(),rows.end(),0);tbb::parallel_sort(rows.begin(),rows.end(),[&](auto a,auto b){return inode(a)<inode(b);});d.inodeOrder=std::move(rows);}},
        [&]{if(d.entryOrder.empty()){std::vector<uint32_t> rows(n);std::iota(rows.begin(),rows.end(),0);tbb::parallel_sort(rows.begin(),rows.end(),[&](auto a,auto b){return entry(a)<entry(b);});d.entryOrder=std::move(rows);}});
}
namespace {
// Result keys hold a 24-bit world row, so all devices share 16,777,216 slots.
// Each device gets its records plus live-growth headroom, 64 Ki-aligned. When
// that does not fit, headroom shrinks step by step down to the exact counts;
// only a world whose records genuinely exceed the key space is rejected. A
// device that outgrows its slot later just triggers a re-merge, never a scan.
constexpr uint64_t SlotCapacity = uint64_t(RecordMask) + 1, SlotAlign = 65536;
uint64_t slotWithHeadroom(uint64_t n) {
    return (n + std::max<uint64_t>(SlotAlign, n / 8) + SlotAlign - 1) / SlotAlign * SlotAlign;
}
uint64_t slotAligned(uint64_t n) { return (n + 1024 + SlotAlign - 1) / SlotAlign * SlotAlign; }
uint64_t slotSmall(uint64_t n) { return (n + 1024 + 1023) / 1024 * 1024; }
uint64_t slotExact(uint64_t n) { return n + 1; }
std::vector<uint32_t> deviceSlotOffsets(const std::vector<std::shared_ptr<const IC::DeviceIndex>> &devices) {
    auto layout = [&](uint64_t (*slot)(uint64_t)) -> std::optional<std::vector<uint32_t>> {
        std::vector<uint32_t> offsets;
        uint64_t offset = 0;
        for (std::size_t i = 0; i < devices.size(); ++i) {
            if (offset > SlotCapacity) return std::nullopt;
            offsets.push_back(uint32_t(offset));
            // The last slot ends at the key space, so it needs no headroom.
            const uint64_t n = devices[i]->fileRecords.size();
            offset += i + 1 == devices.size() ? n : slot(n);
        }
        if (offset > SlotCapacity) return std::nullopt;
        return offsets;
    };
    for (auto slot : {slotWithHeadroom, slotAligned, slotSmall, slotExact})
        if (auto offsets = layout(slot)) return std::move(*offsets);
    uint64_t records = 0;
    for (auto &d : devices) records += d->fileRecords.size();
    throw std::length_error(QStringLiteral("Indexed devices hold %1 records in total; the search world is "
                                           "limited to 16,777,216 records across all devices")
                                .arg(records)
                                .toStdString());
}
} // namespace
std::shared_ptr<const IndexController::SearchWorld>
IndexController::buildWorld(std::vector<std::shared_ptr<const DeviceIndex>> devices, const IndexPolicy &policy) {
    auto w = std::make_shared<SearchWorld>();
    w->policy = policy;
    w->devices = std::move(devices);
    w->offsets = deviceSlotOffsets(w->devices);
    auto merge = [&](int column) {
        auto order = std::make_shared<IndexSequence<uint32_t>>();
        std::size_t count = 0;
        for (auto &d : w->devices)
            if (d->isReady && d->isSearchable())
                count += d->fileRecords.size();
        order->reserve(count);
        struct Cursor {
            std::size_t device;
            uint32_t position, row;
        };
        auto rowAt = [&](std::size_t device, uint32_t pos) {
            auto &d = *w->devices[device];
            return column == 0 ? (d.nameOrder.empty() ? pos : d.nameOrder[pos]) : column == 1 ? d.sizeOrder[pos] : d.modifiedOrder[pos];
        };
        auto cmp = [&](const Cursor &a, const Cursor &b) {
            auto &x = *w->devices[a.device];
            auto &y = *w->devices[b.device];
            if (column == 0) {
                auto c = compareNames(x.recordName(a.row), y.recordName(b.row));
                if (c)
                    return c > 0;
            } else {
                auto &xr = (*x.fileRecords.values)[a.row];
                auto &yr = (*y.fileRecords.values)[b.row];
                auto k = column == 1 ? xr.size : x.fileRecords.modificationTimeAt(a.row);
                auto l = column == 1 ? yr.size : y.fileRecords.modificationTimeAt(b.row);
                if (k != l)
                    return k > l;
            }
            return std::tie(a.device, a.row) > std::tie(b.device, b.row);
        };
        std::priority_queue<Cursor, std::vector<Cursor>, decltype(cmp)> heap(cmp);
        for (std::size_t i = 0; i < w->devices.size(); ++i) {
            auto &d = *w->devices[i];
            if (d.isReady && d.isSearchable() && !d.fileRecords.empty())
                heap.push({i, 0, rowAt(i, 0)});
        }
        while (!heap.empty()) {
            auto c = heap.top();
            heap.pop();
            auto &d = *w->devices[c.device];
            const auto flags=(*d.fileRecords.values)[c.row].flags;
            if (!(flags & InvalidFlag))
                d.forEachResultMountForRecord(c.row, [&](int m) {
                    order->push_back((uint32_t(uint8_t(m)) << 24) | (w->offsets[c.device] + c.row));
                });
            if (++c.position < d.fileRecords.size()) {
                c.row = rowAt(c.device, c.position);
                heap.push(c);
            }
        }
        w->orders[column] = order;
    };
    tbb::parallel_invoke([&] { merge(0); }, [&] { merge(1); }, [&] { merge(2); });
    return w;
}
bool IndexController::publishDevice(std::shared_ptr<const DeviceIndex> candidate,
                                    const std::shared_ptr<const DeviceIndex> &expected, bool runtimeOnly) {
    PublicationLock publication(*this);
    std::vector<std::shared_ptr<const DeviceIndex>> devices;
    {
        std::shared_lock lock(indexMutex_);
        devices = world_->devices;
    }
    auto it = std::find_if(devices.begin(), devices.end(),
                           [&](auto &d) { return d->indexId == candidate->indexId; });
    if (it == devices.end())
        return false; // forgotten while a worker built: never resurrect
    auto current = *it;
    auto copyRuntime = [](DeviceIndex &to, const DeviceIndex &from) {
        to.mounted = from.mounted;
        to.showOfflineResults = from.showOfflineResults;
        to.mountPoints = from.mountPoints;
        to.primaryMountPoint = from.primaryMountPoint;
        to.mounts = from.mounts;
        to.label = from.label;
        to.devNode = from.devNode;
        to.fsType = from.fsType;
        to.lastKnownMountPoints = from.lastKnownMountPoints;
        to.lastKnownPrimaryMountPoint = from.lastKnownPrimaryMountPoint;
        to.lastKnownMounts = from.lastKnownMounts;
    };
    std::shared_ptr<DeviceIndex> next;
    if (runtimeOnly) {
        // A runtime update overlays the newest core, not obsolete rows/generation.
        next = std::make_shared<DeviceIndex>(*current);
        copyRuntime(*next, *candidate);
    } else {
        if (!expected || current->generation != expected->generation ||
            current->fileRecords.values != expected->fileRecords.values)
            return false;
        next = std::make_shared<DeviceIndex>(*candidate);
        copyRuntime(*next, *current);
        auto newReasons =
            IndexStaleReason(quint32(candidate->staleReasons) & ~quint32(expected->staleReasons));
        next->staleReasons = current->staleReasons | newReasons;
        next->lastIndexedTime = current->lastIndexedTime;
        next->lastUpdatedTime = std::max(next->lastUpdatedTime, current->lastUpdatedTime);
    }
    IndexPolicy policy;
    { std::shared_lock lock(indexMutex_); policy=indexPolicy_; }
    const bool sameGeometry = runtimeOnly && current->isSearchable() == next->isSearchable() &&
        current->mountPoints == next->mountPoints && current->primaryMountPoint == next->primaryMountPoint &&
        current->fsType == next->fsType && current->mounts.size() == next->mounts.size() &&
        std::equal(current->mounts.begin(), current->mounts.end(), next->mounts.begin(), [](const auto& a, const auto& b) {
            return a.mountPoint == b.mountPoint && a.root == b.root && a.btrfsRootId == b.btrfsRootId && a.subvolPath == b.subvolPath && a.fsType == b.fsType;
        });
    if (sameGeometry) {
        // Mount availability/label changes do not change result coordinates.
        // Reuse the three immutable orders rather than merging millions of rows.
        std::unique_lock lock(indexMutex_);
        auto w = std::make_shared<SearchWorld>(*world_);
        for (auto& device : w->devices) if (device->indexId == next->indexId) device = next;
        world_ = std::move(w);
        return true;
    }
    updatePolicyVisibility(*next,policy);
    *it = next;
    auto w = buildWorld(std::move(devices),currentIndexPolicy());
    {
        std::unique_lock lock(indexMutex_);
        world_ = std::move(w);
    }
    return true;
}

bool IndexController::finalizeScan(quint32 request) {
    auto s = stagingForRequest(request);
    if (!s)
        return false;
    {
        // Cache loading and scanning start together. Take the comparison core
        // here, after the cache has published, not at scan-start time.
        auto previous=sharedDeviceIndex(s->device->indexId);
        std::lock_guard lock(s->mutex);
        s->previous=std::move(previous);
        buildCompact(*s);
    }
    PublicationLock publication(*this);
    std::vector<std::shared_ptr<const DeviceIndex>> devices;
    {
        std::shared_lock lock(indexMutex_);
        auto it = staging_.find(request);
        if (it == staging_.end() || it->second != s)
            return false;
        devices = world_->devices;
    }
    auto it = std::find_if(devices.begin(), devices.end(),
                           [&](auto &d) { return d->indexId == s->device->indexId; });
    std::shared_ptr<const DeviceIndex> published;
    {
        std::lock_guard stageLock(s->mutex);
        IndexPolicy policy;
        { std::shared_lock lock(indexMutex_); policy=indexPolicy_; }
        updatePolicyVisibility(*s->device,policy);
        published = std::make_shared<const DeviceIndex>(*s->device);
    }
    std::shared_ptr<const SearchWorld> w;
    const bool sameCore = it != devices.end() && (*it)->fileRecords.values == published->fileRecords.values &&
        samePolicyVisibility(**it, *published) &&
        (*it)->isSearchable()==published->isSearchable() && (*it)->mountPoints==published->mountPoints &&
        (*it)->mounts.size()==published->mounts.size() &&
        std::equal((*it)->mounts.begin(),(*it)->mounts.end(),published->mounts.begin(),[](const auto& a,const auto& b) {
            return a.mountPoint==b.mountPoint && a.root==b.root && a.btrfsRootId==b.btrfsRootId && a.subvolPath==b.subvolPath && a.fsType==b.fsType;
        });
    if (sameCore) {
        std::shared_lock lock(indexMutex_);
        auto reused=std::make_shared<SearchWorld>(*world_);
        for (auto& device:reused->devices) if (device->indexId==published->indexId) device=published;
        w=std::move(reused);
    } else {
        if (it == devices.end()) devices.push_back(published);
        else *it=published;
        w=buildWorld(std::move(devices),currentIndexPolicy());
    }
    s->previous.reset();
    {
        std::unique_lock lock(indexMutex_);
        auto found = staging_.find(request);
        if (found == staging_.end() || found->second != s)
            return false;
        world_ = std::move(w);
    }
    std::vector<LiveUpdateOperation> operations;
    {
        std::lock_guard replayLock(replayMutex_);
        if(auto replay=nativeScanReplay_.find(published->deviceId);replay!=nativeScanReplay_.end()) {
            operations=std::move(replay->second);nativeScanReplay_.erase(replay);
        }
    }
    if(!operations.empty())applyLiveUpdateOperationsLocked(published->deviceId,operations);
#if defined(__GLIBC__)
    ::malloc_trim(0);
#endif
    return true;
}
void IndexController::setReadyState(quint32 request, bool ready) {
    if (ready)
        finalizeScan(request);
}
void IndexController::resolveParentPointersByRequestId(quint32) {}
void IndexController::buildLowercaseStringPoolByRequestId(quint32) {}
void IndexController::sortByNameAscendingParallelByRequestId(quint32) {}
void IndexController::buildTrigramIndexParallelByRequestId(quint32) {}
void IndexController::buildBigramIndexParallelByRequestId(quint32) {}
void IndexController::buildExtensionIndexByRequestId(quint32) {}
bool IndexController::removeRequestId(quint32 request) {
    std::unique_lock lock(indexMutex_);
    return staging_.erase(request) > 0;
}
bool IndexController::removeDeviceByRequestId(quint32 request) { return removeRequestId(request); }
void IndexController::removeDeviceByIndexId(quint64 id) {
    PublicationLock publication(*this);
    std::vector<std::shared_ptr<const DeviceIndex>> devices;
    {
        std::unique_lock lock(indexMutex_);
        devices = world_->devices;
        for (auto it = staging_.begin(); it != staging_.end();)
            if (it->second->device->indexId == id)
                it = staging_.erase(it);
            else
                ++it;
    }
    std::erase_if(devices, [&](auto &d) { return d->indexId == id; });
    auto w = buildWorld(std::move(devices),currentIndexPolicy());
    {
        std::unique_lock lock(indexMutex_);
        world_ = std::move(w);
    }
    Q_EMIT deviceRemoved(id);
}
bool IndexController::removeDeviceByDeviceId(const QString &id) {
    quint64 index = 0;
    {
        std::shared_lock lock(indexMutex_);
        for (auto &d : world_->devices)
            if (d->deviceId == id)
                index = d->indexId;
    }
    if (!index)
        return false;
    removeDeviceByIndexId(index);
    return true;
}
FileRecordNamespace IndexController::DeviceIndex::namespaceForRecord(uint32_t i) const {
    if (i >= fileRecords.size())
        return {};
    auto p = uint32_t((*fileRecords.values)[i].parentRecordIdx);
    auto index = fileRecords.namespaceIndexAt(i);
    auto current = index < indexedFsNamespaces.size() ? indexedFsNamespaces[index] : 0;
    auto parent = p < fileRecords.size() ? fileRecords.namespaceIndexAt(p) : index;
    return {current, parent < indexedFsNamespaces.size() ? indexedFsNamespaces[parent] : 0};
}
std::string_view IndexController::DeviceIndex::recordName(uint32_t i) const {
    if (i >= fileRecords.size())
        return {};
    auto &r = (*fileRecords.values)[i];
    auto length = fileRecords.nameLengthAt(i);
    if (uint64_t(r.nameOffset) + length >= namePoolSize())
        return {};
    return {nameData(r.nameOffset), length};
}

std::string IndexController::DeviceIndex::lowercaseRecordName(uint32_t i) const {
    return folded(recordName(i));
}
bool IndexController::DeviceIndex::isFilesystemRootRecord(uint32_t i) const {
    return i < fileRecords.size() && ((*fileRecords.values)[i].flags & RootFlag);
}
std::string IndexController::DeviceIndex::getFullPath(uint32_t i) const {
    if (i == NoParent)
        return "/";
    if (i >= fileRecords.size())
        return {};
    std::vector<uint32_t> chain;
    ParentWalkGuard guard(i, fileRecords.size());
    for (;;) {
        auto &r = (*fileRecords.values)[i];
        if (r.flags & InvalidFlag)
            return {};
        if (r.flags & RootFlag)
            break;
        chain.push_back(i);
        if (r.flags & AnchorFlag)
            break;
        i = r.parentRecordIdx;
        // A missing parent or a parent cycle has no path.
        if (i >= fileRecords.size() || !guard.advance(i))
            return {};
    }
    std::string path;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        auto n = recordName(*it);
        if (n.empty() || n == "." || n == ".." || n == "/")
            continue;
        path += '/';
        path.append(n);
    }
    return path.empty() ? "/" : path;
}
int IndexController::DeviceIndex::mountInfoIndexForMountPointIndex(int i) const {
    if (i < 0 || i >= mountPoints.size())
        return -1;
    for (std::size_t j = 0; j < mounts.size(); ++j)
        if (mounts[j].mountPoint == mountPoints[i])
            return int(j);
    return -1;
}
bool IndexController::DeviceIndex::mountCanExposeRecord(uint32_t r, int m) const {
    if (m < 0 || std::size_t(m) >= mounts.size())
        return false;
    return !usesNamespaceAwareMountExpansion() ||
           (mounts[m].btrfsRootId && mounts[m].btrfsRootId == namespaceForRecord(r).fsNamespace);
}
bool IndexController::DeviceIndex::policyMountCanExposeRecord(uint32_t r, int i) const {
    const auto &points = policyMountPoints();
    const auto &infos = policyMounts();
    if (i < 0 || i >= points.size())
        return false;
    for (const auto &info : infos)
        if (info.mountPoint == points[i])
            return !usesNamespaceAwareMountExpansion() ||
                   (info.btrfsRootId && info.btrfsRootId == namespaceForRecord(r).fsNamespace);
    return false;
}
QString IndexController::DeviceIndex::policyMountedPath(int i, const std::string &path) const {
    if (path.empty())
        return {};
    const auto &points = policyMountPoints();
    if (i < 0 || i >= points.size())
        return QString::fromStdString(path);
    if (path == "/")
        return QDir::cleanPath(points[i]);
    return QDir::cleanPath(points[i] + QString::fromStdString(path));
}
QString IndexController::DeviceIndex::mountedPathForMountPointIndex(int i, const std::string &path) const {
    if (path.empty())
        return {};
    if (i < 0 || i >= mountPoints.size())
        return QString::fromStdString(path);
    auto mount = mountPoints[i];
    if (path == "/")
        return QDir::cleanPath(mount);
    return QDir::cleanPath(mount + QString::fromStdString(path));
}
IndexController::RecordHandle IndexController::SearchResultSet::at(std::size_t row) const {
    if (row >= size())
        throw std::out_of_range("Search result row");
    if (descending_)
        row = size() - 1 - row;
    return world_->handle(selected_ ? selected_[row] : (*order_)[row]);
}
const IndexController::DeviceIndex *
IndexController::SearchResultSet::deviceForHandle(const RecordHandle &h) const {
    if (!world_)
        return nullptr;
    for (auto &d : world_->devices)
        if (d->indexId == h.indexId && uint32_t(d->generation) == h.generation)
            return d.get();
    return nullptr;
}
bool IndexController::SearchResultSet::sameRows(const SearchResultSet& other) const {
    if(size()!=other.size()||descending_!=other.descending_)return false;
    if(!world_||!other.world_)return size()==0;
    if(world_->offsets!=other.world_->offsets||world_->devices.size()!=other.world_->devices.size())return false;
    for(size_t i=0;i<world_->devices.size();++i)if(world_->devices[i]->indexId!=other.world_->devices[i]->indexId||world_->devices[i]->generation!=other.world_->devices[i]->generation)return false;
    if(selected_&&other.selected_)return std::equal(selected_.get(),selected_.get()+selectedSize_,other.selected_.get());
    if(!selected_&&!other.selected_)return order_==other.order_||(order_&&other.order_&&std::equal(order_->begin(),order_->end(),other.order_->begin()));
    for(size_t i=0;i<size();++i) {auto a=at(i),b=other.at(i);if(a.indexId!=b.indexId||a.recordIdx!=b.recordIdx||a.mountPointIdx!=b.mountPointIdx)return false;}
    return true;
}
int IndexController::SearchResultSet::rowForHandle(const RecordHandle &h) const {
    auto target = deviceForHandle(h);
    if (!target || h.recordIdx >= target->fileRecords.size())
        return -1;
    auto compare = [&](const RecordHandle &a, const RecordHandle &b) {
        auto ad = deviceForHandle(a), bd = deviceForHandle(b);
        auto &x = (*ad->fileRecords.values)[a.recordIdx];
        auto &y = (*bd->fileRecords.values)[b.recordIdx];
        int c = 0;
        if (column_ == SearchResultColumn::Name)
            c = compareNames(ad->recordName(a.recordIdx), bd->recordName(b.recordIdx));
        else if (column_ == SearchResultColumn::Path) {
            auto ap = ad->mountedPathForMountPointIndex(a.mountPointIdx, ad->getFullPath(x.parentRecordIdx))
                          .toStdString();
            auto bp = bd->mountedPathForMountPointIndex(b.mountPointIdx, bd->getFullPath(y.parentRecordIdx))
                          .toStdString();
            c = compareNames(ap, bp);
            if (!c)
                c = compareNames(ad->recordName(a.recordIdx), bd->recordName(b.recordIdx));
        } else {
            uint64_t av = column_ == SearchResultColumn::Size ? x.size
                          : column_ == SearchResultColumn::DateModified
                              ? ad->fileRecords.modificationTimeAt(a.recordIdx)
                          : column_ == SearchResultColumn::DateCreated ? x.creationTime
                                                                       : x.flags & 0x1c;
            uint64_t bv = column_ == SearchResultColumn::Size ? y.size
                          : column_ == SearchResultColumn::DateModified
                              ? bd->fileRecords.modificationTimeAt(b.recordIdx)
                          : column_ == SearchResultColumn::DateCreated ? y.creationTime
                                                                       : y.flags & 0x1c;
            c = av < bv ? -1 : av > bv ? 1 : 0;
        }
        if (c)
            return c;
        auto index = [&](const DeviceIndex *d) {
            return std::size_t(std::find_if(world_->devices.begin(), world_->devices.end(),
                                            [&](auto &v) { return v.get() == d; }) -
                               world_->devices.begin());
        };
        auto ai = index(ad), bi = index(bd);
        if (column_ == SearchResultColumn::Path || column_ == SearchResultColumn::DateCreated ||
            column_ == SearchResultColumn::Attributes) {
            auto ak = (uint32_t(a.mountPointIdx) << 24) | (world_->offsets[ai] + a.recordIdx);
            auto bk = (uint32_t(b.mountPointIdx) << 24) | (world_->offsets[bi] + b.recordIdx);
            return ak < bk ? -1 : ak > bk ? 1 : 0;
        }
        auto ak = std::tuple(ai, a.recordIdx, a.mountPointIdx),
             bk = std::tuple(bi, b.recordIdx, b.mountPointIdx);
        return ak < bk ? -1 : ak > bk ? 1 : 0;
    };
    std::size_t lo = 0, hi = size();
    while (lo < hi) {
        auto mid = (lo + hi) / 2;
        auto c = compare(at(mid), h);
        if (descending_ ? c > 0 : c < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo >= size() || compare(at(lo), h))
        return -1;
    return int(lo);
}

namespace {
std::string asciiLowercaseCopy(std::string_view text) { return folded(text); }
bool parseUnsignedDecimal(std::string_view text, quint64 &value) {
    if (text.empty()) {
        return false;
    }

    quint64 parsed = 0;
    const char *begin = text.data();
    const char *end = text.data() + text.size();

    const auto result = std::from_chars(begin, end, parsed, 10);
    if (result.ec != std::errc{} || result.ptr != end) {
        return false;
    }

    value = parsed;
    return true;
}

std::optional<quint64> parseSizeValue(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }

    std::size_t numberEnd = 0;
    while (numberEnd < text.size() && (std::isdigit(static_cast<unsigned char>(text[numberEnd])) || text[numberEnd] == '.')) {
        ++numberEnd;
    }

    if (numberEnd == 0) {
        return std::nullopt;
    }

    auto numeric = text.substr(0,numberEnd);
    quint64 integer = 0;
    bool integral = numeric.find('.') == std::string_view::npos;
    double number = 0;
    if (integral) {
        if (!parseUnsignedDecimal(numeric,integer)) return std::nullopt;
    } else {
        auto conversion = std::from_chars(numeric.data(),numeric.data()+numeric.size(),number);
        if (conversion.ec != std::errc() || conversion.ptr != numeric.data()+numeric.size() || !std::isfinite(number) || number < 0)
            return std::nullopt;
    }

    const std::string unit = asciiLowercaseCopy(text.substr(numberEnd));
    quint64 multiplier = 1;

    if (unit.empty() || unit == "b") {
        multiplier = 1;
    } else if (unit == "k" || unit == "kb" || unit == "kib") {
        multiplier = 1024ULL;
    } else if (unit == "m" || unit == "mb" || unit == "mib") {
        multiplier = 1024ULL * 1024ULL;
    } else if (unit == "g" || unit == "gb" || unit == "gib") {
        multiplier = 1024ULL * 1024ULL * 1024ULL;
    } else if (unit == "t" || unit == "tb" || unit == "tib") {
        multiplier = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
    } else if (unit == "p" || unit == "pb" || unit == "pib") {
        multiplier = 1024ULL * 1024ULL * 1024ULL * 1024ULL * 1024ULL;
    } else {
        return std::nullopt;
    }

    if (integral) {
        if (integer > std::numeric_limits<quint64>::max() / multiplier) return std::nullopt;
        return integer * multiplier;
    }
    long double bytes = static_cast<long double>(number) * multiplier;
    if (bytes > std::numeric_limits<quint64>::max()) return std::nullopt;
    return static_cast<quint64>(bytes);
}

std::optional<std::size_t> rangeSeparatorPosForSizeFilter(std::string_view expression) {
    if (const std::size_t dotRangePos = expression.find(".."); dotRangePos != std::string_view::npos) {
        return dotRangePos;
    }

    if (const std::size_t hyphenRangePos = expression.find('-'); hyphenRangePos != std::string_view::npos) {
        return hyphenRangePos;
    }

    return std::nullopt;
}

std::optional<std::size_t> rangeSeparatorPosForModifiedFilter(std::string_view expression) {
    if (const std::size_t dotRangePos = expression.find(".."); dotRangePos != std::string_view::npos) {
        return dotRangePos;
    }

    // ISO date range shorthand: YYYY-MM-DD-YYYY-MM-DD
    // The separator hyphen is the one after the first 10-character date.
    static constexpr std::size_t IsoDateLength = 10;
    if (expression.size() > IsoDateLength && expression[IsoDateLength] == '-') {
        return IsoDateLength;
    }

    return std::nullopt;
}

// Named size buckets, as Everything defines them (KB = 1024 bytes).
std::optional<IndexController::ParsedSearchQuery::UInt64Range> sizeBucket(std::string_view text) {
    constexpr quint64 KiB = 1024, MiB = 1024 * KiB;
    struct Bucket {
        std::string_view name;
        quint64 min;
        std::optional<quint64> max;
    };
    static constexpr std::array<Bucket, 7> buckets{{{"empty", 0, 0},
                                                    {"tiny", 1, 10 * KiB},
                                                    {"small", 10 * KiB + 1, 100 * KiB},
                                                    {"medium", 100 * KiB + 1, MiB},
                                                    {"large", MiB + 1, 16 * MiB},
                                                    {"huge", 16 * MiB + 1, 128 * MiB},
                                                    {"gigantic", 128 * MiB + 1, std::nullopt}}};
    for (const auto &bucket : buckets)
        if (text == bucket.name)
            return IndexController::ParsedSearchQuery::UInt64Range{bucket.min, bucket.max};
    return std::nullopt;
}

bool parseSizeFilter(std::string_view expression, IndexController::ParsedSearchQuery::UInt64Range &out) {
    if (expression.empty()) {
        return false;
    }

    // size:large is the whole bucket; comparisons use its edges, so
    // size:>large means "larger than large" and size:<=small "small or less".
    {
        auto op = expression.starts_with(">=") || expression.starts_with("<=") ? expression.substr(0, 2)
                  : expression.starts_with('>') || expression.starts_with('<') || expression.starts_with('=')
                      ? expression.substr(0, 1)
                      : std::string_view();
        if (auto bucket = sizeBucket(expression.substr(op.size()))) {
            out = {};
            if (op.empty() || op == "=")
                out = *bucket;
            else if (op == ">=")
                out.min = bucket->min;
            else if (op == "<=")
                out.max = bucket->max;
            else if (op == ">") {
                if (!bucket->max)
                    return false;
                out.min = *bucket->max + 1;
            } else {
                if (*bucket->min == 0)
                    return false;
                out.max = *bucket->min - 1;
            }
            return true;
        }
    }

    if (const std::optional<std::size_t> rangePos = rangeSeparatorPosForSizeFilter(expression)) {
        const std::size_t separatorLength = expression.substr(*rangePos).starts_with("..") ? 2 : 1;

        const std::string_view minText = expression.substr(0, *rangePos);
        const std::string_view maxText = expression.substr(*rangePos + separatorLength);

        if (minText.empty() && maxText.empty()) {
            return false;
        }

        out = {};

        if (!minText.empty()) {
            const auto bucket = sizeBucket(minText);
            const std::optional<quint64> min = bucket ? bucket->min : parseSizeValue(minText);
            if (!min) {
                return false;
            }

            out.min = *min;
        }

        if (!maxText.empty()) {
            const auto bucket = sizeBucket(maxText);
            const std::optional<quint64> max = bucket ? bucket->max : parseSizeValue(maxText);
            if (!max && !(bucket && !bucket->max)) {
                return false;
            }

            out.max = max; // "small..gigantic" has no upper edge
        }

        if (out.min && out.max && *out.min > *out.max) {
            return false;
        }

        return true;
    }

    if (expression.starts_with(">=")) {
        const std::optional<quint64> value = parseSizeValue(expression.substr(2));
        if (!value) {
            return false;
        }

        out = {};
        out.min = *value;
        return true;
    }

    if (expression.starts_with("<=")) {
        const std::optional<quint64> value = parseSizeValue(expression.substr(2));
        if (!value) {
            return false;
        }

        out = {};
        out.max = *value;
        return true;
    }

    if (expression.starts_with('>')) {
        const std::optional<quint64> value = parseSizeValue(expression.substr(1));
        if (!value || *value == std::numeric_limits<quint64>::max()) {
            return false;
        }

        out = {};
        out.min = *value + 1;
        return true;
    }

    if (expression.starts_with('<')) {
        const std::optional<quint64> value = parseSizeValue(expression.substr(1));
        if (!value || *value == 0) {
            return false;
        }

        out = {};
        out.max = *value - 1;
        return true;
    }

    if (expression.starts_with('=')) {
        const std::optional<quint64> exact = parseSizeValue(expression.substr(1));
        if (!exact) {
            return false;
        }

        out = {};
        out.min = *exact;
        out.max = *exact;
        return true;
    }

    const std::optional<quint64> exact = parseSizeValue(expression);
    if (!exact) {
        return false;
    }

    out = {};
    out.min = *exact;
    out.max = *exact;
    auto unitAt = expression.find_first_not_of("0123456789.");
    if (unitAt != std::string_view::npos) {
        auto unit = expression.substr(unitAt);
        auto multiplier = parseSizeValue(std::string("1")+std::string(unit));
        auto dot = expression.substr(0,unitAt).find('.');
        double scale = dot == std::string_view::npos ? 1 : std::pow(10.0,unitAt-dot-1);
        if (multiplier) {
            auto width = static_cast<quint64>(std::ceil(*multiplier/scale));
            if (width > 1 && *exact <= std::numeric_limits<quint64>::max()-(width-1)) out.max = *exact+width-1;
        }
    }
    return true;
}

std::optional<qint64> localStartOfDaySecs(const QDate &date) {
    if (!date.isValid()) {
        return std::nullopt;
    }

    const QDateTime startOfDay = date.startOfDay();
    if (!startOfDay.isValid()) {
        return std::nullopt;
    }

    return startOfDay.toSecsSinceEpoch();
}

bool parseIsoDateDayRange(std::string_view text, qint64 &startInclusive, qint64 &endExclusive) {
    auto string = QString::fromLatin1(text.data(), static_cast<qsizetype>(text.size()));
    if (text.find('T') != std::string_view::npos || text.find('t') != std::string_view::npos) {
        auto datetime = QDateTime::fromString(string,Qt::ISODate);
        if (!datetime.isValid()) return false;
        startInclusive = datetime.toSecsSinceEpoch(); endExclusive = startInclusive+1; return true;
    }
    if (text.size() == 4 || text.size() == 7) {
        auto date = QDate::fromString(string+(text.size() == 4 ? "-01-01" : "-01"),Qt::ISODate);
        auto start = localStartOfDaySecs(date), end = localStartOfDaySecs(text.size() == 4 ? date.addYears(1) : date.addMonths(1));
        if (!start || !end) return false;
        startInclusive = *start; endExclusive = *end; return true;
    }
    const QDate date = QDate::fromString(string, Qt::ISODate);

    if (!date.isValid()) {
        return false;
    }

    const std::optional<qint64> start = localStartOfDaySecs(date);
    const std::optional<qint64> end = localStartOfDaySecs(date.addDays(1));

    if (!start || !end) {
        return false;
    }

    startInclusive = *start;
    endExclusive = *end;
    return true;
}

bool parseModifiedFilter(std::string_view expression,
                         IndexController::ParsedSearchQuery::Int64HalfOpenRange &out) {
    if (expression.empty()) {
        return false;
    }

    if (expression.starts_with(">=") || expression.starts_with("<=") || expression.starts_with('>') || expression.starts_with('<') || expression.starts_with('=')) {
        auto length = expression.size() > 1 && expression[1] == '=' ? 2u : 1u;
        IndexController::ParsedSearchQuery::Int64HalfOpenRange value;
        // A comparison takes one date value, not a range ("dm:>2024..").
        if (expression.substr(length).find("..") != std::string_view::npos ||
            !parseModifiedFilter(expression.substr(length),value)) return false;
        out = {};
        if (expression.starts_with(">=")) out.minInclusive = value.minInclusive;
        else if (expression.starts_with("<=")) out.maxExclusive = value.maxExclusive;
        else if (expression.starts_with('>')) out.minInclusive = value.maxExclusive;
        else if (expression.starts_with('<')) out.maxExclusive = value.minInclusive;
        else out = value;
        return true;
    }

    // Ranges first: "2024-01-01..today" must not be read as a count of days.
    if (const std::optional<std::size_t> rangePos = rangeSeparatorPosForModifiedFilter(expression)) {
        const std::size_t separatorLength = expression.substr(*rangePos).starts_with("..") ? 2 : 1;

        const std::string_view minText = expression.substr(0, *rangePos);
        const std::string_view maxText = expression.substr(*rangePos + separatorLength);

        if (minText.empty() && maxText.empty()) {
            return false;
        }

        out = {};

        // Each side is one date value (ISO date or keyword such as lastweek),
        // never another comparison or range.
        auto side = [](std::string_view text, IndexController::ParsedSearchQuery::Int64HalfOpenRange &value) {
            if (text.find_first_of("<>=") != std::string_view::npos || text.find("..") != std::string_view::npos)
                return false;
            qint64 start = 0, end = 0;
            if (parseIsoDateDayRange(text, start, end)) {
                value.minInclusive = start;
                value.maxExclusive = end;
                return true;
            }
            return parseModifiedFilter(text, value) && value.minInclusive && value.maxExclusive;
        };

        if (!minText.empty()) {
            IndexController::ParsedSearchQuery::Int64HalfOpenRange value;
            if (!side(minText, value)) {
                return false;
            }

            out.minInclusive = value.minInclusive;
        }

        if (!maxText.empty()) {
            IndexController::ParsedSearchQuery::Int64HalfOpenRange value;
            if (!side(maxText, value)) {
                return false;
            }

            out.maxExclusive = value.maxExclusive;
        }

        if (out.minInclusive && out.maxExclusive && *out.minInclusive >= *out.maxExclusive) {
            return false;
        }

        return true;
    }

    const QDate today = QDate::currentDate();

    if (expression == "today") {
        const std::optional<qint64> start = localStartOfDaySecs(today);
        const std::optional<qint64> end = localStartOfDaySecs(today.addDays(1));

        if (!start || !end) {
            return false;
        }

        out = {};
        out.minInclusive = *start;
        out.maxExclusive = *end;
        return true;
    }

    if (expression == "yesterday") {
        const QDate yesterday = today.addDays(-1);
        const std::optional<qint64> start = localStartOfDaySecs(yesterday);
        const std::optional<qint64> end = localStartOfDaySecs(today);

        if (!start || !end) {
            return false;
        }

        out = {};
        out.minInclusive = *start;
        out.maxExclusive = *end;
        return true;
    }

    // Calendar periods. Weeks start on Monday (QDate::dayOfWeek() == 1), the
    // ISO 8601 week Qt uses regardless of locale.
    {
        std::optional<QDate> start, end;
        const QDate weekStart = today.addDays(1 - today.dayOfWeek());
        const QDate monthStart(today.year(), today.month(), 1);
        const QDate yearStart(today.year(), 1, 1);
        if (expression == "thisweek") {
            start = weekStart;
            end = weekStart.addDays(7);
        } else if (expression == "lastweek") {
            start = weekStart.addDays(-7);
            end = weekStart;
        } else if (expression == "thismonth") {
            start = monthStart;
            end = monthStart.addMonths(1);
        } else if (expression == "lastmonth") {
            start = monthStart.addMonths(-1);
            end = monthStart;
        } else if (expression == "thisyear") {
            start = yearStart;
            end = yearStart.addYears(1);
        } else if (expression == "lastyear") {
            start = yearStart.addYears(-1);
            end = yearStart;
        } else {
            // A month name is that month of the current year (as in Everything),
            // even when it is still in the future.
            static constexpr std::array<std::pair<std::string_view, std::string_view>, 12> months{{
                {"jan", "january"}, {"feb", "february"}, {"mar", "march"}, {"apr", "april"},
                {"may", "may"}, {"jun", "june"}, {"jul", "july"}, {"aug", "august"},
                {"sep", "september"}, {"oct", "october"}, {"nov", "november"}, {"dec", "december"}}};
            for (int month = 0; month < 12; ++month)
                if (expression == months[month].first || expression == months[month].second ||
                    (month == 8 && expression == "sept")) {
                    start = QDate(today.year(), month + 1, 1);
                    end = start->addMonths(1);
                }
        }
        if (start) {
            const auto from = localStartOfDaySecs(*start), to = localStartOfDaySecs(*end);
            if (!from || !to) {
                return false;
            }
            out = {};
            out.minInclusive = *from;
            out.maxExclusive = *to;
            return true;
        }
    }

    // "N<unit>": the last N minutes/hours (from now) or days/weeks/months/
    // years (from the start of that day), up to and including now.
    {
        const auto digits = std::find_if(expression.begin(), expression.end(),
                                         [](unsigned char c) { return c < '0' || c > '9'; }) - expression.begin();
        const auto unit = expression.substr(digits);
        enum Unit { Minutes, Weeks, Months, Years, None } kind = None;
        for (std::string_view u : {"min", "mins", "minute", "minutes"})
            if (unit == u) kind = Minutes;
        for (std::string_view u : {"w", "week", "weeks"})
            if (unit == u) kind = Weeks;
        for (std::string_view u : {"month", "months"})
            if (unit == u) kind = Months;
        for (std::string_view u : {"y", "year", "years"})
            if (unit == u) kind = Years;
        if (kind != None) {
            quint64 count = 0;
            if (!parseUnsignedDecimal(expression.substr(0, digits), count) ||
                count > static_cast<quint64>(std::numeric_limits<int>::max() / 7)) {
                return false;
            }
            const qint64 now = QDateTime::currentSecsSinceEpoch();
            const int n = static_cast<int>(count);
            std::optional<qint64> from;
            if (kind == Minutes)
                from = now - static_cast<qint64>(count) * 60;
            else
                from = localStartOfDaySecs(kind == Weeks    ? today.addDays(-7 * n)
                                           : kind == Months ? today.addMonths(-n)
                                                            : today.addYears(-n));
            if (!from) {
                return false;
            }
            out = {};
            out.minInclusive = *from;
            out.maxExclusive = now + 1;
            return true;
        }
    }

    // Long units ("2days", "3hours") are only shorthand for a digit count.
    // "today"/"yesterday" are handled above; words merely ending in "day"
    // must not be rewritten into a bogus numeric form.
    for (const auto &[suffix,shortUnit] : std::array<std::pair<std::string_view,char>,4>{{{"days",'d'},{"day",'d'},{"hours",'h'},{"hour",'h'}}})
        if (expression.size() > suffix.size() && expression.ends_with(suffix)) {
            const auto count = expression.substr(0,expression.size()-suffix.size());
            if (!std::all_of(count.begin(),count.end(),[](unsigned char c){return c >= '0' && c <= '9';}))
                return false;
            auto shortExpression = std::string(count)+shortUnit;
            return parseModifiedFilter(shortExpression,out);
        }

    if (expression.size() >= 2 && expression.back() == 'h') {
        quint64 hours = 0;
        if (!parseUnsignedDecimal(expression.substr(0, expression.size() - 1), hours) ||
            hours > static_cast<quint64>(std::numeric_limits<int>::max())) {
            return false;
        }

        const qint64 now = QDateTime::currentSecsSinceEpoch();
        const qint64 seconds = static_cast<qint64>(hours) * 3600;

        out = {};
        out.minInclusive = now - seconds;
        // Timestamps have second precision; include the current second.
        out.maxExclusive = now + 1;
        return true;
    }

    if (expression.size() >= 2 && expression.back() == 'd') {
        quint64 days = 0;
        if (!parseUnsignedDecimal(expression.substr(0, expression.size() - 1), days) ||
            days > static_cast<quint64>(std::numeric_limits<int>::max())) {
            return false;
        }

        const std::optional<qint64> start = localStartOfDaySecs(today.addDays(-static_cast<int>(days)));

        if (!start) {
            return false;
        }

        out = {};
        out.minInclusive = *start;
        out.maxExclusive = QDateTime::currentSecsSinceEpoch() + 1;
        return true;
    }

    qint64 start = 0;
    qint64 end = 0;

    if (!parseIsoDateDayRange(expression, start, end)) {
        return false;
    }

    out = {};
    out.minInclusive = start;
    out.maxExclusive = end;
    return true;
}

bool recordMatchesStructuredFilters(const FileRecord &record,
                                    const IndexController::ParsedSearchQuery &parsedQuery) {
    if (parsedQuery.invalidStructuredFilter) {
        return false;
    }

    if (!parsedQuery.sizeFilters.empty()) {
        // Kerything displays directories as "<DIR>" instead of a byte size,
        // so size filters should apply to files only.
        if ((record.flags & FileRecord_IsDir) != 0) {
            return false;
        }

        for (const auto &filter : parsedQuery.sizeFilters) {
            if (filter.min && record.size < *filter.min) {
                return false;
            }

            if (filter.max && record.size > *filter.max) {
                return false;
            }
        }
    }

    for (const auto &filter : parsedQuery.modifiedTimeFilters) {
        if (filter.minInclusive && record.modificationTime < *filter.minInclusive) {
            return false;
        }

        if (filter.maxExclusive && record.modificationTime >= *filter.maxExclusive) {
            return false;
        }
    }

    return true;
}

} // namespace
IndexController::ParsedSearchQuery IndexController::parseSearchQuery(std::string_view query,
                                                                     SearchQueryParseMode mode) {
    ParsedSearchQuery parsed;

    std::string lowercaseQuery(query);
    std::transform(lowercaseQuery.begin(), lowercaseQuery.end(), lowercaseQuery.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    auto consumeExtensionList = [&parsed](std::string_view extensionList) {
        const std::size_t estimatedTokenCount =
            1 + static_cast<std::size_t>(std::count_if(extensionList.begin(), extensionList.end(),
                                                       [](char c) { return c == ';' || c == ','; }));

        parsed.extensions.reserve(parsed.extensions.size() + estimatedTokenCount);

        std::size_t start = 0;

        while (start <= extensionList.size()) {
            const std::size_t end = extensionList.find_first_of(";,", start);
            const std::string_view token = end == std::string_view::npos
                                               ? extensionList.substr(start)
                                               : extensionList.substr(start, end - start);

            std::string normalized = normalizeExtensionToken(token);
            if (!normalized.empty()) {
                parsed.extensions.insert(std::move(normalized));
            }

            if (end == std::string_view::npos) {
                break;
            }

            start = end + 1;
        }
    };

    auto consumeToken = [&](std::string_view token, std::string_view lowercaseToken) {
        if (token.empty()) {
            return;
        }

        if (lowercaseToken.starts_with("ext:")) {
            consumeExtensionList(lowercaseToken.substr(4));
        } else if (lowercaseToken.starts_with("extension:")) {
            consumeExtensionList(lowercaseToken.substr(10));
        } else if (lowercaseToken.starts_with("size:")) {
            ParsedSearchQuery::UInt64Range filter;
            if (parseSizeFilter(lowercaseToken.substr(5), filter)) {
                parsed.sizeFilters.push_back(filter);
            } else {
                parsed.invalidStructuredFilter = true;
            }
        } else if (lowercaseToken.starts_with("modified:")) {
            ParsedSearchQuery::Int64HalfOpenRange filter;
            if (parseModifiedFilter(lowercaseToken.substr(9), filter)) {
                parsed.modifiedTimeFilters.push_back(filter);
            } else {
                parsed.invalidStructuredFilter = true;
            }
        } else if (lowercaseToken.starts_with("datemodified:")) {
            ParsedSearchQuery::Int64HalfOpenRange filter;
            if (parseModifiedFilter(lowercaseToken.substr(13), filter)) {
                parsed.modifiedTimeFilters.push_back(filter);
            } else {
                parsed.invalidStructuredFilter = true;
            }
        } else if (lowercaseToken.starts_with("dm:")) {
            ParsedSearchQuery::Int64HalfOpenRange filter;
            if (parseModifiedFilter(lowercaseToken.substr(3), filter)) {
                parsed.modifiedTimeFilters.push_back(filter);
            } else {
                parsed.invalidStructuredFilter = true;
            }
        } else if (lowercaseToken == "file:" || lowercaseToken == "files:" || lowercaseToken == "type:file" ||
                   lowercaseToken == "type:files") {
            parsed.filesOnly = true;
        } else if (lowercaseToken == "folder:" || lowercaseToken == "folders:" ||
                   lowercaseToken == "type:folder" || lowercaseToken == "type:folders") {
            parsed.foldersOnly = true;
        } else {
            parsed.keywords.emplace_back(token);
        }
    };

    if (mode == SearchQueryParseMode::Regex) {
        std::size_t start = 0;
        while (start < query.size()) {
            while (start < query.size() && std::isspace(static_cast<unsigned char>(query[start]))) {
                ++start;
            }

            if (start >= query.size()) {
                break;
            }

            std::size_t end = start;
            while (end < query.size() && !std::isspace(static_cast<unsigned char>(query[end]))) {
                ++end;
            }

            consumeToken(std::string_view(query.data() + start, end - start),
                         std::string_view(lowercaseQuery.data() + start, end - start));

            start = end;
        }

        return parsed;
    }

    std::string token;
    std::string lowercaseToken;

    auto flushToken = [&]() {
        consumeToken(token, lowercaseToken);
        token.clear();
        lowercaseToken.clear();
    };

    auto appendByte = [&](char c) {
        token.push_back(c);
        lowercaseToken.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    };

    std::size_t pos = 0;

    while (pos < query.size()) {
        const char c = query[pos];

        if (std::isspace(static_cast<unsigned char>(c))) {
            flushToken();

            while (pos < query.size() && std::isspace(static_cast<unsigned char>(query[pos]))) {
                ++pos;
            }

            continue;
        }

        if (c == '\\') {
            if (pos + 1 < query.size() && query[pos + 1] == '"') {
                appendByte('"');
                pos += 2;
                continue;
            }

            appendByte(c);
            ++pos;
            continue;
        }

        if (c != '"') {
            appendByte(c);
            ++pos;
            continue;
        }

        flushToken();
        ++pos;

        std::string phrase;

        while (pos < query.size()) {
            const char phraseChar = query[pos];

            if (phraseChar == '\\' && pos + 1 < query.size()) {
                const char escaped = query[pos + 1];

                if (escaped == '"' || escaped == '\\') {
                    phrase.push_back(escaped);
                    pos += 2;
                    continue;
                }
            }

            if (phraseChar == '"') {
                ++pos;
                break;
            }

            phrase.push_back(phraseChar);
            ++pos;
        }

        if (!phrase.empty()) {
            parsed.phrases.push_back(std::move(phrase));
        }
    }

    flushToken();

    return parsed;
}

bool IndexController::contains(std::string_view a, std::string_view b) {
    return a.find(b) != std::string_view::npos;
}
std::string IndexController::normalizeExtensionToken(std::string_view extension) {
    while (!extension.empty() && extension.front() == '.')
        extension.remove_prefix(1);
    std::string out;
    for (unsigned char c : extension)
        if (!std::isspace(c) && c != ';' && c != ',')
            out += char(lower(c));
    return out;
}
std::string_view IndexController::finalExtension(std::string_view name) {
    auto p = name.rfind('.');
    return p == std::string_view::npos || p == 0 || p + 1 == name.size() ? std::string_view{}
                                                                         : name.substr(p + 1);
}
bool IndexController::matchesFileExtensionFilter(const FileRecord &r, std::string_view name,
                                                 const ExtensionSet &extensions) {
    if (extensions.empty()) return true;
    if (r.flags & FileRecord_IsDir) return false;
    auto dot = name.rfind('.');
    auto ext = dot == std::string_view::npos ? std::string_view() : name.substr(dot+1);
    return extensions.contains(folded(ext));
}

namespace {
std::string regexPattern(const IC::ParsedSearchQuery &parsed) {
    std::string out;
    for (auto &token : parsed.keywords) {
        if (!out.empty())
            out += ' ';
        out += token;
    }
    return out;
}
re2::RE2::Options regexOptions(const IC::SearchOptions &options) {
    re2::RE2::Options out;
    out.set_log_errors(false);
    out.set_case_sensitive(options.matchCase);
    return out;
}
} // namespace
namespace {
// Query-local streaming substring states. Only parent-directory states are
// memoized; filenames and mounted paths are never duplicated into a path pool.
struct PathPlan {
    const IC::DeviceIndex &device;
    std::string term;
    std::vector<uint32_t> failure, baseStates;
    QueryArray<uint32_t> cache;
    std::size_t lastSlash = 0;
    const std::vector<uint8_t> &primary;
    const std::vector<std::string> &mounts;
    bool matchCase;
    static constexpr uint32_t Found = 0x80000000, Broken = 0x40000000;
    PathPlan(const IC::DeviceIndex &d, const std::string &t, const std::vector<uint8_t> &p,
             const std::vector<std::string> &m, bool sensitive)
        : device(d), term(t), failure(t.size()), cache(d.fileRecords.size()), primary(p), mounts(m),
          matchCase(sensitive) {
        for (uint32_t i = 1, j = 0; i < term.size(); ++i) {
            while (j && term[i] != term[j])
                j = failure[j - 1];
            if (term[i] == term[j])
                ++j;
            failure[i] = j;
        }
        lastSlash = term.rfind('/');
        for (auto &mount : mounts)
            baseStates.push_back(feed(0, mount));
        baseStates.push_back(feed(0, "/"));
    }
    uint32_t feed(uint32_t state, std::string_view text) const {
        if (state & Found)
            return Found;
        for (unsigned char byte : text) {
            auto c = matchCase ? byte : lower(byte);
            while (state && c != static_cast<unsigned char>(term[state]))
                state = failure[state - 1];
            if (c == static_cast<unsigned char>(term[state]))
                ++state;
            if (state == term.size())
                return Found;
        }
        return state;
    }
    std::string_view mountText(uint8_t mount) const {
        return mount < mounts.size() ? std::string_view(mounts[mount]) : std::string_view("/");
    }
    uint32_t mountBase(uint8_t mount) const {
        return mount < mounts.size() ? baseStates[mount] : baseStates.back();
    }
    uint32_t append(uint32_t state, uint32_t row, uint8_t mount, bool leaf = false) const {
        auto &r = (*device.fileRecords.values)[row];
        bool rootParent = r.parentRecordIdx == NoParent ||
                          (r.parentRecordIdx < device.fileRecords.size() &&
                           ((*device.fileRecords.values)[r.parentRecordIdx].flags & RootFlag));
        if (!(rootParent && mountText(mount) == "/"))
            state = feed(state, "/");
        if (state & Found)
            return Found;
        if (leaf && lastSlash != std::string::npos && state <= lastSlash)
            return 0; // a basename contains no remaining slash
        auto text = device.recordName(row);
        if (term.front() == '/' || leaf) {
            for (char c : text) {
                state = feed(state, std::string_view(&c, 1));
                if (state & Found)
                    return Found;
                if (term.front() == '/' && state == 0)
                    return 0;
                if (leaf && lastSlash != std::string::npos && state <= lastSlash)
                    return 0;
            }
            return state;
        }
        return feed(state, text);
    }
    uint32_t parentState(uint32_t row, uint8_t mount) {
        uint32_t base = mountBase(mount);
        if (row == NoParent)
            return base;
        thread_local std::vector<uint32_t> trail;
        trail.clear();
        auto cur = row;
        ParentWalkGuard guard(cur, device.fileRecords.size());
        for (;;) {
            if (cur >= device.fileRecords.size())
                return Broken;
            auto &r = (*device.fileRecords.values)[cur];
            if (mount == primary[device.fileRecords.namespaceIndexAt(cur)]) {
                auto saved = std::atomic_ref<uint32_t>(cache[cur]).load(std::memory_order_relaxed);
                if (saved) {
                    base = saved - 1;
                    break;
                }
            }
            if (r.flags & RootFlag)
                break;
            trail.push_back(cur);
            if (r.parentRecordIdx == NoParent)
                break;
            cur = r.parentRecordIdx;
            // A parent cycle has no path: never cache or match it.
            if (!guard.advance(cur))
                return Broken;
        }
        for (auto it = trail.rbegin(); it != trail.rend(); ++it) {
            base = append(base, *it, mount);
            auto &r = (*device.fileRecords.values)[*it];
            if (mount == primary[device.fileRecords.namespaceIndexAt(*it)])
                std::atomic_ref<uint32_t>(cache[*it]).store(base + 1, std::memory_order_relaxed);
        }
        return base;
    }
    bool matches(uint32_t row, uint8_t mount) {
        auto &r = (*device.fileRecords.values)[row];
        if (r.flags & RootFlag)
            return mountBase(mount) & Found;
        const auto parent = parentState(r.parentRecordIdx, mount);
        if (parent == Broken)
            return false;
        return append(parent, row, mount, true) & Found;
    }
};
} // namespace
namespace {
// Folder-column order: (parent folder path, name, key). Each distinct
// (device, parent, mount) path is built once and ranked, instead of building
// two full paths per comparison. Returns false when cancelled mid-sort.
bool sortKeysByFolder(const IC::SearchWorld &w, uint32_t *keys, std::size_t count,
                      const std::shared_ptr<std::atomic_bool> &cancellation) {
    auto stopped = [&] { return cancellation && cancellation->load(std::memory_order_relaxed); };
    if (count < 2) return !stopped();
    tbb::task_group_context context;
    tbb::task_group group(context);
    bool cancelled = false;
    auto run = [&](auto &&work) {
        if (cancelled) return;
        searchArena().execute([&] { group.run_and_wait(work); });
        cancelled = context.is_group_execution_cancelled() || stopped();
    };
    auto check = [&] {
        if (stopped()) context.cancel_group_execution();
    };
    auto deviceOf = [&](uint32_t key) {
        return std::size_t(std::upper_bound(w.offsets.begin(), w.offsets.end(), key & RecordMask) -
                           w.offsets.begin() - 1);
    };
    // (device << 40) | (mount << 32) | parent row (NoParent for top-level rows)
    std::vector<uint64_t> parents(count);
    run([&] {
        tbb::parallel_for(tbb::blocked_range<std::size_t>(0, count, 4096), [&](const auto &range) {
            check();
            for (auto i = range.begin(); i != range.end(); ++i) {
                uint32_t row = 0;
                const auto *d = w.decode(keys[i], row);
                const uint32_t parent = (*d->fileRecords.values)[row].parentRecordIdx;
                parents[i] = (uint64_t(deviceOf(keys[i])) << 40) | (uint64_t(keys[i] >> 24) << 32) | parent;
            }
        });
    });
    std::vector<uint64_t> unique;
    run([&] {
        unique = parents;
        tbb::parallel_sort(unique.begin(), unique.end());
        unique.erase(std::unique(unique.begin(), unique.end()), unique.end());
    });
    std::vector<std::string> paths(unique.size());
    run([&] {
        tbb::parallel_for(tbb::blocked_range<std::size_t>(0, unique.size(), 256), [&](const auto &range) {
            check();
            for (auto i = range.begin(); i != range.end(); ++i) {
                const auto &d = *w.devices[unique[i] >> 40];
                const auto mount = int((unique[i] >> 32) & 0xff);
                const auto parent = uint32_t(unique[i]);
                paths[i] = d.mountedPathForMountPointIndex(mount, d.getFullPath(parent)).toStdString();
            }
        });
    });
    std::vector<uint32_t> ranks(unique.size());
    run([&] {
        std::vector<uint32_t> byPath(unique.size());
        std::iota(byPath.begin(), byPath.end(), 0);
        tbb::parallel_sort(byPath.begin(), byPath.end(), [&](uint32_t a, uint32_t b) {
            const int c = compareNames(paths[a], paths[b]);
            return c ? c < 0 : a < b;
        });
        uint32_t rank = 0;
        for (std::size_t i = 0; i < byPath.size(); ++i) {
            if (i && compareNames(paths[byPath[i - 1]], paths[byPath[i]]) != 0) ++rank;
            ranks[byPath[i]] = rank;
        }
    });
    std::vector<std::pair<uint32_t, uint32_t>> ranked(count);
    run([&] {
        tbb::parallel_for(tbb::blocked_range<std::size_t>(0, count, 4096), [&](const auto &range) {
            check();
            for (auto i = range.begin(); i != range.end(); ++i) {
                const auto at = std::lower_bound(unique.begin(), unique.end(), parents[i]) - unique.begin();
                ranked[i] = {ranks[at], keys[i]};
            }
        });
    });
    std::vector<uint64_t>().swap(parents);
    run([&] {
        tbb::parallel_sort(ranked.begin(), ranked.end(), [&](const auto &a, const auto &b) {
            if (a.first != b.first) return a.first < b.first;
            uint32_t ar = 0, br = 0;
            const auto *ad = w.decode(a.second, ar), *bd = w.decode(b.second, br);
            const int c = compareNames(ad->recordName(ar), bd->recordName(br));
            return c ? c < 0 : a.second < b.second;
        });
    });
    if (cancelled) return false;
    for (std::size_t i = 0; i < count; ++i) keys[i] = ranked[i].second;
    return true;
}
} // namespace
#include "SearchProgram.inc"
#include "SearchLiveResults.inc"
IndexController::SearchResultPtr
IndexController::searchSortedSimple(const std::string &query, const SearchOptions &options, int column,
                              Qt::SortOrder sort, std::shared_ptr<std::atomic_bool> cancellation) const {
    auto out = std::make_shared<SearchResultSet>();
    {
        std::shared_lock lock(indexMutex_);
        out->world_ = world_;
    }
    out->query_=query;out->options_=options;
    auto stopped = [&] { return cancellation && cancellation->load(std::memory_order_relaxed); };
    if (stopped()) {
        out->cancelled = true;
        return out;
    }
    auto first = query.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        // An empty result has no handles to resolve. Do not pin a retired
        // index/order world while repeated live publications replace it.
        out->world_.reset();
        return out;
    }
    auto text = query.substr(first, query.find_last_not_of(" \t\r\n") - first + 1);
    auto parsed =
        parseSearchQuery(text, options.useRegex ? SearchQueryParseMode::Regex : SearchQueryParseMode::Normal);
    for(const auto& range:parsed.modifiedTimeFilters)out->dateRanges_.emplace_back(range.minInclusive,range.maxExclusive);
    if (parsed.invalidStructuredFilter || (parsed.filesOnly && parsed.foldersOnly))
        return out;
    std::vector<std::string> names, paths;
    std::unique_ptr<re2::RE2> regex;
    if (options.useRegex) {
        auto pattern = regexPattern(parsed);
        if (!pattern.empty()) {
            regex = std::make_unique<re2::RE2>(pattern, regexOptions(options));
            if (!regex->ok()) {
                out->errorText = QString::fromStdString(regex->error());
                return out;
            }
        }
    } else {
        auto add = [&](const std::string &t) {
            if (t == "*.*")
                return;
            (t.find('/') == std::string::npos ? names : paths).push_back(options.matchCase ? t : folded(t));
        };
        for (auto &t : parsed.keywords)
            add(t);
        for (auto &t : parsed.phrases)
            add(t);
    }
    if (!options.matchWholeWord)
        std::erase(paths, std::string("/")); // every mounted/filesystem path is absolute
    std::vector<NameTerm> nameTerms;
    for (auto &name : names)
        nameTerms.emplace_back(name, options);
    int orderIndex = column == SearchResultColumn::Size           ? 1
                     : column == SearchResultColumn::DateModified ? 2
                                                                  : 0;
    out->column_ = column;
    out->descending_ = sort == Qt::DescendingOrder;
    out->order_ = out->world_->orders[orderIndex];
    bool onDemand = column != SearchResultColumn::Name && column != SearchResultColumn::Size &&
                    column != SearchResultColumn::DateModified;
    bool all = names.empty() && paths.empty() && !regex && parsed.extensions.empty() && !parsed.filesOnly &&
               !parsed.foldersOnly && parsed.sizeFilters.empty() && parsed.modifiedTimeFilters.empty();
    if (all && !onDemand)
        return out;
    const auto &w = *out->world_;
    const auto &order = *out->order_;
    // Scan physical records/names contiguously, independent of selected sort.
    // The second pass filters the saved active order using a small match-byte
    // array. Numeric sorts no longer force random filename reads.
    std::size_t recordCount = w.devices.empty() ? 0 : w.offsets.back() + w.devices.back()->fileRecords.size();
    QueryArray<uint8_t> matches(recordCount), primaryMount(paths.empty() ? 0 : recordCount);
    std::vector<std::vector<std::string>> mounts(w.devices.size());
    std::vector<std::vector<uint8_t>> namespaceMounts(w.devices.size());
    std::vector<std::vector<std::unique_ptr<PathPlan>>> pathPlans(w.devices.size());
    if (!paths.empty())
        for (std::size_t i = 0; i < w.devices.size(); ++i) {
            auto &d = *w.devices[i];
            for (auto &point : d.mountPoints)
                mounts[i].push_back(QDir::cleanPath(point).toStdString());
            auto &map = namespaceMounts[i];
            map.resize(d.indexedFsNamespaces.size(), RecordHandle::NoMountPoint);
            for (std::size_t ns = 0; ns < map.size(); ++ns)
                for (int m = 0; m < std::min<int>(d.mountPoints.size(), 255); ++m) {
                    auto mi = d.mountInfoIndexForMountPointIndex(m);
                    if (!d.usesNamespaceAwareMountExpansion() ||
                        (mi >= 0 && d.mounts[mi].btrfsRootId == d.indexedFsNamespaces[ns])) {
                        map[ns] = m;
                        break;
                    }
                }
            if (!options.matchWholeWord)
                for (auto &term : paths)
                    pathPlans[i].push_back(
                        std::make_unique<PathPlan>(d, term, map, mounts[i], options.matchCase));
        }
    auto pathMatches = [&](std::size_t device, uint32_t row, uint8_t mount) {
        if (paths.empty())
            return true;
        if (!options.matchWholeWord) {
            for (auto &plan : pathPlans[device])
                if (!plan->matches(row, mount))
                    return false;
            return true;
        }
        auto &d = *w.devices[device];
        auto relative = d.getFullPath(row);
        if (relative.empty())
            return false;
        auto path = d.mountedPathForMountPointIndex(mount, relative).toStdString();
        for (auto &term : paths)
            if (!textMatch(path, term, options))
                return false;
        return true;
    };
    constexpr std::size_t Chunk = 16384;
    struct ScanChunk {
        std::size_t device;
        uint32_t first, last;
    };
    std::vector<ScanChunk> chunks;
    for (std::size_t i = 0; i < w.devices.size(); ++i) {
        auto &d = *w.devices[i];
        if (!d.isReady || !d.isSearchable())
            continue;
        for (std::size_t start = 0; start < d.fileRecords.size(); start += Chunk)
            chunks.push_back({i, uint32_t(start), uint32_t(std::min(start + Chunk, d.fileRecords.size()))});
    }
    searchArena().execute([&] {
        tbb::parallel_for(std::size_t(0), chunks.size(), [&](std::size_t part) {
            auto chunk = chunks[part];
            auto &d = *w.devices[chunk.device];
            auto start = w.offsets[chunk.device];
            for (uint32_t row = chunk.first; row < chunk.last; ++row) {
                if ((row & 255) == 0 && stopped())
                    return;
                auto &record = (*d.fileRecords.values)[row];
                if ((record.flags & InvalidFlag) || d.isDeletedRecord(row) || d.isHiddenRecord(row))
                    continue;
                bool dir = record.flags & FileRecord_IsDir;
                if ((parsed.filesOnly && dir) || (parsed.foldersOnly && !dir))
                    continue;
                if (!parsed.sizeFilters.empty() || !parsed.modifiedTimeFilters.empty())
                    if (!recordMatchesStructuredFilters(d.fileRecords[row], parsed))
                        continue;
                std::string_view name(d.nameData(record.nameOffset),
                                      d.fileRecords.nameLengthAt(row));
                bool match = true;
                for (auto &term : nameTerms)
                    if (!term.matches(name)) {
                        match = false;
                        break;
                    }
                if (!match)
                    continue;
                if (!parsed.extensions.empty() &&
                    !matchesFileExtensionFilter(d.fileRecords[row], name, parsed.extensions))
                    continue;
                if (regex && !re2::RE2::PartialMatch(re2::StringPiece(name.data(), name.size()), *regex))
                    continue;
                uint8_t bits = 1;
                if (paths.empty())
                    bits = 3;
                else {
                    auto mount = namespaceMounts[chunk.device][d.fileRecords.namespaceIndexAt(row)];
                    primaryMount[start + row] = mount;
                    if (pathMatches(chunk.device, row, mount))
                        bits |= 2;
                }
                matches[start + row] = bits;
            }
        });
    });
    if (stopped()) {
        out->cancelled = true;
        out->order_.reset();
        return out;
    }
    auto accepted = [&](uint32_t key) {
        auto global = key & RecordMask;
        auto bits = matches[global];
        if (!(bits & 1))
            return false;
        if (paths.empty() || primaryMount[global] == uint8_t(key >> 24))
            return bool(bits & 2);
        uint32_t row = 0;
        auto d = w.decode(key, row);
        auto device = std::size_t(
            std::find_if(w.devices.begin(), w.devices.end(), [&](auto &v) { return v.get() == d; }) -
            w.devices.begin());
        return pathMatches(device, row, key >> 24);
    };
    std::vector<std::size_t> counts((order.size() + Chunk - 1) / Chunk);
    searchArena().execute([&] {
        tbb::parallel_for(std::size_t(0), counts.size(), [&](std::size_t block) {
            auto end = std::min(order.size(), (block + 1) * Chunk);
            std::size_t n = 0;
            auto orderIt=order.begin()+block*Chunk;
            for (std::size_t i = block * Chunk; i < end; ++i,++orderIt) {
                if ((i & 1023) == 0 && stopped())
                    return;
                n += accepted(*orderIt);
            }
            counts[block] = n;
        });
    });
    if (stopped()) {
        out->cancelled = true;
        out->order_.reset();
        return out;
    }
    std::vector<std::size_t> offsets(counts.size() + 1);
    for (std::size_t i = 0; i < counts.size(); ++i)
        offsets[i + 1] = offsets[i] + counts[i];
    out->selectedSize_ = offsets.back();
    out->selected_ = queryArray<uint32_t>(out->selectedSize_);
    searchArena().execute([&] {
        tbb::parallel_for(std::size_t(0), counts.size(), [&](std::size_t block) {
            auto end = std::min(order.size(), (block + 1) * Chunk);
            auto dest = out->selected_.get() + offsets[block];
            auto orderIt=order.begin()+block*Chunk;
            for (std::size_t i = block * Chunk; i < end; ++i,++orderIt) {
                if ((i & 1023) == 0 && stopped())
                    return;
                auto key = *orderIt;
                if (accepted(key))
                    *dest++ = key;
            }
        });
    });
    if (stopped()) {
        out->cancelled = true;
        out->selected_.reset();
        out->order_.reset();
        return out;
    }
    if (onDemand && column == SearchResultColumn::Path) {
        if (!sortKeysByFolder(w, out->selected_.get(), out->selectedSize_, cancellation) || stopped()) {
            out->cancelled = true;
            out->selected_.reset();
            out->order_.reset();
        }
    } else if (onDemand) {
        // Only columns outside the instant-sort contract sort on demand.
        auto less = [&](uint32_t a, uint32_t b) {
            uint32_t ar = 0, br = 0;
            auto ad = w.decode(a, ar), bd = w.decode(b, br);
            auto &x = (*ad->fileRecords.values)[ar];
            auto &y = (*bd->fileRecords.values)[br];
            if (column == SearchResultColumn::DateCreated) {
                if (x.creationTime != y.creationTime)
                    return x.creationTime < y.creationTime;
            } else if (column == SearchResultColumn::Attributes) {
                if ((x.flags & 0x1c) != (y.flags & 0x1c))
                    return (x.flags & 0x1c) < (y.flags & 0x1c);
            }
            return a < b;
        };
        searchArena().execute([&] {
            tbb::parallel_sort(out->selected_.get(), out->selected_.get() + out->selectedSize_, less);
        });
        if (stopped()) {
            out->cancelled = true;
            out->selected_.reset();
            out->order_.reset();
        }
    }
    return out;
}

namespace {
// Functions only the query program understands (not parseSearchQuery()).
constexpr std::string_view programOnlyKeywords[] = {
    "attrib:", "attr:", "attributes:", "len:", "wfn:", "whole:", "wholefilename:", "startwith:", "endwith:",
    "infolder:", "nosubfolders:", "depth:", "root:", "count:", "diacritics:", "created:"};
} // namespace
IndexController::SearchResultPtr
IndexController::searchSorted(const std::string &query, const SearchOptions &options, int column,
                              Qt::SortOrder sort, std::shared_ptr<std::atomic_bool> cancellation,
                              SearchResultPtr previous) const {
    {
    auto syntax = folded(query);
    // The published visibility bits already apply the world's policy. Only a
    // query policy that differs from it needs the slower per-row checks.
    bool queryPolicy = false;
    {
        const IndexPolicy requested{options.includeHidden, options.includeSystem, options.excludedFolders,
                                    options.systemFolders};
        std::shared_lock lock(indexMutex_);
        queryPolicy = requested.active() && !(requested == world_->policy);
    }
    bool advanced = nonAscii(query) || options.useRegex || options.matchPath || options.ignoreAccents ||
        queryPolicy ||
        std::any_of(options.macros.begin(),options.macros.end(),[&](const auto &m) {
            return syntax.find(m.first+":") != std::string::npos;
        }) || syntax.find_first_of("|!<>?*\"") != std::string::npos ||
        syntax.find("dc:") != std::string::npos || syntax.find("case:") != std::string::npos ||
        syntax.find("path:") != std::string::npos || syntax.find("parent:") != std::string::npos ||
        syntax.find("dupe:") != std::string::npos || syntax.find("content:") != std::string::npos ||
        syntax.find("regex:") != std::string::npos || syntax.find("ww:") != std::string::npos || syntax.find("whole-words:") != std::string::npos ||
        syntax.find("datecreated:") != std::string::npos || syntax.find("date-created:") != std::string::npos ||
        syntax.find("date-modified:") != std::string::npos ||
        syntax.find("==") != std::string::npos || syntax.find("ext:") != std::string::npos || syntax.find("extension:") != std::string::npos ||
        syntax.find("file:") != std::string::npos || syntax.find("folder:") != std::string::npos ||
        syntax.find("files:") != std::string::npos || syntax.find("folders:") != std::string::npos ||
        syntax.find("no-path:") != std::string::npos || syntax.find("no-case:") != std::string::npos ||
        std::any_of(std::begin(programOnlyKeywords), std::end(programOnlyKeywords),
                    [&](std::string_view k) { return syntax.find(k) != std::string::npos; });
    // *.* is the no-copy all-results fast path when no visibility restriction applies.
    if (syntax == "*.*" && !options.useRegex && !queryPolicy) advanced = false;
    if (!advanced && !previous) return searchSortedSimple(query,options,column,sort,cancellation);
    }
    auto out = std::make_shared<SearchResultSet>();
    {
        std::shared_lock lock(indexMutex_);
        out->world_ = world_;
    }
    out->query_=query;out->options_=options;
    auto stopped = [&] { return cancellation && cancellation->load(std::memory_order_relaxed); };
    if (stopped()) {
        out->cancelled = true;
        return out;
    }
    auto first = query.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        // An empty result has no handles to resolve. Do not pin a retired
        // index/order world while repeated live publications replace it.
        out->world_.reset();
        return out;
    }
    auto text = query.substr(first, query.find_last_not_of(" \t\r\n") - first + 1);
    auto program = std::make_unique<SearchProgram>(text,options);
    if (!program->error.isEmpty()) { out->errorText = program->error; return out; }
    for(const auto& leaf:program->leaves)if(leaf.kind==SearchProgram::Modified || leaf.kind==SearchProgram::Created)
        out->dateRanges_.emplace_back(leaf.date.minInclusive,leaf.date.maxExclusive);
    out->limited_ = program->limit.has_value();
    int orderIndex = column == SearchResultColumn::Size           ? 1
                     : column == SearchResultColumn::DateModified ? 2
                                                                  : 0;
    out->column_ = column;
    out->descending_ = sort == Qt::DescendingOrder;
    out->order_ = out->world_->orders[orderIndex];
    bool onDemand = column != SearchResultColumn::Name && column != SearchResultColumn::Size &&
                    column != SearchResultColumn::DateModified;
    const auto &w = *out->world_;
    const auto &order = *out->order_;
    // Scan physical records/names contiguously, independent of selected sort.
    // The second pass filters the saved active order using a small match-byte
    // array. Numeric sorts no longer force random filename reads.
    std::size_t recordCount = w.devices.empty() ? 0 : w.offsets.back() + w.devices.back()->fileRecords.size();
    IndexPolicy policy{options.includeHidden,options.includeSystem,options.excludedFolders,options.systemFolders};
    // The world policy is cached in each device's immutable visibility bits.
    // Only an additional query policy needs ancestor checks.
    if (policy == w.policy) policy = {};
    bool needsPath = program->needsPath || program->hasContent || policy.active();
    std::optional<LiveSearchRows> liveRows;
    if(previous && previous->world_ && previous->order_ && !previous->cancelled && !previous->errorText &&
       previous->query_==query && previous->options_==options && previous->dateRanges_==out->dateRanges_ && previous->column_==column &&
       previous->descending_==(sort==Qt::DescendingOrder) && !policy.active() && !program->limit &&
       std::none_of(program->leaves.begin(),program->leaves.end(),[](const auto& leaf){return leaf.kind==SearchProgram::Duplicate;}))
        liveRows=changedSearchRows(*previous->world_,w,needsPath || program->dependsOnAncestors || column==SearchResultColumn::Path);
    if(liveRows && liveRows->empty())return patchLiveResults(out,previous,*liveRows,[](uint32_t){return false;});
    QueryArray<uint8_t> matches(liveRows?0:recordCount), primaryMount(needsPath && !liveRows ? recordCount : 0);
    std::vector<std::vector<std::string>> mounts(w.devices.size());
    std::vector<std::vector<uint8_t>> namespaceMounts(w.devices.size());
    if (needsPath)
        for (std::size_t i = 0; i < w.devices.size(); ++i) {
            auto &d = *w.devices[i];
            for (auto &point : d.mountPoints)
                mounts[i].push_back(QDir::cleanPath(point).toStdString());
            auto &map = namespaceMounts[i];
            map.resize(d.indexedFsNamespaces.size(), RecordHandle::NoMountPoint);
            for (std::size_t ns = 0; ns < map.size(); ++ns)
                for (int m = 0; m < std::min<int>(d.mountPoints.size(), 255); ++m) {
                    auto mi = d.mountInfoIndexForMountPointIndex(m);
                    if (!d.usesNamespaceAwareMountExpansion() ||
                        (mi >= 0 && d.mounts[mi].btrfsRootId == d.indexedFsNamespaces[ns])) {
                        map[ns] = m;
                        break;
                    }
                }
        }
    std::vector<std::shared_ptr<uint8_t[]>> allowedDirectories;
    for (const auto &d : w.devices) allowedDirectories.push_back(policy.active() ? queryArray<uint8_t>(d->fileRecords.size()) : nullptr);
    // Query-policy path check. An unmounted device is judged by where it was
    // last mounted (visible if allowed through any of those mount points).
    auto queryPathAllowed = [&](const DeviceIndex &d, uint32_t row, uint8_t mount) {
        const bool native = nativeDosFilesystem(d.fsType);
        const auto relative = d.getFullPath(row);
        if (mount < d.mountPoints.size())
            return policy.pathAllowed(d.mountedPathForMountPointIndex(mount, relative), d.mountPoints[mount], native);
        if (!d.usesLastKnownMounts())
            return policy.pathAllowed(d.mountedPathForMountPointIndex(mount, relative), d.primaryMountPoint, native);
        bool exposed = false, allowed = false;
        d.forEachPolicyMountPointForRecord(row, [&](int m) {
            exposed = true;
            if (!allowed)
                allowed = policy.pathAllowed(d.policyMountedPath(m, relative), d.policyMountPoints()[m], native);
        });
        return exposed ? allowed
                       : policy.pathAllowed(QString::fromStdString(relative), d.policyPrimaryMountPoint(), native);
    };
    auto visibleByPolicy = [&](std::size_t device, uint32_t row, uint8_t mount) {
        auto &d = *w.devices[device];
        if (d.isHiddenOnMount(row, mount == RecordHandle::NoMountPoint ? -1 : mount)) return false;
        if (!policy.active()) return true;
        auto &records = *d.fileRecords.values;
        if (!policy.attributesAllowed(records[row].flags)) return false;
        if (records[row].flags & (FileRecord_IsSymlink | AnchorFlag)) {
            if (!queryPathAllowed(d, row, mount)) return false;
        }
        auto cur = (records[row].flags & FileRecord_IsDir) ? row : uint32_t(records[row].parentRecordIdx);
        std::vector<uint32_t> trail;
        bool allowed = true;
        bool cacheable = mount == namespaceMounts[device][d.fileRecords.namespaceIndexAt(row)];
        ParentWalkGuard guard(cur, records.size());
        while (cur < records.size()) {
            if (cacheable) {
                auto cached = std::atomic_ref<uint8_t>(allowedDirectories[device][cur]).load(std::memory_order_relaxed);
                if (cached) { allowed = cached == 2; break; }
            }
            trail.push_back(cur);
            if (!(records[cur].flags & RootFlag) && !policy.attributesAllowed(records[cur].flags)) { allowed = false; break; }
            if (!policy.excludedFolders.isEmpty() || !policy.includeSystem) {
                if (!queryPathAllowed(d, cur, mount)) { allowed = false; break; }
            }
            if (records[cur].flags & RootFlag) break;
            cur = records[cur].parentRecordIdx;
            // A parent cycle has no valid path: never show it.
            if (cur < records.size() && !guard.advance(cur)) { allowed = false; break; }
        }
        // Only the starting directory can be cached: an excluded child says
        // nothing about the visibility of its ancestors.
        if (cacheable && !trail.empty())
            std::atomic_ref<uint8_t>(allowedDirectories[device][trail.front()]).store(allowed ? 2 : 1,std::memory_order_relaxed);
        return allowed;
    };
    if (program) {
        for (auto &leaf : program->leaves) {
            if (!liveRows && leaf.kind == SearchProgram::Text && leaf.path && !leaf.regex &&
                !leaf.options.matchWholeWord && !leaf.options.ignoreAccents && !leaf.value.empty()) {
                for (std::size_t i = 0; i < w.devices.size(); ++i)
                    leaf.plans.push_back(std::make_unique<PathPlan>(*w.devices[i],leaf.value,
                        namespaceMounts[i],mounts[i],leaf.options.matchCase));
            }
            if (!liveRows && leaf.kind == SearchProgram::Parent) {
                auto slash=leaf.value.rfind('/');auto base=leaf.value.substr(slash==std::string::npos?0:slash+1);
                leaf.parents.resize(w.devices.size());
                for(std::size_t i=0;i<w.devices.size();++i) {
                    const auto &d=*w.devices[i];
                    for(std::size_t mount=0;mount<mounts[i].size();++mount)
                        if(normalizedText(mounts[i][mount],leaf.options)==leaf.value)
                            leaf.parents[i].insert((uint64_t(NoParent)<<8)|mount);
                    for(uint32_t row=0;row<d.fileRecords.size();++row) {
                        if((row&1023)==0&&stopped()){out->cancelled=true;out->order_.reset();return out;}
                        const auto &r=(*d.fileRecords.values)[row];
                        if(!(r.flags&FileRecord_IsDir)||r.flags&InvalidFlag||d.isDeletedRecord(row)||d.isHiddenRecord(row))continue;
                        if(!(r.flags&RootFlag)&&normalizedText(d.recordName(row),leaf.options)!=base)continue;
                        d.forEachVisibleMountPointForRecord(row,[&](int mount){
                            if(d.isHiddenOnMount(row,mount))return;
                            auto path=d.mountedPathForMountPointIndex(mount,d.getFullPath(row)).toStdString();
                            if(normalizedText(path,leaf.options)==leaf.value)leaf.parents[i].insert((uint64_t(row)<<8)|uint8_t(mount));
                        });
                    }
                }
            }
            if (leaf.kind == SearchProgram::Content && options.searchContent)
                leaf.contentResults = queryArray<uint8_t>(recordCount);
        }
    }
    auto programMatches = [&](std::size_t device, uint32_t row, uint8_t mount, bool readContent) {
        auto &d = *w.devices[device];
        const auto &r = (*d.fileRecords.values)[row];
        auto name = d.recordName(row);
        std::string fullPath; bool resolved = false;
        auto path = [&]() -> const std::string & {
            if (!resolved) { fullPath = d.mountedPathForMountPointIndex(mount,d.getFullPath(row)).toStdString(); resolved = true; }
            return fullPath;
        };
        auto predicate = [&](int id) -> unsigned {
            auto &l = program->leaves[id]; bool match = false;
            if (auto decided = SearchProgram::recordLeafMatches(l, d, row, r.flags, name))
                return *decided ? 2 : 1;
            switch (l.kind) {
            case SearchProgram::True: match = true; break;
            case SearchProgram::WholeName: case SearchProgram::StartWith: case SearchProgram::EndWith: {
                auto subject = l.path ? std::string_view(path()) : name;
                std::string normalized;
                if ((l.options.ignoreAccents || l.unicode) && nonAscii(subject)) {
                    normalized = normalizedText(subject, l.options); subject = normalized;
                }
                match = SearchProgram::affixMatches(l, subject);
                break;
            }
            case SearchProgram::File: match = !(r.flags & FileRecord_IsDir); break;
            case SearchProgram::Folder: match = r.flags & FileRecord_IsDir; break;
            case SearchProgram::Size:
                match = !(r.flags & FileRecord_IsDir) &&
                    ((!l.size.min || r.size >= *l.size.min) && (!l.size.max || r.size <= *l.size.max)) != l.inverse;
                break;
            case SearchProgram::Modified: case SearchProgram::Created: {
                auto value = l.kind == SearchProgram::Created ? qint64(r.creationTime) : d.fileRecords.modificationTimeAt(row);
                match = value != 0 && ((!l.date.minInclusive || value >= *l.date.minInclusive) &&
                    (!l.date.maxExclusive || value < *l.date.maxExclusive)) != l.inverse;
                break;
            }
            default: break;
            case SearchProgram::Duplicate:
                if (!l.duplicates) return 3;
                match = l.duplicates[w.offsets[device]+row]; break;
            case SearchProgram::Parent: {
                if (r.flags & RootFlag) break;
                if(liveRows) {
                    auto parent=r.parentRecordIdx==NoParent?std::string():d.getFullPath(r.parentRecordIdx);
                    match=normalizedText(d.mountedPathForMountPointIndex(mount,parent).toStdString(),l.options)==l.value;
                } else match = l.parents[device].contains((uint64_t(uint32_t(r.parentRecordIdx))<<8)|mount);
                break;
            }
            case SearchProgram::Content:
                if (!l.options.searchContent || (r.flags & (FileRecord_IsDir | FileRecord_IsSymlink)) || !d.mounted) break;
                if (!readContent) return 3;
                {
                    auto &saved = l.contentResults[w.offsets[device]+row];
                    if (!saved) saved = contentMatches(path(),l,cancellation) ? 2 : 1;
                    return saved;
                }
            case SearchProgram::Text: {
                if (!l.plans.empty()) { match = l.plans[device]->matches(row,mount); break; }
                if(!l.basenameGlob.empty() && !l.options.ignoreAccents && !l.unicode && (!l.hasQuestion || !nonAscii(name)) &&
                    !nameGlob(name,l.basenameGlob,l.options.matchCase))break;
                auto subject = l.path ? std::string_view(path()) : name;
                std::string normalized;
                if ((l.options.ignoreAccents || l.unicode || l.options.matchWholeWord) && nonAscii(subject)) {
                    normalized = normalizedText(subject,l.options); subject = normalized;
                }
                if (l.wildcard && !l.path && (!l.hasQuestion || !nonAscii(subject))) match = nameGlob(subject,l.value,l.options.matchCase);
                else if (l.regex) match = l.wildcard ? re2::RE2::FullMatch(re2::StringPiece(subject.data(),subject.size()),*l.regex)
                                               : re2::RE2::PartialMatch(re2::StringPiece(subject.data(),subject.size()),*l.regex);
                else match = l.name->matches(subject);
                break;
            }
            }
            return match ? 2 : 1;
        };
        return bool(program->evaluate(program->root,predicate) & 2);
    };
    if(liveRows) {
        return patchLiveResults(out,previous,*liveRows,[&](uint32_t key) {
            uint32_t row;auto d=w.decode(key,row);
            const auto device=std::find_if(w.devices.begin(),w.devices.end(),[&](const auto& v){return v.get()==d;})-w.devices.begin();
            if(program->fastMetadata)return program->matchesMetadata(*d,row);
            return programMatches(device,row,key>>24,false) && (!program->hasContent || programMatches(device,row,key>>24,true));
        });
    }
    constexpr std::size_t Chunk = 16384;
    struct ScanChunk {
        std::size_t device;
        uint32_t first, last;
    };
    std::vector<ScanChunk> chunks;
    for (std::size_t i = 0; i < w.devices.size(); ++i) {
        auto &d = *w.devices[i];
        if (!d.isReady || !d.isSearchable())
            continue;
        for (std::size_t start = 0; start < d.fileRecords.size(); start += Chunk)
            chunks.push_back({i, uint32_t(start), uint32_t(std::min(start + Chunk, d.fileRecords.size()))});
    }
    searchArena().execute([&] {
        tbb::parallel_for(std::size_t(0), chunks.size(), [&](std::size_t part) {
            auto chunk = chunks[part];
            auto &d = *w.devices[chunk.device];
            auto start = w.offsets[chunk.device];
            if (program->fastMetadata && !policy.active()) {
                for (uint32_t row = chunk.first; row < chunk.last; ++row) {
                    if ((row & 255) == 0 && stopped()) return;
                    auto &record = (*d.fileRecords.values)[row];
                    if ((record.flags & InvalidFlag) || d.isDeletedRecord(row) || d.isHiddenRecord(row)) continue;
                    matches[start+row] = program->matchesMetadata(d,row) ? 3 : 1;
                }
                return;
            }
            for (uint32_t row = chunk.first; row < chunk.last; ++row) {
                if ((row & 255) == 0 && stopped())
                    return;
                auto &record = (*d.fileRecords.values)[row];
                if ((record.flags & InvalidFlag) || d.isDeletedRecord(row) || d.isHiddenRecord(row))
                    continue;
                auto mount = needsPath ? namespaceMounts[chunk.device][d.fileRecords.namespaceIndexAt(row)] : RecordHandle::NoMountPoint;
                if (needsPath) primaryMount[start + row] = mount;
                bool accepted = visibleByPolicy(chunk.device,row,mount) && programMatches(chunk.device,row,mount,false);
                // Content is never read in the candidate pass. Even a content:
                // term written first cannot force reads before the other terms.
                if (accepted && program && program->hasContent)
                    accepted = programMatches(chunk.device,row,mount,true);
                matches[start + row] = 1 | (accepted ? 2 : 0);
            }
        });
    });
    if (stopped()) {
        out->cancelled = true;
        out->order_.reset();
        return out;
    }
    if (program) for (auto &leaf : program->leaves) {
        if (leaf.kind != SearchProgram::Duplicate) continue;
        leaf.duplicates = queryArray<uint8_t>(recordCount);
        auto &dupeOrder = *w.orders[leaf.duplicateOrder];
        auto same = [&](uint32_t a, uint32_t b) {
            uint32_t ar,br; auto ad = w.decode(a,ar), bd = w.decode(b,br);
            if (leaf.duplicateOrder == 0) return compareNames(ad->recordName(ar),bd->recordName(br)) == 0;
            if (leaf.duplicateOrder == 1) return (*ad->fileRecords.values)[ar].size == (*bd->fileRecords.values)[br].size;
            return ad->fileRecords.modificationTimeAt(ar) == bd->fileRecords.modificationTimeAt(br);
        };
        std::optional<uint32_t> previous;
        for (std::size_t i = 0; i < dupeOrder.size(); ++i) {
            if ((i & 1023) == 0 && stopped()) { out->cancelled = true; out->order_.reset(); return out; }
            auto key = dupeOrder[i], global = key & RecordMask;
            if (!(matches[global] & 2)) continue;
            if (previous && (*previous & RecordMask) == global) continue; // mount aliases
            if (previous && same(*previous,key)) {
                leaf.duplicates[*previous & RecordMask] = 1; leaf.duplicates[global] = 1;
            }
            previous = key;
        }
    }
    if (program && std::any_of(program->leaves.begin(),program->leaves.end(),[](const auto &l) { return l.kind == SearchProgram::Duplicate; })) {
        searchArena().execute([&] {
            tbb::parallel_for(std::size_t(0),chunks.size(),[&](std::size_t part) {
                auto c = chunks[part];
                for (auto row = c.first; row < c.last; ++row) {
                    if ((row & 255) == 0 && stopped()) return;
                    auto global = w.offsets[c.device]+row;
                    if (!(matches[global] & 2)) continue;
                    auto mount = needsPath ? primaryMount[global] : RecordHandle::NoMountPoint;
                    if (!programMatches(c.device,row,mount,true)) matches[global] = 1;
                }
            });
        });
    }
    auto accepted = [&](uint32_t key) {
        auto global = key & RecordMask;
        auto bits = matches[global];
        if (!(bits & 1))
            return false;
        if (!needsPath || primaryMount[global] == uint8_t(key >> 24))
            return bool(bits & 2);
        uint32_t row = 0;
        auto d = w.decode(key, row);
        auto device = std::size_t(
            std::find_if(w.devices.begin(), w.devices.end(), [&](auto &v) { return v.get() == d; }) -
            w.devices.begin());
        return visibleByPolicy(device,row,key >> 24) && programMatches(device,row,key >> 24,false) &&
                (!program->hasContent || programMatches(device,row,key >> 24,true));
    };
    std::vector<std::size_t> counts((order.size() + Chunk - 1) / Chunk);
    searchArena().execute([&] {
        tbb::parallel_for(std::size_t(0), counts.size(), [&](std::size_t block) {
            auto end = std::min(order.size(), (block + 1) * Chunk);
            std::size_t n = 0;
            auto orderIt=order.begin()+block*Chunk;
            for (std::size_t i = block * Chunk; i < end; ++i,++orderIt) {
                if ((i & 1023) == 0 && stopped())
                    return;
                n += accepted(*orderIt);
            }
            counts[block] = n;
        });
    });
    if (stopped()) {
        out->cancelled = true;
        out->order_.reset();
        return out;
    }
    std::vector<std::size_t> offsets(counts.size() + 1);
    for (std::size_t i = 0; i < counts.size(); ++i)
        offsets[i + 1] = offsets[i] + counts[i];
    out->selectedSize_ = offsets.back();
    out->selected_ = queryArray<uint32_t>(out->selectedSize_);
    searchArena().execute([&] {
        tbb::parallel_for(std::size_t(0), counts.size(), [&](std::size_t block) {
            auto end = std::min(order.size(), (block + 1) * Chunk);
            auto dest = out->selected_.get() + offsets[block];
            auto orderIt=order.begin()+block*Chunk;
            for (std::size_t i = block * Chunk; i < end; ++i,++orderIt) {
                if ((i & 1023) == 0 && stopped())
                    return;
                auto key = *orderIt;
                if (accepted(key))
                    *dest++ = key;
            }
        });
    });
    if (stopped()) {
        out->cancelled = true;
        out->selected_.reset();
        out->order_.reset();
        return out;
    }
    if (onDemand && column == SearchResultColumn::Path) {
        if (!sortKeysByFolder(w, out->selected_.get(), out->selectedSize_, cancellation) || stopped()) {
            out->cancelled = true;
            out->selected_.reset();
            out->order_.reset();
        }
    } else if (onDemand) {
        // Only columns outside the instant-sort contract sort on demand.
        auto less = [&](uint32_t a, uint32_t b) {
            uint32_t ar = 0, br = 0;
            auto ad = w.decode(a, ar), bd = w.decode(b, br);
            auto &x = (*ad->fileRecords.values)[ar];
            auto &y = (*bd->fileRecords.values)[br];
            if (column == SearchResultColumn::DateCreated) {
                if (x.creationTime != y.creationTime)
                    return x.creationTime < y.creationTime;
            } else if (column == SearchResultColumn::Attributes) {
                if ((x.flags & 0x1c) != (y.flags & 0x1c))
                    return (x.flags & 0x1c) < (y.flags & 0x1c);
            }
            return a < b;
        };
        searchArena().execute([&] {
            tbb::parallel_sort(out->selected_.get(), out->selected_.get() + out->selectedSize_, less);
        });
        if (stopped()) {
            out->cancelled = true;
            out->selected_.reset();
            out->order_.reset();
        }
    }
    // count:N keeps the first N rows in the displayed order. Descending views
    // read the ascending array from its end, so keep that end.
    if (program->limit && out->selected_ && out->selectedSize_ > *program->limit) {
        if (out->descending_)
            std::memmove(out->selected_.get(), out->selected_.get() + (out->selectedSize_ - *program->limit),
                         *program->limit * sizeof(uint32_t));
        out->selectedSize_ = *program->limit;
    }
    return out;
}
std::vector<IndexController::RecordHandle>
IndexController::performTrigramSearch(const std::string &q, SearchOptions options,
                                      SearchDiagnostics *diagnostics) {
    options.useRegex = false;
    auto result = searchSorted(q, options, 0, Qt::AscendingOrder);
    std::vector<RecordHandle> out;
    out.reserve(result->size());
    for (std::size_t i = 0; i < result->size(); ++i)
        out.push_back(result->at(i));
    if (diagnostics) {
        *diagnostics = {};
        diagnostics->resultCount = out.size();
        std::shared_lock lock(indexMutex_);
        diagnostics->devicesSearched = world_->devices.size();
        diagnostics->linearScanDevices = world_->devices.size();
    }
    return out;
}
IndexController::RegexSearchResult
IndexController::performRegexSearchWithError(const std::string &q, SearchOptions options,
                                             SearchDiagnostics *diagnostics) {
    options.useRegex = true;
    auto r = searchSorted(q, options, 0, Qt::AscendingOrder);
    RegexSearchResult out;
    out.errorText = r->errorText;
    out.records.reserve(r->size());
    for (std::size_t i = 0; i < r->size(); ++i)
        out.records.push_back(r->at(i));
    if (diagnostics) {
        *diagnostics = {};
        diagnostics->resultCount = r->size();
    }
    return out;
}
std::optional<QString> IndexController::validateRegexSearchQuery(const std::string &q,
                                                                 SearchOptions options) const {
    re2::RE2 regex(q, regexOptions(options));
    return regex.ok() ? std::nullopt : std::optional<QString>(QString::fromStdString(regex.error()));
}
std::shared_ptr<const void> IndexController::worldSnapshot() const {
    std::shared_lock lock(indexMutex_);
    return world_;
}
std::size_t IndexController::maxSearchResultCount() const {
    std::shared_lock lock(indexMutex_);
    return world_->orders[0]->size();
}
std::vector<IndexController::RecordHandle>
IndexController::sortSearchResults(std::vector<RecordHandle> rows, int column, Qt::SortOrder order) const {
    SortScratch s;
    return sortSearchResults(std::move(rows), column, order, s);
}
std::vector<IndexController::RecordHandle> IndexController::sortSearchResults(std::vector<RecordHandle> rows,
                                                                              int column, Qt::SortOrder order,
                                                                              SortScratch &) const {
    // Legacy diagnostic API: instant columns filter the precomputed order, not sort.
    auto all = searchSorted("*.*", {}, column, order);
    std::unordered_set<uint64_t> wanted;
    wanted.reserve(rows.size());
    for (auto &h : rows) {
        uint64_t bits;
        std::memcpy(&bits, &h, 8);
        wanted.insert(bits);
    }
    rows.clear();
    for (std::size_t i = 0; i < all->size(); ++i) {
        auto h = all->at(i);
        uint64_t bits;
        std::memcpy(&bits, &h, 8);
        if (wanted.contains(bits))
            rows.push_back(h);
    }
    return rows;
}

bool IndexController::updateDeviceRuntimeStateByDeviceId(const QString &id, bool mounted, bool offline,
                                                         const QStringList &points, const QString &primary,
                                                         const std::vector<BlockDeviceMountInfo> &mounts, const QString &devNode,
                                                         const QString &fsType, const QString &label) {
    std::vector<std::shared_ptr<Staging>> stages;
    std::shared_ptr<const DeviceIndex> old;
    {
        std::shared_lock lock(indexMutex_);
        for (auto &[request, s] : staging_)
            if (s->device->deviceId == id)
                stages.push_back(s);
        for (auto &d : world_->devices)
            if (d->deviceId == id)
                old = d;
    }
    for (auto &s : stages) {
        std::lock_guard lock(s->mutex);
        s->device->mounted = mounted;
        s->device->showOfflineResults = offline;
        s->device->mountPoints = points;
        s->device->primaryMountPoint = primary;
        s->device->mounts = mounts;
        s->device->rememberMountGeometry();
        if (!devNode.isEmpty()) { s->device->devNode = devNode; s->device->fsType = fsType; s->device->label = label; }
    }
    if (!old)
        return !stages.empty();
    if ((devNode.isEmpty() || (old->devNode == devNode && old->fsType == fsType && old->label == label)) &&
        old->mounted == mounted && old->showOfflineResults == offline && old->mountPoints == points &&
        old->primaryMountPoint == primary &&
        std::equal(old->mounts.begin(), old->mounts.end(), mounts.begin(), mounts.end(),
                   [](const auto &a, const auto &b) {
                       return a.mountPoint == b.mountPoint && a.fsType == b.fsType && a.root == b.root &&
                              a.subvolPath == b.subvolPath && a.btrfsRootId == b.btrfsRootId;
                   }))
        return true;
    auto d = std::make_shared<DeviceIndex>(*old);
    d->mounted = mounted;
    d->showOfflineResults = offline;
    d->mountPoints = points;
    d->primaryMountPoint = primary;
    d->mounts = mounts;
    d->rememberMountGeometry();
    if (!devNode.isEmpty()) { d->devNode = devNode; d->fsType = fsType; d->label = label; }
    return publishDevice(d, old, true);
}
bool IndexController::editDeviceMetadata(MetadataEdit edit) {
    {
        std::shared_lock lock(indexMutex_);
        if (std::none_of(world_->devices.begin(), world_->devices.end(),
                         [&](const auto &d) { return d->deviceId == edit.deviceId; }))
            return false;
    }
    {
        std::lock_guard lock(metadataEditMutex_);
        pendingMetadataEdits_.push_back(std::move(edit));
    }
    // Free: apply now, as before. Busy (a scan finalization, world rebuild or
    // live-update replay): the holder applies the queued edit, in order, just
    // before it releases the lock, so the GUI thread never waits for it.
    if (publicationMutex_.try_lock())
        releasePublication(false);
    return true;
}
std::size_t IndexController::applyPendingMetadataEditsLocked() {
    std::vector<MetadataEdit> edits;
    {
        std::lock_guard lock(metadataEditMutex_);
        edits.swap(pendingMetadataEdits_);
    }
    if (edits.empty())
        return 0;
    std::unique_lock lock(indexMutex_);
    auto w = std::make_shared<SearchWorld>(*world_);
    std::vector<std::shared_ptr<DeviceIndex>> copies(w->devices.size());
    for (const auto &edit : edits)
        for (std::size_t i = 0; i < w->devices.size(); ++i) {
            if (w->devices[i]->deviceId != edit.deviceId)
                continue;
            if (!copies[i])
                w->devices[i] = copies[i] = std::make_shared<DeviceIndex>(*w->devices[i]);
            auto &d = *copies[i];
            d.staleReasons = IndexStaleReason((quint32(d.staleReasons) & ~edit.clearReasons) | edit.setReasons);
            if (edit.lastUpdatedTime)
                d.lastUpdatedTime = *edit.lastUpdatedTime;
        }
    if (std::any_of(copies.begin(), copies.end(), [](const auto &copy) { return copy != nullptr; }))
        world_ = std::move(w);
    return edits.size();
}
void IndexController::releasePublication(bool notifyDeferred) {
    bool applied = false;
    for (;;) {
        applied = applyPendingMetadataEditsLocked() > 0 || applied;
        publicationMutex_.unlock();
        // An edit queued after the drain above, while its sender's try_lock
        // still failed, is picked up here (or by whoever holds the lock now).
        {
            std::lock_guard lock(metadataEditMutex_);
            if (pendingMetadataEdits_.empty())
                break;
        }
        if (!publicationMutex_.try_lock())
            break;
    }
    if (applied && notifyDeferred)
        Q_EMIT deferredMetadataApplied();
}
bool IndexController::setStaleReasonsByDeviceId(const QString &id, IndexStaleReason reasons) {
    return editDeviceMetadata({id, quint32(reasons), ~quint32(0), std::nullopt});
}
bool IndexController::addStaleReasonByDeviceId(const QString &id, IndexStaleReason reason) {
    return editDeviceMetadata({id, quint32(reason), 0, std::nullopt});
}
bool IndexController::clearStaleReasonByDeviceId(const QString &id, IndexStaleReason reason) {
    return editDeviceMetadata({id, 0, quint32(reason), std::nullopt});
}
bool IndexController::markStaleByDeviceId(const QString &id, bool stale) {
    return stale ? addStaleReasonByDeviceId(id, IndexStaleReason::LiveUpdateFailure)
                 : setStaleReasonsByDeviceId(id, IndexStaleReason::None);
}
bool IndexController::markUpdatedByDeviceId(const QString &id, qint64 time) {
    return editDeviceMetadata({id, 0, 0, time ? time : QDateTime::currentSecsSinceEpoch()});
}
IndexController::SearchResultPtr IndexController::refreshResultMetadata(const SearchResultPtr& previous) const {
    if(!previous||!previous->world_)return previous;
    std::shared_lock lock(indexMutex_);
    if(previous->world_->devices.size()!=world_->devices.size()||previous->world_->offsets!=world_->offsets||
       !(previous->world_->policy==world_->policy))return {};
    for(size_t i=0;i<world_->devices.size();++i)
        if(previous->world_->devices[i]->indexId!=world_->devices[i]->indexId||previous->world_->devices[i]->generation!=world_->devices[i]->generation||
           !samePolicyVisibility(*previous->world_->devices[i], *world_->devices[i]))return {};
    // A count:N result is a prefix of the full match set; re-sorting it alone
    // could keep rows the full search would no longer place in the first N.
    if(previous->limited_)return {};
    auto result=std::make_shared<SearchResultSet>(*previous);result->world_=world_;
    const auto column=result->column_;
    const bool numeric=column==SearchResultColumn::Size||column==SearchResultColumn::DateModified||column==SearchResultColumn::DateCreated||column==SearchResultColumn::Attributes;
    if(!numeric)return result;
    const int orderIndex=column==SearchResultColumn::Size?1:column==SearchResultColumn::DateModified?2:0;
    if(!result->selected_){result->order_=world_->orders[orderIndex];return result;}
    if((orderIndex==1||orderIndex==2)&&previous->world_->orders[orderIndex]==world_->orders[orderIndex])return result;
    auto value=[&](const SearchWorld& world,uint32_t key){uint32_t row;const auto* d=world.decode(key,row);const auto& c=(*d->fileRecords.values)[row];
        return column==SearchResultColumn::Size?c.size:column==SearchResultColumn::DateModified?d->fileRecords.modificationTimeAt(row):column==SearchResultColumn::DateCreated?quint64(c.creationTime):quint64(c.flags&0x1c);};
    bool changed=false;
    for(size_t i=0;i<result->selectedSize_;++i)if(value(*previous->world_,previous->selected_[i])!=value(*world_,previous->selected_[i])){changed=true;break;}
    if(changed){
        std::vector<uint32_t> keys(previous->selected_.get(),previous->selected_.get()+previous->selectedSize_);
        tbb::parallel_sort(keys.begin(),keys.end(),[&](auto a,auto b){auto x=value(*world_,a),y=value(*world_,b);if(x!=y)return x<y;
            if(column==SearchResultColumn::DateCreated||column==SearchResultColumn::Attributes)return a<b;
            return std::pair(a&RecordMask,a>>24)<std::pair(b&RecordMask,b>>24);});
        result->selected_=queryArray<uint32_t>(keys.size());std::copy(keys.begin(),keys.end(),result->selected_.get());
    }
    return result;
}
bool IndexController::hasStaleIndexes() const { return !staleDeviceIds().empty(); }
QStringList IndexController::staleDeviceIds() const {
    std::shared_lock lock(indexMutex_);
    QStringList out;
    for (auto &d : world_->devices)
        if (hasAnyIndexStaleReason(d->staleReasons))
            out.push_back(d->deviceId);
    return out;
}
std::optional<IndexController::CoreSnapshot>
IndexController::coreSnapshotForDeviceId(const QString &id) const {
    std::shared_lock lock(indexMutex_);
    for (auto &d : world_->devices)
        if (d->deviceId == id) {
            CoreSnapshot s;
            static_cast<DeviceIndex &>(s) = *d;
            return s;
        }
    return {};
}
bool IndexController::addDeviceFromCoreSnapshot(CoreSnapshot snapshot) {
    std::vector<CoreSnapshot> batch;
    batch.push_back(std::move(snapshot));
    return addDevicesFromCoreSnapshots(std::move(batch));
}
bool IndexController::addDevicesFromCoreSnapshots(std::vector<CoreSnapshot> snapshots) {
    // Validate the whole batch before publishing anything. A late disk cache
    // cannot overwrite a ready scan or duplicate an existing device identity.
    // The expensive per-device preparation and the world merge run before
    // publicationMutex_ is taken, so the GUI thread is never held behind a
    // cache load; the lock only covers re-validation and the pointer swap.
    std::vector<std::shared_ptr<const DeviceIndex>> current;
    {
        std::shared_lock lock(indexMutex_);
        current = world_->devices;
    }
    auto exists = [](const std::vector<std::shared_ptr<const DeviceIndex>> &devices, const QString &id) {
        return std::any_of(devices.begin(), devices.end(), [&](const auto &d) { return d->deviceId == id; });
    };
    std::erase_if(snapshots, [&](auto &s) { return exists(current, s.deviceId); });
    if (snapshots.empty())
        return false;
    std::unordered_set<QString> ids;
    for (auto &snapshot : snapshots)
        if (snapshot.deviceId.isEmpty() || snapshot.sizeOrder.size() != snapshot.fileRecords.size() ||
            snapshot.modifiedOrder.size() != snapshot.fileRecords.size() ||
            !ids.insert(snapshot.deviceId).second)
            return false;
    auto release = [&] {
        std::unique_lock lock(indexMutex_);
        for (const auto &id : ids)
            loadingIndexIds_.erase(id);
    };
    std::vector<std::shared_ptr<const DeviceIndex>> prepared;
    const IndexPolicy policy = currentIndexPolicy();
    for (auto &snapshot : snapshots) {
        std::shared_ptr<Staging> pending;
        {
            std::unique_lock lock(indexMutex_);
            for (auto &[request, s] : staging_)
                if (s->device->deviceId == snapshot.deviceId) {
                    pending = s;
                    break;
                }
            if (!pending) {
                if (nextIndexId_ > RecordHandle::MaxIndexId) {
                    lock.unlock();
                    release();
                    return false;
                }
                snapshot.indexId = nextIndexId_++;
                snapshot.generation = 0;
                // A scan starting before this publishes reuses the identity.
                loadingIndexIds_[snapshot.deviceId] = {snapshot.indexId, snapshot.generation};
            }
        }
        if (pending) {
            std::lock_guard stageLock(pending->mutex);
            std::unique_lock indexLock(indexMutex_);
            snapshot.indexId = pending->device->indexId;
            snapshot.generation = pending->device->generation;
            pending->device->generation = snapshot.generation + 1;
        }
        if (snapshot.lastKnownMountPoints.isEmpty())
            snapshot.rememberMountGeometry();
        snapshot.moveMountGeometryToLastKnownIfOffline();
        auto d = std::make_shared<DeviceIndex>(std::move(snapshot));
        updatePolicyVisibility(*d, policy);
        buildLiveLookups(*d);
        d->isReady = true;
        d->staleReasons |= IndexStaleReason::LoadedFromDiskNeedsRefresh;
        prepared.push_back(std::move(d));
    }
    auto merged = current;
    merged.insert(merged.end(), prepared.begin(), prepared.end());
    auto w = buildWorld(merged, policy);
    {
        PublicationLock publication(*this);
        std::vector<std::shared_ptr<const DeviceIndex>> now;
        IndexPolicy nowPolicy;
        {
            std::shared_lock lock(indexMutex_);
            now = world_->devices;
            nowPolicy = indexPolicy_;
        }
        if (now != current || !(nowPolicy == policy)) {
            // The world changed while preparing: rebuild against it.
            std::erase_if(prepared, [&](const auto &d) { return exists(now, d->deviceId); });
            if (prepared.empty()) {
                release();
                return false;
            }
            if (!(nowPolicy == policy))
                for (auto &device : prepared) {
                    auto next = std::make_shared<DeviceIndex>(*device);
                    updatePolicyVisibility(*next, nowPolicy);
                    device = std::move(next);
                }
            merged = now;
            merged.insert(merged.end(), prepared.begin(), prepared.end());
            w = buildWorld(std::move(merged), nowPolicy);
        }
        std::unique_lock lock(indexMutex_);
        world_ = std::move(w);
        for (const auto &id : ids)
            loadingIndexIds_.erase(id);
    }
#if defined(__GLIBC__)
    ::malloc_trim(0);
#endif
    return true;
}

std::vector<IndexSummary> IndexController::indexSummaries() const {
    std::shared_ptr<const SearchWorld> w;
    SavedIndexInfoProvider provider;
    {
        std::shared_lock lock(indexMutex_);
        w = world_;
        provider = savedIndexInfoProvider_;
    }
    std::vector<IndexSummary> out;
    for (auto &d : w->devices) {
        IndexSummary s;
        s.indexId = d->indexId;
        s.deviceId = d->deviceId;
        s.devNode = d->devNode;
        s.fsType = d->fsType;
        s.label = d->label;
        s.displayName = d->label.isEmpty() ? d->deviceId : d->label;
        s.mountPoints = d->mountPoints;
        s.primaryMountPoint = d->primaryMountPoint;
        s.recordCount = d->fileRecords.size();
        s.ready = d->isReady;
        s.mounted = d->mounted;
        s.searchable = d->isSearchable();
        s.showOfflineResults = d->showOfflineResults;
        s.lastIndexedTime = d->lastIndexedTime;
        s.lastUpdatedTime = d->lastUpdatedTime;
        s.staleReasons = d->staleReasons;
        s.stale = hasAnyIndexStaleReason(s.staleReasons);
        for (auto bits : d->deletedRecordBits)
            s.deletedRecordCount += std::popcount(bits);
        if (provider) {
            auto info = provider(d->deviceId);
            s.savedIndexAvailable = info.available;
            s.savedIndexSizeBytes = info.sizeBytes;
            s.savedIndexModifiedAt = info.modifiedAt;
        }
        out.push_back(std::move(s));
    }
    return out;
}
QString IndexController::memoryStatsText() const {
    std::shared_lock lock(indexMutex_);
    quint64 records = 0, names = 0, orders = 0;
    for (auto &d : world_->devices) {
        records += d->fileRecords.capacity() * sizeof(CompactRecord) +
                   d->fileRecords.wideValues.capacity() * sizeof(WideRecordValues);
        names += d->stringPool.capacity();
        orders += (d->sizeOrder.capacity() + d->modifiedOrder.capacity()) * 4;
    }
    for (auto &o : world_->orders)
        orders += o->capacity() * 4;
    return QStringLiteral("Compact record bytes: %1\nName pool bytes: %2\nPersisted + merged order bytes: "
                          "%3\nAccounted bytes: %4\nNo gram/extension/lowercase/inode/child indexes.\n")
        .arg(records)
        .arg(names)
        .arg(orders)
        .arg(records + names + orders);
}

#include "IndexLiveUpdates.inc"
