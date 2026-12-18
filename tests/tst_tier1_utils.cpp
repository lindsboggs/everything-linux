// SPDX-License-Identifier: GPL-3.0-or-later
// Launch-argument queries, shell quoting, result export, Extension/Type
// columns, selection stats, bookmark/search-history preferences, Open With
// (GIO) and Show in File Manager (D-Bus). Everything stays inside temporary
// directories, the build tree's XDG dirs and a private D-Bus session bus.
#include "AppController.h"
#include "FileModel.h"
#include "FileOperations.h"
#include "LiveUpdateEvent.h"
#include "Preferences.h"
#include "SearchResultColumns.h"
#include "SingleInstanceServer.h"
#include "TestIndexFixture.h"

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDesktopServices>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QMimeDatabase>
#include <QProcess>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace TestIndex;

// FileModel only asks its controller for the live index; a model holding a
// published result set never needs one. This keeps AppController out of the test.
IndexController *AppController::indexController() const noexcept { return nullptr; }

namespace {
constexpr qint64 Mtime = 1'700'000'000;
constexpr quint32 Ctime = 1'600'000'000;

QString readAll(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(file.readAll());
}

bool underBuildTree(const char *variable) {
    const QString value = qEnvironmentVariable(variable);
    return !value.isEmpty() && value.contains(QStringLiteral("-home/"));
}
} // namespace

// Stands in for a file manager on the private test bus.
class FakeFileManager : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.FileManager1")
  public:
    QStringList uris;
    QString startupId;
    int calls = 0;
  public Q_SLOTS:
    Q_SCRIPTABLE void ShowItems(const QStringList &items, const QString &startup) {
        uris = items;
        startupId = startup;
        ++calls;
    }
};

class UrlCatcher : public QObject {
    Q_OBJECT
  public:
    QList<QUrl> urls;
  public Q_SLOTS:
    void open(const QUrl &url) { urls << url; }
};

class Tier1UtilsTest : public QObject {
    Q_OBJECT

    IndexController index_;
    QTemporaryDir giodir_;
    bool gioReady_ = false; // test applications installed in the redirected XDG dirs

    IC::SearchResultPtr fixtureResult() {
        static bool installed = false;
        if (!installed) {
            installed = true;
            auto nodes = withRoot({
                dir(QStringLiteral("docs"), 10, 2),
                file(QStringLiteral("report, \"final\".csv"), 11, 10, 1234, Mtime),
                file(QStringLiteral("plain.txt"), 12, 10, 10, Mtime),
                file(QStringLiteral(".hidden.tar.gz"), 13, 2, 7, Mtime, FileRecord_IsHidden | FileRecord_IsReadOnly),
            });
            nodes[2].ctime = Ctime;
            installDevice(index_, QStringLiteral("dev1"), QStringLiteral("ext4"), {QStringLiteral("/mnt/t")}, nodes, 1);
        }
        IC::SearchOptions options;
        options.includeHidden = true;
        options.includeSystem = true;
        return search(index_, "docs|report|plain|hidden", options, SearchResultColumn::Name, Qt::AscendingOrder);
    }

    static int rowNamed(const FileModel &model, const QString &name) {
        for (int row = 0; row < model.rowCount(); ++row)
            if (model.data(model.index(row, SearchResultColumn::Name)).toString() == name) return row;
        return -1;
    }

  private Q_SLOTS:
    void initTestCase() {
        // GIO reads desktop files once; put the test applications in place first.
        if (!underBuildTree("XDG_DATA_HOME") || !underBuildTree("XDG_CONFIG_HOME")) return;
        const QString apps = qEnvironmentVariable("XDG_DATA_HOME") + QStringLiteral("/applications");
        QVERIFY(QDir().mkpath(apps));
        QVERIFY(QDir().mkpath(qEnvironmentVariable("XDG_CONFIG_HOME")));
        QVERIFY(giodir_.isValid());
        const auto writeDesktop = [&](const QString &id, const QString &name, const QString &exec) {
            QFile file(apps + u'/' + id);
            QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
            file.write(QStringLiteral("[Desktop Entry]\nType=Application\nName=%1\nExec=%2\n"
                                      "Icon=accessories-text-editor\nMimeType=text/plain;\n")
                           .arg(name, exec)
                           .toUtf8());
        };
        writeDesktop(QStringLiteral("everything-test-a.desktop"), QStringLiteral("Everything Test A"),
                     QStringLiteral("/usr/bin/cp %f \"%1/launched.txt\"").arg(giodir_.path()));
        writeDesktop(QStringLiteral("everything-test-b.desktop"), QStringLiteral("Everything Test B"),
                     QStringLiteral("/usr/bin/true %F"));
        QFile mimeapps(qEnvironmentVariable("XDG_CONFIG_HOME") + QStringLiteral("/mimeapps.list"));
        QVERIFY(mimeapps.open(QIODevice::WriteOnly | QIODevice::Truncate));
        // Added Associations also lists the default, so the list must deduplicate it.
        mimeapps.write("[Default Applications]\ntext/plain=everything-test-a.desktop;\n"
                       "[Added Associations]\ntext/plain=everything-test-a.desktop;everything-test-b.desktop;\n");
        gioReady_ = true;
    }

    void launchQueries() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString real = QDir(tmp.path()).canonicalPath();
        QVERIFY(QDir().mkpath(real + QStringLiteral("/My Music")));

