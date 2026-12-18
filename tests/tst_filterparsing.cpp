// SPDX-License-Identifier: GPL-3.0-or-later
// Date and size filter parsing, both through the structured parser and end to
// end through searches on a synthetic index.
#include "SearchFilterUtils.h"
#include "TestIndexFixture.h"

#include <QDate>
#include <QDateTime>

using namespace TestIndex;

namespace {
qint64 dayStart(int offsetDays) { return QDate::currentDate().addDays(offsetDays).startOfDay().toSecsSinceEpoch(); }

IC::ParsedSearchQuery parse(const char *query) { return IC::parseSearchQuery(query); }

IC::ParsedSearchQuery::Int64HalfOpenRange onlyDate(const char *query) {
    const auto parsed = parse(query);
    if (parsed.invalidStructuredFilter || parsed.modifiedTimeFilters.size() != 1)
        return {};
    return parsed.modifiedTimeFilters.front();
}
IC::ParsedSearchQuery::UInt64Range onlySize(const char *query) {
    const auto parsed = parse(query);
    if (parsed.invalidStructuredFilter || parsed.sizeFilters.size() != 1)
        return {};
    return parsed.sizeFilters.front();
}
qint64 startOf(const QDate &date) { return date.startOfDay().toSecsSinceEpoch(); }
constexpr quint64 KiB = 1024, MiB = 1024 * KiB;
using OptU = std::optional<quint64>;
using OptI = std::optional<qint64>;
SearchFilterPreference savedFilter(const QString &name, const QString &macro, const QString &query) {
    SearchFilterPreference f;
    f.id = QStringLiteral("id-") + name;
    f.name = name;
    f.macro = macro;
    f.query = query;
    return f;
}
} // namespace

class FilterParsingTest : public QObject {
    Q_OBJECT

  private Q_SLOTS:
    void todayAndYesterday() {
        // Regression: "today"/"yesterday" end in "day" and used to be rewritten
        // to "tod"/"yesterd" before the keyword check, so they were rejected.
        auto today = onlyDate("dm:today");
        QCOMPARE(today.minInclusive, std::optional<qint64>(dayStart(0)));
        QCOMPARE(today.maxExclusive, std::optional<qint64>(dayStart(1)));

        auto yesterday = onlyDate("dm:yesterday");
        QCOMPARE(yesterday.minInclusive, std::optional<qint64>(dayStart(-1)));
        QCOMPARE(yesterday.maxExclusive, std::optional<qint64>(dayStart(0)));

        auto afterToday = onlyDate("dm:>today");
        QCOMPARE(afterToday.minInclusive, std::optional<qint64>(dayStart(1)));
        QVERIFY(!afterToday.maxExclusive);

        auto beforeToday = onlyDate("dm:<today");
        QCOMPARE(beforeToday.maxExclusive, std::optional<qint64>(dayStart(0)));
        QVERIFY(!beforeToday.minInclusive);

        QCOMPARE(onlyDate("modified:today").minInclusive, std::optional<qint64>(dayStart(0)));
        QCOMPARE(onlyDate("datemodified:yesterday").minInclusive, std::optional<qint64>(dayStart(-1)));
        QCOMPARE(onlyDate("DM:Today").minInclusive, std::optional<qint64>(dayStart(0)));
    }

    void relativeUnits() {
        const auto now = QDateTime::currentSecsSinceEpoch();
        for (const char *query : {"dm:2d", "dm:2day", "dm:2days"}) {
            const auto range = onlyDate(query);
            QVERIFY2(range.minInclusive.has_value(), query);
            QCOMPARE(*range.minInclusive, dayStart(-2));
            QVERIFY(range.maxExclusive && *range.maxExclusive >= now && *range.maxExclusive <= now + 5);
        }
        for (const char *query : {"dm:3h", "dm:3hour", "dm:3hours"}) {
            const auto range = onlyDate(query);
            QVERIFY2(range.minInclusive.has_value(), query);
            QVERIFY(qAbs(*range.minInclusive - (now - 3 * 3600)) <= 5);
        }
        // Words ending in a unit are not counts.
        for (const char *query : {"dm:monday", "dm:xdays", "dm:hours", "dm:days", "dm:2x", "dm:-2d", "dm:"})
            QVERIFY2(parse(query).invalidStructuredFilter, query);
    }

