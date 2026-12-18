// SPDX-License-Identifier: GPL-3.0-or-later
#include "OrganizeBookmarksDialog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>

#include "SearchResultColumns.h"

namespace {
QString columnName(int column) {
    switch (column) {
    case SearchResultColumn::Name: return QStringLiteral("Name");
    case SearchResultColumn::Path: return QStringLiteral("Folder");
    case SearchResultColumn::Size: return QStringLiteral("Size");
    case SearchResultColumn::DateModified: return QStringLiteral("Date Modified");
    case SearchResultColumn::DateCreated: return QStringLiteral("Date Created");
    case SearchResultColumn::Attributes: return QStringLiteral("Attributes");
    case SearchResultColumn::Extension: return QStringLiteral("Extension");
    case SearchResultColumn::Type: return QStringLiteral("Type");
    default: return QStringLiteral("Column %1").arg(column);
    }
}

QString listText(const BookmarkPreference& bookmark) {
    // Bookmark macros are not expanded in searches yet, so they are not shown;
    // a saved macro is kept unchanged in Preferences.
    return bookmark.name.isEmpty() ? QStringLiteral("(unnamed)") : bookmark.name;
}
}

OrganizeBookmarksDialog::OrganizeBookmarksDialog(std::vector<BookmarkPreference> bookmarks, QWidget* parent)
    : QDialog(parent), bookmarks_(std::move(bookmarks)) {
    setWindowTitle(QStringLiteral("Organize Bookmarks"));
    setModal(true);
    resize(520, 360);

    list_ = new QListWidget(this);
    list_->setSelectionMode(QAbstractItemView::SingleSelection);

    upButton_ = new QPushButton(QStringLiteral("Move &Up"), this);
    downButton_ = new QPushButton(QStringLiteral("Move &Down"), this);
    editButton_ = new QPushButton(QStringLiteral("&Edit…"), this);
    deleteButton_ = new QPushButton(QStringLiteral("De&lete"), this);

    auto* side = new QVBoxLayout;
    side->addWidget(upButton_);
    side->addWidget(downButton_);
    side->addSpacing(12);
    side->addWidget(editButton_);
    side->addWidget(deleteButton_);
    side->addStretch();

    auto* body = new QHBoxLayout;
    body->addWidget(list_, 1);
    body->addLayout(side);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    auto* layout = new QVBoxLayout(this);
    layout->addLayout(body);
    layout->addWidget(buttons);

    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(upButton_, &QPushButton::clicked, this, [this] { moveSelected(-1); });
    connect(downButton_, &QPushButton::clicked, this, [this] { moveSelected(1); });
    connect(editButton_, &QPushButton::clicked, this, &OrganizeBookmarksDialog::editSelected);
    connect(deleteButton_, &QPushButton::clicked, this, &OrganizeBookmarksDialog::deleteSelected);
    connect(list_, &QListWidget::itemDoubleClicked, this, &OrganizeBookmarksDialog::editSelected);
    connect(list_, &QListWidget::currentRowChanged, this, &OrganizeBookmarksDialog::updateButtons);

    rebuildList(bookmarks_.empty() ? -1 : 0);
}

bool OrganizeBookmarksDialog::organize(QWidget* parent) {
    Preferences preferences;
    OrganizeBookmarksDialog dialog(preferences.bookmarks(), parent);
    if (dialog.exec() != QDialog::Accepted) return false;
    preferences.saveBookmarks(dialog.bookmarks());
    return true;
}

int OrganizeBookmarksDialog::selectedRow() const {
    const int row = list_->currentRow();
    return row >= 0 && row < int(bookmarks_.size()) ? row : -1;
}

void OrganizeBookmarksDialog::rebuildList(int selectRow) {
    list_->clear();
    for (const auto& bookmark : bookmarks_) {
        auto* item = new QListWidgetItem(listText(bookmark), list_);
        item->setToolTip(bookmark.query);
    }
    if (selectRow >= 0 && selectRow < list_->count()) list_->setCurrentRow(selectRow);
    updateButtons();
}

void OrganizeBookmarksDialog::updateButtons() {
    const int row = selectedRow();
    upButton_->setEnabled(row > 0);
    downButton_->setEnabled(row >= 0 && row + 1 < int(bookmarks_.size()));
    editButton_->setEnabled(row >= 0);
    deleteButton_->setEnabled(row >= 0);
}

void OrganizeBookmarksDialog::moveSelected(int delta) {
    const int row = selectedRow();
    const int target = row + delta;
    if (row < 0 || target < 0 || target >= int(bookmarks_.size())) return;
    std::swap(bookmarks_[row], bookmarks_[target]);
    rebuildList(target);
}

void OrganizeBookmarksDialog::editSelected() {
    const int row = selectedRow();
    if (row < 0) return;
    if (editBookmark(bookmarks_[row], this)) rebuildList(row);
}

void OrganizeBookmarksDialog::deleteSelected() {
    const int row = selectedRow();
    if (row < 0) return;
    const auto answer = QMessageBox::question(
        this, QStringLiteral("Delete Bookmark"),
        QStringLiteral("Delete the bookmark \"%1\"?").arg(bookmarks_[row].name));
    if (answer != QMessageBox::Yes) return;
    bookmarks_.erase(bookmarks_.begin() + row);
    rebuildList(std::min(row, int(bookmarks_.size()) - 1));
}

