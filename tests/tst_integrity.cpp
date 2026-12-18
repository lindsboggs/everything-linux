// SPDX-License-Identifier: GPL-3.0-or-later
// Parent-tree integrity: live moves that would create a cycle are rejected,
// every parent walk terminates on a cyclic tree, and saved indexes with a
// cycle, an unsorted name order or inconsistent root flags are refused.
#include "IndexPersistenceManager.h"
#include "TestIndexFixture.h"

#include <QDirIterator>
#include <QTemporaryDir>

using namespace TestIndex;

namespace {
// /a/b/c/f.txt and /z
std::vector<Node> chain() {
    return withRoot({dir("a", 10, 2), dir("b", 11, 10), dir("c", 12, 11), file("f.txt", 13, 12), dir("z", 14, 2)});
}
void editRecords(IC::CoreSnapshot &snapshot) {
    snapshot.fileRecords.values =
        std::make_shared<IndexPages<IC::CompactRecord>>(*snapshot.fileRecords.values);
}
} // namespace

class IntegrityTest : public QObject {
    Q_OBJECT
    QTemporaryDir state_;

  private Q_SLOTS:
    void initTestCase() {
        // Saved indexes go to a throwaway directory, never the user's state.
        QVERIFY(state_.isValid());
        qputenv("XDG_STATE_HOME", QFile::encodeName(state_.path()));
        qputenv("XDG_DATA_HOME", QFile::encodeName(state_.filePath("data")));
    }

    void liveMoveIntoOwnSubtreeIsRejected() {
        IC index;
        IndexPolicy policy;
        policy.excludedFolders = {"/mnt/c/never"}; // exercise live visibility walks too
        index.setIndexPolicy(policy);
        installDevice(index, "cyc", "ext4", {"/mnt/c"}, chain(), 1);

        // mv /a /a/b/c/a
        auto result = index.applyLiveUpdateOperations("cyc", {deleteEntry(10, 2, "a"), upsert(10, 12, "a", true)});
        QCOMPARE(result.needsRescan, qsizetype(1));
        QCOMPARE(result.upserted, qsizetype(0));
        QCOMPARE(paths(search(index, "f.txt", optionsFor(policy))), QStringList({"/mnt/c/a/b/c/f.txt"}));

        // A legitimate move still applies: mv /a/b /z/b
        result = index.applyLiveUpdateOperations("cyc", {deleteEntry(11, 10, "b"), upsert(11, 14, "b", true)});
        QCOMPARE(result.needsRescan, qsizetype(0));
        QCOMPARE(result.upserted, qsizetype(1));
        QCOMPARE(paths(search(index, "f.txt", optionsFor(policy))), QStringList({"/mnt/c/z/b/c/f.txt"}));

        // mv /z /z/b/c/z
        result = index.applyLiveUpdateOperations("cyc", {deleteEntry(14, 2, "z"), upsert(14, 12, "z", true)});
        QCOMPARE(result.needsRescan, qsizetype(1));
        QCOMPARE(paths(search(index, "f.txt", optionsFor(policy))), QStringList({"/mnt/c/z/b/c/f.txt"}));
    }

    void walksTerminateOnCyclicTree() {
        IC index;
        installDevice(index, "cyc", "ext4", {"/mnt/c"}, chain(), 1);
        auto snapshot = *index.coreSnapshotForDeviceId("cyc");
        // a -> c -> b -> a, all still marked valid.
        editRecords(snapshot);
        snapshot.fileRecords.values->edit(rowNamed(snapshot, "a")).parentRecordIdx = rowNamed(snapshot, "c");
        snapshot.deviceId = "cyc2";
        snapshot.mountPoints = {"/mnt/c2"};
        snapshot.primaryMountPoint = "/mnt/c2";
        snapshot.lastKnownMountPoints = {};
        snapshot.inodeOrder = std::vector<uint32_t>{};
        snapshot.entryOrder = std::vector<uint32_t>{};
        QVERIFY(index.addDeviceFromCoreSnapshot(std::move(snapshot)));

        // Name search, path search (PathPlan), folder sort and display paths.
        QVERIFY(paths(search(index, "f.txt")).contains("/mnt/c/a/b/c/f.txt"));
        QCOMPARE(paths(search(index, "c/f")), QStringList({"/mnt/c/a/b/c/f.txt"}));
        QVERIFY(search(index, "*.*", {}, SearchResultColumn::Path)->size() >= 6);

        // A query-time policy walks ancestors for every row.
        IC::SearchOptions strict;
        strict.excludedFolders = {"/mnt/elsewhere"};
        const auto strictPaths = paths(search(index, "f.txt", strict));
        QCOMPARE(strictPaths, QStringList({"/mnt/c/a/b/c/f.txt"}));

        // Published policy visibility, then a live insert below the cycle.
        IndexPolicy policy;
        policy.excludedFolders = {"/mnt/c/never"};
        index.setIndexPolicy(policy);
        const auto result = index.applyLiveUpdateOperations("cyc2", {upsert(60, 11, "x.txt")});
        QCOMPARE(result.upserted, qsizetype(1));
        // Rows on a parent cycle have no path and are hidden by the policy pass.
        QVERIFY(search(index, "x.txt", optionsFor(policy))->empty());
        QCOMPARE(paths(search(index, "f.txt", optionsFor(policy))), QStringList({"/mnt/c/a/b/c/f.txt"}));
    }