    void isoDatesAndRanges() {
        const auto day = QDate(2024, 5, 6);
        auto exact = onlyDate("dm:2024-05-06");
        QCOMPARE(exact.minInclusive, std::optional<qint64>(day.startOfDay().toSecsSinceEpoch()));
        QCOMPARE(exact.maxExclusive, std::optional<qint64>(day.addDays(1).startOfDay().toSecsSinceEpoch()));

        auto year = onlyDate("dm:2024");
        QCOMPARE(year.minInclusive, std::optional<qint64>(QDate(2024, 1, 1).startOfDay().toSecsSinceEpoch()));
        QCOMPARE(year.maxExclusive, std::optional<qint64>(QDate(2025, 1, 1).startOfDay().toSecsSinceEpoch()));

        auto month = onlyDate("dm:2024-02");
        QCOMPARE(month.maxExclusive, std::optional<qint64>(QDate(2024, 3, 1).startOfDay().toSecsSinceEpoch()));

        for (const char *query : {"dm:2024-01-01..2024-01-31", "dm:2024-01-01-2024-01-31"}) {
            auto range = onlyDate(query);
            QCOMPARE(range.minInclusive, std::optional<qint64>(QDate(2024, 1, 1).startOfDay().toSecsSinceEpoch()));
            QCOMPARE(range.maxExclusive, std::optional<qint64>(QDate(2024, 2, 1).startOfDay().toSecsSinceEpoch()));
        }
        auto openEnded = onlyDate("dm:2024-01-01..");
        QVERIFY(openEnded.minInclusive && !openEnded.maxExclusive);

        auto atOrAfter = onlyDate("dm:>=2024-05-06");
        QCOMPARE(atOrAfter.minInclusive, exact.minInclusive);
        auto after = onlyDate("dm:>2024-05-06");
        QCOMPARE(after.minInclusive, exact.maxExclusive);

        QVERIFY(parse("dm:2024-02-01..2024-01-01").invalidStructuredFilter);
        QVERIFY(parse("dm:2024-13-01").invalidStructuredFilter);
        QVERIFY(parse("dm:notadate").invalidStructuredFilter);
    }

    void sizes() {
        auto exact = onlySize("size:10");
        QCOMPARE(exact.min, std::optional<quint64>(10));
        QCOMPARE(exact.max, std::optional<quint64>(10));

        // A unit makes the exact value span that unit.
        auto kib = onlySize("size:1kb");
        QCOMPARE(kib.min, std::optional<quint64>(1024));
        QCOMPARE(kib.max, std::optional<quint64>(2047));

        QCOMPARE(onlySize("size:>1mb").min, std::optional<quint64>(1024 * 1024 + 1));
        QCOMPARE(onlySize("size:>=1mb").min, std::optional<quint64>(1024 * 1024));
        QCOMPARE(onlySize("size:<1k").max, std::optional<quint64>(1023));
        QCOMPARE(onlySize("size:<=1k").max, std::optional<quint64>(1024));

        auto range = onlySize("size:1k..2k");
        QCOMPARE(range.min, std::optional<quint64>(1024));
        QCOMPARE(range.max, std::optional<quint64>(2048));
        auto hyphen = onlySize("size:1k-2k");
        QCOMPARE(hyphen.max, std::optional<quint64>(2048));

        QCOMPARE(onlySize("size:1.5kb").min, std::optional<quint64>(1536));
        QCOMPARE(onlySize("size:2gib").min, std::optional<quint64>(2ull << 30));

        for (const char *query : {"size:abc", "size:2k..1k", "size:<0", "size:1zb", "size:", "size:.."})
            QVERIFY2(parse(query).invalidStructuredFilter, query);
    }

