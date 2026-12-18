// SPDX-License-Identifier: GPL-3.0-or-later
// Search parser/evaluator semantics against a synthetic in-memory index.
#include "TestIndexFixture.h"

#include "Protocol.h"
#include "SocketFramer.h"

using namespace TestIndex;

namespace {
std::vector<Node> library() {
    return withRoot({
        dir("docs", 10, 2),
        file("report.txt", 11, 10, 100),
        file("Report Final.doc", 12, 10, 2000),
        file("notes.md", 13, 10, 1),
        file("say \"hi\".txt", 14, 10, 1),
        dir("music", 20, 2),
        file("song.mp3", 21, 20, 5 << 20),
        file("song.flac", 22, 20, 9 << 20),
        dir("sub", 23, 20),
        file("deep.mp3", 24, 23, 4 << 20),
        dir("src", 30, 2),
        file("main.cpp", 31, 30, 10),
        file("main.h", 32, 30, 20),
        dir("copy", 40, 2),
        file("report.txt", 41, 40, 100),
    });
}
// Names, flags and depths chosen for the search-function tests.
std::vector<Node> syntaxLibrary() {
    return withRoot({
        dir("docs", 10, 2),
        file("report.txt", 11, 10, 100),
        file(".hidden", 12, 10, 1, 1'700'000'000, FileRecord_IsHidden),
        file("readonly.cfg", 13, 10, 1, 1'700'000'000, FileRecord_IsReadOnly),
        file("system.sys", 14, 10, 1, 1'700'000'000, FileRecord_IsSystem | FileRecord_IsHidden),
        file("shortcut", 15, 10, 0, 1'700'000'000, FileRecord_IsSymlink),
        file("a", 16, 10, 3),
        file(QStringLiteral("r\u00e9sum\u00e9.pdf"), 17, 10, 40), // 10 characters, 12 bytes
        file("resume.pdf", 18, 10, 30),
        file(QStringLiteral("Caf\u00e9.md"), 19, 10, 20),
        dir("deep", 20, 10),
        dir("deeper", 21, 20),
        file("bottom.jpeg", 22, 21, 7),
        file("photo.jpg", 23, 21, 8),
        file("pic.png", 24, 21, 9),
        dir("music", 30, 2),
        file("song.mp3", 31, 30, 50),
        file("song.mp4", 32, 30, 60),
        file("tune.mpeg", 33, 30, 70),
        file("top.txt", 40, 2, 5),
    });
}
// Like installDevice(), but names are raw bytes (non-UTF-8 allowed).
void installRawDevice(IC &index, const QString &deviceId, const QString &mount,
                      const std::vector<std::pair<QByteArray, Node>> &nodes, quint32 requestId) {
    BlockDeviceMountInfo info;
    info.mountPoint = mount;
    info.fsType = QStringLiteral("ext4");
    info.root = QStringLiteral("/");
    index.addDevice(deviceId, QStringLiteral("/dev/test-%1").arg(deviceId), info.fsType, deviceId, {mount}, mount,
                    {info}, requestId);
    std::vector<FileRecord> records;
    QByteArray names;
    for (const auto &[bytes, node] : nodes) {
        FileRecord r{};
        r.fsIndex = node.inode;
        r.parentFsIndex = node.parent;
        r.size = node.size;
        r.modificationTime = quint64(node.mtime);
        r.nameOffset = quint32(names.size());
        r.nameLen = quint16(bytes.size());
        r.flags = node.flags | (node.dir ? FileRecord_IsDir : 0);
        names += bytes;
        records.push_back(r);
    }
    index.appendDeviceFileRecordsByRequestId(requestId, records);
    index.appendDeviceStringPoolByRequestId(requestId, QByteArrayView(names));
    QVERIFY(index.finalizeScan(requestId));
}
QByteArray frameHeader(quint32 magic, quint16 version, quint32 payloadSize) {
    QByteArray out(Protocol::HeaderSize, '\0');
    auto *p = reinterpret_cast<uchar *>(out.data());
    qToBigEndian<quint32>(magic, p);
    qToBigEndian<quint16>(version, p + 4);
    qToBigEndian<quint16>(quint16(Protocol::MessageType::Ready), p + 6);
    qToBigEndian<quint32>(7, p + 8);
    qToBigEndian<quint32>(payloadSize, p + 12);
    return out;
}
QString folderOf(const QString &path) { return path.left(path.lastIndexOf('/')); }
QString fileNameOf(const QString &path) { return path.mid(path.lastIndexOf('/') + 1); }
} // namespace

class SearchEngineTest : public QObject {
    Q_OBJECT
    IC index_;

    QStringList find(const std::string &query, const IC::SearchOptions &options = {}) {
        const auto result = search(index_, query, options);
        if (result->errorText)
            qWarning() << "search error for" << QString::fromStdString(query) << *result->errorText;
        return sorted(paths(result));
    }

  private Q_SLOTS:
    void initTestCase() { installDevice(index_, "main", "ext4", {"/mnt/t"}, library(), 1); }

    void plainTerms() {
        QCOMPARE(find("report"),
                 QStringList({"/mnt/t/copy/report.txt", "/mnt/t/docs/Report Final.doc", "/mnt/t/docs/report.txt"}));
        QCOMPARE(find("main cpp"), QStringList({"/mnt/t/src/main.cpp"}));
        QCOMPARE(find("REPORT final"), QStringList({"/mnt/t/docs/Report Final.doc"}));
        QVERIFY(find("nothing-matches-this").isEmpty());
    }

    void andOrPrecedence() {
        // '|' binds tighter than the implicit AND: (report | song) AND mp3.
        QCOMPARE(find("report | song mp3"), QStringList({"/mnt/t/music/song.mp3"}));
        QCOMPARE(find("song | deep mp3"), QStringList({"/mnt/t/music/song.mp3", "/mnt/t/music/sub/deep.mp3"}));
        QCOMPARE(find("main.h | notes"), QStringList({"/mnt/t/docs/notes.md", "/mnt/t/src/main.h"}));
    }

    void quotesAndEscapes() {
        QCOMPARE(find("\"report final\""), QStringList({"/mnt/t/docs/Report Final.doc"}));
        QCOMPARE(find("\\\"hi\\\""), QStringList({"/mnt/t/docs/say \"hi\".txt"}));
        QCOMPARE(find("\"say \\\"hi\""), QStringList({"/mnt/t/docs/say \"hi\".txt"}));
        QVERIFY(search(index_, "\"unterminated")->errorText.has_value());
    }

    void notAndGroups() {
        QCOMPARE(find("mp3 !deep"), QStringList({"/mnt/t/music/song.mp3"}));
        QCOMPARE(find("<song | deep> mp3"), QStringList({"/mnt/t/music/song.mp3", "/mnt/t/music/sub/deep.mp3"}));
        QCOMPARE(find("song !<mp3 | flac>"), QStringList());
        // Terms match file names, so this keeps both report.txt files.
        QCOMPARE(find("ext:txt;doc !<say | final>"),
                 QStringList({"/mnt/t/copy/report.txt", "/mnt/t/docs/report.txt"}));
        QVERIFY(search(index_, "<song | deep")->errorText.has_value());
    }

    void wildcards() {
        QCOMPARE(find("*.mp3"), QStringList({"/mnt/t/music/song.mp3", "/mnt/t/music/sub/deep.mp3"}));
        QCOMPARE(find("song.*"), QStringList({"/mnt/t/music/song.flac", "/mnt/t/music/song.mp3"}));
        QCOMPARE(find("ma?n.h"), QStringList({"/mnt/t/src/main.h"}));
        // In a path, '*' stays within one folder; '**' crosses folders.
        QCOMPARE(find("**/music/*.mp3"), QStringList({"/mnt/t/music/song.mp3"}));
        QCOMPARE(find("**/music/**.mp3"), QStringList({"/mnt/t/music/song.mp3", "/mnt/t/music/sub/deep.mp3"}));
        QCOMPARE(find("/mnt/t/*/report.txt"), QStringList({"/mnt/t/copy/report.txt", "/mnt/t/docs/report.txt"}));
    }

    void pathTerms() {
        QCOMPARE(find("music/sub/"), QStringList({"/mnt/t/music/sub/deep.mp3"}));
        QCOMPARE(find("docs/report"), QStringList({"/mnt/t/docs/Report Final.doc", "/mnt/t/docs/report.txt"}));
        IC::SearchOptions o;
        o.matchPath = true;
        QCOMPARE(find("copy report", o), QStringList({"/mnt/t/copy/report.txt"}));
    }

    void parentExtensionDuplicates() {
        QCOMPARE(find("parent:/mnt/t/music"),
                 QStringList({"/mnt/t/music/song.flac", "/mnt/t/music/song.mp3", "/mnt/t/music/sub"}));
        QCOMPARE(find("parent:/mnt/t/music/sub"), QStringList({"/mnt/t/music/sub/deep.mp3"}));
        QCOMPARE(find("ext:mp3;flac"),
                 QStringList({"/mnt/t/music/song.flac", "/mnt/t/music/song.mp3", "/mnt/t/music/sub/deep.mp3"}));
        QCOMPARE(find("ext:.CPP"), QStringList({"/mnt/t/src/main.cpp"}));
        QCOMPARE(find("dupe:"), QStringList({"/mnt/t/copy/report.txt", "/mnt/t/docs/report.txt"}));
        QCOMPARE(find("ext:txt sizedupe:"), QStringList({"/mnt/t/copy/report.txt", "/mnt/t/docs/report.txt"}));
        QCOMPARE(find("file: music"), QStringList());
        QCOMPARE(find("folder: s"), QStringList({"/mnt/t/docs", "/mnt/t/music", "/mnt/t/music/sub", "/mnt/t/src"}));
        QCOMPARE(find("file: s ext:md"), QStringList({"/mnt/t/docs/notes.md"}));
    }

    void regex() {
        QCOMPARE(find("regex:\"^main\\.(cpp|h)$\""), QStringList({"/mnt/t/src/main.cpp", "/mnt/t/src/main.h"}));
        IC::SearchOptions o;
        o.useRegex = true;
        QCOMPARE(find("^song\\.(mp3|flac)$", o), QStringList({"/mnt/t/music/song.flac", "/mnt/t/music/song.mp3"}));
        QVERIFY(search(index_, "(unclosed", o)->errorText.has_value());
    }

    void macros() {
        IC::SearchOptions o;
        o.macros = {{"audio", "ext:mp3;flac"}, {"code", "ext:cpp;h"}, {"loop", "loop:"},
                    {"pinga", "pingb:"}, {"pingb", "<pinga: | x>"}};
        QCOMPARE(find("audio:", o),
                 QStringList({"/mnt/t/music/song.flac", "/mnt/t/music/song.mp3", "/mnt/t/music/sub/deep.mp3"}));
        QCOMPARE(find("<audio: | code:> song", o), QStringList({"/mnt/t/music/song.flac", "/mnt/t/music/song.mp3"}));
        QCOMPARE(find("ext:cpp;mp3 !audio:", o), QStringList({"/mnt/t/src/main.cpp"}));
        // Recursive macros stop with an error instead of recursing forever.
        for (const char *query : {"loop:", "pinga:"}) {
            const auto result = search(index_, query, o);
            QVERIFY2(result->errorText.has_value(), query);
            QVERIFY(result->empty());
        }
    }

    void folderColumnSort() {
        IC index;
        installDevice(index, "main", "ext4", {"/mnt/t"}, library(), 1);
        installDevice(index, "second", "ext4", {"/mnt/s"},
                      withRoot({dir("docs", 10, 2), file("report.txt", 11, 10), file("a.txt", 12, 10)}), 2);
        for (const char *query : {"*.*", "report", "ext:txt"}) {
            for (auto order : {Qt::AscendingOrder, Qt::DescendingOrder}) {
                const auto result = search(index, query, {}, SearchResultColumn::Path, order);
                QVERIFY2(!result->cancelled && result->size() > 0, query);
                const auto list = paths(result);
                const auto leafNames = names(result);
                // Same rows as the name-sorted search.
                QCOMPARE(sorted(list), sorted(paths(search(index, query))));
                // A filesystem root (empty name) sorts in its mount point's folder.
                auto key = [&](qsizetype i) {
                    return leafNames[i].isEmpty() ? std::pair(list[i].toLower(), QString())
                                                  : std::pair(folderOf(list[i]).toLower(), fileNameOf(list[i]).toLower());
                };
                for (qsizetype i = 1; i < list.size(); ++i) {
                    const auto a = key(i - 1);
                    const auto b = key(i);
                    QVERIFY2(order == Qt::AscendingOrder ? a <= b : a >= b,
                             qPrintable(QStringLiteral("%1 before %2").arg(list[i - 1], list[i])));
                }
                // rowForHandle agrees with the sorted order (used to keep selection).
                for (std::size_t i = 0; i < result->size(); ++i)
                    QCOMPARE(result->rowForHandle(result->at(i)), int(i));
            }
        }
        const auto byFolder = paths(search(index, "report", {}, SearchResultColumn::Path));
        QCOMPARE(byFolder, QStringList({"/mnt/s/docs/report.txt", "/mnt/t/copy/report.txt",
                                        "/mnt/t/docs/Report Final.doc", "/mnt/t/docs/report.txt"}));
    }

    // Table: query -> expected sorted paths (prefix /mnt/s added), or an error.
    void searchFunctions_data() {
        QTest::addColumn<QString>("query");
        QTest::addColumn<QStringList>("expected");
        QTest::addColumn<bool>("error");
        auto row = [](const char *query, QStringList expected, bool error = false) {
            for (auto &path : expected)
                path.prepend("/mnt/s/");
            QTest::newRow(query) << QString::fromUtf8(query) << expected << error;
        };
        const QString resumeAccent = QStringLiteral("docs/résumé.pdf");
        const QString cafe = QStringLiteral("docs/Café.md");
        // attrib: / attr: — every listed letter must be set.
        row("attrib:h", {"docs/.hidden", "docs/system.sys"});
        row("attrib:HS", {"docs/system.sys"});
        row("attrib:sh", {"docs/system.sys"});
        row("attrib:r", {"docs/readonly.cfg"});
        row("attr:l", {"docs/shortcut"});
        row("attrib:d startwith:dee", {"docs/deep", "docs/deep/deeper"});
        row("!attrib:d ext:txt", {"docs/report.txt", "top.txt"});
        row("attrib:hr", {});
        row("attrib:hx", {}, true);
        row("attrib:a", {}, true);
        // len: — characters (code points), not bytes.
        row("len:1", {"docs/a"});
        row("len:>10", {"docs/deep/deeper/bottom.jpeg", "docs/readonly.cfg"});
        row("len:>=11", {"docs/deep/deeper/bottom.jpeg", "docs/readonly.cfg"});
        row("len:10 ext:pdf", {"docs/resume.pdf", resumeAccent.toUtf8().constData()});
        row("len:9-9", {"docs/deep/deeper/photo.jpg", "music/tune.mpeg"});
        row("len:1..3", {"docs/a"});
        row("len:<=1 file:", {"docs/a"});
        row("len:abc", {}, true);
        row("len:5..3", {}, true);
        // wfn: / whole: — the whole name, honouring case and diacritics.
        row("wfn:report.txt", {"docs/report.txt"});
        row("wfn:report", {});
        row("whole:REPORT.TXT", {"docs/report.txt"});
        row("case:wfn:REPORT.TXT", {});
        row("wholefilename:top.txt", {"top.txt"});
        row("wfn:song.*", {"music/song.mp3", "music/song.mp4"});
        row("wfn:resume.pdf", {"docs/resume.pdf"});
        row("nodiacritics:wfn:resume.pdf", {"docs/resume.pdf", resumeAccent.toUtf8().constData()});
        row("wfn:/mnt/s/docs/report.txt", {"docs/report.txt"});
        // startwith: / endwith: — name, or the full path for path: or a '/'.
        row("startwith:song", {"music/song.mp3", "music/song.mp4"});
        row("endwith:.jpeg", {"docs/deep/deeper/bottom.jpeg"});
        row("endwith:PEG", {"docs/deep/deeper/bottom.jpeg", "music/tune.mpeg"});
        row("case:endwith:PEG", {});
        row("startwith:caf", {cafe.toUtf8().constData()});
        row("startwith:CAF\xc3\x89", {cafe.toUtf8().constData()});
        row("endwith:e.md", {});
        row("nodiacritics:endwith:e.md", {cafe.toUtf8().constData()});
        row("startwith:/mnt/s/docs/deep",
            {"docs/deep", "docs/deep/deeper", "docs/deep/deeper/bottom.jpeg", "docs/deep/deeper/photo.jpg",
             "docs/deep/deeper/pic.png"});
        row("path:endwith:music/tune.mpeg", {"music/tune.mpeg"});
        row("startwith:", {}, true);
        // infolder: / nosubfolders: are parent:.
        row("infolder:/mnt/s/music", {"music/song.mp3", "music/song.mp4", "music/tune.mpeg"});
        row("nosubfolders:/mnt/s/docs/deep", {"docs/deep/deeper"});
        row("parent:/mnt/s/docs/deep/deeper ext:png", {"docs/deep/deeper/pic.png"});
        // ext: wildcards (and the exact lookup they sit beside).
        row("ext:mp*", {"music/song.mp3", "music/song.mp4", "music/tune.mpeg"});
        row("ext:MP?", {"music/song.mp3", "music/song.mp4"});
        row("ext:jp?g;png", {"docs/deep/deeper/bottom.jpeg", "docs/deep/deeper/pic.png"});
        row("ext:jp*g", {"docs/deep/deeper/bottom.jpeg", "docs/deep/deeper/photo.jpg"});
        row("ext:jpg", {"docs/deep/deeper/photo.jpg"});
        row("ext:*", {"docs/.hidden", "docs/Caf\xc3\xa9.md", "docs/deep/deeper/bottom.jpeg",
                      "docs/deep/deeper/photo.jpg", "docs/deep/deeper/pic.png", "docs/r\xc3\xa9sum\xc3\xa9.pdf",
                      "docs/readonly.cfg", "docs/report.txt", "docs/resume.pdf", "docs/system.sys",
                      "music/song.mp3", "music/song.mp4", "music/tune.mpeg", "top.txt"});
        // depth: / root: count components below the device root.
        row("root:", {"docs", "music", "top.txt"});
        row("depth:1", {"docs", "music", "top.txt"});
        row("depth:4", {"docs/deep/deeper/bottom.jpeg", "docs/deep/deeper/photo.jpg", "docs/deep/deeper/pic.png"});
        row("depth:>=3", {"docs/deep/deeper", "docs/deep/deeper/bottom.jpeg", "docs/deep/deeper/photo.jpg",
                          "docs/deep/deeper/pic.png"});
        row("depth:2..3 folder:", {"docs/deep", "docs/deep/deeper"});
        row("!root: ext:txt", {"docs/report.txt"});
        row("root: | depth:4 ext:png", {"docs/deep/deeper/pic.png"}); // '|' binds tighter than AND
        row("root: | <depth:4 ext:png>", {"docs/deep/deeper/pic.png", "docs", "music", "top.txt"});
        row("root:x", {}, true);
        row("depth:x", {}, true);
        // diacritics: / nodiacritics: override Ignore Accents per term.
        row("resume", {"docs/resume.pdf"});
        row("nodiacritics:resume", {"docs/resume.pdf", resumeAccent.toUtf8().constData()});
        row("<nodiacritics:cafe> | top", {cafe.toUtf8().constData(), "top.txt"});
        row("nodiacritics:", {}, true);
        // count: limits rows but is otherwise a no-op term.
        row("count:2 ext:mp3;mp4;mpeg", {"music/song.mp3", "music/song.mp4"});
        row("ext:mp3;mp4;mpeg count:0", {});
        row("count:100 ext:png", {"docs/deep/deeper/pic.png"});
        row("count:x", {}, true);
    }
    void searchFunctions() {
        QFETCH(QString, query);
        QFETCH(QStringList, expected);
        QFETCH(bool, error);
        IC index;
        installDevice(index, "syntax", "ext4", {"/mnt/s"}, syntaxLibrary(), 1);
        const auto result = search(index, query.toStdString());
        QCOMPARE(result->errorText.has_value(), error);
        if (result->errorText && !error)
            qWarning() << *result->errorText;
        QCOMPARE(sorted(paths(result)), sorted(expected));
    }

    void ignoreAccentsOption() {
        IC index;
        installDevice(index, "syntax", "ext4", {"/mnt/s"}, syntaxLibrary(), 1);
        IC::SearchOptions o;
        o.ignoreAccents = true;
        auto find = [&](const char *query) { return sorted(names(search(index, query, o))); };
        const QString accent = QStringLiteral("résumé.pdf");
        QCOMPARE(find("resume"), sorted({"resume.pdf", accent}));
        QCOMPARE(find("diacritics:resume"), QStringList({"resume.pdf"}));
        QCOMPARE(find("diacritics:wfn:resume.pdf"), QStringList({"resume.pdf"}));
        QCOMPARE(find("wfn:resume.pdf"), sorted({"resume.pdf", accent}));
        QCOMPARE(find("endwith:e.md"), QStringList({QStringLiteral("Café.md")}));
    }

    // count:N is the first N rows of the same search in the shown order.
    void countFollowsSortOrder() {
        IC index;
        installDevice(index, "syntax", "ext4", {"/mnt/s"}, syntaxLibrary(), 1);
        for (int column : {int(SearchResultColumn::Name), int(SearchResultColumn::Size), int(SearchResultColumn::Path),
                           int(SearchResultColumn::DateModified), int(SearchResultColumn::DateCreated)})
            for (auto order : {Qt::AscendingOrder, Qt::DescendingOrder}) {
                const auto all = paths(search(index, "file:", {}, column, order));
                QVERIFY(all.size() > 5);
                const auto capped = search(index, "file: count:5", {}, column, order);
                QCOMPARE(paths(capped), all.mid(0, 5));
                for (std::size_t i = 0; i < capped->size(); ++i)
                    QCOMPARE(capped->rowForHandle(capped->at(i)), int(i));
            }
    }

    // A capped result cannot be patched in place: a new row may belong in the
    // first N. The live path falls back to a full search.
    // A live entry whose parent never appears is retried a bounded number of
    // times, then dropped; the drop is reported so the drive can be flagged stale.
    void missingParentDropAfterRetriesIsReported() {
        IC index;
        installDevice(index, "orphans", "ext4", {"/mnt/o"}, withRoot({dir("a", 10, 2)}), 1);
        auto result = index.applyLiveUpdateOperations("orphans", {upsert(60, 999, "lost.txt")});
        QCOMPARE(result.missingParent, qsizetype(1));
        QCOMPARE(result.droppedMissingParent, qsizetype(0));
        int applies = 1;
        qsizetype dropped = 0;
        while (applies < 10 && dropped == 0) {
            result = index.applyLiveUpdateOperations("orphans", {});
            dropped += result.droppedMissingParent;
            ++applies;
        }
        QCOMPARE(dropped, qsizetype(1));
        QCOMPARE(applies, 5); // four saved retries, then the drop
        QCOMPARE(index.applyLiveUpdateOperations("orphans", {}).missingParent, qsizetype(0));
    }

    void countWithLiveUpdates() {
        IC index;
        installDevice(index, "syntax", "ext4", {"/mnt/s"}, syntaxLibrary(), 1);
        const auto before = index.searchSorted("ext:txt count:1", {}, SearchResultColumn::Name, Qt::AscendingOrder);
        QCOMPARE(names(before), QStringList({"report.txt"}));
        QCOMPARE(index.applyLiveUpdateOperations("syntax", {upsert(50, 10, "aaa.txt")}).upserted, qsizetype(1));
        const auto after =
            index.searchSorted("ext:txt count:1", {}, SearchResultColumn::Name, Qt::AscendingOrder, {}, before);
        QVERIFY(!after->incremental);
        QCOMPARE(names(after), QStringList({"aaa.txt"}));
        // Without count: the same change is patched incrementally.
        const auto plain = index.searchSorted("ext:txt", {}, SearchResultColumn::Name, Qt::AscendingOrder);
        index.applyLiveUpdateOperations("syntax", {upsert(51, 10, "aab.txt")});
        const auto patched =
            index.searchSorted("ext:txt", {}, SearchResultColumn::Name, Qt::AscendingOrder, {}, plain);
        QVERIFY(patched->incremental);
        QCOMPARE(names(patched), QStringList({"aaa.txt", "aab.txt", "report.txt", "top.txt"}));
        QVERIFY(!index.refreshResultMetadata(after));
    }

    // Moving a folder changes its descendants' depth; live patching must
    // re-check them even though their own records did not change.
    void depthWithLiveFolderMove() {
        IC index;
        installDevice(index, "syntax", "ext4", {"/mnt/s"}, syntaxLibrary(), 1);
        const auto before = index.searchSorted("depth:4", {}, SearchResultColumn::Name, Qt::AscendingOrder);
        QCOMPARE(names(before), QStringList({"bottom.jpeg", "photo.jpg", "pic.png"}));
        // mv /docs/deep/deeper /deeper
        index.applyLiveUpdateOperations("syntax", {deleteEntry(21, 20, "deeper"), upsert(21, 2, "deeper", true)});
        const auto after =
            index.searchSorted("depth:4", {}, SearchResultColumn::Name, Qt::AscendingOrder, {}, before);
        QVERIFY(after->empty());
        QCOMPARE(sorted(names(search(index, "depth:2 ext:jp*g;png"))), QStringList({"bottom.jpeg", "photo.jpg", "pic.png"}));
        QCOMPARE(sorted(names(search(index, "root: folder:"))), QStringList({"deeper", "docs", "music"}));
    }

    // Non-UTF-8 names survive the QString fields (and IPC) byte-exactly.
    void liveUpdateNameRoundTrip_data() {
        QTest::addColumn<QByteArray>("bytes");
        QTest::newRow("ascii") << QByteArray("plain.txt");
        QTest::newRow("utf8") << QByteArray("caf\xc3\xa9.txt");
        QTest::newRow("emoji") << QByteArray("\xf0\x9f\x98\x80.png");
        QTest::newRow("latin1") << QByteArray("caf\xe9.txt");
        QTest::newRow("bytes ff fe") << QByteArray("\xff\xfe");
        QTest::newRow("overlong slash") << QByteArray("a\xc0\xaf" "b");
        QTest::newRow("encoded surrogate") << QByteArray("\xed\xa0\x80");
        QTest::newRow("truncated") << QByteArray("x\xe2\x82");
        QTest::newRow("beyond U+10FFFF") << QByteArray("\xf4\x90\x80\x80");
        QTest::newRow("lone continuation") << QByteArray("\x80\xbf");
        QTest::newRow("emoji then invalid") << QByteArray("\xf0\x9f\x98\x80\xe9");
        QTest::newRow("escape-like utf8") << QByteArray("\xee\xb2\x80"); // U+EC80, valid
    }
    void liveUpdateNameRoundTrip() {
        QFETCH(QByteArray, bytes);
        const QString name = liveUpdateNameFromBytes(bytes);
        QCOMPARE(liveUpdateNameBytes(name), bytes);
        if (QString::fromUtf8(bytes).toUtf8() == bytes)
            QCOMPARE(name, QString::fromUtf8(bytes)); // valid UTF-8 is unchanged
        // Over the wire (QDataStream UTF-16) and back.
        LiveUpdateOperation op;
        op.kind = LiveUpdateOperationKind::DeleteEntry;
        op.name = name;
        const auto parsed = Protocol::parseLiveUpdateOperationBatchPayload(
            Protocol::makeLiveUpdateOperationBatchPayload("dev", "/mnt", {op}));
        QVERIFY(parsed);
        QCOMPARE(std::get<2>(*parsed).at(0).nameBytes(), bytes);
        LiveUpdateEventInfo info;
        info.name = name;
        QCOMPARE(info.nameBytes(), bytes);
    }

    void nonUtf8LiveUpdates() {
        IC index;
        const QByteArray latin1("caf\xe9.txt"), other("r\xe9sum\xe9.doc");
        installRawDevice(index, "raw", "/mnt/r",
                         {{QByteArray(), dir(QString(), 2, 2)},
                          {QByteArray("dir\xff"), dir(QString(), 10, 2)},
                          {latin1, file(QString(), 11, 2)},
                          {QByteArray("keep.txt"), file(QString(), 12, 10)}},
                         1);
        auto rawNames = [&] {
            QList<QByteArray> out;
            const auto result = search(index, "*.*");
            for (std::size_t i = 0; i < result->size(); ++i)
                result->withDeviceIndex(result->at(i), [&](const IC::DeviceIndex *d) {
                    const auto n = d->recordName(result->at(i).recordIdx);
                    out << QByteArray(n.data(), qsizetype(n.size()));
                    return 0;
                });
            std::sort(out.begin(), out.end());
            return out;
        };
        QCOMPARE(rawNames(), QList<QByteArray>({QByteArray(), QByteArray("caf\xe9.txt"), QByteArray("dir\xff"),
                                                QByteArray("keep.txt")}));
        // Delete by the escaped name finds the raw entry.
        auto result = index.applyLiveUpdateOperations("raw", {deleteEntry(11, 2, liveUpdateNameFromBytes(latin1))});
        QCOMPARE(result.deleted, qsizetype(1));
        QCOMPARE(result.missingEntry, qsizetype(0));
        QVERIFY(!rawNames().contains(latin1));
        // A new non-UTF-8 name is stored byte-exactly, inside a non-UTF-8 folder.
        result = index.applyLiveUpdateOperations("raw", {upsert(13, 10, liveUpdateNameFromBytes(other))});
        QCOMPARE(result.upserted, qsizetype(1));
        QVERIFY(rawNames().contains(other));
        // Rename it to a UTF-8 name, then rename the folder and delete keep.txt.
        result = index.applyLiveUpdateOperations(
            "raw", {deleteEntry(13, 10, liveUpdateNameFromBytes(other)), upsert(13, 10, "resume.doc")});
        QCOMPARE(result.upserted, qsizetype(1));
        QVERIFY(!rawNames().contains(other));
        QCOMPARE(paths(search(index, "resume.doc")), QStringList({"/mnt/r/dir�/resume.doc"}));
        result = index.applyLiveUpdateOperations("raw", {deleteEntry(10, 2, liveUpdateNameFromBytes("dir\xff")),
                                                         upsert(10, 2, liveUpdateNameFromBytes("d\xfe"), true),
                                                         deleteEntry(12, 10, "keep.txt")});
        QCOMPARE(result.missingEntry, qsizetype(0));
        QCOMPARE(rawNames(), QList<QByteArray>({QByteArray(), QByteArray("d\xfe"), QByteArray("resume.doc")}));
    }

    void lengthCountsInvalidBytes() {
        // len: counts one character per valid UTF-8 sequence and one per byte
        // of an invalid one, including stray continuation bytes.
        IC index;
        installRawDevice(index, "len", "/mnt/l",
                         {{QByteArray(), dir(QString(), 2, 2)},
                          {QByteArray("ab\x80"), file(QString(), 10, 2)},         // 3: stray continuation
                          {QByteArray("\x80\x80"), file(QString(), 11, 2)},      // 2: continuations only
                          {QByteArray("x\xe9\x80"), file(QString(), 12, 2)},     // 3: truncated 3-byte sequence
                          {QByteArray("caf\xc3\xa9"), file(QString(), 13, 2)},   // 4: valid UTF-8
                          {QByteArray("\xf0\x9f\x98\x80z"), file(QString(), 14, 2)}}, // 2: emoji + z
                         1);
        auto inodes = [&](const std::string &query) {
            QList<quint64> out;
            const auto result = search(index, query);
            for (std::size_t i = 0; i < result->size(); ++i)
                out << result->withDeviceIndex(result->at(i), [&](const IC::DeviceIndex *d) {
                    return d->fileRecords.fsIndexAt(result->at(i).recordIdx);
                });
            std::sort(out.begin(), out.end());
            return out;
        };
        QCOMPARE(inodes("len:2 file:"), QList<quint64>({11, 14}));
        QCOMPARE(inodes("len:3 file:"), QList<quint64>({10, 12}));
        QCOMPARE(inodes("len:4 file:"), QList<quint64>({13}));
    }

    void socketFramerSplitsFrames() {
        const auto a = Protocol::packMessage(Protocol::MessageType::Ready, 1, QByteArray("one"));
        const auto b = Protocol::packMessage(Protocol::MessageType::Error, 2, QByteArray());
        SocketFramer framer;
        Protocol::MessageFrame frame;
        QVERIFY(!framer.hasBufferedData());
        const auto both = a + b;
        QList<quint32> ids;
        for (char c : both) {
            framer.append(QByteArray(1, c));
            for (;;) {
                const auto r = framer.take(frame);
                QVERIFY(r != SocketFramer::TakeResult::Malformed);
                if (r == SocketFramer::TakeResult::NeedMoreData)
                    break;
                ids << frame.header.requestId;
            }
        }
        QCOMPARE(ids, QList<quint32>({1, 2}));
        QVERIFY(!framer.hasBufferedData());
        // A burst in one append drains in one loop.
        framer.append(a + b + a);
        int frames = 0;
        while (framer.tryTake(frame))
            ++frames;
        QCOMPARE(frames, 3);
        QVERIFY(!framer.isMalformed());
    }

    void socketFramerRejectsMalformedHeaders_data() {
        QTest::addColumn<QByteArray>("bytes");
        QTest::addColumn<int>("framesFirst");
        const auto good = Protocol::packMessage(Protocol::MessageType::Ready, 1, QByteArray("ok"));
        QTest::newRow("bad magic") << frameHeader(0x12345678, Protocol::Version, 0) << 0;
        QTest::newRow("old version") << frameHeader(Protocol::Magic, Protocol::Version - 1, 0) << 0;
        QTest::newRow("future version") << frameHeader(Protocol::Magic, Protocol::Version + 1, 2) << 0;
        // An oversized length is rejected from the header alone, without
        // waiting for (or buffering) 4 GiB of payload.
        QTest::newRow("oversized") << frameHeader(Protocol::Magic, Protocol::Version, Protocol::MaxPayloadSize + 1)
                                   << 0;
        QTest::newRow("max u32 size") << frameHeader(Protocol::Magic, Protocol::Version, 0xffffffffu) << 0;
        QTest::newRow("garbage after frame") << good + QByteArray(Protocol::HeaderSize, 'x') << 1;
    }
    void socketFramerRejectsMalformedHeaders() {
        QFETCH(QByteArray, bytes);
        QFETCH(int, framesFirst);
        SocketFramer framer;
        Protocol::MessageFrame frame;
        framer.append(bytes);
        for (int i = 0; i < framesFirst; ++i)
            QCOMPARE(framer.take(frame), SocketFramer::TakeResult::Frame);
        QCOMPARE(framer.take(frame), SocketFramer::TakeResult::Malformed);
        QVERIFY(framer.isMalformed());
        QVERIFY(!framer.hasBufferedData());
        // Latched: later valid bytes cannot resynchronise the stream.
        framer.append(Protocol::packMessage(Protocol::MessageType::Ready, 9, {}));
        QCOMPARE(framer.take(frame), SocketFramer::TakeResult::Malformed);
        QVERIFY(!framer.tryTake(frame));
    }

    void socketFramerCustomLimit() {
        SocketFramer framer(4);
        Protocol::MessageFrame frame;
        framer.append(Protocol::packMessage(Protocol::MessageType::Ready, 1, QByteArray("1234")));
        QCOMPARE(framer.take(frame), SocketFramer::TakeResult::Frame);
        framer.append(frameHeader(Protocol::Magic, Protocol::Version, 5));
        QCOMPARE(framer.take(frame), SocketFramer::TakeResult::Malformed);
        // A partial header is not malformed yet.
        SocketFramer partial;
        partial.append(frameHeader(Protocol::Magic, Protocol::Version, 3).left(7));
        QCOMPARE(partial.take(frame), SocketFramer::TakeResult::NeedMoreData);
        QVERIFY(partial.hasBufferedData());
    }

    void cancelledSearch() {
        auto cancel = std::make_shared<std::atomic_bool>(true);
        const auto result = index_.searchSorted("*.*", {}, SearchResultColumn::Path, Qt::AscendingOrder, cancel);
        QVERIFY(result->cancelled);
        QVERIFY(result->empty());
    }
};

QTEST_GUILESS_MAIN(SearchEngineTest)
#include "tst_searchengine.moc"
