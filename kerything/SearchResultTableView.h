// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>

#ifndef KERYTHING_SEARCHRESULTTABLEVIEW_H
#define KERYTHING_SEARCHRESULTTABLEVIEW_H

#include <QElapsedTimer>
#include <QModelIndex>
#include <QString>
#include <QTableView>

class QAbstractItemModel;
class QMenu;
class QStyledItemDelegate;
QStyledItemDelegate* createResultTextDelegate(QObject* parent, bool labelOnly = false);

/*
 * Type-to-jump for result views without QAbstractItemView::keyboardSearch's
 * linear QAbstractItemModel::match() walk, which stalls the GUI thread on
 * millions of rows. When rows are sorted by Name the match range is found by
 * binary search (the index sorts names byte-wise with ASCII case folding, so the
 * same folding is used here); otherwise at most UnsortedScanLimit rows (and
 * UnsortedScanBudgetMs) after the start row are checked.
 */
class ResultPrefixSearch {
public:
    static constexpr int UnsortedScanLimit = 4096;
    static constexpr int UnsortedScanBudgetMs = 4;

    struct Result {
        int row = -1;       // matching row, or -1
        int probes = 0;     // model data() reads performed
        bool binary = false; // true when the sorted-by-Name path produced the result
    };

    // Accumulates `search` like Qt's keyboardSearch (within keyboardInputInterval,
    // repeated same key cycles) and returns the row to jump to from `currentRow`.
    Result next(const QAbstractItemModel* model, int currentRow, const QString& search,
                int sortColumn, Qt::SortOrder order);
    void reset() { input_.clear(); timer_.invalidate(); }
    QString input() const { return input_; }

    // Stateless lookup: first row at or after `startRow` (wrapping) whose Name
    // (column 0, Qt::DisplayRole) starts with `prefix`.
    static Result find(const QAbstractItemModel* model, int startRow, const QString& prefix,
                       int sortColumn, Qt::SortOrder order);

private:
    QString input_;
    QElapsedTimer timer_;
};

class SearchResultTableView final : public QTableView {
    Q_OBJECT

public:
    explicit SearchResultTableView(QWidget* parent = nullptr);

    void keyboardSearch(const QString& search) override;

    // Checkable entry per model column (Name is always shown and disabled) plus
    // "Reset Columns to Default". The header's right-click menu uses this; it can
    // also back a View > Columns submenu. Caller owns the returned menu.
    QMenu* createColumnMenu(QWidget* parent = nullptr);

public Q_SLOTS:
    // Shows every column and restores the logical column order, then emits
    // resetColumnsRequested() so the owner can restore default widths and persist.
    void resetColumnsToDefault();

Q_SIGNALS:
    // The user showed/hid `column` (logical index) from the column menu.
    void columnVisibilityChanged(int column, bool hidden);
    void resetColumnsRequested();

protected:
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    void showHeaderMenu(const QPoint& pos);

    QModelIndex dragPressIndex_;
    bool dragPressCanDrag_ = false;
    ResultPrefixSearch prefixSearch_;
};

#endif // KERYTHING_SEARCHRESULTTABLEVIEW_H