    // Everything's named size buckets (KB = 1024 bytes), exact and as edges.
    void sizeConstants() {
        struct Row {
            const char *query;
            OptU min, max;
        };
        const Row rows[] = {
            {"size:empty", 0, 0},
            {"size:tiny", 1, 10 * KiB},
            {"size:small", 10 * KiB + 1, 100 * KiB},
            {"size:medium", 100 * KiB + 1, MiB},
            {"size:large", MiB + 1, 16 * MiB},
            {"size:huge", 16 * MiB + 1, 128 * MiB},
            {"size:gigantic", 128 * MiB + 1, std::nullopt},
            {"SIZE:Large", MiB + 1, 16 * MiB},
            {"size:=large", MiB + 1, 16 * MiB},
            {"size:>large", 16 * MiB + 1, std::nullopt},
            {"size:>=large", MiB + 1, std::nullopt},
            {"size:<large", std::nullopt, MiB},
            {"size:<=large", std::nullopt, 16 * MiB},
            {"size:>empty", 1, std::nullopt},
            {"size:small..large", 10 * KiB + 1, 16 * MiB},
            {"size:tiny-small", 1, 100 * KiB},
            {"size:1k..small", 1024, 100 * KiB},
            {"size:medium..", 100 * KiB + 1, std::nullopt},
            {"size:..tiny", std::nullopt, 10 * KiB},
            {"size:large..gigantic", MiB + 1, std::nullopt},
        };
        for (const auto &row : rows) {
            const auto parsed = parse(row.query);
            QVERIFY2(!parsed.invalidStructuredFilter && parsed.sizeFilters.size() == 1, row.query);
            QVERIFY2(parsed.sizeFilters.front().min == row.min, row.query);
            QVERIFY2(parsed.sizeFilters.front().max == row.max, row.query);
        }
        for (const char *query : {"size:>gigantic", "size:<empty", "size:large..small", "size:enormous", "size:largest",
                                  "size:>=huge..large"})
            QVERIFY2(parse(query).invalidStructuredFilter, query);
    }

    void calendarKeywords() {
        const QDate today = QDate::currentDate();
        const QDate week = today.addDays(1 - today.dayOfWeek()); // Monday
        const QDate month(today.year(), today.month(), 1), year(today.year(), 1, 1);
        QCOMPARE(week.dayOfWeek(), 1);
        struct Row {
            const char *query;
            OptI min, max;
        };
        const Row rows[] = {
            {"dm:thisweek", startOf(week), startOf(week.addDays(7))},
            {"dm:lastweek", startOf(week.addDays(-7)), startOf(week)},
            {"dm:thismonth", startOf(month), startOf(month.addMonths(1))},
            {"dm:lastmonth", startOf(month.addMonths(-1)), startOf(month)},
            {"dm:thisyear", startOf(year), startOf(year.addYears(1))},
            {"dm:lastyear", startOf(year.addYears(-1)), startOf(year)},
            {"DM:ThisWeek", startOf(week), startOf(week.addDays(7))},
            {"modified:lastmonth", startOf(month.addMonths(-1)), startOf(month)},
            // Comparisons use the period's edges.
            {"dm:>thisweek", startOf(week.addDays(7)), std::nullopt},
            {"dm:>=thisweek", startOf(week), std::nullopt},
            {"dm:<lastmonth", std::nullopt, startOf(month.addMonths(-1))},
            {"dm:<=lastyear", std::nullopt, startOf(year)},
            // Ranges accept keywords on either side.
            {"dm:lastweek..thisweek", startOf(week.addDays(-7)), startOf(week.addDays(7))},
            {"dm:2024-01-01..lastyear", startOf(QDate(2024, 1, 1)), startOf(year)},
            {"dm:lastmonth..", startOf(month.addMonths(-1)), std::nullopt},
            {"dm:..yesterday", std::nullopt, startOf(today)},
            {"dm:2024-01-01..today", startOf(QDate(2024, 1, 1)), startOf(today.addDays(1))},
        };
        for (const auto &row : rows) {
            const auto range = onlyDate(row.query);
            QVERIFY2(range.minInclusive == row.min, row.query);
            QVERIFY2(range.maxExclusive == row.max, row.query);
        }
        // Month names mean that month of the current year (Everything's rule),
        // also when the month is still ahead.
        const char *shortNames[] = {"jan", "feb", "mar", "apr", "may", "jun",
                                    "jul", "aug", "sep", "oct", "nov", "dec"};
        const char *longNames[] = {"january", "february", "march",     "april",   "may",      "june",
                                   "july",    "august",   "september", "october", "november", "december"};
        for (int m = 0; m < 12; ++m) {
            const QDate first(today.year(), m + 1, 1);
            for (const char *name : {shortNames[m], longNames[m]}) {
                const auto query = QByteArray("dm:") + name;
                const auto range = onlyDate(query.constData());
                QVERIFY2(range.minInclusive == OptI(startOf(first)), query.constData());
                QVERIFY2(range.maxExclusive == OptI(startOf(first.addMonths(1))), query.constData());
            }
        }
        QCOMPARE(onlyDate("dm:sept").minInclusive, OptI(startOf(QDate(today.year(), 9, 1))));
        QCOMPARE(onlyDate("dm:DECEMBER").minInclusive, OptI(startOf(QDate(today.year(), 12, 1))));
        for (const char *query : {"dm:thisdecade", "dm:nextweek", "dm:janu", "dm:thisweek..lastweek", "dm:>thisweek..",
                                  "dm:lastweek..>today"})
            QVERIFY2(parse(query).invalidStructuredFilter, query);
    }

