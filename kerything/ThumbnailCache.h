// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 GM (Flea); adapted under MIT, see LICENSES/Flea-MIT.txt.
#pragma once
#include <QImage>
#include <QString>
#include <atomic>
#include <memory>
struct ThumbnailResult {
    QImage image;
    QString route;
    bool cacheHit = false, generated = false, failed = false;
};
namespace ThumbnailCache {
    QString uriFor(const QString& path);
    QString root();
    QString cachePath(const QString& path, int size);
    ThumbnailResult load(const QString& path, int size, const std::shared_ptr<std::atomic_bool>& cancelled);
}