        QCOMPARE(LaunchArguments::folderScopeQuery(real + QStringLiteral("/My Music")),
                 QStringLiteral("\"%1/My Music/\"").arg(real));
        // Trailing slashes and dot segments normalize away.
        QCOMPARE(LaunchArguments::folderScopeQuery(real + QStringLiteral("/My Music/./")),
                 QStringLiteral("\"%1/My Music/\"").arg(real));
        // Symlinks resolve to the indexed (real) path.
        QVERIFY(QFile::link(real + QStringLiteral("/My Music"), real + QStringLiteral("/link")));
        QCOMPARE(LaunchArguments::folderScopeQuery(real + QStringLiteral("/link")),
                 QStringLiteral("\"%1/My Music/\"").arg(real));
        // A folder that does not exist (offline drive) is still scoped, just cleaned.
        QCOMPARE(LaunchArguments::folderScopeQuery(QStringLiteral("/mnt/offline//drive/../disk")),
                 QStringLiteral("\"/mnt/offline/disk/\""));
        QCOMPARE(LaunchArguments::folderScopeQuery(QStringLiteral("/")), QStringLiteral("\"/\""));
        QCOMPARE(LaunchArguments::folderScopeQuery(QString()), QString());

        // Relative paths resolve against the launching process's directory.
        const QString previous = QDir::currentPath();
        QVERIFY(QDir::setCurrent(real));
        QCOMPARE(LaunchArguments::folderScopeQuery(QStringLiteral("My Music")),
                 QStringLiteral("\"%1/My Music/\"").arg(real));
        QCOMPARE(LaunchArguments::folderScopeQuery(QStringLiteral(".")), QStringLiteral("\"%1/\"").arg(real));
        QVERIFY(QDir::setCurrent(previous));