    void relativeDurations() {
        const auto now = QDateTime::currentSecsSinceEpoch();
        const QDate today = QDate::currentDate();
        for (const char *query : {"dm:30min", "dm:30mins", "dm:30minute", "dm:30minutes"}) {
            const auto range = onlyDate(query);
            QVERIFY2(range.minInclusive && qAbs(*range.minInclusive - (now - 1800)) <= 5, query);
            QVERIFY2(range.maxExclusive && *range.maxExclusive >= now && *range.maxExclusive <= now + 5, query);
        }
        struct Row {
            const char *query;
            QDate start;
        };
        const Row rows[] = {
            {"dm:2w", today.addDays(-14)},         {"dm:2week", today.addDays(-14)},
            {"dm:2weeks", today.addDays(-14)},     {"dm:3month", today.addMonths(-3)},
            {"dm:3months", today.addMonths(-3)},   {"dm:1y", today.addYears(-1)},
            {"dm:1year", today.addYears(-1)},      {"dm:2years", today.addYears(-2)},
            {"dm:0w", today},                      // existing units are unchanged:
            {"dm:4d", today.addDays(-4)},          {"dm:4days", today.addDays(-4)},
        };
        for (const auto &row : rows) {
            const auto range = onlyDate(row.query);
            QVERIFY2(range.minInclusive == OptI(startOf(row.start)), row.query);
            QVERIFY2(range.maxExclusive && *range.maxExclusive >= now && *range.maxExclusive <= now + 5, row.query);
        }
        // Older than: the edge of the relative period.
        QCOMPARE(onlyDate("dm:<2weeks").maxExclusive, OptI(startOf(today.addDays(-14))));
        // "m" alone is ambiguous (minutes or months) and stays invalid.
        for (const char *query : {"dm:min", "dm:weeks", "dm:years", "dm:2m", "dm:2fortnights", "dm:xw", "dm:-2w",
                                  "dm:2.5w", "dm:99999999999w"})
            QVERIFY2(parse(query).invalidStructuredFilter, query);
    }

