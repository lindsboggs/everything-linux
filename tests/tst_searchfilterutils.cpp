// SPDX-License-Identifier: GPL-3.0-or-later
// Saved search filter validation: macro references inside groups/negation,
// unknown keywords and circular macro references.
#include "SearchFilterUtils.h"

#include <QtTest>

using namespace SearchFilterUtils;

namespace {
SearchFilterPreference filter(const QString &name, const QString &macro, const QString &query) {
    SearchFilterPreference f;
    f.id = QStringLiteral("id-") + name;
    f.name = name;
    f.macro = macro;
    f.query = query;
    return f;
}
QStringList messagesFor(const std::vector<SearchFilterValidationIssue> &issues, int row) {
    QStringList out;
    for (const auto &issue : issues)
        if (issue.row == row)
            out << issue.message;
    return out;
}
bool anyContains(const QStringList &messages, const QString &needle) {
    return std::any_of(messages.begin(), messages.end(), [&](const QString &m) { return m.contains(needle); });
}
} // namespace

class SearchFilterUtilsTest : public QObject {
    Q_OBJECT

  private Q_SLOTS:
    void groupedAndNegatedMacros() {
        std::vector<SearchFilterPreference> filters{
            filter("Audio", "audio", "ext:mp3;flac"),
            filter("Video", "video", "ext:mkv,mp4"),
            filter("Media", "media", "<audio: | video:>"),
            filter("Media tight", "media2", "<audio:|video:>"),
            filter("Not audio", "notaudio", "!audio:"),
            filter("Not grouped", "notgroup", "!<audio: | video:> size:<10mb dm:>2024-01-01"),
        };
        const auto issues = validateAndNormalizeSearchFilters(filters);
        for (const auto &issue : issues)
            qWarning() << issue.row << issue.message;
        QVERIFY(issues.empty());
        QCOMPARE(filters[1].query, QStringLiteral("ext:mkv;mp4"));
    }

    void unknownKeywordInsideGroup() {
        std::vector<SearchFilterPreference> filters{
            filter("Audio", "audio", "ext:mp3"),
            filter("Bad", "bad", "<bogus: | audio:>"),
            filter("Bad negated", "", "!nosuchmacro:"),
        };
        const auto issues = validateAndNormalizeSearchFilters(filters);
        QVERIFY(messagesFor(issues, 0).isEmpty());
        QVERIFY(anyContains(messagesFor(issues, 1), QStringLiteral("\"bogus:\"")));
        QVERIFY(anyContains(messagesFor(issues, 2), QStringLiteral("\"nosuchmacro:\"")));
    }

    void cyclesThroughGroupsAndNegation() {
        std::vector<SearchFilterPreference> filters{
            filter("A", "a", "<b: | ext:x>"),
            filter("B", "b", "!a:"),
            filter("Self", "self", "<self:|ext:y>"),
            filter("Ok", "ok", "a: | ext:z"),
        };
        const auto issues = validateAndNormalizeSearchFilters(filters);
        const auto circular = QStringLiteral("circular");
        QVERIFY(anyContains(messagesFor(issues, 0), circular));
        QVERIFY(anyContains(messagesFor(issues, 1), circular));
        QVERIFY(anyContains(messagesFor(issues, 2), circular));
        // "ok" is not on the cycle but expands into it, so it cannot expand either.
        QVERIFY(anyContains(messagesFor(issues, 3), circular));
    }

    void plainFiltersStillValidate() {
        std::vector<SearchFilterPreference> filters{
            filter("", "x", "ext:a"),
            filter("Empty", "", ""),
            filter("Bad macro", "bad macro", "ext:a"),
            filter("Builtin", "ext", "ext:a"),
            filter("NoExt", "", "ext:"),
            filter("Type", "", "type:nope"),
            filter("Semicolon", "", "ext;mp3"),
        };
        const auto issues = validateAndNormalizeSearchFilters(filters);
        QVERIFY(!messagesFor(issues, 0).isEmpty());
        QVERIFY(!messagesFor(issues, 1).isEmpty());
        QVERIFY(!messagesFor(issues, 2).isEmpty());
        QVERIFY(!messagesFor(issues, 3).isEmpty());
        QVERIFY(!messagesFor(issues, 4).isEmpty());
        QVERIFY(!messagesFor(issues, 5).isEmpty());
        QVERIFY(messagesFor(issues, 6).isEmpty());
        QCOMPARE(filters[6].query, QStringLiteral("ext:mp3"));
    }
};

QTEST_GUILESS_MAIN(SearchFilterUtilsTest)
#include "tst_searchfilterutils.moc"