        QCOMPARE(LaunchArguments::initialSearchQuery(QStringLiteral("  *.flac "), QString()), QStringLiteral("*.flac"));
        QCOMPARE(LaunchArguments::initialSearchQuery(QString(), QStringLiteral("/data")), QStringLiteral("\"/data/\""));
        QCOMPARE(LaunchArguments::initialSearchQuery(QStringLiteral("*.flac"), QStringLiteral("/data/")),
                 QStringLiteral("\"/data/\" *.flac"));
        QCOMPARE(LaunchArguments::initialSearchQuery(QString(), QString()), QString());
    }

    void folderScopeEscapesQuotes() {
        // Embedded quotes and backslashes are escaped so the term stays one quoted phrase.
        QCOMPARE(LaunchArguments::folderScopeQuery(QStringLiteral("/mnt/q/say \"hi\"")),
                 QStringLiteral("\"/mnt/q/say \\\"hi\\\"/\""));
        QCOMPARE(LaunchArguments::folderScopeQuery(QStringLiteral("/mnt/q/back\\slash")),
                 QStringLiteral("\"/mnt/q/back\\\\slash/\""));

        // The escaped term scopes the search to exactly that folder.
        IndexController index;
        installDevice(index, QStringLiteral("devq"), QStringLiteral("ext4"), {QStringLiteral("/mnt/q")},
                      withRoot({
                          dir(QStringLiteral("say \"hi\""), 10, 2),
                          file(QStringLiteral("inside.txt"), 11, 10),
                          dir(QStringLiteral("say"), 12, 2),
                          file(QStringLiteral("outside.txt"), 13, 12),
                          dir(QStringLiteral("back\\slash"), 14, 2),
                          file(QStringLiteral("slashed.txt"), 15, 14),
                      }),
                      1);
        const auto scoped = [&](const QString &folder) {
            return names(search(index, (LaunchArguments::folderScopeQuery(folder) + QStringLiteral(" .txt")).toStdString()));
        };
        QCOMPARE(scoped(QStringLiteral("/mnt/q/say \"hi\"")), QStringList{QStringLiteral("inside.txt")});
        QCOMPARE(scoped(QStringLiteral("/mnt/q/back\\slash")), QStringList{QStringLiteral("slashed.txt")});
    }

    void shellQuoting() {
        QCOMPARE(FileOperations::shellQuotePath(QStringLiteral("/usr/bin/ls")), QStringLiteral("/usr/bin/ls"));
        QCOMPARE(FileOperations::shellQuotePath(QStringLiteral("/a/b-c_d.e+f@g%h=i:j,k")),
                 QStringLiteral("/a/b-c_d.e+f@g%h=i:j,k"));
        QCOMPARE(FileOperations::shellQuotePath(QStringLiteral("/home/me/My Music")),
                 QStringLiteral("'/home/me/My Music'"));
        QCOMPARE(FileOperations::shellQuotePath(QStringLiteral("/tmp/it's")), QStringLiteral("'/tmp/it'\\''s'"));
        QCOMPARE(FileOperations::shellQuotePath(QStringLiteral("/tmp/$HOME")), QStringLiteral("'/tmp/$HOME'"));
        QCOMPARE(FileOperations::shellQuotePath(QStringLiteral("/tmp/a\nb")), QStringLiteral("'/tmp/a\nb'"));
        QCOMPARE(FileOperations::shellQuotePath(QString()), QStringLiteral("''"));
        QCOMPARE(FileOperations::shellQuotePaths({QStringLiteral("/a"), QStringLiteral("/b c")}),
                 QStringLiteral("/a '/b c'"));
        QCOMPARE(FileOperations::shellQuotePaths({}), QString());

        // A real POSIX shell reads every quoted path back unchanged.
        const QStringList paths = {QStringLiteral("/plain/path"),       QStringLiteral("/sp ace/x"),
                                   QStringLiteral("/q'uo\"te/'"),       QStringLiteral("/$(echo hi)`id`;*?[x]"),
                                   QStringLiteral("/new\nline\ttab\\"), QStringLiteral("/ünï cödé/!#&|<>~"),
                                   QString()};
        QProcess sh;
        sh.start(QStringLiteral("/bin/sh"),
                 {QStringLiteral("-c"),
                  QStringLiteral("for a in %1; do printf '%s\\0' \"$a\"; done").arg(FileOperations::shellQuotePaths(paths))});
        QVERIFY(sh.waitForFinished(5000));
        QCOMPARE(sh.exitCode(), 0);
        QStringList echoed = QString::fromUtf8(sh.readAllStandardOutput()).split(QChar(0));
        QCOMPARE(echoed.takeLast(), QString());
        QCOMPARE(echoed, paths);
    }

    void extensionColumn() {
        QCOMPARE(FileModel::extensionForName(u"report.PDF", false), QStringLiteral("pdf"));
        QCOMPARE(FileModel::extensionForName(u"movie.final.mkv", false), QStringLiteral("mkv"));
        QCOMPARE(FileModel::extensionForName(u"archive.tar.gz", false), QStringLiteral("gz"));
        QCOMPARE(FileModel::extensionForName(u".bashrc", false), QString());
        QCOMPARE(FileModel::extensionForName(u".config.json", false), QStringLiteral("json"));
        QCOMPARE(FileModel::extensionForName(u"Makefile", false), QString());
        QCOMPARE(FileModel::extensionForName(u"trailing.", false), QString());
        QCOMPARE(FileModel::extensionForName(u"folder.d", true), QString());
    }

    void typeColumn() {
        FileModel model(nullptr);
        const QMimeDatabase db;
        const auto comment = [&](const char *mime) { return db.mimeTypeForName(QString::fromLatin1(mime)).comment(); };
        QVERIFY(!comment("application/pdf").isEmpty());
        QCOMPARE(model.typeForName(u"Report.PDF", false), comment("application/pdf"));
        QCOMPARE(model.typeForName(u"report.pdf", false), comment("application/pdf")); // cached path
        QCOMPARE(model.typeForName(u"clip.mkv", false), comment("video/x-matroska"));
        QCOMPARE(model.typeForName(u"backup.tar.gz", false), comment("application/x-compressed-tar"));
        QCOMPARE(model.typeForName(u"single.gz", false), comment("application/gzip"));
        // A numeric middle part is not a multi-part extension.
        QCOMPARE(model.typeForName(u"IMG.0001.jpg", false), comment("image/jpeg"));
        QCOMPARE(model.typeForName(u"blob.zzqqxx", false), QStringLiteral("ZZQQXX File"));
        QCOMPARE(model.typeForName(u".bashrc", false), QStringLiteral("File"));
        QCOMPARE(model.typeForName(u"Makefile", false), QStringLiteral("File"));
        QCOMPARE(model.typeForName(u"photos.jpg", true), QStringLiteral("Folder"));
    }

    // A selection above LargeSelectionRows is captured by handle only and
    // restored in one pass; across a live update that shifts every row it
    // still lands on exactly the same files, and a deleted file drops out.
    void largeSelectionSurvivesLiveRefreshExactly() {
        IC index;
        constexpr int Files = 2 * int(FileModel::LargeSelectionRows) + 600;
        std::vector<Node> nodes;
        for (int i = 0; i < Files; ++i)
            nodes.push_back(file(QStringLiteral("f%1.txt").arg(i, 5, 10, QLatin1Char('0')), quint64(100 + i), 2));
        installDevice(index, QStringLiteral("big"), QStringLiteral("ext4"), {QStringLiteral("/mnt/big")},
                      withRoot(nodes), 1);
        FileModel model(nullptr);
        const auto before = search(index, "ext:txt", {}, SearchResultColumn::Name, Qt::AscendingOrder);
        model.setSearchResultSet(before);
        QCOMPARE(model.rowCount(), Files);

        // Every other row from 100: well over the threshold.
        std::vector<FileModel::RecordIdentity> selected;
        QStringList selectedNames;
        for (int row = 100; row < Files; row += 1) {
            if (row % 2) continue;
            const auto identity = model.handleIdentityForRow(row);
            QVERIFY(identity && identity->handleOnly && identity->name.isEmpty());
            selected.push_back(*identity);
            selectedNames << model.data(model.index(row, SearchResultColumn::Name)).toString();
        }
        QVERIFY(selected.size() > FileModel::LargeSelectionRows);
        const auto current = model.recordIdentityForRow(102); // the full identity rides along
        QVERIFY(current);
        selected.push_back(*current);

        // Names sorting first shift every row; one selected file is deleted.
        const QString deleted = selectedNames.at(5);
        const quint64 deletedInode = 100 + deleted.mid(1, 5).toULongLong();
        const auto applied = index.applyLiveUpdateOperations(
            QStringLiteral("big"), {upsert(90, 2, QStringLiteral("a1.txt")), upsert(91, 2, QStringLiteral("a2.txt")),
                                    deleteEntry(deletedInode, 2, deleted)});
        QCOMPARE(applied.upserted, qsizetype(2));
        QCOMPARE(applied.deleted, qsizetype(1));
        model.setSearchResultSet(search(index, "ext:txt", {}, SearchResultColumn::Name, Qt::AscendingOrder));
        QCOMPARE(model.rowCount(), Files + 1);

        const auto rows = model.rowsForIdentities(selected);
        QCOMPARE(rows.size(), selected.size());
        for (std::size_t i = 0; i + 1 < selected.size(); ++i) {
            const QString name = selectedNames.at(qsizetype(i));
            if (name == deleted) {
                QCOMPARE(rows[i], -1);
                continue;
            }
            QVERIFY2(rows[i] >= 0, qPrintable(name));
            QCOMPARE(model.data(model.index(rows[i], SearchResultColumn::Name)).toString(), name);
        }
        QCOMPARE(model.data(model.index(rows.back(), SearchResultColumn::Name)).toString(),
                 current->name);
    }

    void modelColumnsAndSelection() {
        FileModel model(nullptr);
        model.setSearchResultSet(fixtureResult());
        QCOMPARE(model.rowCount(), 4);
        QCOMPARE(model.columnCount(), int(SearchResultColumn::Count));
        QCOMPARE(model.headerData(SearchResultColumn::Extension, Qt::Horizontal).toString(), QStringLiteral("Extension"));
        QCOMPARE(model.headerData(SearchResultColumn::Type, Qt::Horizontal).toString(), QStringLiteral("Type"));

        const int docs = rowNamed(model, QStringLiteral("docs"));
        const int report = rowNamed(model, QStringLiteral("report, \"final\".csv"));
        const int plain = rowNamed(model, QStringLiteral("plain.txt"));
        const int hidden = rowNamed(model, QStringLiteral(".hidden.tar.gz"));
        QVERIFY(docs >= 0 && report >= 0 && plain >= 0 && hidden >= 0);
        const auto cell = [&](int row, int column) { return model.data(model.index(row, column)).toString(); };
        QCOMPARE(cell(docs, SearchResultColumn::Extension), QString());
        QCOMPARE(cell(docs, SearchResultColumn::Type), QStringLiteral("Folder"));
        QCOMPARE(cell(report, SearchResultColumn::Extension), QStringLiteral("csv"));
        QCOMPARE(cell(report, SearchResultColumn::Type), QMimeDatabase().mimeTypeForName("text/csv").comment());
        QCOMPARE(cell(plain, SearchResultColumn::Extension), QStringLiteral("txt"));
        QCOMPARE(cell(hidden, SearchResultColumn::Extension), QStringLiteral("gz"));
        QCOMPARE(cell(hidden, SearchResultColumn::Type),
                 QMimeDatabase().mimeTypeForName("application/x-compressed-tar").comment());

        const auto info = model.rowInfo(report);
        QVERIFY(info);
        QCOMPARE(info->folder, QStringLiteral("/mnt/t/docs"));
        QCOMPARE(info->fullPath, QStringLiteral("/mnt/t/docs/report, \"final\".csv"));
        QCOMPARE(info->size, quint64(1234));
        QCOMPARE(info->creationTime, quint64(Ctime));
        QVERIFY(info->mounted && !info->isDirectory);
        QVERIFY(!model.rowInfo(-1));
        QVERIFY(!model.rowInfo(model.rowCount()));

        // Several columns of the same row count once.
        QModelIndexList selection = {model.index(report, 0), model.index(report, 1), model.index(plain, 0),
                                     model.index(docs, 0), model.index(docs, 3), QModelIndex()};
        auto stats = model.selectionStats(selection);
        QCOMPARE(stats.files, qsizetype(2));
        QCOMPARE(stats.folders, qsizetype(1));
        QCOMPARE(stats.totalFileBytes, quint64(1244));
        stats = model.selectionStats(std::vector<int>{hidden, hidden, -1, 9999});
        QCOMPARE(stats.files, qsizetype(1));
        QCOMPARE(stats.folders, qsizetype(0));
        QCOMPARE(stats.totalFileBytes, quint64(7));

        // Straight from selection ranges. Overlapping ranges (whole row plus one
        // of its cells, a span covering both) count each row once.
        const int lastColumn = model.columnCount() - 1;
        QItemSelection ranges;
        ranges.select(model.index(report, 0), model.index(report, lastColumn));
        ranges.select(model.index(report, 1), model.index(report, 1));
        ranges.select(model.index(plain, 0), model.index(plain, lastColumn));
        stats = model.selectionStats(ranges);
        QCOMPARE(stats.files, qsizetype(2));
        QCOMPARE(stats.folders, qsizetype(0));
        QCOMPARE(stats.totalFileBytes, quint64(1244));

        QItemSelection all;
        all.select(model.index(0, 0), model.index(model.rowCount() - 1, lastColumn));
        all.select(model.index(1, 0), model.index(2, 0)); // inside the first span
        stats = model.selectionStats(all);
        QCOMPARE(stats.files, qsizetype(3));
        QCOMPARE(stats.folders, qsizetype(1));
        QCOMPARE(stats.totalFileBytes, quint64(1251));
        // Same answer as the row-list overload.
        const auto byRows = model.selectionStats(std::vector<int>{0, 1, 2, 3});
        QCOMPARE(byRows.files, stats.files);
        QCOMPARE(byRows.totalFileBytes, stats.totalFileBytes);

        QCOMPARE(model.selectionStats(QItemSelection()).files, qsizetype(0));
        // Ranges of another model are ignored.
        FileModel other(nullptr);
        other.setSearchResultSet(fixtureResult());
        QItemSelection foreign;
        foreign.select(other.index(0, 0), other.index(other.rowCount() - 1, 0));
        stats = model.selectionStats(foreign);
        QCOMPARE(stats.files + stats.folders, qsizetype(0));
    }

    void nonUtf8FileActionsRefused() {
        QVERIFY(!liveUpdateNameHasEscapedBytes(u"caf\u00e9 \U0001F600.txt"));
        QVERIFY(liveUpdateNameHasEscapedBytes(liveUpdateNameFromBytes(QByteArray("caf\xe9.txt"))));

        // A real folder stands in for the mount. The decoy is what the lossy
        // display path ("caf\uFFFD.txt") names on disk; the indexed record carries
        // the decoy's inode, so only the UTF-8 check stands between a rename or
        // delete of the non-UTF-8 entry and the decoy.
        QTemporaryDir mount;
        QVERIFY(mount.isValid());
        const QString decoy = mount.filePath(QStringLiteral("caf\uFFFD.txt"));
        {
            QFile file(decoy);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("decoy\n");
        }
        struct stat st{};
        QCOMPARE(::lstat(QFile::encodeName(decoy).constData(), &st), 0);
        QVERIFY(QDir(mount.path()).mkdir(QStringLiteral("ok")));

        IndexController index;
        auto rawFile = [](const QByteArray &name, quint64 inode, quint64 parent) {
            auto node = file(QString(), inode, parent);
            node.rawName = name;
            return node;
        };
        auto rawDir = [](const QByteArray &name, quint64 inode, quint64 parent) {
            auto node = dir(QString(), inode, parent);
            node.rawName = name;
            return node;
        };
        installDevice(index, QStringLiteral("raw"), QStringLiteral("ext4"), {mount.path()},
                      withRoot({rawFile(QByteArray("caf\xe9.txt"), quint64(st.st_ino), 2),
                                rawDir(QByteArray("dir\xff"), 20, 2),
                                file(QStringLiteral("inside.txt"), 21, 20),
                                dir(QStringLiteral("ok"), 22, 2),
                                file(QStringLiteral("fine.txt"), 23, 22)}),
                      1);
        FileModel model(nullptr);
        model.setSearchResultSet(search(index, "caf|inside|fine"));
        QCOMPARE(model.rowCount(), 3);
        const auto requestFor = [&](const QString &prefix) -> std::optional<FileOperationRequest> {
            for (int row = 0; row < model.rowCount(); ++row)
                if (model.data(model.index(row, SearchResultColumn::Name)).toString().startsWith(prefix))
                    return FileOperations::capture(model, row);
            return std::nullopt;
        };
        const auto cafe = requestFor(QStringLiteral("caf"));
        const auto inside = requestFor(QStringLiteral("inside"));
        const auto fine = requestFor(QStringLiteral("fine"));
        QVERIFY(cafe && inside && fine);
        QCOMPARE(cafe->path, decoy);           // the lossy path really names the decoy
        QVERIFY(cafe->invalidUtf8Path);        // invalid name
        QVERIFY(inside->invalidUtf8Path);      // valid name in an invalid folder
        QVERIFY(!fine->invalidUtf8Path);

        auto rename = *cafe;
        rename.renameTo = QStringLiteral("renamed.txt");
        auto remove = *cafe;
        remove.permanent = true;
        auto trash = *inside; // trash goes through GIO; its path does not exist anyway
        const auto result = FileOperations::run(index, {rename, remove, trash});
        QCOMPARE(result.completed, 0);
        QCOMPARE(result.errors.size(), 3);
        for (const auto &error : result.errors)
            QVERIFY2(error.endsWith(FileOperations::invalidUtf8PathError()), qPrintable(error));
        QVERIFY(QFile::exists(decoy));
        QVERIFY(!QFile::exists(mount.filePath(QStringLiteral("renamed.txt"))));
        QCOMPARE(readAll(decoy), QStringLiteral("decoy\n"));
        QVERIFY(result.changedDevices.isEmpty());
    }

    void permanentDeleteDeepTree() {
        // 1500 nested folders under a 256-descriptor limit: the delete holds one
        // descriptor at any depth. A symlink inside points outside the tree and
        // must be removed itself, never followed.
        QTemporaryDir mount;
        QVERIFY(mount.isValid());
        const QString outside = mount.filePath(QStringLiteral("outside.txt"));
        {
            QFile file(outside);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("keep\n");
        }
        QVERIFY(QDir(mount.path()).mkdir(QStringLiteral("deep")));
        const QString deep = mount.filePath(QStringLiteral("deep"));
        constexpr int Depth = 1500;
        int fd = ::open(QFile::encodeName(deep).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        QVERIFY(fd >= 0);
        QVERIFY(::symlinkat(QFile::encodeName(outside).constData(), fd, "link") == 0);
        for (int level = 0; level < Depth; ++level) {
            QVERIFY(::mkdirat(fd, "d", 0700) == 0);
            if (level % 100 == 0) {
                const int f = ::openat(fd, "f", O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
                QVERIFY(f >= 0);
                ::close(f);
            }
            const int next = ::openat(fd, "d", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            ::close(fd);
            fd = next;
            QVERIFY(fd >= 0);
        }
        ::close(fd);
        struct stat st{};
        QCOMPARE(::lstat(QFile::encodeName(deep).constData(), &st), 0);

        IndexController index;
        installDevice(index, QStringLiteral("deep"), QStringLiteral("ext4"), {mount.path()},
                      withRoot({dir(QStringLiteral("deep"), quint64(st.st_ino), 2)}), 1);
        FileModel model(nullptr);
        model.setSearchResultSet(search(index, "deep"));
        QCOMPARE(model.rowCount(), 1);
        auto request = FileOperations::capture(model, 0);
        QVERIFY(request);
        QCOMPARE(request->path, deep);
        request->permanent = true;

        struct rlimit saved{};
        QCOMPARE(::getrlimit(RLIMIT_NOFILE, &saved), 0);
        struct rlimit low = saved;
        low.rlim_cur = std::min<rlim_t>(saved.rlim_cur, 256);
        QCOMPARE(::setrlimit(RLIMIT_NOFILE, &low), 0);
        const auto result = FileOperations::run(index, {*request});
        ::setrlimit(RLIMIT_NOFILE, &saved);

        QVERIFY2(result.errors.isEmpty(), qPrintable(result.errors.join(u'\n')));
        QCOMPARE(result.completed, 1);
        QVERIFY(!QFileInfo::exists(deep));
        QCOMPARE(readAll(outside), QStringLiteral("keep\n"));
    }

    void exportResults() {
        FileModel model(nullptr);
        model.setSearchResultSet(fixtureResult());
        QTemporaryDir out;
        QVERIFY(out.isValid());

        QStringList fullPaths;
        for (int row = 0; row < model.rowCount(); ++row) fullPaths << model.rowInfo(row)->fullPath;
        QVERIFY(fullPaths.contains(QStringLiteral("/mnt/t/docs/plain.txt")));

        // TXT: one full path per line.
        QString error;
        const QString txt = out.filePath(QStringLiteral("results.txt"));
        QVERIFY2(FileOperations::exportResults(txt, FileOperations::ExportFormat::Txt, model, &error), qPrintable(error));
        QCOMPARE(readAll(txt), fullPaths.join(u'\n') + u'\n');

        const auto local = [](qint64 secs) {
            return QDateTime::fromSecsSinceEpoch(secs).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
        };

        // CSV: RFC 4180 with CRLF; quotes doubled, commas quoted.
        const QString csv = out.filePath(QStringLiteral("results.csv"));
        QVERIFY(FileOperations::exportResults(csv, FileOperations::ExportFormat::Csv, model, &error));
        const QStringList csvLines = readAll(csv).split(QStringLiteral("\r\n"));
        QCOMPARE(csvLines.first(), QStringLiteral("Filename,Path,Size,Date Modified,Date Created,Attributes"));
        QCOMPARE(csvLines.last(), QString());
        QCOMPARE(csvLines.size(), model.rowCount() + 2);
        QVERIFY(csvLines.contains(QStringLiteral("\"report, \"\"final\"\".csv\",/mnt/t/docs,1234,%1,%2,")
                                      .arg(local(Mtime), local(Ctime))));
        QVERIFY(csvLines.contains(QStringLiteral("docs,/mnt/t,,%1,,D").arg(local(Mtime))));
        QVERIFY(csvLines.contains(QStringLiteral(".hidden.tar.gz,/mnt/t,7,%1,,HR").arg(local(Mtime))));

        // EFU: full path always quoted, FILETIME dates, Windows attribute bits.
        const QString efu = out.filePath(QStringLiteral("results.efu"));
        QVERIFY(FileOperations::exportResults(efu, FileOperations::ExportFormat::Efu, model, &error));
        const QStringList efuLines = readAll(efu).split(QStringLiteral("\r\n"));
        QCOMPARE(efuLines.first(), QStringLiteral("Filename,Size,Date Modified,Date Created,Attributes"));
        QCOMPARE(efuLines.size(), model.rowCount() + 2);
        // (1'700'000'000 + 11'644'473'600) * 10'000'000
        const QString mtimeFt = QStringLiteral("133444736000000000");
        const QString ctimeFt = QString::number((quint64(Ctime) + 11644473600ULL) * 10000000ULL);
        QVERIFY(efuLines.contains(
            QStringLiteral("\"/mnt/t/docs/report, \"\"final\"\".csv\",1234,%1,%2,0").arg(mtimeFt, ctimeFt)));
        QVERIFY(efuLines.contains(QStringLiteral("\"/mnt/t/docs\",,%1,,16").arg(mtimeFt)));
        QVERIFY(efuLines.contains(QStringLiteral("\"/mnt/t/.hidden.tar.gz\",7,%1,,3").arg(mtimeFt)));

        // Failure is reported and leaves nothing behind.
        const QString bad = out.filePath(QStringLiteral("missing-dir/results.csv"));
        error.clear();
        QVERIFY(!FileOperations::exportResults(bad, FileOperations::ExportFormat::Csv, model, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(!QFile::exists(bad));

        QVERIFY(FileOperations::exportFormatForFileName(QStringLiteral("a.CSV")) == FileOperations::ExportFormat::Csv);
        QVERIFY(FileOperations::exportFormatForFileName(QStringLiteral("a.txt")) == FileOperations::ExportFormat::Txt);
        QVERIFY(FileOperations::exportFormatForFileName(QStringLiteral("a.efu")) == FileOperations::ExportFormat::Efu);
        QVERIFY(!FileOperations::exportFormatForFileName(QStringLiteral("a.xlsx")));
    }

    // QSettings rewrites the file through a temp file + rename, so the file's
    // inode changes exactly when a flush happens. Saving unchanged values
    // (every window close) writes nothing; a batch of changes writes once.
    void preferenceWritesSkipUnchangedAndCoalesce() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString ini = dir.filePath(QStringLiteral("everything.ini"));
        const auto inode = [&] {
            struct stat st {};
            return ::stat(QFile::encodeName(ini).constData(), &st) == 0 ? quint64(st.st_ino) : quint64(0);
        };
        const QStringList options{"matchCase", "wholeWord", "regex", "matchPath", "ignoreAccents", "searchContent"};
        Preferences preferences(ini);
        WindowPreference state{QByteArray("geometry\x00\xff", 10), QByteArray("columns"), 2, Qt::DescendingOrder, true, 256};
        preferences.saveWindowState(state);
        for (const auto &option : options) preferences.setSearchOption(option, true);
        const quint64 written = inode();
        QVERIFY(written != 0);

        preferences.saveWindowState(state);
        for (const auto &option : options) preferences.setSearchOption(option, true);
        QCOMPARE(inode(), written);
        {
            // A fresh object reads the values back as strings ("true", "2").
            Preferences reread(ini);
            reread.saveWindowState(state);
            for (const auto &option : options) reread.setSearchOption(option, true);
        }
        QCOMPARE(inode(), written);

        {
            const Preferences::Batch batch(preferences);
            state.sortColumn = 3;
            preferences.saveWindowState(state);
            for (const auto &option : options) preferences.setSearchOption(option, false);
            QCOMPARE(inode(), written); // nothing flushed while the batch is open
        }
        QVERIFY(inode() != written);
        Preferences reread(ini);
        QCOMPARE(reread.windowState().sortColumn, 3);
        QCOMPARE(reread.windowState().geometry, state.geometry);
        for (const auto &option : options) QVERIFY(!reread.searchOption(option));
    }

    void bookmarkAndHistoryPreferences() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString ini = dir.filePath(QStringLiteral("everything.ini"));
        {
            // A bookmark saved before the new fields existed.
            QSettings old(ini, QSettings::IniFormat);
            old.setValue("bookmarks/items",
                         QVariantList{QVariantMap{{"id", "old"}, {"name", "Music"}, {"query", "*.flac"},
                                                  {"kind", "audio"}, {"column", 99}, {"order", 1}, {"grid", true},
                                                  {"size", 256}, {"filterId", "f"}, {"filterName", "Audio"},
                                                  {"filterQuery", "ext:flac"}}});
            old.setValue("ui/lastSortColumn", 99);
            old.sync();
        }
        Preferences preferences(ini);
        auto bookmarks = preferences.bookmarks();
        QCOMPARE(bookmarks.size(), std::size_t(1));
        const auto &legacy = bookmarks.front();
        QCOMPARE(legacy.name, QStringLiteral("Music"));
        QCOMPARE(legacy.query, QStringLiteral("*.flac"));
        QCOMPARE(legacy.sortColumn, SearchResultColumn::Count - 1);
        QCOMPARE(legacy.sortOrder, 1);
        QVERIFY(legacy.grid);
        QCOMPARE(legacy.thumbnailSize, 256);
        QCOMPARE(legacy.filterQuery, QStringLiteral("ext:flac"));
        QVERIFY(legacy.macro.isEmpty());
        QVERIFY(!legacy.hasSearchOptions);
        QVERIFY(!legacy.matchCase && !legacy.matchPath && !legacy.wholeWord && !legacy.regex);
        QVERIFY(!legacy.ignoreAccents && !legacy.searchContent);
        QVERIFY(legacy.columnState.isEmpty());
        QCOMPARE(preferences.windowState().sortColumn, SearchResultColumn::Count - 1);

        BookmarkPreference full;
        full.id = QStringLiteral("new");
        full.name = QStringLiteral("Code");
        full.query = QStringLiteral("\"/src/\" *.cpp");
        full.sortColumn = SearchResultColumn::Type;
        full.macro = QStringLiteral("code");
        full.hasSearchOptions = true;
        full.matchCase = full.matchPath = full.regex = full.searchContent = true;
        full.wholeWord = false;
        full.ignoreAccents = true;
        full.columnState = QByteArray("\x00\x01header\xff", 10);
        bookmarks.push_back(full);
        preferences.saveBookmarks(bookmarks);

        const auto reread = Preferences(ini).bookmarks();
        QCOMPARE(reread.size(), std::size_t(2));
        const auto &b = reread[1];
        QCOMPARE(b.id, full.id);
        QCOMPARE(b.query, full.query);
        QCOMPARE(b.sortColumn, int(SearchResultColumn::Type));
        QCOMPARE(b.macro, full.macro);
        QVERIFY(b.hasSearchOptions && b.matchCase && b.matchPath && b.regex && b.searchContent && b.ignoreAccents);
        QVERIFY(!b.wholeWord);
        QCOMPARE(b.columnState, full.columnState);
        QCOMPARE(reread[0].name, QStringLiteral("Music"));

        // Search history is opt-in.
        QVERIFY(!preferences.searchHistoryEnabled());
        QVERIFY(!preferences.addSearchHistoryEntry(QStringLiteral("ignored")));
        QVERIFY(preferences.searchHistory().isEmpty());
        preferences.setSearchHistoryEnabled(true);
        QVERIFY(preferences.addSearchHistoryEntry(QStringLiteral("alpha")));
        QVERIFY(preferences.addSearchHistoryEntry(QStringLiteral(" beta ")));
        QVERIFY(!preferences.addSearchHistoryEntry(QStringLiteral("   ")));
        QVERIFY(!preferences.addSearchHistoryEntry(QStringLiteral("beta"))); // already newest
        QVERIFY(preferences.addSearchHistoryEntry(QStringLiteral("alpha"))); // moves to front
        QCOMPARE(preferences.searchHistory(), (QStringList{QStringLiteral("alpha"), QStringLiteral("beta")}));
        for (int i = 0; i < 60; ++i) preferences.addSearchHistoryEntry(QStringLiteral("q%1").arg(i));
        auto history = Preferences(ini).searchHistory();
        QCOMPARE(history.size(), Preferences::MaxSearchHistoryEntries);
        QCOMPARE(history.front(), QStringLiteral("q59"));
        QCOMPARE(history.back(), QStringLiteral("q10"));
        QVERIFY(Preferences(ini).searchHistoryEnabled());
        preferences.clearSearchHistory();
        QVERIFY(Preferences(ini).searchHistory().isEmpty());
    }

    void openWithApplications() {
        if (!gioReady_) QSKIP("XDG dirs are not redirected into the build tree");
        const QString note = giodir_.filePath(QStringLiteral("note.txt"));
        {
            QFile file(note);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("hello from everything\n");
        }
        const auto apps = FileOperations::applicationsForFile(note);
        QVERIFY(!apps.isEmpty());
        QCOMPARE(apps.first().id, QStringLiteral("everything-test-a.desktop"));
        QCOMPARE(apps.first().name, QStringLiteral("Everything Test A"));
        QCOMPARE(apps.first().iconName, QStringLiteral("accessories-text-editor"));
        QVERIFY(apps.first().isDefault);
        QSet<QString> ids;
        for (const auto &app : apps) {
            QVERIFY2(!ids.contains(app.id), qPrintable(app.id));
            ids.insert(app.id);
            if (&app != &apps.first()) QVERIFY(!app.isDefault);
        }
        QVERIFY(ids.contains(QStringLiteral("everything-test-b.desktop")));

        // Offline file: no file to read, type guessed from the name.
        const auto guessed = FileOperations::applicationsForFile(QStringLiteral("/nonexistent/everything/x.txt"));
        QVERIFY(!guessed.isEmpty());
        QCOMPARE(guessed.first().id, QStringLiteral("everything-test-a.desktop"));

        // Launch runs the desktop entry's Exec with the file.
        QString error;
        QVERIFY2(FileOperations::launchWithApplication(QStringLiteral("everything-test-a.desktop"), {note}, &error),
                 qPrintable(error));
        const QString launched = giodir_.filePath(QStringLiteral("launched.txt"));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(launched) && readAll(launched) == readAll(note), 10000);

        QVERIFY(!FileOperations::launchWithApplication(QStringLiteral("no-such-app.desktop"), {note}, &error));
        QVERIFY(error.contains(QStringLiteral("no-such-app.desktop")));
    }

    void showInFileManager() {
        if (qEnvironmentVariable("EVERYTHING_TEST_PRIVATE_BUS") != QStringLiteral("1"))
            QSKIP("needs the private D-Bus session from dbus-run-session");
        auto bus = QDBusConnection::sessionBus();
        QVERIFY(bus.isConnected());

        // No file manager on the bus: the parent folder opens through QDesktopServices.
        UrlCatcher catcher;
        QDesktopServices::setUrlHandler(QStringLiteral("file"), &catcher, "open");
        FileOperations::showInFileManager({QStringLiteral("/mnt/t/docs/plain.txt")});
        QCOMPARE(catcher.urls, (QList<QUrl>{QUrl::fromLocalFile(QStringLiteral("/mnt/t/docs"))}));

        FakeFileManager manager;
        QVERIFY(bus.registerObject(QStringLiteral("/org/freedesktop/FileManager1"), &manager,
                                   QDBusConnection::ExportScriptableSlots));
        QVERIFY(bus.registerService(QStringLiteral("org.freedesktop.FileManager1")));
        FileOperations::showInFileManager(
            {QStringLiteral("/mnt/t/docs/report, \"final\".csv"), QStringLiteral("/mnt/t/ünï code/a#b.txt")});
        QTRY_COMPARE(manager.calls, 1);
        QCOMPARE(manager.uris, (QStringList{QStringLiteral("file:///mnt/t/docs/report,%20%22final%22.csv"),
                                            QStringLiteral("file:///mnt/t/%C3%BCn%C3%AF%20code/a%23b.txt")}));
        QCOMPARE(manager.startupId, QString());
        QTest::qWait(100);
        QCOMPARE(catcher.urls.size(), 1); // no fallback after a successful call

        QVERIFY(bus.unregisterService(QStringLiteral("org.freedesktop.FileManager1")));
        bus.unregisterObject(QStringLiteral("/org/freedesktop/FileManager1"));
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }
};

QTEST_MAIN(Tier1UtilsTest)
#include "tst_tier1_utils.moc"