bool OrganizeBookmarksDialog::editBookmark(BookmarkPreference& bookmark, QWidget* parent) {
    QDialog dialog(parent);
    dialog.setWindowTitle(QStringLiteral("Edit Bookmark"));
    dialog.setModal(true);

    auto* name = new QLineEdit(bookmark.name, &dialog);
    auto* query = new QLineEdit(bookmark.query, &dialog);

    auto* sortColumn = new QComboBox(&dialog);
    for (int column = 0; column < SearchResultColumn::Count; ++column) {
        // Offer only orders the index can produce, but never drop a saved one.
        if (SearchResultColumn::isIndexSortable(column) || column == bookmark.sortColumn)
            sortColumn->addItem(columnName(column), column);
    }
    sortColumn->setCurrentIndex(std::max(0, sortColumn->findData(bookmark.sortColumn)));

    auto* sortOrder = new QComboBox(&dialog);
    sortOrder->addItem(QStringLiteral("Ascending"), 0);
    sortOrder->addItem(QStringLiteral("Descending"), 1);
    sortOrder->setCurrentIndex(bookmark.sortOrder == 1 ? 1 : 0);

    auto* view = new QComboBox(&dialog);
    view->addItem(QStringLiteral("Details"), false);
    view->addItem(QStringLiteral("Thumbnails"), true);
    view->setCurrentIndex(bookmark.grid ? 1 : 0);

    auto* thumbnailSize = new QComboBox(&dialog);
    for (const int size : {64, 128, 256, 512, 1024})
        thumbnailSize->addItem(QStringLiteral("%1 px").arg(size), size);
    {
        int index = thumbnailSize->findData(bookmark.thumbnailSize);
        if (index < 0) {
            thumbnailSize->addItem(QStringLiteral("%1 px").arg(bookmark.thumbnailSize), bookmark.thumbnailSize);
            index = thumbnailSize->count() - 1;
        }
        thumbnailSize->setCurrentIndex(index);
    }

    auto* form = new QFormLayout;
    form->addRow(QStringLiteral("&Name:"), name);
    form->addRow(QStringLiteral("&Search:"), query);
    form->addRow(QStringLiteral("Sort &by:"), sortColumn);
    form->addRow(QStringLiteral("Sort &order:"), sortOrder);
    form->addRow(QStringLiteral("&View:"), view);
    form->addRow(QStringLiteral("&Thumbnail size:"), thumbnailSize);
    if (!bookmark.kind.isEmpty()) form->addRow(QStringLiteral("Kind:"), new QLabel(bookmark.kind, &dialog));
    if (!bookmark.filterName.isEmpty())
        form->addRow(QStringLiteral("Filter:"), new QLabel(bookmark.filterName, &dialog));

    auto* options = new QGroupBox(QStringLiteral("Restore search &options"), &dialog);
    options->setCheckable(true);
    options->setChecked(bookmark.hasSearchOptions);
    auto* matchCase = new QCheckBox(QStringLiteral("Match case"), options);
    auto* wholeWord = new QCheckBox(QStringLiteral("Match whole word"), options);
    auto* matchPath = new QCheckBox(QStringLiteral("Match path"), options);
    auto* regex = new QCheckBox(QStringLiteral("Regex"), options);
    auto* ignoreAccents = new QCheckBox(QStringLiteral("Ignore accents"), options);
    auto* searchContent = new QCheckBox(QStringLiteral("Search content"), options);
    matchCase->setChecked(bookmark.matchCase);
    wholeWord->setChecked(bookmark.wholeWord);
    matchPath->setChecked(bookmark.matchPath);
    regex->setChecked(bookmark.regex);
    ignoreAccents->setChecked(bookmark.ignoreAccents);
    searchContent->setChecked(bookmark.searchContent);
    auto* optionsLayout = new QFormLayout(options);
    for (auto* box : {matchCase, wholeWord, matchPath, regex, ignoreAccents, searchContent})
        optionsLayout->addRow(box);

    auto* columns = new QCheckBox(QStringLiteral("Restore saved &column layout"), &dialog);
    columns->setChecked(!bookmark.columnState.isEmpty());
    columns->setEnabled(!bookmark.columnState.isEmpty());

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    auto* ok = buttons->button(QDialogButtonBox::Ok);
    const auto updateOk = [ok, name] { ok->setEnabled(!name->text().trimmed().isEmpty()); };
    QObject::connect(name, &QLineEdit::textChanged, &dialog, updateOk);
    updateOk();
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    auto* layout = new QVBoxLayout(&dialog);
    layout->addLayout(form);
    layout->addWidget(options);
    layout->addWidget(columns);
    layout->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted) return false;

    bookmark.name = name->text().trimmed();
    bookmark.query = query->text();
    bookmark.sortColumn = sortColumn->currentData().toInt();
    bookmark.sortOrder = sortOrder->currentData().toInt();
    bookmark.grid = view->currentData().toBool();
    bookmark.thumbnailSize = thumbnailSize->currentData().toInt();
    bookmark.hasSearchOptions = options->isChecked();
    bookmark.matchCase = matchCase->isChecked();
    bookmark.wholeWord = wholeWord->isChecked();
    bookmark.matchPath = matchPath->isChecked();
    bookmark.regex = regex->isChecked();
    bookmark.ignoreAccents = ignoreAccents->isChecked();
    bookmark.searchContent = searchContent->isChecked();
    if (!columns->isChecked()) bookmark.columnState.clear();
    return true;
}
