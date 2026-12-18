// SPDX-License-Identifier: GPL-3.0-or-later
// Per-device cooldown for rescans triggered by a lost live-update stream
// (fanotify queue overflow, or a pending-operation backlog dropped past its
// cap). Heavy writes can overflow again during or right after the rescan, so
// these rescans are spaced 15 s -> 30 s -> 60 s (cap) apart. A scan finished
// with no overflow resets the escalation. An overflow during a cooldown is
// never dropped: exactly one deferred rescan is kept for when it expires.
// Manual and mount-arrival scans bypass this class and are never delayed;
// any scan that starts satisfies a pending deferred rescan.
#ifndef EVERYTHING_OVERFLOWRESCANBACKOFF_H
#define EVERYTHING_OVERFLOWRESCANBACKOFF_H

#include <QHash>
#include <QString>
#include <QtGlobal>

#include <algorithm>

class OverflowRescanBackoff {
  public:
    static constexpr qint64 BaseCooldownMs = 15000;
    static constexpr qint64 MaxCooldownMs = 60000;

    enum class Action {
        RescanNow,       // start (or queue) the rescan now
        Deferred,        // schedule one retry after delayMs, then call takeDeferred()
        AlreadyDeferred, // a deferred rescan is already scheduled; nothing to do
    };
    struct Decision {
        Action action = Action::RescanNow;
        qint64 delayMs = 0;
    };

    // The live-update stream of an idle device was lost.
    Decision requestRescan(const QString& deviceId, qint64 nowMs) {
        State& s = states_[deviceId];
        if (s.deferred) return {Action::AlreadyDeferred, std::max<qint64>(0, s.cooldownUntilMs - nowMs)};
        if (nowMs < s.cooldownUntilMs) {
            s.deferred = true;
            return {Action::Deferred, s.cooldownUntilMs - nowMs};
        }
        s.nextScanIsOverflowRescan = true;
        return {Action::RescanNow, 0};
    }

    // A deferred retry fired. True when the rescan is still owed, i.e. no
    // scan of the device started since the overflow that deferred it.
    bool takeDeferred(const QString& deviceId) {
        const auto it = states_.find(deviceId);
        if (it == states_.end() || !it->deferred) return false;
        it->deferred = false;
        it->nextScanIsOverflowRescan = true;
        return true;
    }

    // Any scan of the device was sent. It reads the drive's current state,
    // so it covers every overflow that happened before it.
    void noteScanStarted(const QString& deviceId) {
        State& s = states_[deviceId];
        s.deferred = false;
        s.scanIsOverflowRescan = s.nextScanIsOverflowRescan;
        s.nextScanIsOverflowRescan = false;
    }

    // A scan finished (or failed). overflowedDuringScan: the live stream was
    // lost while it ran, so the device needs another rescan, which the caller
    // then requests through requestRescan().
    void noteScanFinished(const QString& deviceId, qint64 nowMs, bool overflowedDuringScan) {
        State& s = states_[deviceId];
        if (overflowedDuringScan) {
            s.consecutiveOverflowScans = std::min(s.consecutiveOverflowScans + 1, 3);
            s.cooldownUntilMs = nowMs + cooldownMs(s.consecutiveOverflowScans);
        } else {
            s.consecutiveOverflowScans = 0;
            // Even a clean overflow rescan keeps the base gap before the next
            // one, so an overflow right after it cannot start a scan at once.
            s.cooldownUntilMs = s.scanIsOverflowRescan ? nowMs + BaseCooldownMs : 0;
        }
        s.scanIsOverflowRescan = false;
    }

    void forget(const QString& deviceId) { states_.remove(deviceId); }
    bool hasDeferred(const QString& deviceId) const {
        const auto it = states_.constFind(deviceId);
        return it != states_.constEnd() && it->deferred;
    }

    static constexpr qint64 cooldownMs(int consecutiveOverflowScans) {
        return std::min(MaxCooldownMs, BaseCooldownMs << std::clamp(consecutiveOverflowScans - 1, 0, 2));
    }

  private:
    struct State {
        qint64 cooldownUntilMs = 0;
        int consecutiveOverflowScans = 0;
        bool deferred = false;
        bool nextScanIsOverflowRescan = false;
        bool scanIsOverflowRescan = false;
    };
    QHash<QString, State> states_;
};

#endif
