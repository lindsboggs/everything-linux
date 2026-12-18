// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "IndexController.h"
#include <QList>
#include <QString>
#include <QStringList>
#include <optional>
class FileModel;
struct FileOperationRequest {
    QString deviceId, path, renameTo;
    LiveUpdateOperation entry;
    bool permanent = false;
    // The indexed name or a parent folder is not valid UTF-8. `path` is then a
    // lossy rendering (U+FFFD) that could name a different file, so run()
    // refuses to rename, trash or delete it.
    bool invalidUtf8Path = false;
};
struct FileOperationResult {
    QStringList errors, changedDevices;
    int completed = 0;
};
class FileOperations {
public:
    static std::optional<FileOperationRequest> capture(const FileModel& model, int row);
    static const QString& invalidUtf8PathError();
    static FileOperationResult run(IndexController& index, const std::vector<FileOperationRequest>& requests);
    static bool trash(const QString& path, QString* error);

    // Show in File Manager: asks org.freedesktop.FileManager1.ShowItems on the
    // session bus to open the parent folders with the items selected. The call
    // is asynchronous; if the bus or service is missing, or the call fails, the
    // parent folder of the first path is opened with QDesktopServices instead.
    static void showInFileManager(const QStringList& filePaths);

    // Open With: applications registered for the file's content type, guessed
    // by GIO from the file name alone (the file is never opened or stat'ed).
    // The default application comes first; each desktop id appears once.
    // iconName is a theme icon name, or an absolute path for file icons.
    struct OpenWithApp {
        QString id;      // desktop file id, e.g. "org.gnome.TextEditor.desktop"
        QString name;
        QString iconName;
        bool isDefault = false;
    };
    static QList<OpenWithApp> applicationsForFile(const QString& filePath);
    static bool launchWithApplication(const QString& appId, const QStringList& filePaths,
                                      QString* errorMessage = nullptr);

    // POSIX shell quoting for "Copy as shell path". Paths made only of
    // [A-Za-z0-9_@%+=:,./-] are returned as is; anything else is wrapped in
    // single quotes with embedded ' written as '\''. shellQuotePaths joins with spaces.
    static QString shellQuotePath(const QString& path);
    static QString shellQuotePaths(const QStringList& paths);

    // Export the model's current rows. Written through QSaveFile, so a failed
    // export never leaves a partial file. UTF-8 without BOM.
    //  Txt: one full path per line (LF).
    //  Csv: RFC 4180 (CRLF, quoted when needed): Filename,Path,Size,Date Modified,
    //       Date Created,Attributes. Dates are local "yyyy-MM-dd HH:mm:ss";
    //       Size and Date Created are empty for folders / unknown creation time;
    //       Attributes are letters D,H,S,R.
    //  Efu: Everything File List: Filename(full path),Size,Date Modified,
    //       Date Created,Attributes with Windows FILETIME dates and Windows
    //       attribute bits (1 read-only, 2 hidden, 4 system, 16 directory).
    enum class ExportFormat { Csv, Txt, Efu };
    static std::optional<ExportFormat> exportFormatForFileName(const QString& fileName);
    static bool exportResults(const QString& outputPath, ExportFormat format, const FileModel& model,
                              QString* errorMessage = nullptr);
};