    void endToEndCalendar() {
        IC index;
        const auto now = QDateTime::currentSecsSinceEpoch();
        const QDate today = QDate::currentDate();
        const QDate week = today.addDays(1 - today.dayOfWeek());
        auto created = [](Node n, quint32 ctime) {
            n.ctime = ctime;
            return n;
        };
        installDevice(index, "cal", "ext4", {"/mnt/cal"},
                      withRoot({file("now.txt", 10, 2, 1, now - 60),
                                file("hours.txt", 11, 2, 1, std::min(now - 3 * 3600, startOf(today) + 1)),
                                file("lastweek.txt", 12, 2, 1, startOf(week.addDays(-3)) + 60),
                                file("oldyear.txt", 13, 2, 1, startOf(QDate(today.year() - 1, 6, 15))),
                                file("january.txt", 14, 2, 1, startOf(QDate(today.year(), 1, 15))),
                                created(file("born-lastyear.txt", 15, 2, 1, now - 60),
                                        quint32(startOf(QDate(today.year() - 1, 3, 1)) + 60)),
                                created(file("born-today.txt", 16, 2, 1, now - 60), quint32(now - 30))}),
                      1);
        auto find = [&](const char *query) {
            const auto result = search(index, query);
            if (result->errorText)
                qWarning() << query << *result->errorText;
            return sorted(names(result));
        };
        QCOMPARE(find("dm:5min"), QStringList({"born-lastyear.txt", "born-today.txt", "now.txt"}));
        QCOMPARE(find("dm:5min | dm:lastweek"),
                 QStringList({"born-lastyear.txt", "born-today.txt", "lastweek.txt", "now.txt"}));
        QCOMPARE(find("ext:txt dm:lastweek"), QStringList({"lastweek.txt"}));
        QCOMPARE(find("ext:txt dm:lastyear"), QStringList({"oldyear.txt"}));
        QVERIFY(find("dm:jan").contains("january.txt"));
        QCOMPARE(find("ext:txt dm:<thisyear"), QStringList({"oldyear.txt"}));
        QVERIFY(find("dm:thisweek").contains("now.txt"));
        QVERIFY(!find("dm:thisweek").contains("lastweek.txt"));
        // created: is an alias of dc:.
        QCOMPARE(find("created:lastyear"), QStringList({"born-lastyear.txt"}));
        QCOMPARE(find("dc:5min"), QStringList({"born-today.txt"}));
        QCOMPARE(find("created:>=thisyear"), QStringList({"born-today.txt"}));
        QVERIFY(search(index, "dm:thisdecade")->empty());
        QVERIFY(search(index, "created:thisdecade")->errorText.has_value());
    }

    void endToEndSizeConstants() {
        IC index;
        installDevice(index, "buckets", "ext4", {"/mnt/b"},
                      withRoot({file("empty", 10, 2, 0), file("tiny", 11, 2, 5 * KiB), file("small", 12, 2, 50 * KiB),
                                file("medium", 13, 2, 500 * KiB), file("large", 14, 2, 5 * MiB),
                                file("huge", 15, 2, 50 * MiB), file("gigantic", 16, 2, 500 * MiB),
                                file("edge-tiny", 17, 2, 10 * KiB), file("edge-small", 18, 2, 10 * KiB + 1),
                                dir("folder", 19, 2)}),
                      1);
        struct Row {
            const char *query;
            QStringList expected;
        };
        const Row rows[] = {
            {"size:empty", {"empty"}},
            {"size:tiny", {"edge-tiny", "tiny"}},
            {"size:small", {"edge-small", "small"}},
            {"size:medium", {"medium"}},
            {"size:large", {"large"}},
            {"size:huge", {"huge"}},
            {"size:gigantic", {"gigantic"}},
            {"size:>huge", {"gigantic"}},
            {"size:<small", {"edge-tiny", "empty", "tiny"}},
            {"size:medium..huge", {"huge", "large", "medium"}},
            {"!size:empty file:", {"edge-small", "edge-tiny", "gigantic", "huge", "large", "medium", "small", "tiny"}},
        };
        for (const auto &row : rows)
            QVERIFY2(sorted(names(search(index, row.query))) == row.expected, row.query);
    }

