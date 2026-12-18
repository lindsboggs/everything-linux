// SPDX-License-Identifier: GPL-3.0-or-later
// View-only exclusion visibility: offline drives keep mount-relative rules,
// and a filesystem mounted twice is filtered per mount point.
#include "TestIndexFixture.h"

using namespace TestIndex;

namespace {
std::vector<Node> windowsVolume() {
    return withRoot(
        {
            dir("$Recycle.Bin", 10, 5),
            file("junk.txt", 11, 10),
            dir("System Volume Information", 12, 5),
            file("tracking.log", 13, 12),
            dir("tmp", 14, 5),
            file("keep.txt", 15, 14),
            dir("Users", 16, 5),
            dir("x", 17, 16),
            file("secret.txt", 18, 17),
            dir("Docs", 19, 5),
            file("a.txt", 20, 19),
            file("hidden.txt", 21, 19, 1, 1'700'000'000, FileRecord_IsHidden),
        },
        5);
}
std::vector<Node> plainVolume() {
    return withRoot({dir("docs", 10, 2), file("r.txt", 11, 10), dir("pics", 12, 2), file("p.png", 13, 12)});
}
} // namespace

class VisibilityTest : public QObject {
    Q_OBJECT

  private Q_SLOTS:
    void offlineDriveKeepsMountRelativeRules() {
        IC index;
        IndexPolicy policy;
        policy.includeHidden = false;
        policy.includeSystem = false;
        policy.systemFolders = IndexPolicy::defaultSystemFolders();
        // "/tmp" names the host's /tmp, never this volume's own top-level tmp.
        policy.excludedFolders = {"/tmp", "/mnt/win/Users/x"};
        index.setIndexPolicy(policy);
        installDevice(index, "win", "ntfs3", {"/mnt/win"}, windowsVolume(), 1);
        const QStringList expected{"", "Docs", "Users", "a.txt", "keep.txt", "tmp"};

        QCOMPARE(sorted(names(search(index, "*.*", optionsFor(policy)))), expected);
        QVERIFY(paths(search(index, "keep", optionsFor(policy))).contains("/mnt/win/tmp/keep.txt"));

        // Unplugged: no mount points, but the same rules must still apply.
        QVERIFY(index.updateDeviceRuntimeStateByDeviceId("win", false, true));
        const auto offlineMounts = index.withDeviceIndexRead(1, [](const IC::DeviceIndex *d) {
            return std::pair(d->mountPoints, d->lastKnownMountPoints);
        });
        QVERIFY(offlineMounts.first.isEmpty());
        QCOMPARE(offlineMounts.second, QStringList({"/mnt/win"}));
        QCOMPARE(sorted(names(search(index, "*.*", optionsFor(policy)))), expected);

        // A query-time policy (differs from the published one) is evaluated per
        // row; it also has to use the last-known mount for an offline drive.
        auto stricter = policy;
        stricter.excludedFolders << "/mnt/win/Docs";
        QCOMPARE(sorted(names(search(index, "*.*", optionsFor(stricter)))),
                 QStringList({"", "Users", "keep.txt", "tmp"}));

        // Plugged back in elsewhere: rules follow the new mount point.
        QVERIFY(index.updateDeviceRuntimeStateByDeviceId("win", true, true, {"/media/win"}, "/media/win"));
        QCOMPARE(sorted(names(search(index, "*.*", optionsFor(policy)))),
                 QStringList({"", "Docs", "Users", "a.txt", "keep.txt", "secret.txt", "tmp", "x"}));
    }