    void savedIndexRoundTrip() {
        IC index;
        installDevice(index, "persist", "ext4", {"/mnt/p"}, chain(), 1);
        QVERIFY(index.updateDeviceRuntimeStateByDeviceId("persist", false, true));
        IndexPersistenceManager store;
        QString error;
        QVERIFY2(store.saveCoreSnapshot(*index.coreSnapshotForDeviceId("persist"), &error), qPrintable(error));

        // The file landed in the throwaway state directory.
        bool found = false;
        for (QDirIterator it(state_.path(), {"*.kix"}, QDir::Files, QDirIterator::Subdirectories); it.hasNext();) {
            it.next();
            found = true;
        }
        QVERIFY(found);

        const auto loaded = store.loadCoreSnapshot("persist", &error);
        QVERIFY2(loaded.has_value(), qPrintable(error));
        // Saved while unplugged: it loads unmounted, with the saved mount
        // geometry as last-known only.
        QVERIFY(!loaded->mounted);
        QVERIFY(loaded->mountPoints.isEmpty());
        QCOMPARE(loaded->lastKnownMountPoints, QStringList({"/mnt/p"}));
        QCOMPARE(loaded->lastKnownPrimaryMountPoint, QStringLiteral("/mnt/p"));
        QCOMPARE(loaded->fileRecords.size(), std::size_t(6));

        IC reloaded;
        QVERIFY(reloaded.addDeviceFromCoreSnapshot(*loaded));
        QCOMPARE(paths(search(reloaded, "f.txt")), QStringList({"/a/b/c/f.txt"}));
        // Plugged back in: paths follow the mount point again.
        QVERIFY(reloaded.updateDeviceRuntimeStateByDeviceId("persist", true, true, {"/mnt/p"}, "/mnt/p"));
        QCOMPARE(paths(search(reloaded, "f.txt")), QStringList({"/mnt/p/a/b/c/f.txt"}));
    }

    void offlineMultiMountReloadHasNoDuplicateRows() {
        IC index;
        installDevice(index, "multi", "ext4", {"/mnt/m1", "/mnt/m2"}, chain(), 1);
        QCOMPARE(sorted(paths(search(index, "f.txt"))), QStringList({"/mnt/m1/a/b/c/f.txt", "/mnt/m2/a/b/c/f.txt"}));
        QVERIFY(index.updateDeviceRuntimeStateByDeviceId("multi", false, true));
        QCOMPARE(paths(search(index, "f.txt")), QStringList({"/a/b/c/f.txt"}));

        IndexPersistenceManager store;
        QString error;
        QVERIFY2(store.saveCoreSnapshot(*index.coreSnapshotForDeviceId("multi"), &error), qPrintable(error));
        const auto loaded = store.loadCoreSnapshot("multi", &error);
        QVERIFY2(loaded.has_value(), qPrintable(error));
        QVERIFY(!loaded->mounted);
        QVERIFY(loaded->mountPoints.isEmpty());
        QVERIFY(loaded->mounts.empty());
        QCOMPARE(loaded->lastKnownMountPoints, QStringList({"/mnt/m1", "/mnt/m2"}));
        QCOMPARE(loaded->lastKnownMounts.size(), std::size_t(2));

        // One offline row per record, not one per former mount point.
        IC reloaded;
        QVERIFY(reloaded.addDeviceFromCoreSnapshot(*loaded));
        QCOMPARE(paths(search(reloaded, "f.txt")), QStringList({"/a/b/c/f.txt"}));
        QCOMPARE(search(reloaded, "*.*")->size(), std::size_t(6));

        // A snapshot handed over unmounted with current mount points (not via
        // the file) is normalised the same way.
        auto direct = *index.coreSnapshotForDeviceId("multi");
        direct.deviceId = "multi-direct";
        direct.mountPoints = {"/mnt/d1", "/mnt/d2"};
        direct.primaryMountPoint = "/mnt/d1";
        direct.lastKnownMountPoints = {};
        IC other;
        QVERIFY(other.addDeviceFromCoreSnapshot(std::move(direct)));
        QCOMPARE(paths(search(other, "f.txt")), QStringList({"/a/b/c/f.txt"}));

        // Exclusions still match the last-known mount points: hidden only when
        // excluded through every one of them.
        IndexPolicy policy;
        policy.excludedFolders = {"/mnt/m1/a"};
        reloaded.setIndexPolicy(policy);
        QCOMPARE(paths(search(reloaded, "f.txt", optionsFor(policy))), QStringList({"/a/b/c/f.txt"}));
        policy.excludedFolders = {"/mnt/m1/a", "/mnt/m2/a/b"};
        reloaded.setIndexPolicy(policy);
        QVERIFY(search(reloaded, "f.txt", optionsFor(policy))->empty());
    }