    // Saved filters that use the new functions and modifiers validate cleanly;
    // macros are still found through modifiers, and a valueless function is
    // reported instead of being called an unknown keyword.
    void savedFiltersWithNewSyntax() {
        std::vector<SearchFilterPreference> filters{
            savedFilter("Attrib", "", "attrib:hr !attr:d"),
            savedFilter("Sizes", "", "size:>large size:<=gigantic"),
            savedFilter("Dates", "", "dm:thisweek | dc:lastmonth | created:jan | dm:2weeks | dm:30min"),
            savedFilter("Names", "", "len:5..10 wfn:a.txt whole:b startwith:x endwith:.y"),
            savedFilter("Folders", "", "infolder:/tmp nosubfolders:/srv depth:>2 root:"),
            savedFilter("Misc", "", "ext:mp*;jp?g count:10 diacritics:cafe nodiacritics:resume"),
            savedFilter("Audio", "audio", "ext:mp3"),
            savedFilter("Modified macro", "", "nocase:audio: | nodiacritics:<audio: | x>"),
            savedFilter("Root alone", "", "root:"),
            savedFilter("Bad attrib", "", "attrib:"),
            savedFilter("Bad modifier", "", "nodiacritics:"),
            savedFilter("Unknown", "", "nocase:bogus:"),
            savedFilter("Loop", "loop", "case:loop:"),
        };
        const auto issues = SearchFilterUtils::validateAndNormalizeSearchFilters(filters);
        auto messages = [&](int row) {
            QStringList out;
            for (const auto &issue : issues)
                if (issue.row == row)
                    out << issue.message;
            return out;
        };
        for (int row = 0; row <= 8; ++row)
            QVERIFY2(messages(row).isEmpty(), qPrintable(filters[row].name + ": " + messages(row).join("; ")));
        QVERIFY(messages(9).join(' ').contains("\"attrib:\" needs a value"));
        QVERIFY(messages(10).join(' ').contains("\"nodiacritics:\" needs a value"));
        QVERIFY(messages(11).join(' ').contains("\"bogus:\""));
        QVERIFY(messages(12).join(' ').contains("circular"));
    }

    // The same parsers drive the query evaluator (operators force it).
    void endToEndDates() {
        IC index;
        const auto now = QDateTime::currentSecsSinceEpoch();
        const qint64 today = std::min(now, dayStart(0) + 1);
        installDevice(index, "dates", "ext4", {"/mnt/dates"},
                      withRoot({file("today.txt", 10, 2, 1, today), file("yesterday.txt", 11, 2, 1, dayStart(-1) + 60),
                                file("old.txt", 12, 2, 1, dayStart(-10)),
                                file("future.txt", 13, 2, 1, dayStart(2) + 60)}),
                      1);
        QCOMPARE(sorted(names(search(index, "dm:today"))), QStringList({"today.txt"}));
        QCOMPARE(sorted(names(search(index, "dm:yesterday"))), QStringList({"yesterday.txt"}));
        QCOMPARE(sorted(names(search(index, "dm:>today"))), QStringList({"future.txt"}));
        QCOMPARE(sorted(names(search(index, "ext:txt dm:<today"))), QStringList({"old.txt", "yesterday.txt"}));
        // Relative ranges end now, so a future timestamp is outside them.
        QCOMPARE(sorted(names(search(index, "dm:2days"))), QStringList({"today.txt", "yesterday.txt"}));
        QCOMPARE(sorted(names(search(index, "<dm:today | dm:yesterday>"))),
                 QStringList({"today.txt", "yesterday.txt"}));
        QCOMPARE(sorted(names(search(index, "ext:txt !dm:today"))),
                 QStringList({"future.txt", "old.txt", "yesterday.txt"}));
    }

    void endToEndSizes() {
        IC index;
        installDevice(index, "sizes", "ext4", {"/mnt/sizes"},
                      withRoot({file("tiny", 10, 2, 10), file("kilo", 11, 2, 1500), file("mega", 12, 2, 3 << 20),
                                dir("folder", 13, 2)}),
                      1);
        QCOMPARE(sorted(names(search(index, "size:10"))), QStringList({"tiny"}));
        QCOMPARE(sorted(names(search(index, "size:1kb"))), QStringList({"kilo"}));
        QCOMPARE(sorted(names(search(index, "size:>1mb"))), QStringList({"mega"}));
        QCOMPARE(sorted(names(search(index, "size:<1mb"))), QStringList({"kilo", "tiny"}));
        // Folders have no size and never match a size filter.
        QCOMPARE(sorted(names(search(index, "size:0..10gb"))), QStringList({"kilo", "mega", "tiny"}));
        QVERIFY(search(index, "size:abc")->empty());
    }
};

QTEST_GUILESS_MAIN(FilterParsingTest)
#include "tst_filterparsing.moc"