    void bindMountExclusionHidesOnlyThatMount() {
        IC index;
        IndexPolicy policy;
        policy.excludedFolders = {"/srv/a"};
        index.setIndexPolicy(policy);
        installDevice(index, "bind", "ext4", {"/srv/a", "/mnt/a"}, plainVolume(), 1);

        const auto all = sorted(paths(search(index, "*.*", optionsFor(policy))));
        QCOMPARE(all, QStringList({"/mnt/a", "/mnt/a/docs", "/mnt/a/docs/r.txt", "/mnt/a/pics", "/mnt/a/pics/p.png"}));
        struct RowVisibility {
            bool onSrv = false, onMnt = false, record = false;
            std::size_t multiplicity = 0;
        };
        const auto visibility = index.withDeviceIndexRead(1, [](const IC::DeviceIndex *d) {
            const auto row = rowNamed(*d, "r.txt");
            return RowVisibility{d->isHiddenOnMount(row, 0), d->isHiddenOnMount(row, 1), d->isHiddenRecord(row),
                                 d->mountedResultMultiplicity(row)};
        });
        QVERIFY(visibility.onSrv);
        QVERIFY(!visibility.onMnt);
        QVERIFY(!visibility.record);
        QCOMPARE(visibility.multiplicity, std::size_t(1));

        // A narrower rule: only /srv/a/docs is hidden.
        policy.excludedFolders = {"/srv/a/docs"};
        index.setIndexPolicy(policy);
        QCOMPARE(sorted(paths(search(index, "*.*", optionsFor(policy)))),
                 QStringList({"/mnt/a", "/mnt/a/docs", "/mnt/a/docs/r.txt", "/mnt/a/pics", "/mnt/a/pics/p.png",
                              "/srv/a", "/srv/a/pics", "/srv/a/pics/p.png"}));
        // Folder-column sort and path terms see the same per-mount view.
        QCOMPARE(sorted(paths(search(index, "*.*", optionsFor(policy), SearchResultColumn::Path))).size(), qsizetype(8));
        QCOMPARE(sorted(paths(search(index, "docs/", optionsFor(policy)))), QStringList({"/mnt/a/docs/r.txt"}));

        // Live: a new file in docs appears only under the visible mount.
        auto applied = index.applyLiveUpdateOperations("bind", {upsert(50, 10, "new.txt")});
        QCOMPARE(applied.upserted, qsizetype(1));
        QCOMPARE(sorted(paths(search(index, "new", optionsFor(policy)))), QStringList({"/mnt/a/docs/new.txt"}));

        // Live: renaming docs out from under the rule reveals it on both mounts.
        applied = index.applyLiveUpdateOperations(
            "bind", {deleteEntry(10, 2, "docs"), upsert(10, 2, "docs2", true)});
        QCOMPARE(applied.upserted, qsizetype(1));
        QCOMPARE(sorted(paths(search(index, "txt", optionsFor(policy)))),
                 QStringList({"/mnt/a/docs2/new.txt", "/mnt/a/docs2/r.txt", "/srv/a/docs2/new.txt",
                              "/srv/a/docs2/r.txt"}));
        // ...and renaming it back hides it again under /srv/a.
        index.applyLiveUpdateOperations("bind", {deleteEntry(10, 2, "docs2"), upsert(10, 2, "docs", true)});
        QCOMPARE(sorted(paths(search(index, "txt", optionsFor(policy)))),
                 QStringList({"/mnt/a/docs/new.txt", "/mnt/a/docs/r.txt"}));

        // Renaming a folder that no rule touches keeps descendants visible.
        index.applyLiveUpdateOperations("bind", {deleteEntry(12, 2, "pics"), upsert(12, 2, "photos", true)});
        QCOMPARE(sorted(paths(search(index, "p.png", optionsFor(policy)))),
                 QStringList({"/mnt/a/photos/p.png", "/srv/a/photos/p.png"}));
    }

    void liveRenameIntoExcludedFolder() {
        IC index;
        IndexPolicy policy;
        policy.excludedFolders = {"/mnt/p/private"};
        index.setIndexPolicy(policy);
        installDevice(index, "plain", "ext4", {"/mnt/p"}, plainVolume(), 1);
        QCOMPARE(sorted(names(search(index, "txt", optionsFor(policy)))), QStringList({"r.txt"}));
        index.applyLiveUpdateOperations("plain", {deleteEntry(10, 2, "docs"), upsert(10, 2, "private", true)});
        QVERIFY(search(index, "txt", optionsFor(policy))->empty());
        index.applyLiveUpdateOperations("plain", {deleteEntry(10, 2, "private"), upsert(10, 2, "public", true)});
        QCOMPARE(sorted(paths(search(index, "txt", optionsFor(policy)))), QStringList({"/mnt/p/public/r.txt"}));
    }
};

QTEST_GUILESS_MAIN(VisibilityTest)
#include "tst_visibility.moc"
