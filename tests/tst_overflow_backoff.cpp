// SPDX-License-Identifier: GPL-3.0-or-later
// Cooldown between rescans triggered by a lost live-update stream: they are
// spaced 15 s -> 30 s -> 60 s, a clean scan resets the escalation, an overflow
// in a cooldown keeps exactly one deferred rescan, and any other scan that
// starts meanwhile satisfies it.
#include "OverflowRescanBackoff.h"

#include <QTest>

using Backoff = OverflowRescanBackoff;
using Action = OverflowRescanBackoff::Action;

namespace {
const QString Dev = QStringLiteral("dev");

// One overflow-triggered rescan that lost its stream again while it ran;
// returns the decision for the rescan owed afterwards.
Backoff::Decision dirtyRescan(Backoff &backoff, qint64 finishedAt) {
    backoff.noteScanStarted(Dev);
    backoff.noteScanFinished(Dev, finishedAt, true);
    return backoff.requestRescan(Dev, finishedAt);
}
} // namespace

class OverflowBackoffTest : public QObject {
    Q_OBJECT
  private Q_SLOTS:
    void idleOverflowRescansAtOnce() {
        Backoff backoff;
        QCOMPARE(backoff.requestRescan(Dev, 1000).action, Action::RescanNow);
    }

    void repeatedOverflowsEscalateToTheCap() {
        Backoff backoff;
        qint64 now = 0;
        QCOMPARE(backoff.requestRescan(Dev, now).action, Action::RescanNow);
        for (const qint64 expected : {15000, 30000, 60000, 60000}) {
            const auto decision = dirtyRescan(backoff, now);
            QCOMPARE(decision.action, Action::Deferred);
            QCOMPARE(decision.delayMs, expected);
            now += decision.delayMs;
            QVERIFY(backoff.takeDeferred(Dev));
        }
    }

    void overflowDuringCooldownKeepsOneDeferredRescan() {
        Backoff backoff;
        QCOMPARE(backoff.requestRescan(Dev, 0).action, Action::RescanNow);
        backoff.noteScanStarted(Dev);
        backoff.noteScanFinished(Dev, 1000, false); // clean, but still spaced
        const auto first = backoff.requestRescan(Dev, 5000);
        QCOMPARE(first.action, Action::Deferred);
        QCOMPARE(first.delayMs, qint64(11000));
        QCOMPARE(backoff.requestRescan(Dev, 6000).action, Action::AlreadyDeferred);
        QVERIFY(backoff.hasDeferred(Dev));
        QVERIFY(backoff.takeDeferred(Dev));
        QVERIFY(!backoff.takeDeferred(Dev)); // exactly one
    }

    void cleanScanResetsEscalation() {
        Backoff backoff;
        QCOMPARE(backoff.requestRescan(Dev, 0).action, Action::RescanNow);
        QCOMPARE(dirtyRescan(backoff, 0).delayMs, qint64(15000));
        QVERIFY(backoff.takeDeferred(Dev));
        QCOMPARE(dirtyRescan(backoff, 15000).delayMs, qint64(30000));
        QVERIFY(backoff.takeDeferred(Dev));
        backoff.noteScanStarted(Dev);
        backoff.noteScanFinished(Dev, 50000, false);
        // Back to the base gap, and the next dirty scan starts over at 15 s.
        QCOMPARE(backoff.requestRescan(Dev, 50000).delayMs, qint64(15000));
        QVERIFY(backoff.takeDeferred(Dev));
        QCOMPARE(dirtyRescan(backoff, 65000).delayMs, qint64(15000));
    }

    void otherScanSatisfiesDeferredRescan() {
        Backoff backoff;
        QCOMPARE(backoff.requestRescan(Dev, 0).action, Action::RescanNow);
        QCOMPARE(dirtyRescan(backoff, 0).action, Action::Deferred);
        backoff.noteScanStarted(Dev); // e.g. a manual rescan, never delayed
        QVERIFY(!backoff.takeDeferred(Dev));
    }

    void manualScanLeavesNoCooldown() {
        Backoff backoff;
        backoff.noteScanStarted(Dev); // not overflow-triggered
        backoff.noteScanFinished(Dev, 1000, false);
        QCOMPARE(backoff.requestRescan(Dev, 1001).action, Action::RescanNow);
    }

    void devicesAreIndependent() {
        Backoff backoff;
        QCOMPARE(backoff.requestRescan(Dev, 0).action, Action::RescanNow);
        QCOMPARE(dirtyRescan(backoff, 0).action, Action::Deferred);
        QCOMPARE(backoff.requestRescan(QStringLiteral("other"), 0).action, Action::RescanNow);
    }
};

QTEST_GUILESS_MAIN(OverflowBackoffTest)
#include "tst_overflow_backoff.moc"
