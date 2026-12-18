// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 GM (Flea); adapted under MIT, see LICENSES/Flea-MIT.txt.
#pragma once
#include <QAbstractItemView>
#include <QHash>
#include <QPixmap>
#include <QSize>
#include <QThreadPool>
#include <atomic>
#include <memory>
#include "SearchResultTableView.h"

class QStyledItemDelegate;

// Arithmetic viewport layout: no QListView per-result geometry allocation.
class ResultsGrid final : public QAbstractItemView {
    Q_OBJECT
public:
    explicit ResultsGrid(QWidget* parent = nullptr);
    ~ResultsGrid() override;
    void setModel(QAbstractItemModel* model) override;
    static constexpr int DefaultThumbnailSize = 128;
    int thumbnailSize() const { return size_; }
    void setThumbnailSize(int size);
    // The table's sort indicator; type-to-jump binary-searches only when sorted by Name.
    int sortColumn() const { return sortColumn_; }
    Qt::SortOrder sortOrder() const { return sortOrder_; }
    void keyboardSearch(const QString& search) override;
    QRect visualRect(const QModelIndex& index) const override;
    QModelIndex indexAt(const QPoint& point) const override;
    void scrollTo(const QModelIndex& index, ScrollHint hint = EnsureVisible) override;
    int residentThumbnails() const;
    int visibleItems() const { return visible_.size(); }
    int activeJobs() const { return running_; }
    int maxActiveJobs() const { return maxRunning_; }
    int jobsStarted() const { return started_; }
    int generated() const { return generated_; }
    int cacheHits() const { return hits_; }
    int failed() const { return failed_; }
    QStringList routes() const { return routes_; }
public Q_SLOTS:
    // One tier per call (64/128/256/512/1024), keeping the current item (or the
    // top-left visible item) where it is. Ctrl+= / Ctrl++ / Ctrl+- / Ctrl+0 call these.
    void zoomIn();
    void zoomOut();
    void resetZoom();
    // Connect to QHeaderView::sortIndicatorChanged of the shared table header.
    void setSortState(int column, Qt::SortOrder order);
Q_SIGNALS:
    void thumbnailSizeChanged(int size);
protected:
    bool event(QEvent*) override;
    void keyPressEvent(QKeyEvent*) override;
    void paintEvent(QPaintEvent*) override;
    void resizeEvent(QResizeEvent*) override;
    void showEvent(QShowEvent*) override;
    void hideEvent(QHideEvent*) override;
    void wheelEvent(QWheelEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseReleaseEvent(QMouseEvent*) override;
    void scrollContentsBy(int, int) override;
    void updateGeometries() override;
    QModelIndex moveCursor(CursorAction action, Qt::KeyboardModifiers modifiers) override;
    int horizontalOffset() const override { return 0; }
    int verticalOffset() const override;
    bool isIndexHidden(const QModelIndex&) const override { return false; }
    void setSelection(const QRect& rect, QItemSelectionModel::SelectionFlags flags) override;
    QRegion visualRegionForSelection(const QItemSelection& selection) const override;
private:
    struct Slot {
        QPixmap image;
        QPixmap scaled; // image smooth-scaled once for its current paint rect
        QSize scaledFor;
        std::shared_ptr<std::atomic_bool> cancelled = std::make_shared<std::atomic_bool>(false);
        bool started = false, done = false;
    };
    void syncVisible();
    void scheduleSync();
    void pump();
    void clear();
    int columns() const;
    int columnX(int column) const;
    int cellWidth(int column) const { return columnX(column + 1) - columnX(column); }
    int imageWidth(int column) const { return std::max(1, cellWidth(column) - 4); }
    int imageHeight(int column) const { return imageWidth(column) * 9 / 16; }
    int thumbnailTier() const;
    int cellHeight() const;
    // Linear model row for a viewport point, even outside the viewport (clamped to the model).
    int rowForPoint(const QPoint& point) const;
    // Zooms to `size`, keeping the item under viewport point `anchor` under it.
    bool zoomAround(int size, const QPoint& anchor);
    QPoint keyboardZoomAnchor() const;
    enum class ZoomKey { None, In, Out, Reset };
    static ZoomKey zoomKey(const QKeyEvent* event);
    // Content-coordinate press point (y includes the scroll offset): the fixed
    // anchor of a rubber-band drag selection. Shift+press keeps the previous one,
    // as QAbstractItemView does.
    QPoint pressContentPos_;
    int size_ = DefaultThumbnailSize;
    int sortColumn_ = -1;
    Qt::SortOrder sortOrder_ = Qt::AscendingOrder;
    ResultPrefixSearch prefixSearch_;
    QHash<QString, Slot> slots_;
    QHash<int,QString> visible_;
    QHash<QString,int> visibleRows_; // inverse of visible_, for O(1) key lookups
    bool resetting_=false, syncQueued_=false;
    int wheelDelta_ = 0;
    QThreadPool pool_;
    int running_ = 0, maxRunning_ = 0, started_ = 0, generated_ = 0, hits_ = 0, failed_ = 0;
    QStringList routes_;
    quint64 epoch_ = 0;
    QStyledItemDelegate* textDelegate_ = nullptr;
};