    void savedIndexWithInvalidOnlyCycleLoads() {
        // The scanner marks unreachable cycles invalid but keeps their links;
        // such a saved index is still valid.
        IC index;
        auto nodes = chain();
        nodes.push_back(dir("q", 70, 71));
        nodes.push_back(dir("r", 71, 70));
        installDevice(index, "orphans", "ext4", {"/mnt/o"}, nodes, 1);
        IndexPersistenceManager store;
        QString error;
        QVERIFY(store.saveCoreSnapshot(*index.coreSnapshotForDeviceId("orphans"), &error));
        QVERIFY2(store.loadCoreSnapshot("orphans", &error).has_value(), qPrintable(error));
    }

    void corruptSavedIndexesAreRejected_data() {
        QTest::addColumn<QString>("corruption");
        QTest::newRow("parent cycle") << "cycle";
        QTest::newRow("self parent") << "self";
        QTest::newRow("unsorted name order") << "nameorder";
        QTest::newRow("top-level row without root flag") << "orphan";
        QTest::newRow("root with a parent") << "rootparent";
    }
    void corruptSavedIndexesAreRejected() {
        QFETCH(QString, corruption);
        IC index;
        installDevice(index, "corrupt", "ext4", {"/mnt/x"}, chain(), 1);
        auto snapshot = *index.coreSnapshotForDeviceId("corrupt");
        const auto a = rowNamed(snapshot, "a"), b = rowNamed(snapshot, "b"), c = rowNamed(snapshot, "c"),
                   f = rowNamed(snapshot, "f.txt"), z = rowNamed(snapshot, "z"), root = rowNamed(snapshot, "");
        editRecords(snapshot);
        if (corruption == "cycle") {
            snapshot.fileRecords.values->edit(a).parentRecordIdx = c;
        } else if (corruption == "self") {
            snapshot.fileRecords.values->edit(b).parentRecordIdx = b;
        } else if (corruption == "nameorder") {
            std::vector<uint32_t> order(snapshot.nameOrder.begin(), snapshot.nameOrder.end());
            QVERIFY(order.size() > 3);
            std::swap(order[1], order[2]);
            snapshot.nameOrder = std::move(order);
        } else if (corruption == "orphan") {
            snapshot.fileRecords.values->edit(f).parentRecordIdx = 0xffffffff;
        } else if (corruption == "rootparent") {
            snapshot.fileRecords.values->edit(root).parentRecordIdx = z;
        }
        IndexPersistenceManager store;
        QString error;
        QVERIFY(store.saveCoreSnapshot(snapshot, &error));
        error.clear();
        QVERIFY(!store.loadCoreSnapshot("corrupt", &error).has_value());
        QVERIFY2(error.contains("invalid", Qt::CaseInsensitive), qPrintable(error));
        // An untouched snapshot of the same device still loads.
        QVERIFY(store.saveCoreSnapshot(*index.coreSnapshotForDeviceId("corrupt"), &error));
        QVERIFY2(store.loadCoreSnapshot("corrupt", &error).has_value(), qPrintable(error));
    }
};

QTEST_GUILESS_MAIN(IntegrityTest)
#include "tst_integrity.moc"
