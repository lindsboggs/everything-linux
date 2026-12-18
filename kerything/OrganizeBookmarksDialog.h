// SPDX-License-Identifier: GPL-3.0-or-later
// Bookmarks > Organize Bookmarks: reorder, edit and delete saved bookmarks.
#ifndef KERYTHING_ORGANIZEBOOKMARKSDIALOG_H
#define KERYTHING_ORGANIZEBOOKMARKSDIALOG_H

#include <QDialog>
#include <vector>

#include "Preferences.h"

class QListWidget;
class QPushButton;

class OrganizeBookmarksDialog final : public QDialog {
    Q_OBJECT

public:
    explicit OrganizeBookmarksDialog(std::vector<BookmarkPreference> bookmarks, QWidget* parent = nullptr);

    // The edited list, in display order. Valid after the dialog is accepted.
    [[nodiscard]] std::vector<BookmarkPreference> bookmarks() const { return bookmarks_; }

    // Runs the dialog modally on the saved bookmarks and saves them on OK.
    // Returns true when the user accepted (the caller should rebuild its menu).
    static bool organize(QWidget* parent = nullptr);

    // Edits one bookmark in place in a modal form. Returns false on Cancel.
    static bool editBookmark(BookmarkPreference& bookmark, QWidget* parent = nullptr);

private:
    void rebuildList(int selectRow);
    void updateButtons();
    void moveSelected(int delta);
    void editSelected();
    void deleteSelected();
    [[nodiscard]] int selectedRow() const;

    std::vector<BookmarkPreference> bookmarks_;
    QListWidget* list_ = nullptr;
    QPushButton* upButton_ = nullptr;
    QPushButton* downButton_ = nullptr;
    QPushButton* editButton_ = nullptr;
    QPushButton* deleteButton_ = nullptr;
};

#endif // KERYTHING_ORGANIZEBOOKMARKSDIALOG_H
