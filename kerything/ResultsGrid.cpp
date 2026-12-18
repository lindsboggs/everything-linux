// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 GM (Flea); adapted under MIT, see LICENSES/Flea-MIT.txt.
// Visible-only ask/drop planning follows Flea ui/js/Thumbs.js (MIT).
#include "ResultsGrid.h"
#include "FileModel.h"
#include "SearchResultTableView.h"
#include "ThumbnailCache.h"
#include <QApplication>
#include <QFutureWatcher>
#include <QPainter>
#include <QScrollBar>
#include <QStyledItemDelegate>
#include <QWheelEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QTimer>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>
#include <cstdlib>
#include <utility>

ResultsGrid::ResultsGrid(QWidget* parent) : QAbstractItemView(parent) {
    pool_.setMaxThreadCount(2);
    setSelectionMode(ExtendedSelection); setSelectionBehavior(SelectRows);
    setDragDropMode(NoDragDrop); setEditTriggers(EditKeyPressed);
    setVerticalScrollMode(ScrollPerPixel); setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    textDelegate_ = createResultTextDelegate(this, true);
    setItemDelegate(textDelegate_);
    viewport()->setAutoFillBackground(true);
}
ResultsGrid::~ResultsGrid() { clear(); pool_.waitForDone(); }
void ResultsGrid::setModel(QAbstractItemModel* model) {
    if (this->model()) disconnect(this->model(), nullptr, this, nullptr);
    QAbstractItemView::setModel(model);
    connect(model, &QAbstractItemModel::modelAboutToBeReset, this, [this]{resetting_=true;});
    connect(model, &QAbstractItemModel::modelReset, this, [this] { QTimer::singleShot(0,this,[this]{resetting_=false;updateGeometries();viewport()->update();}); });
    // Row/metadata changes alter the visible keys; resync once per event-loop turn, not per paint.
    connect(model, &QAbstractItemModel::dataChanged, this, &ResultsGrid::scheduleSync);
    connect(model, &QAbstractItemModel::layoutChanged, this, [this] { updateGeometries(); });
    connect(model, &QAbstractItemModel::rowsInserted, this, [this] { updateGeometries(); });
    connect(model, &QAbstractItemModel::rowsRemoved, this, [this] { updateGeometries(); });
}
void ResultsGrid::scheduleSync() {
    if (syncQueued_) return;
    syncQueued_ = true;
    QTimer::singleShot(0, this, [this] { syncQueued_ = false; syncVisible(); viewport()->update(); });
}
void ResultsGrid::clear() {
    ++epoch_;
    for (auto& slot : slots_) slot.cancelled->store(true);
    slots_.clear(); visible_.clear(); visibleRows_.clear();
}
int ResultsGrid::columns() const { return std::max(1, viewport()->width() / (size_ + 4)); }
int ResultsGrid::columnX(int column) const { return int(qint64(column) * viewport()->width() / columns()); }
int ResultsGrid::cellHeight() const {
    // The last column has the largest cell when the division has a remainder.
    return imageHeight(columns() - 1) + fontMetrics().height() + 10;
}
int ResultsGrid::thumbnailTier() const {
    // The zoom tier, not the stretched cell width: stretching a 128 grid to fill
    // the viewport must not move every thumbnail to large/ (or 512 to xx-large/).
    // Tiers up to 128 share freedesktop normal/.
    return std::max(128, size_);
}
int ResultsGrid::verticalOffset() const { return verticalScrollBar()->value(); }
void ResultsGrid::setThumbnailSize(int size) {
    const int next = size <= 64 ? 64 : size <= 128 ? 128 : size <= 256 ? 256 : size <= 512 ? 512 : 1024;
    if (next == size_) return;
    size_ = next; clear(); updateGeometries(); viewport()->update();
    Q_EMIT thumbnailSizeChanged(size_);
}
bool ResultsGrid::zoomAround(int size, const QPoint& pos) {
    const int row = rowForPoint(pos);
    const auto before = row >= 0 ? visualRect(model()->index(row, 0)) : QRect();
    const double fraction = before.isValid() ? double(pos.y() - before.top()) / std::max(1, before.height()) : 0.0;
    const int old = size_;
    setThumbnailSize(size);
    if (size_ == old) return false;
    if (row >= 0) {
        const auto after = visualRect(model()->index(row, 0));
        verticalScrollBar()->setValue(verticalOffset() + after.top() + int(fraction * after.height()) - pos.y());
    }
    return true;
}
QPoint ResultsGrid::keyboardZoomAnchor() const {
    // The current item when any of it is on screen, otherwise the top-left visible item.
    const auto rect = currentIndex().isValid() ? visualRect(currentIndex()) : QRect();
    if (rect.isValid() && rect.intersects(viewport()->rect()))
        return QPoint(std::clamp(rect.center().x(), 0, viewport()->width() - 1),
                      std::clamp(rect.center().y(), 0, std::max(0, viewport()->height() - 1)));
    return {0, 0};
}
void ResultsGrid::zoomIn() { zoomAround(size_ * 2, keyboardZoomAnchor()); }
void ResultsGrid::zoomOut() { zoomAround(size_ / 2, keyboardZoomAnchor()); }
void ResultsGrid::resetZoom() { zoomAround(DefaultThumbnailSize, keyboardZoomAnchor()); }
void ResultsGrid::setSortState(int column, Qt::SortOrder order) { sortColumn_ = column; sortOrder_ = order; }
ResultsGrid::ZoomKey ResultsGrid::zoomKey(const QKeyEvent* e) {
    // Shift is part of '+' on most layouts; keypad keys carry KeypadModifier.
    if ((e->modifiers() & ~(Qt::ShiftModifier | Qt::KeypadModifier)) != Qt::ControlModifier) return ZoomKey::None;
    switch (e->key()) {
    case Qt::Key_Equal: case Qt::Key_Plus: return ZoomKey::In;
    case Qt::Key_Minus: return ZoomKey::Out;
    case Qt::Key_0: return ZoomKey::Reset;
    default: break;
    }
    if (e->matches(QKeySequence::ZoomIn)) return ZoomKey::In;
    if (e->matches(QKeySequence::ZoomOut)) return ZoomKey::Out;
    return ZoomKey::None;
}
bool ResultsGrid::event(QEvent* e) {
    // Claim the zoom keys while focused, ahead of any window-level shortcut.
    if (e->type() == QEvent::ShortcutOverride && zoomKey(static_cast<QKeyEvent*>(e)) != ZoomKey::None) {
        e->accept();
        return true;
    }
    return QAbstractItemView::event(e);
}
void ResultsGrid::keyPressEvent(QKeyEvent* e) {
    switch (zoomKey(e)) {
    case ZoomKey::In: zoomIn(); e->accept(); return;
    case ZoomKey::Out: zoomOut(); e->accept(); return;
    case ZoomKey::Reset: resetZoom(); e->accept(); return;
    case ZoomKey::None: break;
    }
    QAbstractItemView::keyPressEvent(e);
}
void ResultsGrid::keyboardSearch(const QString& search) {
    // Never QAbstractItemView::keyboardSearch: its model()->match() walk is linear in rows.
    if (!model()) return;
    const QModelIndex current = currentIndex();
    const auto result = prefixSearch_.next(model(), current.isValid() ? current.row() : -1, search, sortColumn_, sortOrder_);
    if (result.row < 0) return;
    const QModelIndex index = model()->index(result.row, 0);
    setCurrentIndex(index);
    if (selectionModel()) selectionModel()->select(index, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    scrollTo(index);
}
QRect ResultsGrid::visualRect(const QModelIndex& index) const {
    if (!index.isValid()) return {};
    const int column = index.row() % columns();
    return {columnX(column), index.row() / columns() * cellHeight() - verticalOffset(), cellWidth(column), cellHeight()};
}
QModelIndex ResultsGrid::indexAt(const QPoint& point) const {
    if (!model() || !viewport()->rect().contains(point)) return {};
    // Invert the floor-divided column boundaries, including remainder pixels.
    const int column = int((qint64(point.x() + 1) * columns() - 1) / viewport()->width());
    const auto row = (point.y() + verticalOffset()) / cellHeight() * columns() + column;
    return row >= 0 && row < model()->rowCount() ? model()->index(row, 0) : QModelIndex();
}
int ResultsGrid::rowForPoint(const QPoint& point) const {
    if (!model() || model()->rowCount() <= 0) return -1;
    const int width = std::max(1, viewport()->width());
    const int x = std::clamp(point.x(), 0, width - 1);
    const int column = std::clamp(int((qint64(x + 1) * columns() - 1) / width), 0, columns() - 1);
    const qint64 y = std::max<qint64>(0, qint64(point.y()) + verticalOffset());
    const qint64 row = y / cellHeight() * columns() + column;
    return int(std::clamp<qint64>(row, 0, model()->rowCount() - 1));
}
void ResultsGrid::scrollTo(const QModelIndex& index, ScrollHint hint) {
    const auto rect = visualRect(index); if (!index.isValid()) return;
    auto y = verticalOffset();
    if (hint == PositionAtTop) y += rect.top();
    else if (hint == PositionAtBottom) y += rect.bottom() - viewport()->height();
    else if (hint == PositionAtCenter) y += rect.center().y() - viewport()->height() / 2;
    else if (rect.top() < 0) y += rect.top();
    else if (rect.bottom() >= viewport()->height()) y += rect.bottom() - viewport()->height() + 1;
    verticalScrollBar()->setValue(y);
}
void ResultsGrid::updateGeometries() {
    const qint64 rows = model() ? (qint64(model()->rowCount()) + columns() - 1) / columns() : 0;
    verticalScrollBar()->setPageStep(viewport()->height()); verticalScrollBar()->setSingleStep(cellHeight() / 3);
    verticalScrollBar()->setRange(0, int(std::clamp<qint64>(rows * cellHeight() - viewport()->height(), 0, INT_MAX)));
    syncVisible();
    updateEditorGeometries();
    viewport()->update();
}
void ResultsGrid::resizeEvent(QResizeEvent* e) { QAbstractItemView::resizeEvent(e); updateGeometries(); }
void ResultsGrid::showEvent(QShowEvent* e) { QAbstractItemView::showEvent(e); updateGeometries(); }
void ResultsGrid::hideEvent(QHideEvent* e) { clear(); QAbstractItemView::hideEvent(e); }
void ResultsGrid::scrollContentsBy(int, int) { syncVisible(); updateEditorGeometries(); viewport()->update(); }
void ResultsGrid::mousePressEvent(QMouseEvent* e) {
    if (e->button() == Qt::RightButton) { e->accept(); return; }
    if (!(e->modifiers() & Qt::ShiftModifier))
        pressContentPos_ = e->position().toPoint() + QPoint(horizontalOffset(), verticalOffset());
    QAbstractItemView::mousePressEvent(e);
}
void ResultsGrid::mouseReleaseEvent(QMouseEvent* e) {
    if (e->button() == Qt::RightButton) { e->accept(); return; }
    QAbstractItemView::mouseReleaseEvent(e);
}
void ResultsGrid::wheelEvent(QWheelEvent* e) {
    if (e->modifiers() & Qt::ControlModifier) {
        e->accept();
        const int delta = e->angleDelta().y();
        if (delta == 0) return; // horizontal scroll: no zoom
        // Touchpads send many small deltas; one tier per full notch (120).
        if ((wheelDelta_ > 0) != (delta > 0)) wheelDelta_ = 0;
        wheelDelta_ += delta;
        const QPoint pos = e->position().toPoint();
        while (std::abs(wheelDelta_) >= 120) {
            const int step = wheelDelta_ > 0 ? 1 : -1; wheelDelta_ -= step * 120;
            // Keep the item under the cursor under the cursor across the zoom.
            if (!zoomAround(step > 0 ? size_ * 2 : size_ / 2, pos)) { wheelDelta_ = 0; break; }
        }
        return;
    }
    QAbstractItemView::wheelEvent(e);
}
void ResultsGrid::syncVisible() {
    if (!isVisible() || !model() || resetting_) return;
    auto* files=qobject_cast<FileModel*>(model());if(!files)return;
    const int first = verticalOffset() / cellHeight() * columns();
    const int last = std::min(model()->rowCount() - 1, (verticalOffset() + viewport()->height() - 1) / cellHeight() * columns() + columns() - 1);
    QHash<int,QString> next; QHash<QString,int> rows;
    for(int row=first;row<=last;++row) {
        const auto url=files->localUrlForRow(row);const auto meta=files->previewMetadataForRow(row);
        auto key=url?url->toString():QStringLiteral("offline:%1").arg(row);
        if(auto identity=files->recordIdentityForRow(row))key+=QStringLiteral("|%1|%2|%3").arg(identity->deviceId).arg(identity->fsNamespace).arg(identity->inode);
        if(meta)key+=QStringLiteral("|%1|%2").arg(meta->size).arg(meta->modificationTime);
        key+=QStringLiteral("|%1").arg(thumbnailTier());
        next.insert(row,key);rows.insert(key,row);if(!slots_.contains(key))slots_.insert(key,Slot{});
    }
    visible_=std::move(next); visibleRows_=std::move(rows);
    for(auto it=slots_.begin();it!=slots_.end();) {
        if(!visibleRows_.contains(it.key())){it->cancelled->store(true);it=slots_.erase(it);}else ++it;
    }
    pump();
}
void ResultsGrid::pump() {
    if (!isVisible() || resetting_) return;
    auto* files = qobject_cast<FileModel*>(model()); if (!files) return;
    for (auto visible = visible_.cbegin(); visible != visible_.cend() && running_ < 2; ++visible) {
        auto it=slots_.find(visible.value());if(it==slots_.end())continue;
        if (it->started || it->done) continue;
        const auto url = files->localUrlForRow(visible.key());
        const auto metadata = files->previewMetadataForRow(visible.key());
        if (!url || !metadata || metadata->isDirectory) { it->done = true; continue; }
        const auto key=visible.value();const int size=thumbnailTier();
        const auto cancelled = it->cancelled;
        const auto epoch = epoch_;
        it->started = true; ++started_; ++running_; maxRunning_ = std::max(maxRunning_, running_);
        auto* watcher = new QFutureWatcher<ThumbnailResult>(this);
        connect(watcher, &QFutureWatcher<ThumbnailResult>::finished, this, [this, watcher, key, cancelled, epoch] {
            auto result = watcher->result(); watcher->deleteLater(); --running_;
            if (!cancelled->load() && epoch == epoch_ && slots_.contains(key)) {
                auto& slot = slots_[key]; slot.done = true;
                if (!result.image.isNull()) { slot.image = QPixmap::fromImage(result.image); slot.scaled = {}; slot.scaledFor = {}; }
                generated_ += result.generated; hits_ += result.cacheHit; failed_ += result.failed;
                if (!result.route.isEmpty() && !routes_.contains(result.route)) routes_ << result.route;
                const int row=visibleRows_.value(key,-1);if(row>=0)viewport()->update(visualRect(model()->index(row, 0)));
            }
            pump();
        });
        watcher->setFuture(QtConcurrent::run(&pool_, [path = url->toLocalFile(), size, cancelled] { return ThumbnailCache::load(path, size, cancelled); }));
    }
}
int ResultsGrid::residentThumbnails() const {
    int n = 0; for (const auto& slot : slots_) n += !slot.image.isNull(); return n;
}
void ResultsGrid::paintEvent(QPaintEvent*) {
    if (!model() || resetting_) return;
    // visible_ is kept current by scroll/geometry/model/zoom changes; painting only reads it.
    QPainter painter(viewport()); painter.fillRect(viewport()->rect(), palette().base());
    const int rowCount = model()->rowCount();
    for (auto it = visible_.cbegin(); it != visible_.cend(); ++it) {
        if (it.key() >= rowCount) continue;
        const auto index = model()->index(it.key(), 0);
        const auto slot=slots_.find(it.value());if(slot==slots_.end())continue;
        QStyleOptionViewItem opt; initViewItemOption(&opt); opt.rect = visualRect(index).adjusted(1, 1, -1, -1);
        opt.state |= QStyle::State_Enabled;
        if (selectionModel()->isRowSelected(it.key())) opt.state |= QStyle::State_Selected;
        if (currentIndex().row() == it.key()) opt.state |= QStyle::State_HasFocus;
        auto bg = opt; bg.text.clear(); bg.icon = QIcon();
        style()->drawControl(QStyle::CE_ItemViewItem, &bg, &painter, this);
        const int column = it.key() % columns();
        const QRect imageRect(opt.rect.center().x() - imageWidth(column)/2, opt.rect.top() + 2, imageWidth(column), imageHeight(column));
        const bool offline = !static_cast<FileModel*>(model())->isMountedRow(it.key());
        if (!slot->image.isNull()) {
            if (slot->scaledFor != imageRect.size()) {
                slot->scaled = slot->image.scaled(imageRect.size(), Qt::KeepAspectRatio, Qt::SmoothTransformation);
                slot->scaledFor = imageRect.size();
            }
            const auto& image = slot->scaled;
            painter.drawPixmap(imageRect.center() - QPoint(image.width()/2, image.height()/2), image);
        }
        else index.data(Qt::DecorationRole).value<QIcon>().paint(&painter, imageRect, Qt::AlignCenter, offline ? QIcon::Disabled : QIcon::Normal);
        opt.rect.setTop(imageRect.bottom() + 3);
        textDelegate_->paint(&painter, opt, index);
        if (offline) { painter.setPen(palette().color(QPalette::Disabled, QPalette::Text)); painter.drawText(imageRect, Qt::AlignBottom | Qt::AlignHCenter, "Offline"); }
    }
}
QModelIndex ResultsGrid::moveCursor(CursorAction action, Qt::KeyboardModifiers) {
    if (!model() || !model()->rowCount()) return {};
    int row = std::max(0, currentIndex().row());
    switch (action) {
    case MoveLeft: case MovePrevious: --row; break;
    case MoveRight: case MoveNext: ++row; break;
    case MoveUp: row -= columns(); break;
    case MoveDown: row += columns(); break;
    case MoveHome: row = 0; break;
    case MoveEnd: row = model()->rowCount() - 1; break;
    case MovePageUp: row -= columns() * std::max(1, viewport()->height() / cellHeight()); break;
    case MovePageDown: row += columns() * std::max(1, viewport()->height() / cellHeight()); break;
    }
    return model()->index(std::clamp(row, 0, model()->rowCount() - 1), 0);
}
void ResultsGrid::setSelection(const QRect& rect, QItemSelectionModel::SelectionFlags flags) {
    if (!model() || !selectionModel()) return;
    // QAbstractItemView spans the rect from the anchor to the current point, and either
    // may be off-screen (Shift+Click after scrolling, Shift+End, drag autoscroll), so
    // work out the linear row range arithmetically instead of from visible cells.
    const QRect r = rect.normalized();
    QPoint anchor = r.topLeft(), moving = r.bottomRight();
    const QRect current = currentIndex().isValid() ? visualRect(currentIndex()) : QRect();
    if (state() == DragSelectingState) {
        // Rubber band: the press point is the anchor. The current index can lag a
        // fast diagonal drag and sit in the wrong corner, which would select the
        // rows between the other two corners instead.
        anchor = pressContentPos_ - QPoint(horizontalOffset(), verticalOffset());
        moving = {std::abs(anchor.x() - r.left()) <= std::abs(anchor.x() - r.right()) ? r.right() : r.left(),
                  std::abs(anchor.y() - r.top()) <= std::abs(anchor.y() - r.bottom()) ? r.bottom() : r.top()};
    } else if (current.isValid()) {
        const std::pair<QPoint, QPoint> corners[] = {
            {r.bottomRight(), r.topLeft()}, {r.topLeft(), r.bottomRight()},
            {r.bottomLeft(), r.topRight()}, {r.topRight(), r.bottomLeft()}};
        for (const auto& [a, m] : corners) if (current.contains(m)) { anchor = a; moving = m; break; }
    }
    const int a = rowForPoint(anchor), b = rowForPoint(moving);
    // A plain click on blank space (past the last item) selects nothing.
    const bool blankClick = r.width() <= 1 && r.height() <= 1 && !indexAt(r.topLeft()).isValid();
    QItemSelection selection;
    if (a >= 0 && b >= 0 && !blankClick)
        selection.select(model()->index(std::min(a, b), 0), model()->index(std::max(a, b), model()->columnCount() - 1));
    selectionModel()->select(selection, flags | QItemSelectionModel::Rows);
}
QRegion ResultsGrid::visualRegionForSelection(const QItemSelection& selection) const {
    QRegion region;
    for (auto it = visible_.cbegin(); it != visible_.cend(); ++it) {
        const auto index = model()->index(it.key(), 0);
        if (selection.contains(index)) region += visualRect(index);
    }
    return region;
}
