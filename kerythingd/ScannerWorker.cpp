// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#include "ScannerWorker.h"

#include "FileRecord.h"
#include "ThrottledProgressReporter.h"

#include <exception>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

ScannerWorker::ScannerWorker(QObject* parent)
    : QObject(parent)
{
}

void ScannerWorker::startScan(std::shared_ptr<ScanJob> job)
{
    if (!job) {
        return;
    }

    if (job->cancelled.load(std::memory_order_relaxed)) {
        Q_EMIT scanCancelled(job->requestId, job->deviceId);
        return;
    }

    currentJob_ = std::move(job);

    const quint32 requestId = currentJob_->requestId;
    const std::shared_ptr<ScanJob> jobRef = currentJob_;

    Q_EMIT scanStarted(
        jobRef->requestId,
        jobRef->deviceId,
        jobRef->devNode,
        jobRef->fsType,
        jobRef->label,
        jobRef->mountPoints,
        jobRef->primaryMountPoint
    );

    // Wrap the Qt signal emission in a small throttler so fast scans do not
    // flood the UI with progress updates.
    //
    // The helper keeps the timing policy separate from the actual Qt signal.
    // That makes the scan code easier to read and keeps the throttling logic
    // reusable if we ever want to report progress somewhere else.
    auto progressReporter = ThrottledProgressReporter{
        [this, requestId](Protocol::ScanProgress progress) {
            Q_EMIT scanProgress(requestId, std::move(progress));
        },
        std::chrono::milliseconds(100) // Maximum update rate: 10 times per second.
    };

    // A chunk receiver returns false when the job was cancelled or when
    // ClientConnection could not deliver the previous frame.
    const auto keepGoing = [jobRef]() -> bool {
        return !jobRef->cancelled.load(std::memory_order_relaxed) &&
               !jobRef->sendFailed.load(std::memory_order_relaxed);
    };

    bool errorReported = false;
    const auto reportError = [this, requestId, &errorReported](const QString& errorText) {
        if (errorReported) {
            return;
        }

        errorReported = true;
        Q_EMIT scanError(requestId, errorText);
    };

    bool ok = false;

    try {
        ScannerHelper::scanPolicy = jobRef->policy;
        ScannerHelper::scanMount = jobRef->primaryMountPoint;
        ok = ScannerHelper::scanDevice(
            jobRef->devNode,
            jobRef->fsType,
            jobRef->primaryMountPoint,
            jobRef->mountPoints,
            [this, requestId, &keepGoing](const std::vector<FileRecord>& fileRecordChunk) -> bool {
                if (!keepGoing()) {
                    return false;
                }

                Q_EMIT scanFileRecordChunkReady(requestId, fileRecordChunk);

                return keepGoing();
            },
            [this, requestId, &keepGoing](const std::vector<FileRecordNamespace>& namespaceChunk) -> bool {
                if (!keepGoing()) {
                    return false;
                }

                Q_EMIT scanFileRecordNamespaceChunkReady(requestId, namespaceChunk);

                return keepGoing();
            },
            [this, requestId, &keepGoing](const std::vector<char>& stringPoolChunk) -> bool {
                if (!keepGoing()) {
                    return false;
                }

                Q_EMIT scanStringPoolChunkReady(requestId, stringPoolChunk);

                return keepGoing();
            },
            [&reportError](const QString& errorText) {
                reportError(errorText);
            },
            [&keepGoing]() -> bool {
                return !keepGoing();
            },
            [&progressReporter](const Protocol::ScanProgress& progress) {
                // Forward raw progress into the throttler.
                // It will decide whether to emit now or skip this update.
                progressReporter(progress);
            }
        );
    } catch (const std::exception& e) {
        ok = false;
        reportError(QStringLiteral("scan failed: %1").arg(QString::fromLocal8Bit(e.what())));
    } catch (...) {
        ok = false;
        reportError(QStringLiteral("scan failed: unknown exception"));
    }

    if (jobRef->sendFailed.load(std::memory_order_relaxed)) {
        // Part of the index never reached the client; completing would leave
        // it with a silently truncated index.
        reportError(QStringLiteral("scan aborted: could not deliver scan data to the client"));
    } else if (jobRef->cancelled.load(std::memory_order_relaxed)) {
        Q_EMIT scanCancelled(requestId, jobRef->deviceId);
    } else if (errorReported) {
        // The client already has an Error for this request; never follow it
        // with ScanCompleted.
    } else if (ok) {
        Q_EMIT scanCompleted(requestId, jobRef->deviceId, jobRef->devNode, jobRef->fsType);
    } else {
        reportError(QStringLiteral("scan failed"));
    }

    currentJob_.reset();

#if defined(__GLIBC__)
    ::malloc_trim(0);
#endif
}