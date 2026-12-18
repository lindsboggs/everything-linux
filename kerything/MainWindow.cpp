// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026  Reikooters <https://github.com/Reikooters>
// Modified 2026-11-13 for Everything for Linux: compact search and filesystem metadata.

#include "MainWindow.h"
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>
#include "SearchResultTableView.h"
#include "ResultsGrid.h"
#include "FileOperations.h"
#include <QStackedWidget>
#include <QStandardItemModel>
#include <QInputDialog>
#include <QUuid>
#include "SaveSearchFilterDialog.h"

#include <algorithm>
#include <iostream>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDesktopServices>
#include <QBitArray>
#include <QDataStream>
#include <QDir>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QHeaderView>
#include <QItemSelection>
#include <QLabel>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSet>
#include <QShortcut>
#include <QSplitter>
#include <QActionGroup>
#include <QSignalBlocker>
#include <QStatusBar>
#include <QToolButton>
#include <sys/stat.h>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>
#include <QWindow>
#include <QDialog>
#include <QDialogButtonBox>
#include <QTextBrowser>

#ifdef KERYTHING_WITH_KF6
#include <QMimeDatabase>
#include <QMimeType>

#include <KAboutApplicationDialog>
#include <KAboutData>
#include <KApplicationTrader>
#include <KFileItem>
#include <KFileItemActions>
#include <KFileItemListProperties>
#include <KIO/ApplicationLauncherJob>
#include <KIO/JobUiDelegateFactory>
#include <KIO/OpenFileManagerWindowJob>
#include <KService>
#else
#include <QProcess>
#endif

#ifdef KERYTHING_ENABLE_MEMORY_STATS
#include <QDialog>
#include <QElapsedTimer>
#include <QFontDatabase>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTextStream>

#include <cmath>
#endif

#include "AppController.h"
#include "HoverRowHighlight.h"
#include "OrganizeBookmarksDialog.h"
#include "SingleInstanceServer.h"
#include "Version.h"
#include "SearchResultColumns.h"

namespace {
    constexpr qsizetype OpenManyFilesConfirmationThreshold = 10;
    // Copying more result paths than this asks first: the joined text can reach hundreds of MB.
    constexpr int CopyAllPathsConfirmationThreshold = 100'000;

    int defaultColumnWidth(int column)
    {
        switch (column) {
            case SearchResultColumn::Name: return 300;
            case SearchResultColumn::Path: return 450;
            case SearchResultColumn::Size: return 100;
            case SearchResultColumn::DateModified: return 175;
            case SearchResultColumn::DateCreated: return 175;
            case SearchResultColumn::Attributes: return 70;
            case SearchResultColumn::Extension: return 90;
            case SearchResultColumn::Type: return 170;
            default: return 100;
        }
    }

    // Number of sections a QHeaderView::saveState() blob describes, or -1 when it
    // can't be read. Mirrors QHeaderView's stream layout (Qt 5/6): marker, version,
    // orientation, sort order/section/shown, visual and logical indices, hidden
    // bits, hidden sizes, total length, then the section count. (The hidden bits
    // can't be used: Qt writes them empty when no section is hidden.)
    int savedHeaderSectionCount(const QByteArray& state)
    {
        QDataStream stream(state);
        stream.setVersion(QDataStream::Qt_5_0);
        int marker = 0, version = 0, orientation = 0, order = 0, sortSection = 0;
        bool sortShown = false;
        QList<int> visualIndices, logicalIndices;
        QBitArray hidden;
        QHash<int, int> hiddenSizes;
        int length = 0, sectionCount = -1;
        stream >> marker >> version >> orientation >> order >> sortSection >> sortShown
               >> visualIndices >> logicalIndices >> hidden >> hiddenSizes >> length >> sectionCount;
        if (stream.status() != QDataStream::Ok || marker != 0x00ff || sectionCount < 0) return -1;
        return sectionCount;
    }

    // Restores a state saved with fewer sections than `header` has. Qt can restore
    // such a state directly, but (Qt 6.12) its total length then leaves out the
    // added sections, and every state saved afterwards fails restoreState(). So the
    // old state goes into a header of its own size and is copied across.
    bool restoreShorterHeaderState(QHeaderView* header, const QByteArray& state, int savedSections)
    {
        QStandardItemModel savedModel(0, savedSections);
        QHeaderView saved(Qt::Horizontal);
        saved.setModel(&savedModel);
        if (!saved.restoreState(state)) return false;

        for (int logical = 0; logical < savedSections; ++logical) {
            const bool hidden = saved.isSectionHidden(logical);
            if (hidden) saved.showSection(logical); // its pre-hide size comes back
            header->resizeSection(logical, saved.sectionSize(logical));
            header->setSectionHidden(logical, hidden);
        }
        for (int visual = 0; visual < savedSections; ++visual) {
            const int logical = saved.logicalIndex(visual);
            if (header->visualIndex(logical) != visual) header->moveSection(header->visualIndex(logical), visual);
        }
        header->setSortIndicator(saved.sortIndicatorSection(), saved.sortIndicatorOrder());
        return true;
    }
    constexpr int FilterDropdownIdRole = Qt::UserRole + 1;
    constexpr int FilterDropdownNameRole = Qt::UserRole + 2;
    constexpr int FilterDropdownQueryRole = Qt::UserRole + 3;
    constexpr int FilterDropdownKindRole = Qt::UserRole + 4;

    struct AboutContributor {
        const char* name;
        const char* task;
        const char* homepage;
    };

    constexpr AboutContributor AboutContributors[] = {
        {
            "derickso",
            "Preview Pane feature",
            "https://github.com/derickso"
        },
        {
            "VitroidFPV",
            "Added RPM builds for Fedora",
            "https://github.com/VitroidFPV"
        }
    };

    QString contributorsHtml()
    {
        QStringList lines;

        for (const AboutContributor& contributor : AboutContributors) {
            lines << QStringLiteral(
                "<p><a href=\"%1\">%2</a> &mdash; %3</p>"
            ).arg(
                QString::fromUtf8(contributor.homepage).toHtmlEscaped(),
                QString::fromUtf8(contributor.name).toHtmlEscaped(),
                QString::fromUtf8(contributor.task).toHtmlEscaped()
            );
        }

        if (lines.isEmpty()) {
            return {};
        }

        return QStringLiteral("<h4>Thanks To</h4>") + lines.join(QString());
    }

#ifdef KERYTHING_WITH_KF6
    void addContributorCredits(KAboutData& aboutData)
    {
        for (const AboutContributor& contributor : AboutContributors) {
            aboutData.addCredit(
                QString::fromUtf8(contributor.name),
                QString::fromUtf8(contributor.task),
                QString(),
                QString::fromUtf8(contributor.homepage)
            );
        }
    }
#endif

    enum FilterDropdownKind {
        FilterDropdownKindFilter = 0,
        FilterDropdownKindManageFilters = 1,
    };

    QString menuTextFromUserText(QString text)
    {
        text.replace(QLatin1Char('&'), QStringLiteral("&&"));
        return text;
    }

    QString staleMenuSuffix(const IndexSummary& summary)
    {
        switch (primaryIndexStaleReason(summary.staleReasons)) {
            case IndexStaleReason::LoadedFromDiskNeedsRefresh:
                return QStringLiteral("needs refresh");

            case IndexStaleReason::LiveUpdatesDisabled:
                return QStringLiteral("live updates not continuous");

            case IndexStaleReason::DaemonDisconnected:
                return QStringLiteral("daemon disconnected");

            case IndexStaleReason::LiveUpdateFailure:
                return QStringLiteral("live update problem");

            case IndexStaleReason::None:
            default:
                return QStringLiteral("stale");
        }
    }

    bool isBuiltInSearchFilterToken(const QString& token)
    {
        const QString foldedToken = token.trimmed().toCaseFolded();

        return foldedToken.startsWith(QStringLiteral("ext:")) ||
               foldedToken.startsWith(QStringLiteral("extension:")) ||
               foldedToken == QStringLiteral("file:") ||
               foldedToken == QStringLiteral("files:") ||
               foldedToken == QStringLiteral("folder:") ||
               foldedToken == QStringLiteral("folders:") ||
               foldedToken == QStringLiteral("type:file") ||
               foldedToken == QStringLiteral("type:files") ||
               foldedToken == QStringLiteral("type:folder") ||
               foldedToken == QStringLiteral("type:folders");
    }

    QStringList highlightTermsForSearchText(const QString& text)
    {
        QStringList terms;

        const IndexController::ParsedSearchQuery parsed =
            IndexController::parseSearchQuery(text.toStdString());

        for (const std::string& keyword : parsed.keywords) {
            const QString term = QString::fromStdString(keyword);

            if (!term.isEmpty()) {
                terms << term;
            }
        }

        for (const std::string& phrase : parsed.phrases) {
            const QString term = QString::fromStdString(phrase);

            if (!term.isEmpty()) {
                terms << term;
            }
        }

        terms.removeDuplicates();
        return terms;
    }

    QString effectiveSearchQueryWithFilterMacros(
        const QString& text,
        const std::vector<SearchFilterPreference>& filters
    ) {
        if (filters.empty()) {
            return text;
        }

        QHash<QString, QString> queryByMacro;

        for (const SearchFilterPreference& filter : filters) {
            QString macro = filter.macro.trimmed();

            while (macro.endsWith(QLatin1Char(':'))) {
                macro.chop(1);
                macro = macro.trimmed();
            }

            if (macro.isEmpty() || filter.query.trimmed().isEmpty()) {
                continue;
            }

            queryByMacro.insert(macro.toCaseFolded(), filter.query.trimmed());
        }

        if (queryByMacro.isEmpty()) {
            return text;
        }

        static constexpr int MaxFilterMacroExpansionDepth = 32;

        auto expandText = [&](const QString& input, QSet<QString>& expandingMacros, int depth, auto&& expandTextRef) -> QString {
            if (depth >= MaxFilterMacroExpansionDepth) {
                return input;
            }

            QStringList expandedTokens;
            const QStringList parts = input.split(
                QRegularExpression(QStringLiteral("\\s+")),
                Qt::SkipEmptyParts
            );

            expandedTokens.reserve(parts.size());

            for (const QString& part : parts) {
                const QString token = part.trimmed();

                if (token.size() > 1 && token.endsWith(QLatin1Char(':'))) {
                    const QString macro = token.left(token.size() - 1).trimmed().toCaseFolded();

                    if (const auto it = queryByMacro.constFind(macro); it != queryByMacro.constEnd()) {
                        if (expandingMacros.contains(macro)) {
                            // Preferences validation should prevent circular macro references.
                            // If a cycle still appears at runtime, keep the original token rather
                            // than dropping it: dropping would silently broaden the search.
                            expandedTokens << token;
                            continue;
                        }

                        expandingMacros.insert(macro);
                        expandedTokens << expandTextRef(
                            it.value(),
                            expandingMacros,
                            depth + 1,
                            expandTextRef
                        );
                        expandingMacros.remove(macro);
                        continue;
                    }
                }

                expandedTokens << token;
            }

            return expandedTokens.join(QLatin1Char(' '));
        };

        QSet<QString> expandingMacros;
        return expandText(text, expandingMacros, 0, expandText);
    }

    QString regexHighlightPatternForSearchText(
        const QString& text,
        const std::vector<SearchFilterPreference>& filters
    ) {
        const QString expandedText = effectiveSearchQueryWithFilterMacros(text, filters);

        QStringList regexTokens;
        const QStringList parts = expandedText.split(
            QRegularExpression(QStringLiteral("\\s+")),
            Qt::SkipEmptyParts
        );

        regexTokens.reserve(parts.size());

        for (const QString& part : parts) {
            const QString token = part.trimmed();

            if (token.isEmpty() || isBuiltInSearchFilterToken(token)) {
                continue;
            }

            regexTokens << token;
        }

        return regexTokens.join(QLatin1Char(' ')).trimmed();
    }

#ifdef KERYTHING_ENABLE_MEMORY_STATS
    struct SearchBenchmarkCase {
        QString query;
        IndexController::SearchOptions options;
        QString label;
    };

    struct SearchBenchmarkResult {
        QString query;
        QString label;
        qsizetype resultCount = 0;
        bool valid = true;
        QString errorText;

        double minMs = 0.0;
        double p50Ms = 0.0;
        double p90Ms = 0.0;
        double p95Ms = 0.0;
        double maxMs = 0.0;
        double meanMs = 0.0;

        IndexController::SearchDiagnostics diagnostics;
    };

    double percentileValue(const std::vector<double>& sortedValues, double percentile)
    {
        if (sortedValues.empty()) {
            return 0.0;
        }

        const double clampedPercentile = std::clamp(percentile, 0.0, 1.0);
        const double rawIndex =
            clampedPercentile * static_cast<double>(sortedValues.size() - 1);

        const auto lowerIndex = static_cast<std::size_t>(std::floor(rawIndex));
        const auto upperIndex = static_cast<std::size_t>(std::ceil(rawIndex));

        if (lowerIndex == upperIndex) {
            return sortedValues[lowerIndex];
        }

        const double fraction = rawIndex - static_cast<double>(lowerIndex);

        return sortedValues[lowerIndex] +
               (sortedValues[upperIndex] - sortedValues[lowerIndex]) * fraction;
    }

    SearchBenchmarkResult summarizeSearchBenchmarkRun(
        const SearchBenchmarkCase& benchmarkCase,
        std::vector<double> timingsMs,
        qsizetype resultCount,
        bool valid,
        const QString& errorText,
        const IndexController::SearchDiagnostics& diagnostics
    ) {
        SearchBenchmarkResult result;
        result.query = benchmarkCase.query;
        result.label = benchmarkCase.label;
        result.resultCount = resultCount;
        result.valid = valid;
        result.errorText = errorText;
        result.diagnostics = diagnostics;

        if (timingsMs.empty()) {
            return result;
        }

        std::sort(timingsMs.begin(), timingsMs.end());

        result.minMs = timingsMs.front();
        result.p50Ms = percentileValue(timingsMs, 0.50);
        result.p90Ms = percentileValue(timingsMs, 0.90);
        result.p95Ms = percentileValue(timingsMs, 0.95);
        result.maxMs = timingsMs.back();

        const double totalMs = std::accumulate(
            timingsMs.begin(),
            timingsMs.end(),
            0.0
        );

        result.meanMs = totalMs / static_cast<double>(timingsMs.size());

        return result;
    }

    std::vector<SearchBenchmarkCase> defaultSearchBenchmarkCases()
    {
        const IndexController::SearchOptions normalOptions{
            .matchCase = false,
            .matchWholeWord = false,
            .useRegex = false
        };

        const IndexController::SearchOptions wholeWordOptions{
            .matchCase = false,
            .matchWholeWord = true,
            .useRegex = false
        };

        const IndexController::SearchOptions regexOptions{
            .matchCase = false,
            .matchWholeWord = false,
            .useRegex = true
        };

        std::vector<SearchBenchmarkCase> cases;

        auto addNormal = [&](QString query, QString label = QStringLiteral("normal")) {
            cases.push_back({
                .query = std::move(query),
                .options = normalOptions,
                .label = std::move(label),
            });
        };

        auto addWholeWord = [&](QString query) {
            cases.push_back({
                .query = std::move(query),
                .options = wholeWordOptions,
                .label = QStringLiteral("whole-word"),
            });
        };

        auto addRegex = [&](QString query) {
            cases.push_back({
                .query = std::move(query),
                .options = regexOptions,
                .label = QStringLiteral("regex"),
            });
        };

        // Rare 2-character terms.
        addNormal(QStringLiteral("zx"));
        addNormal(QStringLiteral("xz"));
        addNormal(QStringLiteral("qz"));
        addNormal(QStringLiteral("jq"));

        // Useful/common 2-character terms.
        addNormal(QStringLiteral("qt"));
        addNormal(QStringLiteral("py"));
        addNormal(QStringLiteral("rs"));
        addNormal(QStringLiteral("go"));
        addNormal(QStringLiteral("so"));
        addNormal(QStringLiteral("as"));
        addNormal(QStringLiteral("er"));
        addNormal(QStringLiteral("in"));
        addNormal(QStringLiteral("on"));
        addNormal(QStringLiteral("re"));
        addNormal(QStringLiteral("st"));
        addNormal(QStringLiteral("th"));
        addNormal(QStringLiteral("li"));

        // Multiple short terms.
        addNormal(QStringLiteral("nu mk"));
        addNormal(QStringLiteral("so py"));
        addNormal(QStringLiteral("as rs"));
        addNormal(QStringLiteral("qt ui"));
        addNormal(QStringLiteral("go mod"));
        addNormal(QStringLiteral("js on"));
        addNormal(QStringLiteral("li bc"));
        addNormal(QStringLiteral("st re"));
        addNormal(QStringLiteral("in er"));
        addNormal(QStringLiteral("re st"));
        addNormal(QStringLiteral("on th"));

        // Mixed 2-character + longer-token searches.
        addNormal(QStringLiteral("so png"));
        addNormal(QStringLiteral("as cache"));
        addNormal(QStringLiteral("ui theme"));
        addNormal(QStringLiteral("qt plugin"));
        addNormal(QStringLiteral("py test"));
        addNormal(QStringLiteral("js package"));
        addNormal(QStringLiteral("rs cargo"));
        addNormal(QStringLiteral("go vendor"));
        addNormal(QStringLiteral("sh config"));

        // Extension filters.
        addNormal(QStringLiteral("as ext:png"));
        addNormal(QStringLiteral("so ext:png"));
        addNormal(QStringLiteral("ui ext:cpp"));
        addNormal(QStringLiteral("qt ext:h"));
        addNormal(QStringLiteral("py ext:py"));
        addNormal(QStringLiteral("js ext:json"));
        addNormal(QStringLiteral("rs ext:rs"));
        addNormal(QStringLiteral("as ext:png;jpg;jpeg"));
        addNormal(QStringLiteral("so ext:cpp;h;hpp"));
        addNormal(QStringLiteral("py ext:py;pyi"));

        // File/folder filters.
        addNormal(QStringLiteral("as type:file"));
        addNormal(QStringLiteral("as type:folder"));
        addNormal(QStringLiteral("so type:file"));
        addNormal(QStringLiteral("so type:folder"));
        addNormal(QStringLiteral("qt type:file"));
        addNormal(QStringLiteral("qt type:folder"));

        // Prefix typing sequences.
        addNormal(QStringLiteral("p"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("pn"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("png"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("s"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("so"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("sou"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("sour"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("source"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("c"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("cm"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("cma"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("cmak"), QStringLiteral("prefix"));
        addNormal(QStringLiteral("cmake"), QStringLiteral("prefix"));

        // Exact phrase searches.
        addNormal(QStringLiteral("\" \""), QStringLiteral("phrase"));
        addNormal(QStringLiteral("\"source code\""), QStringLiteral("phrase"));
        addNormal(QStringLiteral("\"my holiday\""), QStringLiteral("phrase"));
        addNormal(QStringLiteral("ext:jpg \"my holiday\""), QStringLiteral("phrase+filter"));

        // Whole-word checks.
        addWholeWord(QStringLiteral("as"));
        addWholeWord(QStringLiteral("go"));
        addWholeWord(QStringLiteral("rs"));
        addWholeWord(QStringLiteral("ui"));

        // Conservative regex cases that should be safe and representative.
        addRegex(QStringLiteral("\\.cpp$"));
        addRegex(QStringLiteral("\\.(png|jpg)$"));
        addRegex(QStringLiteral("screenshot[0-9]{4}"));
        addRegex(QStringLiteral(".*(draft|final).*\\.pdf$"));

        return cases;
    }

    QString formatBenchmarkMs(double value)
    {
        if (value < 0.01) {
            return QStringLiteral("%1").arg(value, 0, 'f', 4);
        }

        if (value < 1.0) {
            return QStringLiteral("%1").arg(value, 0, 'f', 3);
        }

        return QStringLiteral("%1").arg(value, 0, 'f', 2);
    }
#endif
}

MainWindow::MainWindow(
    AppController* controller,
    std::optional<NewWindowState> initialState,
    QWidget* parent
)
    : QMainWindow(parent),
      controller_(controller) {
    Preferences saved;
    matchCaseEnabled_ = saved.searchOption("matchCase");
    matchWholeWordEnabled_ = saved.searchOption("wholeWord");
    regexEnabled_ = saved.searchOption("regex");
    matchPathEnabled_ = saved.searchOption("matchPath");
    ignoreAccentsEnabled_ = saved.searchOption("ignoreAccents");
    setWindowTitle("Everything");

    // Delete the QWidget object when the user closes the window.
    setAttribute(Qt::WA_DeleteOnClose);

    // Central widget that holds the window's main UI.
    auto* centralWidget = new QWidget(this);
    auto* layout = new QVBoxLayout(centralWidget);

    searchLine_ = new QLineEdit(centralWidget);
    searchLine_->setPlaceholderText("Search...");
    searchLine_->setClearButtonEnabled(true);

    // Add magnifying glass icon to the search bar
    searchLine_->addAction(QIcon::fromTheme("edit-find"), QLineEdit::LeadingPosition);

    filterDropdown_ = new QComboBox(centralWidget);
    filterDropdown_->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    filterDropdown_->setMinimumContentsLength(12);
    filterDropdown_->setVisible(controller_ && controller_->showFiltersDropdown());
    filterDropdown_->setStatusTip(QStringLiteral("Select the active search filter"));
    filterDropdown_->setToolTip(QStringLiteral("Select the active search filter"));

    auto* searchRowLayout = new QHBoxLayout();
    searchRowLayout->setContentsMargins(0, 0, 0, 0);
    searchRowLayout->setSpacing(6);
    searchRowLayout->addWidget(searchLine_, 1);
    searchRowLayout->addWidget(filterDropdown_);

    layout->addLayout(searchRowLayout);

    tableView_ = new SearchResultTableView(centralWidget);
    model_ = new FileModel(controller_, this);
    tableView_->setModel(model_);

    connect(model_, &FileModel::searchSortRequested, this,
        [this](int column, Qt::SortOrder) {
            // Extension and Type are display-only; the sort guard below reverts them.
            if (SearchResultColumn::isIndexSortable(column) && searchLine_) updateSearch(searchLine_->text());
        });

    // Enable Sorting
    tableView_->setSortingEnabled(true);
    tableView_->horizontalHeader()->setSortIndicatorShown(true);

    connect(tableView_->horizontalHeader(), &QHeaderView::sectionClicked,
            this, &MainWindow::handleSortSectionClicked);

    connect(tableView_->horizontalHeader(), &QHeaderView::sortIndicatorChanged,
        this, [this](int section, Qt::SortOrder) {
            auto* header = tableView_->horizontalHeader();
            if (!SearchResultColumn::isIndexSortable(section)) {
                // Keep the indicator on the column the results are really sorted by.
                const QSignalBlocker blocker(header);
                header->setSortIndicator(previousSortSection_, previousSortOrder_);
                header->viewport()->update();
                showTemporaryStatus(QStringLiteral("Results can't be sorted by %1")
                    .arg(model_->headerData(section, Qt::Horizontal, Qt::DisplayRole).toString()), 3000);
            } else {
                previousSortSection_ = section;
                previousSortOrder_ = header->sortIndicatorOrder();
            }
            if (gridView_) gridView_->setSortState(header->sortIndicatorSection(), header->sortIndicatorOrder());
            syncSortMenuActions();
        });

    // Table Styling
    tableView_->setAlternatingRowColors(true);
    tableView_->setSelectionBehavior(QAbstractItemView::SelectRows);
    tableView_->verticalHeader()->setVisible(false);
    tableView_->setWordWrap(false);
    tableView_->setEditTriggers(QAbstractItemView::EditKeyPressed);
    tableView_->setSelectionMode(QAbstractItemView::ExtendedSelection);
    installHoverRowHighlight(tableView_);

    // Full-row hover
    // tableView->setItemDelegate(new HoverRowDelegate(this));
    tableView_->setMouseTracking(true);
    tableView_->viewport()->setMouseTracking(true);
    // connect(tableView, &QAbstractItemView::entered, this, &MainWindow::onTableHovered);
    // connect(tableView, &QAbstractItemView::viewportEntered, this, &MainWindow::onTableViewportHovered);
    tableView_->viewport()->installEventFilter(this);

    // --- Drag and Drop Configuration ---
    // setDragEnabled(true) tells the view to start a drag if the user moves the
    // mouse while pressing the left button on a selected item.
    tableView_->setDragEnabled(false);

    // DragOnly means we can drag items out, but the application doesn't accept drops.
    tableView_->setDragDropMode(QAbstractItemView::NoDragDrop);

    // Setting the default action to CopyAction signals to the OS
    // that we want to share/copy the data, which helps the Portal
    // decide to grant permission.
    tableView_->setDefaultDropAction(Qt::CopyAction);
    // ---------------------

    // Allow resizing and horizontal scrolling
    tableView_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    tableView_->horizontalHeader()->setSectionsMovable(true);
    tableView_->horizontalHeader()->setStretchLastSection(true);
    tableView_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);

    // Set reasonable default column widths
    applyDefaultColumnWidths();
    for (int column = 0; column < SearchResultColumn::Count; ++column)
        tableView_->setColumnHidden(column, !SearchResultColumn::isVisibleByDefault(column));

    connect(tableView_, &SearchResultTableView::columnVisibilityChanged, this, [this](int column, bool hidden) {
        if (hidden && column == tableView_->horizontalHeader()->sortIndicatorSection()) {
            // Don't leave the results sorted by a column the user can no longer see.
            lastSortSection_ = SearchResultColumn::Name;
            tableView_->horizontalHeader()->setSortIndicator(SearchResultColumn::Name, Qt::AscendingOrder);
        }
        saveColumnState();
    });
    connect(tableView_, &SearchResultTableView::resetColumnsRequested, this, [this] {
        applyDefaultColumnWidths();
        for (int column = 0; column < SearchResultColumn::Count; ++column)
            if (!SearchResultColumn::isVisibleByDefault(column)) tableView_->setColumnHidden(column, true);
        ensureSortableSortColumn();
        saveColumnState();
    });

    // Use initial state to set column widths if provided
    if (initialState &&
        static_cast<int>(initialState->columnWidths.size()) == SearchResultColumn::Count) {
        for (int column = 0; column < SearchResultColumn::Count; ++column) {
            if (initialState->columnWidths[column] > 0) {
                tableView_->setColumnWidth(column, initialState->columnWidths[column]);
            }
        }
    }

    resultsStack_ = new QStackedWidget(centralWidget);
    gridView_ = new ResultsGrid(centralWidget);
    gridView_->setModel(model_);
    gridView_->setSelectionModel(tableView_->selectionModel());
    // Table renames use the Name column's own delegate, not the view's default one.
    for(auto* delegate:{tableView_->itemDelegate(),tableView_->itemDelegateForColumn(SearchResultColumn::Name),gridView_->itemDelegate()})
        if(delegate)connect(delegate,&QAbstractItemDelegate::closeEditor,this,[this]{QTimer::singleShot(0,this,&MainWindow::refreshDirtyLiveUpdatesIfNeeded);});
    resultsStack_->addWidget(tableView_);
    resultsStack_->addWidget(gridView_);
    layout->addWidget(resultsStack_, 1);
    connect(gridView_, &QAbstractItemView::doubleClicked, this, &MainWindow::openFile);
    connect(model_, &FileModel::renameRequested, this, [this](int row, const QString& name) {
        if (auto request = FileOperations::capture(*model_, row)) {
            request->renameTo = name;
            controller_->performFileOperations({*request});
        }
    });

    auto* kinds = new QHBoxLayout;
    const QStringList labels = {"Video", "Pictures", "Audio", "Documents", "Archives", "Programs"};
    const QStringList macros = {"video", "image", "audio", "doc", "zip", "exe"};
    for (int i = 0; i < macros.size(); ++i) {
        auto* button = new QToolButton(centralWidget);
        button->setText(labels[i]); button->setCheckable(true);
        button->setProperty("kind", macros[i]);
        button->setStyleSheet("QToolButton:checked { background-color: palette(highlight); color: palette(highlighted-text); border: 1px solid palette(highlight); border-radius: 3px; padding: 3px 8px; font-weight: bold; } QToolButton { padding: 3px 8px; }");
        button->setObjectName("kind-" + macros[i]);
        kindButtons_ << button; kinds->addWidget(button);
        connect(button, &QToolButton::clicked, this, [this, macro = macros[i]] {
            setKind(activeKind_ == macro ? QString() : macro);
        });
    }
    kinds->addStretch();
    auto* viewButton = new QToolButton(centralWidget);
    viewButton->setText("Thumbnails"); viewButton->setCheckable(true);
    viewButton->setObjectName("gridButton");
    connect(viewButton, &QToolButton::toggled, this, &MainWindow::setGridView);
    kinds->addWidget(viewButton);
    layout->insertLayout(1, kinds);

    // --- Action State Management ---
    auto updateActionStates = updateActionStates_ = [this]() {
        const QModelIndexList selectedRows = actionRows();
        const qsizetype count = selectedRows.count();
        const qsizetype mountedCount = model_ ? model_->mountedRowCount(selectedRows) : 0;
        const bool hasMountedSelection = mountedCount > 0;

        // Open: enabled if at least one selected item is currently mounted.
        QAction* openAction = findChild<QAction*>("openAction");
        if (openAction) {
            openAction->setEnabled(hasMountedSelection);
            openAction->setText(actionTextForOpenableCount(
                QStringLiteral("Open"),
                QStringLiteral("Open 1 File"),
                QStringLiteral("Open %1 Files"),
                count,
                mountedCount
            ));
            openAction->setStatusTip(
                hasMountedSelection
                    ? QString()
                    : QStringLiteral("Device is not mounted. Mount the device to open this item.")
            );
        }

        // Open Location: only for single mounted selection.
        QAction* openLocAction = findChild<QAction*>("openLocationAction");
        if (openLocAction) {
            openLocAction->setEnabled(count == 1 && hasMountedSelection);
            openLocAction->setStatusTip(
                count == 1 && !hasMountedSelection
                    ? QStringLiteral("Device is not mounted. Mount the device to open its containing folder.")
                    : QString()
            );
        }

        if (auto* a = findChild<QAction*>("renameAction")) a->setEnabled(count == 1 && mountedCount == 1);
        for (auto name : {"trashAction", "deleteAction"})
            if (auto* a = findChild<QAction*>(name)) a->setEnabled(count > 0 && mountedCount == count);

        // Copy Actions: Enabled if something is selected
        QAction* copyFilesAction = findChild<QAction*>("copyFilesAction");
        if (copyFilesAction) {
            copyFilesAction->setEnabled(hasMountedSelection);
            copyFilesAction->setText(actionTextForOpenableCount(
                QStringLiteral("Copy File"),
                QStringLiteral("Copy 1 File"),
                QStringLiteral("Copy %1 Files"),
                count,
                mountedCount
            ));
            copyFilesAction->setStatusTip(
                hasMountedSelection
                    ? QString()
                    : QStringLiteral("Device is not mounted. Mount the device to copy files.")
            );
        }

        QAction* copyFileNamesAction = findChild<QAction*>("copyFileNamesAction");
        if (copyFileNamesAction) {
            copyFileNamesAction->setEnabled(count > 0);
            copyFileNamesAction->setText(count <= 1 ? "Copy File Name" : "Copy " + QString::number(count) + " File Names");
        }

        QAction* copyPathsAction = findChild<QAction*>("copyPathsAction");
        if (copyPathsAction) {
            copyPathsAction->setEnabled(count > 0);
            copyPathsAction->setText(count <= 1 ? "Copy Full Path" : "Copy " + QString::number(count) + " Full Paths");
        }

        if (auto* a = findChild<QAction*>(QStringLiteral("copyShellPathsAction"))) {
            a->setEnabled(count > 0);
            a->setText(count <= 1 ? QStringLiteral("Copy for Terminal")
                                  : QStringLiteral("Copy %1 Paths for Terminal").arg(count));
        }

        if (auto* a = findChild<QAction*>(QStringLiteral("copyAllResultPathsAction")))
            a->setEnabled(model_ && model_->rowCount() > 0);
        if (auto* a = findChild<QAction*>(QStringLiteral("exportResultsAction")))
            a->setEnabled(model_ && model_->rowCount() > 0);

        QAction* copyParentPathsAction = findChild<QAction*>(QStringLiteral("copyParentPathsAction"));
        if (copyParentPathsAction) {
            copyParentPathsAction->setEnabled(count > 0);
            copyParentPathsAction->setText(
                count <= 1
                    ? QStringLiteral("Copy Parent Path")
                    : QStringLiteral("Copy %1 Parent Paths").arg(count)
            );
        }
    };

    // Trigger update whenever selection changes
    connect(tableView_->selectionModel(), &QItemSelectionModel::selectionChanged, this, updateActionStates);
    connect(tableView_->selectionModel(), &QItemSelectionModel::selectionChanged, this, &MainWindow::updateResultStatus);

    // Also trigger it when the search results change (model reset)
    connect(tableView_->model(), &QAbstractItemModel::modelReset, this, updateActionStates);
    // ---------------------

    // Status Bar
    statusLabel_ = new QLabel(this);
    statusLabel_->setStyleSheet(QStringLiteral(
        "QLabel {"
        "  margin-right: 6px;"
        "}"
    ));
    statusBar()->addPermanentWidget(statusLabel_);
    statusBar()->setSizeGripEnabled(false);

    filterChip_ = new QToolButton(this);
    filterChip_->setAutoRaise(true);
    filterChip_->setCursor(Qt::PointingHandCursor);
    filterChip_->setToolButtonStyle(Qt::ToolButtonTextOnly);
    filterChip_->setVisible(false);
    filterChip_->setStatusTip(QStringLiteral("Click to clear the active filter"));

    auto makeSearchOptionChip = [this](const QString& statusTip) {
        auto* chip = new QToolButton(this);
        chip->setAutoRaise(true);
        chip->setCursor(Qt::PointingHandCursor);
        chip->setToolButtonStyle(Qt::ToolButtonTextOnly);
        chip->setVisible(false);
        chip->setStatusTip(statusTip);
        return chip;
    };

    matchCaseChip_ = makeSearchOptionChip(QStringLiteral("Click to turn off Match Case"));
    matchWholeWordChip_ = makeSearchOptionChip(QStringLiteral("Click to turn off Match Whole Word"));
    regexChip_ = makeSearchOptionChip(QStringLiteral("Click to turn off Regex"));
    matchPathChip_ = makeSearchOptionChip(QStringLiteral("Click to turn off Match Path"));
    ignoreAccentsChip_ = makeSearchOptionChip(QStringLiteral("Click to turn off Ignore Accents"));
    searchContentChip_ = makeSearchOptionChip(QStringLiteral("Click to turn off Words Inside Documents"));
    kindChip_ = makeSearchOptionChip(QStringLiteral("Click to show all kinds"));

    connect(filterChip_, &QToolButton::clicked, this, [this]() {
        applySearchFilter(QString(), QString(), QString());
    });

    connect(matchCaseChip_, &QToolButton::clicked, this, [this]() {
        setMatchCaseEnabled(false);
    });

    connect(matchWholeWordChip_, &QToolButton::clicked, this, [this]() {
        setMatchWholeWordEnabled(false);
    });

    connect(regexChip_, &QToolButton::clicked, this, [this]() {
        setRegexEnabled(false);
    });

    // The option actions persist the change and re-run the search.
    connect(matchPathChip_, &QToolButton::clicked, this, [this]() {
        if (matchPathAct_) matchPathAct_->setChecked(false);
    });
    connect(ignoreAccentsChip_, &QToolButton::clicked, this, [this]() {
        if (ignoreAccentsAct_) ignoreAccentsAct_->setChecked(false);
    });
    connect(searchContentChip_, &QToolButton::clicked, this, [this]() {
        if (searchContentAct_) searchContentAct_->setChecked(false);
    });
    connect(kindChip_, &QToolButton::clicked, this, [this]() {
        setKind(QString());
    });

    chipContainer_ = new QWidget(this);
    auto* chipLayout = new QHBoxLayout(chipContainer_);
    chipLayout->setContentsMargins(6, 0, 0, 0);
    chipLayout->setSpacing(1);
    chipLayout->addWidget(matchCaseChip_);
    chipLayout->addWidget(matchWholeWordChip_);
    chipLayout->addWidget(regexChip_);
    chipLayout->addWidget(matchPathChip_);
    chipLayout->addWidget(ignoreAccentsChip_);
    chipLayout->addWidget(searchContentChip_);
    chipLayout->addWidget(kindChip_);
    chipLayout->addWidget(filterChip_);
    chipContainer_->setVisible(false);

    statusBar()->addPermanentWidget(chipContainer_, 0);

    setCentralWidget(centralWidget);
    resize(1200, 800);

    if (initialState && initialState->windowSize.isValid()) {
        resize(initialState->windowSize);
    }

    // Connect search bar to our search logic
    connect(searchLine_, &QLineEdit::textChanged, this, [this](const QString &text){updateSearch(text);});
    connect(searchLine_, &QLineEdit::returnPressed, this, &MainWindow::recordSearchHistory);
    connect(searchLine_, &QLineEdit::textChanged, this, [this](const QString& text) {
        if (saveSearchFilterAction_) {
            saveSearchFilterAction_->setEnabled(!text.trimmed().isEmpty());
        }
    });

    // Connect filter dropdown to filter logic
    connect(filterDropdown_, &QComboBox::activated, this, [this](int index) {
        if (!filterDropdown_ || index < 0) {
            return;
        }

        const int kind = filterDropdown_->itemData(index, FilterDropdownKindRole).toInt();

        if (kind == FilterDropdownKindManageFilters) {
            syncFilterDropdownSelection();

            if (controller_) {
                controller_->showPreferencesDialog(PreferencesDialogPage::Filters);
            }

            return;
        }

        const QString filterId = filterDropdown_->itemData(index, FilterDropdownIdRole).toString();
        const QString filterName = filterDropdown_->itemData(index, FilterDropdownNameRole).toString();
        const QString queryFragment = filterDropdown_->itemData(index, FilterDropdownQueryRole).toString();

        if (filterId == activeSearchFilterId_) {
            return;
        }

        applySearchFilter(filterId, filterName, queryFragment);
    });

    // --- Keyboard Navigation (Search Bar focus logic) ---
    // Arrow Up/Down in search line moves focus to table
    // We set the context to Qt::WidgetShortcut so it only triggers when the searchLine has focus
    auto *downToTable = new QShortcut(QKeySequence(Qt::Key_Down), searchLine_);
    auto *upToTable = new QShortcut(QKeySequence(Qt::Key_Up), searchLine_);
    downToTable->setContext(Qt::WidgetShortcut);
    upToTable->setContext(Qt::WidgetShortcut);

    auto focusTable = [this]() {
        recordSearchHistory();
        // The visible results view: the table, or the thumbnail grid in grid mode.
        auto* view = resultsStack_ && resultsStack_->currentWidget() == gridView_
            ? static_cast<QAbstractItemView*>(gridView_) : static_cast<QAbstractItemView*>(tableView_);
        view->setFocus();
        if (view->currentIndex().row() < 0 && model_->rowCount() > 0) {
            view->setCurrentIndex(model_->index(0, 0));
        }
    };
    connect(downToTable, &QShortcut::activated, focusTable);
    connect(upToTable, &QShortcut::activated, focusTable);

    auto clearSearchOnly = [this]() {
        searchLine_->clear();
    };

    auto clearSearchAndFocus = [this]() {
        searchLine_->clear();
        searchLine_->setFocus();
    };

    // Escape in the search line clears the search.
    auto *clearSearch = new QShortcut(QKeySequence(Qt::Key_Escape), searchLine_);
    clearSearch->setContext(Qt::WidgetShortcut);
    connect(clearSearch, &QShortcut::activated, this, clearSearchOnly);

    // Escape in the results (table or grid) clears the search and returns focus to the search line.
    // An open rename editor consumes its own Escape (ShortcutOverride) first.
    auto *clearSearchFromTable = new QShortcut(QKeySequence(Qt::Key_Escape), resultsStack_);
    clearSearchFromTable->setContext(Qt::WidgetWithChildrenShortcut);
    connect(clearSearchFromTable, &QShortcut::activated, this, clearSearchAndFocus);
    // ---------------------

    // --- Global Window Actions (Shortcuts + Menu items) ---

    // New Window
    auto *newWindowAct = new QAction(QIcon::fromTheme("window-new"), "New Window", this);
    newWindowAct->setShortcut(QKeySequence::New);
    connect(newWindowAct, &QAction::triggered, this, &MainWindow::openNewWindowFromThisWindow);
    addAction(newWindowAct);

    // Close Window
    auto *closeWindowAct = new QAction(QIcon::fromTheme("window-close"), "Close Window", this);
    closeWindowAct->setShortcut(QKeySequence::Close);
    connect(closeWindowAct, &QAction::triggered, this, &QWidget::close);
    addAction(closeWindowAct);

    // Quit Everything
    auto *quitAct = new QAction(QIcon::fromTheme("application-exit"), "Quit Everything", this);
    quitAct->setShortcut(QKeySequence::Quit);
    connect(quitAct, &QAction::triggered, this, [this]() {
         if (controller_) {
             controller_->quitApplication();
             return;
         }

         qApp->quit();
     });
    addAction(quitAct);

    // Configure Everything
    auto* configureAct = new QAction(QIcon::fromTheme("configure"), QStringLiteral("Configure Everything..."), this);
    configureAct->setShortcut(QKeySequence::Preferences);
    connect(configureAct, &QAction::triggered, this, [this]() {
        if (controller_) {
            controller_->showPreferencesDialog();
        }
    });
    addAction(configureAct);

    // Refresh Indexes
    auto* refreshIndexesAct = new QAction(QIcon::fromTheme(QStringLiteral("view-refresh")), QStringLiteral("Refresh Indexes"), this);
    refreshIndexesAct->setShortcut(QKeySequence(Qt::Key_F5));
    refreshIndexesAct->setStatusTip(QStringLiteral("Refresh indexes for all enabled devices"));
    connect(refreshIndexesAct, &QAction::triggered, this, [this]() {
        if (controller_) {
            controller_->refreshIndexes();
        }
    });
    addAction(refreshIndexesAct);

    refreshStaleIndexesAct_ = new QAction(
        QIcon::fromTheme(QStringLiteral("view-refresh")),
        QStringLiteral("Refresh Stale Indexes"),
        this
    );
    refreshStaleIndexesAct_->setStatusTip(QStringLiteral("Refresh only indexes that may be stale"));
    connect(refreshStaleIndexesAct_, &QAction::triggered, this, [this]() {
        if (controller_) {
            controller_->refreshStaleIndexes();
        }
    });
    addAction(refreshStaleIndexesAct_);

    auto* manageIndexesAct = new QAction(
        QIcon::fromTheme(
            QStringLiteral("folder-database"),
            QIcon::fromTheme(QStringLiteral("database"))
        ),
        QStringLiteral("Manage Indexes..."),
        this
    );
    manageIndexesAct->setStatusTip(QStringLiteral("View, refresh, or forget individual indexes"));
    connect(manageIndexesAct, &QAction::triggered, this, [this]() {
        if (controller_) {
            controller_->showPreferencesDialog(PreferencesDialogPage::Indexes);
        }
    });
    addAction(manageIndexesAct);

    // Automatically Refresh Results for Live Updates
    autoRefreshLiveUpdatesAct_ = new QAction(
        QIcon::fromTheme(
            QStringLiteral("folder-sync"),
            QIcon::fromTheme(
                QStringLiteral("emblem-synchronizing"),
                QIcon::fromTheme(QStringLiteral("view-refresh"))
            )
        ),
        QStringLiteral("Automatically Refresh Results for Live Updates"),
        this
    );
    autoRefreshLiveUpdatesAct_->setCheckable(true);
    autoRefreshLiveUpdatesAct_->setChecked(
        controller_ && controller_->autoRefreshResultsForLiveUpdates()
    );
    autoRefreshLiveUpdatesAct_->setStatusTip(
        QStringLiteral("Refresh and re-sort visible search results as live update events arrive")
    );
    connect(autoRefreshLiveUpdatesAct_, &QAction::toggled, this, [this](bool checked) {
        if (controller_) {
            controller_->setAutoRefreshResultsForLiveUpdates(checked);
        }
    });
    addAction(autoRefreshLiveUpdatesAct_);

    // Filter Dropdown
    showFiltersDropdownAct_ = new QAction(
        QIcon::fromTheme(
            QStringLiteral("view-filter"),
            QIcon::fromTheme(QStringLiteral("filter"))
        ),
        QStringLiteral("Filter Dropdown"),
        this
    );
    showFiltersDropdownAct_->setCheckable(true);
    showFiltersDropdownAct_->setChecked(controller_ && controller_->showFiltersDropdown());
    showFiltersDropdownAct_->setStatusTip(QStringLiteral("Show the filter dropdown next to the search box"));
    connect(showFiltersDropdownAct_, &QAction::toggled, this, [this](bool checked) {
        if (controller_) {
            controller_->setShowFiltersDropdown(checked);
        }
    });
    addAction(showFiltersDropdownAct_);

    // About Everything
    auto *aboutAct = new QAction(QIcon::fromTheme("everything"), "About Everything", this);
    connect(aboutAct, &QAction::triggered, this, &MainWindow::showAbout);

#ifdef KERYTHING_ENABLE_MEMORY_STATS
    auto* memoryStatsAct = new QAction(
        QIcon::fromTheme(QStringLiteral("utilities-system-monitor")),
        QStringLiteral("Memory Statistics..."),
        this
    );
    memoryStatsAct->setStatusTip(QStringLiteral("Show debug memory statistics for the in-memory index and current results"));
    connect(memoryStatsAct, &QAction::triggered, this, &MainWindow::showMemoryStats);

    auto* searchBenchmarkAct = new QAction(
        QIcon::fromTheme(
            QStringLiteral("speedometer"),
            QIcon::fromTheme(QStringLiteral("utilities-system-monitor"))
        ),
        QStringLiteral("Search Benchmark..."),
        this
    );
    searchBenchmarkAct->setStatusTip(QStringLiteral("Run a fixed search-only benchmark suite"));
    connect(searchBenchmarkAct, &QAction::triggered, this, &MainWindow::showSearchBenchmark);
#endif

    // Ctrl+F, Ctrl+L and Alt+D: Focus Search
    auto *focusSearchAct = new QAction(this);
    focusSearchAct->setShortcuts({
        QKeySequence::Find,
        QKeySequence(Qt::CTRL | Qt::Key_L),
        QKeySequence(Qt::ALT | Qt::Key_D)
    });
    connect(focusSearchAct, &QAction::triggered, searchLine_, [this]() {
        searchLine_->setFocus();
        searchLine_->selectAll();
    });
    addAction(focusSearchAct);

    // Reset Search
    auto* resetSearchAct = new QAction(
        QIcon::fromTheme(QStringLiteral("edit-clear")),
        QStringLiteral("Reset Search"),
        this
    );
    resetSearchAct->setShortcuts({
        QKeySequence(Qt::CTRL | Qt::Key_Escape),
        QKeySequence(Qt::ShiftModifier | Qt::AltModifier | Qt::Key_Backspace),
    });
    resetSearchAct->setStatusTip(
        QStringLiteral("Clear the search text, active filter, and search options, then focus the search box")
    );
    connect(resetSearchAct, &QAction::triggered, this, &MainWindow::resetSearchStateAndFocus);
    addAction(resetSearchAct);

    auto optionAction = [&](const QString &label, const QString &key, bool checked, auto changed) {
        auto *action = new QAction(label,this);
        action->setCheckable(true); action->setChecked(checked);
        connect(action,&QAction::toggled,this,[this,key,changed](bool enabled) {
            Preferences().setSearchOption(key,enabled); changed(enabled);
            updateSearchOptionChips();
            updateSearchMenuTitle();
            updateSearch(searchLine_ ? searchLine_->text() : QString());
        });
        return action;
    };
    matchPathAct_ = optionAction("Match Path","matchPath",matchPathEnabled_,[this](bool v) { matchPathEnabled_ = v; });
    ignoreAccentsAct_ = optionAction("Ignore Accents","ignoreAccents",ignoreAccentsEnabled_,[this](bool v) { ignoreAccentsEnabled_ = v; });
    searchContentAct_ = optionAction("Words Inside Documents (content:)","searchContent",Preferences().searchOption("searchContent"),[](bool) {});
    // Match Case
    matchCaseAct_ = new QAction(
        QIcon::fromTheme(
            QStringLiteral("format-text-uppercase"),
            QIcon::fromTheme(QStringLiteral("format-text-bold"))
        ),
        QStringLiteral("Match Case"),
        this
    );
    matchCaseAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_I));
    matchCaseAct_->setCheckable(true);
    matchCaseAct_->setChecked(matchCaseEnabled_);
    matchCaseAct_->setStatusTip(QStringLiteral("Match uppercase and lowercase letters exactly in file names"));
    connect(matchCaseAct_, &QAction::toggled, this, &MainWindow::setMatchCaseEnabled);
    addAction(matchCaseAct_);

    // Match Whole Word
    matchWholeWordAct_ = new QAction(
        QIcon::fromTheme(
            QStringLiteral("tools-check-spelling"),
            QIcon::fromTheme(QStringLiteral("format-text-bold"))
        ),
        QStringLiteral("Match Whole Word"),
        this
    );
    matchWholeWordAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_B));
    matchWholeWordAct_->setCheckable(true);
    matchWholeWordAct_->setChecked(matchWholeWordEnabled_);
    matchWholeWordAct_->setStatusTip(QStringLiteral("Match complete words in file names"));
    connect(matchWholeWordAct_, &QAction::toggled, this, &MainWindow::setMatchWholeWordEnabled);
    addAction(matchWholeWordAct_);

    // Regex
    regexAct_ = new QAction(
        QIcon::fromTheme(
            QStringLiteral("code-context"),
            QIcon::fromTheme(QStringLiteral("code-variable"))
        ),
        QStringLiteral("Regex"),
        this
    );
    regexAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_R));
    regexAct_->setCheckable(true);
    regexAct_->setChecked(regexEnabled_);
    regexAct_->setStatusTip(QStringLiteral("Interpret the search text as an RE2 regular expression"));
    regexAct_->setToolTip(
        QStringLiteral(
            "Interpret the search text as an RE2 regular expression.\n"
            "RE2 is fast and safe for interactive search, but does not support every PCRE feature."
        )
    );
    connect(regexAct_, &QAction::toggled, this, &MainWindow::setRegexEnabled);
    addAction(regexAct_);

    // Enter: Open
    auto *openAct = new QAction(QIcon::fromTheme("system-run"), "Open", this);
    openAct->setShortcuts({
        QKeySequence(Qt::Key_Return),
        QKeySequence(Qt::Key_Enter)
    });
    openAct->setObjectName("openAction");
    connect(openAct, &QAction::triggered, this, &MainWindow::openSelectedFiles);
    addAction(openAct);

    // Ctrl+Enter: Show in File Manager
    auto *showInFileManagerAct = new QAction(QIcon::fromTheme("folder-open"), "Show in File Manager", this);
    showInFileManagerAct->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Return));
    showInFileManagerAct->setObjectName("openLocationAction");
    connect(showInFileManagerAct, &QAction::triggered, this, &MainWindow::openSelectedLocation);
    addAction(showInFileManagerAct);

    // Ctrl+C: Copy Files
    auto *copyFilesAct = new QAction(QIcon::fromTheme("edit-copy"), "Copy File", this);
    copyFilesAct->setShortcut(QKeySequence::Copy);
    copyFilesAct->setObjectName("copyFilesAction");
    connect(copyFilesAct, &QAction::triggered, this, &MainWindow::copyFiles);
    addAction(copyFilesAct);

    // Ctrl+Shift+C: Copy File Names
    auto *copyFileNamesAct = new QAction(QIcon::fromTheme("edit-copy"), "Copy File Name", this);
    copyFileNamesAct->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_C));
    copyFileNamesAct->setObjectName("copyFileNamesAction");
    connect(copyFileNamesAct, &QAction::triggered, this, &MainWindow::copyFileNames);
    addAction(copyFileNamesAct);

    // Ctrl+Alt+C: Copy Full Paths
    auto *copyPathsAct = new QAction(QIcon::fromTheme("edit-copy-path"), "Copy Full Path", this);
    copyPathsAct->setShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_C));
    copyPathsAct->setObjectName("copyPathsAction");
    connect(copyPathsAct, &QAction::triggered, this, &MainWindow::copyPaths);
    addAction(copyPathsAct);

    // Copy Parent Paths
    auto *copyParentPathsAct = new QAction(QIcon::fromTheme("edit-copy-path"), "Copy Parent Path", this);
    copyParentPathsAct->setObjectName("copyParentPathsAction");
    connect(copyParentPathsAct, &QAction::triggered, this, &MainWindow::copyParentPaths);
    addAction(copyParentPathsAct);

    // Copy for Terminal: POSIX shell-quoted full paths, space-separated
    auto* copyShellPathsAct = new QAction(QIcon::fromTheme("utilities-terminal"), "Copy for Terminal", this);
    copyShellPathsAct->setObjectName("copyShellPathsAction");
    copyShellPathsAct->setStatusTip(QStringLiteral("Copy the selected paths quoted for pasting into a shell"));
    connect(copyShellPathsAct, &QAction::triggered, this, &MainWindow::copyShellQuotedPaths);
    addAction(copyShellPathsAct);

    auto* copyAllResultPathsAct = new QAction(QIcon::fromTheme("edit-copy-path"), "Copy All Result Paths", this);
    copyAllResultPathsAct->setObjectName("copyAllResultPathsAction");
    copyAllResultPathsAct->setStatusTip(QStringLiteral("Copy the full path of every result, one per line"));
    connect(copyAllResultPathsAct, &QAction::triggered, this, &MainWindow::copyAllResultPaths);
    addAction(copyAllResultPathsAct);

    auto* exportResultsAct = new QAction(QIcon::fromTheme("document-export", QIcon::fromTheme("document-save-as")),
                                         QStringLiteral("Export Results…"), this);
    exportResultsAct->setObjectName("exportResultsAction");
    exportResultsAct->setStatusTip(QStringLiteral("Save the current results as CSV, plain text, or an Everything file list (EFU)"));
    connect(exportResultsAct, &QAction::triggered, this, &MainWindow::exportResults);
    addAction(exportResultsAct);

    // Hidden/system visibility: view-only policy (no rescan), shared with Preferences > Advanced.
    const IndexPolicy initialPolicy = Preferences().indexPolicy();
    showHiddenAct_ = new QAction(QStringLiteral("Show Hidden Files"), this);
    showHiddenAct_->setCheckable(true);
    showHiddenAct_->setChecked(initialPolicy.includeHidden);
    showHiddenAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_H));
    showHiddenAct_->setStatusTip(QStringLiteral("Show hidden files and folders in results (no rescan needed)"));
    connect(showHiddenAct_, &QAction::toggled, this, [this](bool checked) {
        setIndexVisibility(checked, showSystemAct_ ? showSystemAct_->isChecked() : true);
    });
    addAction(showHiddenAct_);

    showSystemAct_ = new QAction(QStringLiteral("Show System Files"), this);
    showSystemAct_->setCheckable(true);
    showSystemAct_->setChecked(initialPolicy.includeSystem);
    showSystemAct_->setStatusTip(QStringLiteral("Show system files and folders in results (no rescan needed)"));
    connect(showSystemAct_, &QAction::toggled, this, [this](bool checked) {
        setIndexVisibility(showHiddenAct_ ? showHiddenAct_->isChecked() : true, checked);
    });
    addAction(showSystemAct_);

    auto* searchHistoryAct = new QAction(QIcon::fromTheme("view-history", QIcon::fromTheme("document-open-recent")),
                                         QStringLiteral("Search History…"), this);
    searchHistoryAct->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Space));
    searchHistoryAct->setStatusTip(QStringLiteral("Pick a recent search (when search history is enabled in Settings)"));
    connect(searchHistoryAct, &QAction::triggered, this, &MainWindow::showSearchHistoryMenu);
    addAction(searchHistoryAct);

    addBookmarkAct_ = new QAction(QIcon::fromTheme("bookmark-new"), QStringLiteral("Add Bookmark…"), this);
    addBookmarkAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_D));
    addBookmarkAct_->setStatusTip(QStringLiteral("Save the search, filter, options, sort and columns as a bookmark"));
    connect(addBookmarkAct_, &QAction::triggered, this, &MainWindow::promptAddBookmark);
    addAction(addBookmarkAct_);

    organizeBookmarksAct_ = new QAction(QIcon::fromTheme("bookmarks-organize"), QStringLiteral("Organize Bookmarks…"), this);
    organizeBookmarksAct_->setStatusTip(QStringLiteral("Reorder, edit and delete bookmarks"));
    connect(organizeBookmarksAct_, &QAction::triggered, this, [this] {
        if (OrganizeBookmarksDialog::organize(this)) rebuildBookmarksMenu();
    });
    addAction(organizeBookmarksAct_);

    auto* renameAct = new QAction("Rename", this);
    renameAct->setObjectName("renameAction"); renameAct->setShortcut(QKeySequence(Qt::Key_F2));
    connect(renameAct, &QAction::triggered, this, [this] {
        auto rows = actionRows();
        if (rows.size() == 1 && model_->isMountedRow(rows.first().row())) {
            auto* view = resultsStack_->currentWidget() == gridView_ ? static_cast<QAbstractItemView*>(gridView_) : tableView_;
            view->edit(model_->index(rows.first().row(), 0));
        }
    });
    auto* trashAct = new QAction("Move to Trash", this);
    trashAct->setObjectName("trashAction"); trashAct->setShortcut(QKeySequence(Qt::Key_Delete));
    connect(trashAct, &QAction::triggered, this, [this] { deleteSelected(false); });
    auto* deleteAct = new QAction("Delete Permanently…", this);
    deleteAct->setObjectName("deleteAction"); deleteAct->setShortcut(QKeySequence(Qt::SHIFT | Qt::Key_Delete));
    connect(deleteAct, &QAction::triggered, this, [this] { deleteSelected(true); });
    // Rename/Delete keys act on results only while the results have focus: Delete in the
    // search box or filter dropdown must never trash the selection.
    for (auto* action : {renameAct, trashAct, deleteAct}) {
        action->setShortcutContext(Qt::WidgetWithChildrenShortcut);
        resultsStack_->addAction(action);
    }

    // File Menu
    auto* fileMenu = menuBar()->addMenu("File");
    fileMenu->addAction(newWindowAct);
    fileMenu->addAction(closeWindowAct);
    fileMenu->addSeparator();
    fileMenu->addAction(openAct);
    fileMenu->addAction(showInFileManagerAct);
    fileMenu->addAction(renameAct);
    fileMenu->addAction(trashAct);
    fileMenu->addAction(deleteAct);
    fileMenu->addSeparator();
    fileMenu->addAction(exportResultsAct);
    fileMenu->addSeparator();
    fileMenu->addAction(quitAct);

    // Edit Menu
    auto* editMenu = menuBar()->addMenu("Edit");
    editMenu->addAction(copyFilesAct);
    editMenu->addAction(copyFileNamesAct);
    editMenu->addAction(copyPathsAct);
    editMenu->addAction(copyShellPathsAct);
    editMenu->addAction(copyParentPathsAct);
    editMenu->addSeparator();
    editMenu->addAction(copyAllResultPathsAct);

    // View Menu
    auto* viewMenu = menuBar()->addMenu(QStringLiteral("View"));
    viewMenu->addAction(showFiltersDropdownAct_);

    gridAct_ = viewMenu->addAction("Thumbnail Grid");
    gridAct_->setCheckable(true); gridAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_G));
    addAction(gridAct_);
    connect(gridAct_, &QAction::toggled, this, &MainWindow::setGridView);

    // Thumbnail zoom (grid view only). The grid handles these keys itself when it has
    // focus; the actions make them work from the search box and the menu too.
    // The platform's standard zoom keys usually include Ctrl+- itself; register each
    // key once, or Qt reports the duplicate as an ambiguous shortcut and ignores it.
    const auto zoomShortcuts = [](QKeySequence primary, QKeySequence::StandardKey standard) {
        QList<QKeySequence> keys{primary};
        for (const auto& key : QKeySequence::keyBindings(standard))
            if (!key.isEmpty() && !keys.contains(key)) keys << key;
        return keys;
    };
    zoomInAct_ = viewMenu->addAction(QIcon::fromTheme("zoom-in"), QStringLiteral("Zoom In"));
    zoomInAct_->setShortcuts(zoomShortcuts(QKeySequence(Qt::CTRL | Qt::Key_Equal), QKeySequence::ZoomIn));
    zoomOutAct_ = viewMenu->addAction(QIcon::fromTheme("zoom-out"), QStringLiteral("Zoom Out"));
    zoomOutAct_->setShortcuts(zoomShortcuts(QKeySequence(Qt::CTRL | Qt::Key_Minus), QKeySequence::ZoomOut));
    resetZoomAct_ = viewMenu->addAction(QIcon::fromTheme("zoom-original"), QStringLiteral("Reset Zoom"));
    resetZoomAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_0));
    for (auto* action : {zoomInAct_, zoomOutAct_, resetZoomAct_}) {
        action->setEnabled(false);
        addAction(action);
    }
    connect(zoomInAct_, &QAction::triggered, gridView_, &ResultsGrid::zoomIn);
    connect(zoomOutAct_, &QAction::triggered, gridView_, &ResultsGrid::zoomOut);
    connect(resetZoomAct_, &QAction::triggered, gridView_, &ResultsGrid::resetZoom);
    connect(gridView_, &ResultsGrid::thumbnailSizeChanged, this, [this](int size) {
        Preferences preferences;
        auto state = preferences.windowState();
        state.thumbnailSize = size;
        preferences.saveWindowState(state);
        // Restoring a saved size also lands here; only report user zooms.
        if (isActiveWindow() && resultsStack_->currentWidget() == gridView_)
            showTemporaryStatus(QStringLiteral("Thumbnail size: %1 px").arg(size), 2000);
    });

    viewMenu->addSeparator();

    // View > Columns: rebuilt each time the View menu opens so checkmarks match the header.
    columnsMenu_ = tableView_->createColumnMenu(viewMenu);
    viewMenu->addMenu(columnsMenu_);
    connect(viewMenu, &QMenu::aboutToShow, this, [this, viewMenu] {
        QMenu* fresh = tableView_->createColumnMenu(viewMenu);
        viewMenu->insertMenu(columnsMenu_->menuAction(), fresh);
        viewMenu->removeAction(columnsMenu_->menuAction());
        columnsMenu_->deleteLater();
        columnsMenu_ = fresh;
    });

    // View Menu > Sort by
    auto* sortByMenu = viewMenu->addMenu(
        QIcon::fromTheme(
            QStringLiteral("view-sort"),
            QIcon::fromTheme(
                QStringLiteral("sort-name"),
                QIcon::fromTheme(QStringLiteral("format-list-unordered"))
            )
        ),
        QStringLiteral("Sort by")
    );

    sortColumnActionGroup_ = new QActionGroup(this);
    sortColumnActionGroup_->setExclusive(true);

    sortByNameAct_ = new QAction(QStringLiteral("Name"), this);
    sortByNameAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_1));
    sortByNameAct_->setCheckable(true);
    sortByNameAct_->setStatusTip(QStringLiteral("Sort results by file name"));
    sortColumnActionGroup_->addAction(sortByNameAct_);
    addAction(sortByNameAct_);
    sortByMenu->addAction(sortByNameAct_);
    connect(sortByNameAct_, &QAction::triggered, this, [this]() {
        applySortColumnFromMenu(SearchResultColumn::Name);
    });

    sortByPathAct_ = new QAction(QStringLiteral("Folder"), this);
    sortByPathAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_2));
    sortByPathAct_->setCheckable(true);
    sortByPathAct_->setStatusTip(QStringLiteral("Sort results by parent path"));
    sortColumnActionGroup_->addAction(sortByPathAct_);
    addAction(sortByPathAct_);
    sortByMenu->addAction(sortByPathAct_);
    connect(sortByPathAct_, &QAction::triggered, this, [this]() {
        applySortColumnFromMenu(SearchResultColumn::Path);
    });

    sortBySizeAct_ = new QAction(QStringLiteral("Size"), this);
    sortBySizeAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_3));
    sortBySizeAct_->setCheckable(true);
    sortBySizeAct_->setStatusTip(QStringLiteral("Sort results by size"));
    sortColumnActionGroup_->addAction(sortBySizeAct_);
    addAction(sortBySizeAct_);
    sortByMenu->addAction(sortBySizeAct_);
    connect(sortBySizeAct_, &QAction::triggered, this, [this]() {
        applySortColumnFromMenu(SearchResultColumn::Size);
    });

    sortByDateModifiedAct_ = new QAction(QStringLiteral("Date Modified"), this);
    sortByDateModifiedAct_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_4));
    sortByDateModifiedAct_->setCheckable(true);
    sortByDateModifiedAct_->setStatusTip(QStringLiteral("Sort results by modified date"));
    sortColumnActionGroup_->addAction(sortByDateModifiedAct_);
    addAction(sortByDateModifiedAct_);
    sortByMenu->addAction(sortByDateModifiedAct_);
    connect(sortByDateModifiedAct_, &QAction::triggered, this, [this]() {
        applySortColumnFromMenu(SearchResultColumn::DateModified);
    });

    for (const auto& pair : {qMakePair(QString("Date Created"), int(SearchResultColumn::DateCreated)), qMakePair(QString("Attributes"), int(SearchResultColumn::Attributes))}) {
        auto* action = sortByMenu->addAction(pair.first); action->setCheckable(true);
        action->setData(pair.second); sortColumnActionGroup_->addAction(action);
        connect(action, &QAction::triggered, this, [this, column = pair.second] { applySortColumnFromMenu(column); });
    }
    sortByMenu->addSeparator();

    sortOrderActionGroup_ = new QActionGroup(this);
    sortOrderActionGroup_->setExclusive(true);

    sortAscendingAct_ = new QAction(QStringLiteral("Ascending"), this);
    sortAscendingAct_->setCheckable(true);
    sortAscendingAct_->setStatusTip(QStringLiteral("Sort results in ascending order"));
    sortOrderActionGroup_->addAction(sortAscendingAct_);
    sortByMenu->addAction(sortAscendingAct_);
    connect(sortAscendingAct_, &QAction::triggered, this, [this]() {
        applySortOrderFromMenu(Qt::AscendingOrder);
    });

    sortDescendingAct_ = new QAction(QStringLiteral("Descending"), this);
    sortDescendingAct_->setCheckable(true);
    sortDescendingAct_->setStatusTip(QStringLiteral("Sort results in descending order"));
    sortOrderActionGroup_->addAction(sortDescendingAct_);
    sortByMenu->addAction(sortDescendingAct_);
    connect(sortDescendingAct_, &QAction::triggered, this, [this]() {
        applySortOrderFromMenu(Qt::DescendingOrder);
    });

    // Search Menu
    searchMenu_ = menuBar()->addMenu(QStringLiteral("Search"));
    searchMenu_->addAction(matchCaseAct_);
    searchMenu_->addAction(matchWholeWordAct_);
    searchMenu_->addAction(matchPathAct_);
    searchMenu_->addAction(ignoreAccentsAct_);
    searchMenu_->addAction(searchContentAct_);
    searchMenu_->addAction(regexAct_);
    searchMenu_->addSeparator();
    searchMenu_->addAction(showHiddenAct_);
    searchMenu_->addAction(showSystemAct_);
    searchMenu_->addSeparator();
    searchMenu_->addAction(searchHistoryAct);
    searchMenu_->addAction(resetSearchAct);
    updateSearchMenuTitle();

    // Filter Menu
    filterMenu_ = menuBar()->addMenu(QStringLiteral("Filter"));
    rebuildFilterMenu();

    bookmarksMenu_ = menuBar()->addMenu("Bookmarks");
    connect(bookmarksMenu_, &QMenu::aboutToShow, this, &MainWindow::rebuildBookmarksMenu);
    rebuildBookmarksMenu();

    // Index Menu
    indexMenu_ = menuBar()->addMenu(QStringLiteral("Index"));
    indexMenu_->addAction(refreshIndexesAct);
    indexMenu_->addAction(refreshStaleIndexesAct_);
    refreshIndexMenu_ = indexMenu_->addMenu(
        QIcon::fromTheme(QStringLiteral("view-refresh")),
        QStringLiteral("Refresh Index")
    );
    indexMenu_->addAction(manageIndexesAct);
    indexMenu_->addSeparator();
    indexMenu_->addAction(autoRefreshLiveUpdatesAct_);
    rebuildIndexMenu();

    // Settings Menu
    auto* settingsMenu = menuBar()->addMenu(QStringLiteral("Settings"));
    settingsMenu->addAction(configureAct);

    // Help Menu
    auto* helpMenu = menuBar()->addMenu("Help");
#ifdef KERYTHING_ENABLE_MEMORY_STATS
    helpMenu->addAction(memoryStatsAct);
    helpMenu->addAction(searchBenchmarkAct);
    helpMenu->addSeparator();
#endif
    // The dialog itself is built only when this is first triggered.
    auto* searchSyntaxAct = new QAction(QIcon::fromTheme(QStringLiteral("help-contents")),
                                        QStringLiteral("Search Syntax && Shortcuts"), this);
    connect(searchSyntaxAct, &QAction::triggered, this, &MainWindow::showSearchSyntaxHelp);
    helpMenu->addAction(searchSyntaxAct);
    helpMenu->addSeparator();
    helpMenu->addAction(aboutAct);
    // ---------------------

    if (controller_) {
        connect(controller_, &AppController::searchFiltersChanged, this, [this]() {
            rebuildFilterMenu();
            rebuildFilterDropdown();
            updateSearch(searchLine_->text());
        });

        connect(controller_, &AppController::autoRefreshResultsForLiveUpdatesChanged,
                this, [this](bool enabled) {
                    if (!autoRefreshLiveUpdatesAct_) {
                        return;
                    }

                    const QSignalBlocker blocker(autoRefreshLiveUpdatesAct_);
                    autoRefreshLiveUpdatesAct_->setChecked(enabled);
                });

        connect(controller_, &AppController::showFiltersDropdownChanged,
                this, [this](bool enabled) {
                    setFiltersDropdownVisible(enabled);
                });

        connect(controller_, &AppController::indexesChanged,
                this, [this]() {
                    indexPolicy_.reset();
                    rebuildIndexMenu();
                    syncIndexVisibilityActions();
                });
    }

    updateActionStates();

    // Handle double-click on item in table view to open file
    connect(tableView_, &SearchResultTableView::doubleClicked, this, &MainWindow::openFile);

    // Initialize initial search chip/menu state
    rebuildFilterDropdown();
    updateSearchOptionChips();
    updateSearchMenuTitle();

    if (initialState) {
        applyNewWindowState(*initialState);
    } else {
        const auto state = saved.windowState();
        // Restore geometry through Qt so maximized/fullscreen state and moved
        // or removed monitors are handled along with the normal window rect.
        restoreGeometry(state.geometry);
        restoreColumnState(state.columns);
        gridView_->setThumbnailSize(state.thumbnailSize);
        setGridView(state.grid);
        const int defaultSortColumn = SearchResultColumn::isIndexSortable(state.sortColumn)
            ? state.sortColumn : int(SearchResultColumn::Name);
        const Qt::SortOrder defaultSortOrder = state.sortOrder;

        tableView_->horizontalHeader()->setSortIndicator(defaultSortColumn, defaultSortOrder);
        lastSortSection_ = defaultSortColumn;
        ensureSortableSortColumn();
        gridView_->setSortState(tableView_->horizontalHeader()->sortIndicatorSection(),
                                tableView_->horizontalHeader()->sortIndicatorOrder());
        syncSortMenuActions();


        updateSearch(QString());
    }
}

MainWindow::~MainWindow()
{
    stopSearches();
}

void MainWindow::stopSearches()
{
    if (searchCancelled_) searchCancelled_->store(true, std::memory_order_relaxed);
    for (auto& future : searchFutures_) future.waitForFinished();
    searchFutures_.clear();
}

void MainWindow::updateSearch(const QString &text, bool live) {
    if (model_) {
        const QString regexHighlightPattern = regexEnabled_
            ? regexHighlightPatternForSearchText(
                text,
                controller_ ? controller_->searchFilters() : std::vector<SearchFilterPreference>{}
            )
            : QString();

        const QStringList highlightTerms =
            regexEnabled_
                ? (regexHighlightPattern.isEmpty()
                    ? QStringList{}
                    : QStringList{ regexHighlightPattern })
                : highlightTermsForSearchText(text);

        model_->setSearchHighlightTerms(
            highlightTerms,
            controller_ && controller_->showHighlightedSearchTerms(),
            matchCaseEnabled_,
            matchWholeWordEnabled_,
            regexEnabled_
        );
    }

    if (!controller_ || !controller_->indexController() || !model_) return;
    if (searchCancelled_) searchCancelled_->store(true, std::memory_order_relaxed);
    const auto cancelled = searchCancelled_ = std::make_shared<std::atomic_bool>(false);
    const quint64 generation = ++searchGeneration_;

    QString rawEffectiveQuery = text;
    if (!activeKind_.isEmpty()) rawEffectiveQuery = "<" + (text.trimmed().isEmpty() ? QString("*.*") : text) + "> " + activeKind_ + ":";
    if (!activeSearchFilter_.isEmpty()) {
        if (!rawEffectiveQuery.trimmed().isEmpty()) rawEffectiveQuery += QLatin1Char(' ');
        rawEffectiveQuery += "<"+activeSearchFilter_+">";
    }
    const bool structuredRegex = regexEnabled_ && (!activeKind_.isEmpty() || !activeSearchFilter_.isEmpty());
    if (structuredRegex) {
        auto pattern = text;
        pattern.replace("\\", "\\\\"); pattern.replace("\"", "\\\"");
        rawEffectiveQuery = "regex:\"" + pattern + "\"";
        if (!activeKind_.isEmpty()) rawEffectiveQuery += " " + activeKind_ + ":";
        if (!activeSearchFilter_.isEmpty()) rawEffectiveQuery += " <" + activeSearchFilter_ + ">";
    }
    const auto query = (regexEnabled_ && !structuredRegex ? text : rawEffectiveQuery).toStdString();
    IndexController::SearchOptions options{
        .matchCase = matchCaseEnabled_,
        .matchWholeWord = matchWholeWordEnabled_,
        .useRegex = regexEnabled_ && !structuredRegex,
        .matchPath = matchPathEnabled_,
        .ignoreAccents = ignoreAccentsEnabled_
    };
    // The menu action mirrors the saved "searchContent" option for this window.
    options.searchContent = searchContentAct_ ? searchContentAct_->isChecked() : Preferences().searchOption("searchContent");
    if (!indexPolicy_) indexPolicy_ = Preferences().indexPolicy();
    const auto& policy = *indexPolicy_;
    options.includeHidden = policy.includeHidden;
    options.includeSystem = policy.includeSystem;
    options.excludedFolders = policy.excludedFolders;
    options.systemFolders = policy.systemFolders;
    for (const auto &filter : controller_->searchFilters())
        if (!filter.macro.isEmpty()) options.macros[filter.macro.toCaseFolded().toStdString()] = filter.query.toStdString();
    const int sortColumn = tableView_->horizontalHeader()->sortIndicatorSection();
    const auto sortOrder = tableView_->horizontalHeader()->sortIndicatorOrder();
    auto* indexController = controller_->indexController();
    const auto previous = live ? model_->searchResultSet() : IndexController::SearchResultPtr{};
    const auto started = std::chrono::steady_clock::now();
    auto* watcher = new QFutureWatcher<IndexController::SearchResultPtr>(this);
    connect(watcher, &QFutureWatcher<IndexController::SearchResultPtr>::finished,
        this, [this, watcher, generation, cancelled, started] {
            const auto results = watcher->result();
            watcher->deleteLater();
            std::erase_if(searchFutures_, [](const auto& future) { return future.isFinished(); });
            if (generation != searchGeneration_ || cancelled->load(std::memory_order_relaxed)) return;
            if (shouldDeferLiveRefresh()) { markLiveStructuralRefreshDirty(); return; }
            if(results && !results->incremental)++fullSearchRuns_;
            const auto selectedHandles = captureSelectedRecordHandles();
            const auto currentHandle = captureCurrentRecordHandle();
            auto* view = resultsStack_->currentWidget() == gridView_ ? static_cast<QAbstractItemView*>(gridView_) : tableView_;
            const int vertical = view->verticalScrollBar()->value();
            const int horizontal = view->horizontalScrollBar()->value();
            const auto anchor = view->indexAt(QPoint(1,1));
            const auto anchorHandle = model_->recordIdentityForRow(anchor.row());
            const int anchorTop = anchor.isValid() ? view->visualRect(anchor).top() : 0;
            model_->setSearchResultSet(results);
            if (results && results->errorText) {
                resultStatusValid_ = false;
                statusBar()->showMessage(QStringLiteral("Invalid regex: %1").arg(*results->errorText));
                return;
            }
            restoreSelectedRecordHandles(selectedHandles, currentHandle);
            view->doItemsLayout();
            int restoredVertical = vertical;
            if (anchorHandle) {
                const int row = model_->rowForIdentity(*anchorHandle);
                if (row >= 0) restoredVertical = view->verticalScrollBar()->value() + view->visualRect(model_->index(row,0)).top() - anchorTop;
            }
            view->verticalScrollBar()->setValue(restoredVertical);
            view->horizontalScrollBar()->setValue(horizontal);
            lastSearchElapsedMs_ = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - started).count();
            resultStatusValid_ = true;
            updateResultStatus();
        });
    std::erase_if(searchFutures_, [](const auto& future) { return future.isFinished(); });
    auto future = QtConcurrent::run([indexController, query, options, sortColumn, sortOrder, cancelled, previous] {
        return indexController->searchSorted(query, options, sortColumn, sortOrder, cancelled, previous);
    });
    searchFutures_.push_back(future);
    watcher->setFuture(future);
}

int MainWindow::hoveredRow() const {
    return hoveredRow_;
}

int MainWindow::resultCount() const
{
    return model_ ? model_->rowCount() : 0;
}

MainWindow::NewWindowState MainWindow::newWindowState() const
{
    const auto* header = tableView_ ? tableView_->horizontalHeader() : nullptr;

    std::vector<int> columnWidths;
    columnWidths.reserve(SearchResultColumn::Count);

    for (int column = 0; column < SearchResultColumn::Count; ++column) {
        columnWidths.push_back(tableView_ ? tableView_->columnWidth(column) : 0);
    }

    return NewWindowState{
        .activeSearchFilterId = activeSearchFilterId_,
        .activeSearchFilterName = activeSearchFilterName_,
        .activeSearchFilter = activeSearchFilter_,
        .searchText = searchLine_ ? searchLine_->text() : QString(),
        .windowSize = size(),
        .columnWidths = std::move(columnWidths),
        .columnState = header ? header->saveState() : QByteArray(),
        .sortColumn = header ? header->sortIndicatorSection() : SearchResultColumn::Name,
        .sortOrder = header ? header->sortIndicatorOrder() : Qt::AscendingOrder,
        .matchCaseEnabled = matchCaseEnabled_,
        .matchWholeWordEnabled = matchWholeWordEnabled_,
        .regexEnabled = regexEnabled_,
        .matchPathEnabled = matchPathEnabled_,
        .ignoreAccentsEnabled = ignoreAccentsEnabled_,
        .kind = activeKind_,
        .grid = resultsStack_->currentWidget() == gridView_,
        .thumbnailSize = gridView_->thumbnailSize(),
    };
}

void MainWindow::applyNewWindowState(const NewWindowState& state)
{
    activeSearchFilterId_ = state.activeSearchFilterId;
    activeSearchFilterName_ = state.activeSearchFilterName;
    activeSearchFilter_ = state.activeSearchFilter;

    matchCaseEnabled_ = state.matchCaseEnabled;
    matchWholeWordEnabled_ = state.matchWholeWordEnabled;
    regexEnabled_ = state.regexEnabled;
    matchPathEnabled_ = state.matchPathEnabled;
    ignoreAccentsEnabled_ = state.ignoreAccentsEnabled;
    if (matchPathAct_) { QSignalBlocker block(matchPathAct_); matchPathAct_->setChecked(matchPathEnabled_); }
    if (ignoreAccentsAct_) { QSignalBlocker block(ignoreAccentsAct_); ignoreAccentsAct_->setChecked(ignoreAccentsEnabled_); }

    activeKind_ = state.kind;
    for (auto* button : kindButtons_) button->setChecked(button->property("kind").toString() == activeKind_);
    gridView_->setThumbnailSize(state.thumbnailSize);
    setGridView(state.grid);

    if (matchCaseAct_) {
        const QSignalBlocker blocker(matchCaseAct_);
        matchCaseAct_->setChecked(matchCaseEnabled_);
    }

    if (matchWholeWordAct_) {
        const QSignalBlocker blocker(matchWholeWordAct_);
        matchWholeWordAct_->setChecked(matchWholeWordEnabled_);
        matchWholeWordAct_->setEnabled(!regexEnabled_);
        matchWholeWordAct_->setStatusTip(
            regexEnabled_
                ? QStringLiteral("Match Whole Word is unavailable while Regex is enabled")
                : QStringLiteral("Match complete words in file names")
        );
    }

    if (regexAct_) {
        const QSignalBlocker blocker(regexAct_);
        regexAct_->setChecked(regexEnabled_);
    }

    rebuildFilterMenu();
    syncFilterDropdownSelection();
    updateSearchOptionChips();
    updateSearchMenuTitle();
    updateSearchLineFilterHint();

    if (tableView_ && tableView_->horizontalHeader()) {
        // Header state includes its sort indicator; restore the carried layout
        // before applying the independently selected new-window sort policy.
        restoreColumnState(state.columnState);
        const int sortColumn = SearchResultColumn::isIndexSortable(state.sortColumn)
            ? state.sortColumn : int(SearchResultColumn::Name);
        tableView_->horizontalHeader()->setSortIndicator(sortColumn, state.sortOrder);
        lastSortSection_ = sortColumn;
        ensureSortableSortColumn();
        gridView_->setSortState(tableView_->horizontalHeader()->sortIndicatorSection(),
                                tableView_->horizontalHeader()->sortIndicatorOrder());
        syncSortMenuActions();

        if (static_cast<int>(state.columnWidths.size()) == SearchResultColumn::Count) {
            for (int column = 0; column < SearchResultColumn::Count; ++column) {
                if (state.columnWidths[column] > 0) {
                    tableView_->setColumnWidth(column, state.columnWidths[column]);
                }
            }
        }
    }

    if (!searchLine_) {
        updateSearch(QString());
        return;
    }

    if (searchLine_->text() == state.searchText) {
        updateSearch(state.searchText);
    } else {
        searchLine_->setText(state.searchText);
    }
}

int MainWindow::preferredLiveRefreshIntervalMs() const
{
    const int rows = resultCount();

    if (rows >= 2'000'000) {
        return 2000;
    }

    if (rows >= 1'000'000) {
        return 1500;
    }

    return 1000;
}

bool MainWindow::shouldDeferLiveRefresh() const
{
    if (!contextRows_.empty() || QApplication::activeModalWidget() || QApplication::activePopupWidget()) return true;
    for(auto* view : {static_cast<QAbstractItemView*>(tableView_),static_cast<QAbstractItemView*>(gridView_)})
        if(view)for(auto* editor:view->findChildren<QLineEdit*>())if(editor->isVisible())return true;
    if (!isVisible() ||
        isMinimized() ||
        windowState().testFlag(Qt::WindowMinimized)) {
        return true;
    }

    const QWindow* nativeWindow = windowHandle();

    if (!nativeWindow) {
        return false;
    }

    const QWindow::Visibility visibility = nativeWindow->visibility();

    if (visibility == QWindow::Hidden ||
        visibility == QWindow::Minimized) {
        return true;
    }

    return !nativeWindow->isExposed();
}

void MainWindow::refresh() {
    if (shouldDeferLiveRefresh()) {
        markLiveStructuralRefreshDirty();
        return;
    }

    liveStructuralRefreshDirty_ = false;
    liveMetadataRefreshDirty_ = false;

    updateSearch(searchLine_->text(),true);
}

void MainWindow::refreshLiveMetadata()
{
    if (shouldDeferLiveRefresh()) { markLiveMetadataRefreshDirty(); return; }
    liveMetadataRefreshDirty_ = false;
    updateSearch(searchLine_->text(),true);
}

void MainWindow::refreshSearchHighlighting()
{
    if (!model_ || !searchLine_) {
        return;
    }

    const QString searchText = searchLine_->text();
    const QString regexHighlightPattern = regexEnabled_
        ? regexHighlightPatternForSearchText(
            searchText,
            controller_ ? controller_->searchFilters() : std::vector<SearchFilterPreference>{}
        )
        : QString();

    const QStringList highlightTerms =
        regexEnabled_
            ? (regexHighlightPattern.isEmpty()
                ? QStringList{}
                : QStringList{ regexHighlightPattern })
            : highlightTermsForSearchText(searchText);

    model_->setSearchHighlightTerms(
        highlightTerms,
        controller_ && controller_->showHighlightedSearchTerms(),
        matchCaseEnabled_,
        matchWholeWordEnabled_,
        regexEnabled_
    );

    if (tableView_ && tableView_->viewport()) {
        tableView_->viewport()->update();
    }
}

void MainWindow::markLiveStructuralRefreshDirty()
{
    liveStructuralRefreshDirty_ = true;
}

void MainWindow::markLiveMetadataRefreshDirty()
{
    liveMetadataRefreshDirty_ = true;
}

void MainWindow::trimSortScratch()
{
    if (model_) {
        model_->trimSortScratch();
    }
}

void MainWindow::resetSearchStateAndFocus()
{
    activeSearchFilterId_.clear();
    activeSearchFilterName_.clear();
    activeSearchFilter_.clear();
    activeKind_.clear();
    for (auto* b : kindButtons_) b->setChecked(false);

    matchPathEnabled_ = false; ignoreAccentsEnabled_ = false;
    if (matchPathAct_) { QSignalBlocker b(matchPathAct_); matchPathAct_->setChecked(false); }
    if (ignoreAccentsAct_) { QSignalBlocker b(ignoreAccentsAct_); ignoreAccentsAct_->setChecked(false); }
    if (searchContentAct_) { QSignalBlocker b(searchContentAct_); searchContentAct_->setChecked(false); }
    {
        Preferences preferences;
        const Preferences::Batch batch(preferences);
        for (const auto &key : {"matchCase","wholeWord","regex","matchPath","ignoreAccents","searchContent"})
            preferences.setSearchOption(key, false);
    }
    matchCaseEnabled_ = false;
    matchWholeWordEnabled_ = false;
    regexEnabled_ = false;

    if (matchCaseAct_) {
        const QSignalBlocker blocker(matchCaseAct_);
        matchCaseAct_->setChecked(false);
    }

    if (matchWholeWordAct_) {
        const QSignalBlocker blocker(matchWholeWordAct_);
        matchWholeWordAct_->setChecked(false);
        matchWholeWordAct_->setEnabled(true);
        matchWholeWordAct_->setStatusTip(QStringLiteral("Match complete words in file names"));
    }

    if (regexAct_) {
        const QSignalBlocker blocker(regexAct_);
        regexAct_->setChecked(false);
    }

    rebuildFilterMenu();
    syncFilterDropdownSelection();
    updateSearchOptionChips();
    updateSearchMenuTitle();
    updateSearchLineFilterHint();

    if (!searchLine_) {
        updateSearch(QString());
        return;
    }

    if (searchLine_->text().isEmpty()) {
        updateSearch(QString());
    } else {
        searchLine_->clear();
    }

    searchLine_->setFocus();
    showTemporaryStatus(QStringLiteral("Search reset"), 2500);
}

void MainWindow::openNewWindowFromThisWindow()
{
    if (controller_) {
        controller_->openNewWindow(this);
    }
}

bool MainWindow::event(QEvent* event)
{
    const bool handled = QMainWindow::event(event);

    switch (event->type()) {
        case QEvent::Show:
        case QEvent::WindowActivate:
        case QEvent::Expose:
            refreshDirtyLiveUpdatesIfNeeded();
            break;

        default:
            break;
    }

    return handled;
}

void MainWindow::changeEvent(QEvent* event)
{
    QMainWindow::changeEvent(event);

    if ((event->type() == QEvent::PaletteChange || event->type() == QEvent::ApplicationPaletteChange) && filterDropdown_) {
        // The "Manage Filters..." hint stores a brush; follow live light/dark switches.
        // The window's palette is already the new one here; the dropdown (a child)
        // only receives its own PaletteChange after this, so it still has the old one.
        const QBrush hint = palette().brush(QPalette::PlaceholderText);
        for (int i = 0; i < filterDropdown_->count(); ++i)
            if (filterDropdown_->itemData(i, FilterDropdownKindRole).toInt() == FilterDropdownKindManageFilters)
                filterDropdown_->setItemData(i, hint, Qt::ForegroundRole);
    }

    if (event->type() != QEvent::WindowStateChange) {
        return;
    }

    refreshDirtyLiveUpdatesIfNeeded();
}

void MainWindow::saveWindowPreferences() const
{
    Preferences preferences;
    saveWindowPreferences(preferences);
}

void MainWindow::saveWindowPreferences(Preferences& preferences) const
{
    const Preferences::Batch batch(preferences); // one flush for all of these
    const auto* header = tableView_->horizontalHeader();
    preferences.saveWindowState({saveGeometry(), header->saveState(),
        header->sortIndicatorSection(), header->sortIndicatorOrder(),
        resultsStack_->currentWidget() == gridView_, gridView_->thumbnailSize()});
    // Options may have been applied by a bookmark or a carried window state,
    // not just their menu actions. Search text, kind and filter stay transient.
    preferences.setSearchOption("matchCase", matchCaseEnabled_);
    preferences.setSearchOption("wholeWord", matchWholeWordEnabled_);
    preferences.setSearchOption("regex", regexEnabled_);
    preferences.setSearchOption("matchPath", matchPathEnabled_);
    preferences.setSearchOption("ignoreAccents", ignoreAccentsEnabled_);
    if (searchContentAct_) preferences.setSearchOption("searchContent", searchContentAct_->isChecked());
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    // Closing the last window quits, and the quit saves this window (last,
    // so its state wins) together with any others in one settings flush.
    if (!controller_ || !controller_->closeSearchWindow(this)) {
        saveWindowPreferences();
    }

    QMainWindow::closeEvent(event);
}

void MainWindow::rebuildFilterMenu()
{
    if (!filterMenu_) {
        return;
    }

    filterMenu_->clear();

    auto* filterActionGroup = new QActionGroup(filterMenu_);
    filterActionGroup->setExclusive(true);

    auto* allFilterAction = new QAction(QStringLiteral("All"), filterMenu_);
    allFilterAction->setCheckable(true);
    allFilterAction->setChecked(activeSearchFilterId_.isEmpty());
    filterActionGroup->addAction(allFilterAction);
    filterMenu_->addAction(allFilterAction);

    connect(allFilterAction, &QAction::triggered, this, [this]() {
        applySearchFilter(QString(), QString(), QString());
    });

    auto* foldersFilterAction = new QAction(QStringLiteral("Folders"), filterMenu_);
    foldersFilterAction->setCheckable(true);
    foldersFilterAction->setStatusTip(QStringLiteral("folder:"));
    foldersFilterAction->setToolTip(QStringLiteral("folder:"));
    foldersFilterAction->setChecked(activeSearchFilterId_ == QStringLiteral("builtin-folders"));
    filterActionGroup->addAction(foldersFilterAction);
    filterMenu_->addAction(foldersFilterAction);

    connect(foldersFilterAction, &QAction::triggered, this, [this]() {
        applySearchFilter(
            QStringLiteral("builtin-folders"),
            QStringLiteral("Folders"),
            QStringLiteral("folder:")
        );
    });

    auto* filesFilterAction = new QAction(QStringLiteral("Files"), filterMenu_);
    filesFilterAction->setCheckable(true);
    filesFilterAction->setStatusTip(QStringLiteral("files:"));
    filesFilterAction->setToolTip(QStringLiteral("files:"));
    filesFilterAction->setChecked(activeSearchFilterId_ == QStringLiteral("builtin-files"));
    filterActionGroup->addAction(filesFilterAction);
    filterMenu_->addAction(filesFilterAction);

    connect(filesFilterAction, &QAction::triggered, this, [this]() {
        applySearchFilter(
            QStringLiteral("builtin-files"),
            QStringLiteral("Files"),
            QStringLiteral("files:")
        );
    });

    filterMenu_->addSeparator();

    bool activeFilterStillExists =
        activeSearchFilterId_.isEmpty() ||
        activeSearchFilterId_ == QStringLiteral("builtin-folders") ||
        activeSearchFilterId_ == QStringLiteral("builtin-files");

    const std::vector<SearchFilterPreference> filters =
        controller_ ? controller_->searchFilters() : std::vector<SearchFilterPreference>{};

    for (const SearchFilterPreference& filter : filters) {
        auto* filterAction = new QAction(menuTextFromUserText(filter.name), filterMenu_);
        filterAction->setCheckable(true);

        const QString macroTip = filter.macro.trimmed().isEmpty()
            ? QString()
            : QStringLiteral("\nMacro: %1:").arg(filter.macro.trimmed());

        filterAction->setStatusTip(filter.query + macroTip);
        filterAction->setToolTip(filter.query + macroTip);

        if (filter.id == activeSearchFilterId_) {
            filterAction->setChecked(true);
            activeSearchFilterName_ = filter.name;
            activeSearchFilter_ = filter.query;
            activeFilterStillExists = true;
        }

        filterActionGroup->addAction(filterAction);
        filterMenu_->addAction(filterAction);

        connect(filterAction, &QAction::triggered, this, [this, filter]() {
            applySearchFilter(filter.id, filter.name, filter.query);
        });
    }

    if (!activeFilterStillExists) {
        activeSearchFilterId_.clear();
        activeSearchFilterName_.clear();
        activeSearchFilter_.clear();
        allFilterAction->setChecked(true);
    }

    filterMenu_->addSeparator();

    saveSearchFilterAction_ = new QAction(
        QStringLiteral("Save Current Search as Filter..."),
        filterMenu_
    );
    saveSearchFilterAction_->setEnabled(searchLine_ && !searchLine_->text().trimmed().isEmpty());
    connect(saveSearchFilterAction_, &QAction::triggered, this, [this]() {
        if (!controller_ || !searchLine_) {
            return;
        }

        SaveSearchFilterDialog dialog(
            searchLine_->text(),
            controller_->searchFilters(),
            this
        );

        if (dialog.exec() == QDialog::Accepted) {
            controller_->addSearchFilter(dialog.searchFilter());
        }
    });
    filterMenu_->addAction(saveSearchFilterAction_);

    auto* manageFiltersAction = new QAction(QStringLiteral("Manage Filters..."), filterMenu_);
    connect(manageFiltersAction, &QAction::triggered, this, [this]() {
        if (controller_) {
            controller_->showPreferencesDialog(PreferencesDialogPage::Filters);
        }
    });
    filterMenu_->addAction(manageFiltersAction);

    updateSearchLineFilterHint();
    rebuildFilterDropdown();
}

void MainWindow::rebuildFilterDropdown()
{
    if (!filterDropdown_) {
        return;
    }

    const QSignalBlocker blocker(filterDropdown_);

    filterDropdown_->clear();

    filterDropdown_->addItem(QStringLiteral("All"));
    filterDropdown_->setItemData(0, QString(), FilterDropdownIdRole);
    filterDropdown_->setItemData(0, QString(), FilterDropdownNameRole);
    filterDropdown_->setItemData(0, QString(), FilterDropdownQueryRole);
    filterDropdown_->setItemData(0, FilterDropdownKindFilter, FilterDropdownKindRole);

    filterDropdown_->addItem(QStringLiteral("Folders"));
    filterDropdown_->setItemData(1, QStringLiteral("builtin-folders"), FilterDropdownIdRole);
    filterDropdown_->setItemData(1, QStringLiteral("Folders"), FilterDropdownNameRole);
    filterDropdown_->setItemData(1, QStringLiteral("folder:"), FilterDropdownQueryRole);
    filterDropdown_->setItemData(1, QStringLiteral("folder:"), Qt::ToolTipRole);
    filterDropdown_->setItemData(1, FilterDropdownKindFilter, FilterDropdownKindRole);

    filterDropdown_->addItem(QStringLiteral("Files"));
    filterDropdown_->setItemData(2, QStringLiteral("builtin-files"), FilterDropdownIdRole);
    filterDropdown_->setItemData(2, QStringLiteral("Files"), FilterDropdownNameRole);
    filterDropdown_->setItemData(2, QStringLiteral("files:"), FilterDropdownQueryRole);
    filterDropdown_->setItemData(2, QStringLiteral("files:"), Qt::ToolTipRole);
    filterDropdown_->setItemData(2, FilterDropdownKindFilter, FilterDropdownKindRole);

    const std::vector<SearchFilterPreference> filters =
        controller_ ? controller_->searchFilters() : std::vector<SearchFilterPreference>{};

    for (const SearchFilterPreference& filter : filters) {
        filterDropdown_->addItem(filter.name);

        const QString macroTip = filter.macro.trimmed().isEmpty()
            ? filter.query
            : QStringLiteral("%1\nMacro: %2:").arg(filter.query, filter.macro.trimmed());

        const int index = filterDropdown_->count() - 1;
        filterDropdown_->setItemData(index, filter.id, FilterDropdownIdRole);
        filterDropdown_->setItemData(index, filter.name, FilterDropdownNameRole);
        filterDropdown_->setItemData(index, filter.query, FilterDropdownQueryRole);
        filterDropdown_->setItemData(index, macroTip, Qt::ToolTipRole);
        filterDropdown_->setItemData(index, FilterDropdownKindFilter, FilterDropdownKindRole);
    }

    filterDropdown_->addItem(QStringLiteral("  Manage Filters..."));

    const int manageIndex = filterDropdown_->count() - 1;
    filterDropdown_->setItemData(manageIndex, FilterDropdownKindManageFilters, FilterDropdownKindRole);
    filterDropdown_->setItemData(
        manageIndex,
        QStringLiteral("Open the Filters page in Preferences"),
        Qt::ToolTipRole
    );

    QFont manageFont = filterDropdown_->font();
    manageFont.setItalic(true);
    filterDropdown_->setItemData(manageIndex, manageFont, Qt::FontRole);
    filterDropdown_->setItemData(
        manageIndex,
        filterDropdown_->palette().brush(QPalette::PlaceholderText),
        Qt::ForegroundRole
    );

    syncFilterDropdownSelection();
}

void MainWindow::setFiltersDropdownVisible(bool visible)
{
    if (showFiltersDropdownAct_ && showFiltersDropdownAct_->isChecked() != visible) {
        const QSignalBlocker blocker(showFiltersDropdownAct_);
        showFiltersDropdownAct_->setChecked(visible);
    }

    if (filterDropdown_) {
        filterDropdown_->setVisible(visible);
    }
}

void MainWindow::syncFilterDropdownSelection()
{
    if (!filterDropdown_) {
        return;
    }

    for (int index = 0; index < filterDropdown_->count(); ++index) {
        if (filterDropdown_->itemData(index, FilterDropdownIdRole).toString() == activeSearchFilterId_) {
            filterDropdown_->setCurrentIndex(index);
            return;
        }
    }

    filterDropdown_->setCurrentIndex(0);
}

void MainWindow::applySearchFilter(const QString& filterId, const QString& filterName, const QString& queryFragment)
{
    activeSearchFilterId_ = filterId;
    activeSearchFilterName_ = filterName;
    activeSearchFilter_ = queryFragment;
    rebuildFilterMenu();
    syncFilterDropdownSelection();
    updateSearch(searchLine_->text());

    if (queryFragment.isEmpty()) {
        showTemporaryStatus(QStringLiteral("Filter cleared"), 2500);
    } else {
        showTemporaryStatus(QStringLiteral("Filter applied: %1").arg(filterName), 3500);
    }
}

void MainWindow::updateSearchLineFilterHint()
{
    if (!searchLine_) {
        return;
    }

    if (activeSearchFilter_.isEmpty()) {
        searchLine_->setPlaceholderText(
            regexEnabled_
                ? QStringLiteral("Search with regex...")
                : QStringLiteral("Search...")
        );
        searchLine_->setToolTip(
            regexEnabled_
                ? QStringLiteral(
                    "Search indexed file names using RE2 regular expressions.\n"
                    "The Match Case option controls regex case sensitivity.\n\n"
                    "Examples:\n"
                    "  \\.cpp$                  files ending in .cpp\n"
                    "  screenshot[0-9]{4}      screenshot followed by four digits\n"
                    "  holiday\\.(png|jpg)$     holiday image files\n"
                    "  .*(draft|final)\\.pdf$   draft or final PDFs\n\n"
                    "Filters such as files:, folders:, ext:mp4, ext:wav;mp3, or a custom filter macro such as audio: can still be used.\n\n"
                    "Help > Search Syntax & Shortcuts lists everything."
                )
                : QStringLiteral(
                    "Search indexed file names (anywhere in the name).\n\n"
                    "  a b          both (space = AND)\n"
                    "  a|b          either (OR)\n"
                    "  !a           not containing a (NOT)\n"
                    "  <a|b> c      group with < >\n"
                    "  \"a b\"        exact phrase; \\\" is a literal quote\n"
                    "  *.mkv  a?c   wildcards match the whole name\n"
                    "  /mnt/x/**/*.jpg   a / matches the full path; ** crosses folders\n\n"
                    "Functions:\n"
                    "  ext:jpg;png  size:>10mb  dm:today  dc:2026-01-01\n"
                    "  attrib:h  parent:/mnt/x/  len:>40  depth:2\n"
                    "  dupe:size (or name, dm)  file:  folder:  content:text\n"
                    "  (content: needs Search > Words Inside Documents)\n\n"
                    "Help > Search Syntax & Shortcuts lists everything."
                )
        );
        updateFilterChip();
        updateFilterMenuTitle();
        return;
    }

    if (activeSearchFilterId_ == QStringLiteral("builtin-folders")) {
        searchLine_->setPlaceholderText(
            regexEnabled_
                ? QStringLiteral("Search folders with regex...")
                : QStringLiteral("Search folders...")
        );
    } else if (activeSearchFilterId_ == QStringLiteral("builtin-files")) {
        searchLine_->setPlaceholderText(
            regexEnabled_
                ? QStringLiteral("Search files with regex...")
                : QStringLiteral("Search files...")
        );
    } else {
        searchLine_->setPlaceholderText(
            regexEnabled_
                ? QStringLiteral("Search files in %1 with regex...").arg(activeSearchFilterName_)
                : QStringLiteral("Search files in %1...").arg(activeSearchFilterName_)
        );
    }

    searchLine_->setToolTip(
        regexEnabled_
            ? QStringLiteral(
                "Active filter: %1\n"
                "Query fragment: %2\n\n"
                "Search text is interpreted as an RE2 regular expression."
            ).arg(
                activeSearchFilterName_,
                activeSearchFilter_
            )
            : QStringLiteral(
                "Active filter: %1\n"
                "Query fragment: %2\n\n"
                "Use double quotes for exact phrases, e.g. \"my holiday\".\n"
                "Use \" \" to search for names containing spaces."
            ).arg(
                activeSearchFilterName_,
                activeSearchFilter_
            )
    );

    updateFilterChip();
    updateFilterMenuTitle();
}

void MainWindow::updateFilterChip()
{
    if (!filterChip_) {
        updateChipSpacing();
        return;
    }

    if (activeSearchFilter_.isEmpty()) {
        filterChip_->hide();
        filterChip_->setText(QString());
        filterChip_->setToolTip(QString());
        filterChip_->setStatusTip(QStringLiteral("No filter is active"));
        updateChipSpacing();
        return;
    }

    filterChip_->setText(QStringLiteral("%1  ×").arg(menuTextFromUserText(activeSearchFilterName_)));
    filterChip_->setToolTip(
        QStringLiteral(
            "Active filter: %1\n"
            "Query fragment: %2\n\n"
            "Click to clear this filter."
        ).arg(
            activeSearchFilterName_,
            activeSearchFilter_
        )
    );
    filterChip_->setStatusTip(QStringLiteral("Click to clear filter: %1").arg(activeSearchFilterName_));
    filterChip_->show();

    updateChipSpacing();
}

void MainWindow::updateFilterMenuTitle()
{
    if (!filterMenu_) {
        return;
    }

    if (activeSearchFilter_.isEmpty()) {
        filterMenu_->setTitle(QStringLiteral("Filter"));
        filterMenu_->menuAction()->setToolTip(QString());
        filterMenu_->menuAction()->setStatusTip(QString());
        return;
    }

    filterMenu_->setTitle(QStringLiteral("Filter ●"));
    filterMenu_->menuAction()->setToolTip(
        QStringLiteral("Active filter: %1").arg(activeSearchFilterName_)
    );
    filterMenu_->menuAction()->setStatusTip(
        QStringLiteral("Active filter: %1").arg(activeSearchFilterName_)
    );
}

void MainWindow::updateSearchOptionChips()
{
    if (matchCaseChip_) {
        if (matchCaseEnabled_) {
            matchCaseChip_->setText(QStringLiteral("Case  ×"));
            matchCaseChip_->setToolTip(
                QStringLiteral(
                    "Search option enabled: Match Case\n\n"
                    "Click to turn off Match Case."
                )
            );
            matchCaseChip_->setStatusTip(QStringLiteral("Click to turn off Match Case"));
            matchCaseChip_->show();
        } else {
            matchCaseChip_->hide();
            matchCaseChip_->setText(QString());
            matchCaseChip_->setToolTip(QString());
            matchCaseChip_->setStatusTip(QStringLiteral("Match Case is off"));
        }
    }

    if (matchWholeWordChip_) {
        if (matchWholeWordEnabled_) {
            matchWholeWordChip_->setText(QStringLiteral("Whole Word  ×"));
            matchWholeWordChip_->setToolTip(
                QStringLiteral(
                    "Search option enabled: Match Whole Word\n\n"
                    "Click to turn off Match Whole Word."
                )
            );
            matchWholeWordChip_->setStatusTip(QStringLiteral("Click to turn off Match Whole Word"));
            matchWholeWordChip_->show();
        } else {
            matchWholeWordChip_->hide();
            matchWholeWordChip_->setText(QString());
            matchWholeWordChip_->setToolTip(QString());
            matchWholeWordChip_->setStatusTip(QStringLiteral("Match Whole Word is off"));
        }
    }

    if (regexChip_) {
        if (regexEnabled_) {
            regexChip_->setText(QStringLiteral("Regex  ×"));
            regexChip_->setToolTip(
                QStringLiteral(
                    "Search option enabled: Regex\n\n"
                    "Click to turn off Regex."
                )
            );
            regexChip_->setStatusTip(QStringLiteral("Click to turn off Regex"));
            regexChip_->show();
        } else {
            regexChip_->hide();
            regexChip_->setText(QString());
            regexChip_->setToolTip(QString());
            regexChip_->setStatusTip(QStringLiteral("Regex is off"));
        }
    }

    // Compact chips for the remaining modifiers: "<label>  ×", hidden when off.
    auto setChip = [](QToolButton* chip, bool active, const QString& label, const QString& optionName) {
        if (!chip) return;
        chip->setVisible(active);
        chip->setText(active ? QStringLiteral("%1  ×").arg(label) : QString());
        chip->setToolTip(active ? QStringLiteral("Search option enabled: %1\n\nClick to turn off %1.").arg(optionName)
                                : QString());
    };
    setChip(matchPathChip_, matchPathEnabled_, QStringLiteral("Path"), QStringLiteral("Match Path"));
    setChip(ignoreAccentsChip_, ignoreAccentsEnabled_, QStringLiteral("Accents"), QStringLiteral("Ignore Accents"));
    setChip(searchContentChip_, searchContentAct_ && searchContentAct_->isChecked(), QStringLiteral("Content"),
            QStringLiteral("Words Inside Documents"));

    if (kindChip_) {
        QString kindLabel = activeKind_;
        for (const auto* button : kindButtons_)
            if (button->property("kind").toString() == activeKind_) kindLabel = button->text();
        kindChip_->setVisible(!activeKind_.isEmpty());
        kindChip_->setText(activeKind_.isEmpty() ? QString() : QStringLiteral("%1  ×").arg(menuTextFromUserText(kindLabel)));
        kindChip_->setToolTip(activeKind_.isEmpty() ? QString()
            : QStringLiteral("Showing only: %1\n\nClick to show all kinds.").arg(kindLabel));
    }

    updateChipSpacing();
}

void MainWindow::updateSearchMenuTitle()
{
    if (!searchMenu_) {
        return;
    }

    QStringList activeOptions;

    if (matchCaseEnabled_) {
        activeOptions << QStringLiteral("Match Case");
    }

    if (matchWholeWordEnabled_) {
        activeOptions << QStringLiteral("Match Whole Word");
    }

    if (regexEnabled_) {
        activeOptions << QStringLiteral("Regex");
    }

    if (matchPathEnabled_) {
        activeOptions << QStringLiteral("Match Path");
    }

    if (ignoreAccentsEnabled_) {
        activeOptions << QStringLiteral("Ignore Accents");
    }

    if (searchContentAct_ && searchContentAct_->isChecked()) {
        activeOptions << QStringLiteral("Words Inside Documents");
    }

    if (activeOptions.isEmpty()) {
        searchMenu_->setTitle(QStringLiteral("Search"));
        searchMenu_->menuAction()->setToolTip(QString());
        searchMenu_->menuAction()->setStatusTip(QString());
        return;
    }

    const QString activeText = activeOptions.join(QStringLiteral(", "));

    searchMenu_->setTitle(QStringLiteral("Search ●"));
    searchMenu_->menuAction()->setToolTip(
        QStringLiteral("Active search options: %1").arg(activeText)
    );
    searchMenu_->menuAction()->setStatusTip(
        QStringLiteral("Active search options: %1").arg(activeText)
    );
}

void MainWindow::updateChipSpacing()
{
    const QList<QToolButton*> chips = {
        matchCaseChip_,
        matchWholeWordChip_,
        regexChip_,
        matchPathChip_,
        ignoreAccentsChip_,
        searchContentChip_,
        kindChip_,
        filterChip_
    };

    const int chipHeight = std::max(
        12,
        (statusLabel_ ? statusLabel_->fontMetrics().height() : fontMetrics().height()) - 2
    );

    bool anyShownChip = false;

    for (QToolButton* chip : chips) {
        if (!chip) {
            continue;
        }

        anyShownChip = anyShownChip || !chip->isHidden();

        chip->setStyleSheet(QStringLiteral(
            "QToolButton {"
            "  background: palette(midlight);"
            "  color: palette(window-text);"
            "  border: 1px solid palette(midlight);"
            "  border-radius: 4px;"
            "  padding: 0px 7px;"
            "  margin-left: 0px;"
            "  margin-right: 0px;"
            "  min-height: %1px;"
            "  max-height: %1px;"
            "}"
            "QToolButton:hover {"
            "  background: palette(midlight);"
            "  color: palette(window-text);"
            "  border: 1px solid palette(highlight);"
            "}"
            "QToolButton:pressed {"
            "  background: palette(alternate-base);"
            "  color: palette(window-text);"
            "  border: 1px solid palette(highlight);"
            "}"
        ).arg(chipHeight));
    }

    if (chipContainer_) {
        chipContainer_->setVisible(anyShownChip);
    }

    statusLabel_->setStyleSheet(
        anyShownChip
            ? QStringLiteral(
                "QLabel {"
                "  margin-right: 0px;"
                "}"
            )
            : QStringLiteral(
                "QLabel {"
                "  margin-right: 6px;"
                "}"
            )
    );
}

void MainWindow::refreshDirtyLiveUpdatesIfNeeded()
{
    if (shouldDeferLiveRefresh()) {
        return;
    }

    if (liveStructuralRefreshDirty_) {
        refresh();
        return;
    }

    if (liveMetadataRefreshDirty_) {
        refreshLiveMetadata();
    }
}

void MainWindow::handleSortSectionClicked(int section)
{
    if (!tableView_ || !model_ || !controller_) {
        return;
    }

    auto* header = tableView_->horizontalHeader();
    if (!header) {
        return;
    }

    if (!SearchResultColumn::isIndexSortable(section)) {
        // The sort indicator guard already put the indicator back.
        syncSortMenuActions();
        return;
    }

    const bool switchedColumn = section != lastSortSection_;
    lastSortSection_ = section;

    if (!switchedColumn) {
        syncSortMenuActions();
        return;
    }

    const bool shouldPreferDescending =
        (section == SearchResultColumn::Size && controller_->sortSizeDescendingFirst()) ||
        (section == SearchResultColumn::DateModified && controller_->sortDateDescendingFirst());

    if (!shouldPreferDescending) {
        syncSortMenuActions();
        return;
    }

    /*
     * Qt's default sorting makes the first click on a newly selected column
     * ascending. For Size and Date Modified, descending is usually the desired
     * initial direction, so correct only that first click after switching columns.
     *
     * Subsequent clicks on the same column are left alone so normal toggling works.
     */
    if (header->sortIndicatorSection() == section &&
        header->sortIndicatorOrder() == Qt::AscendingOrder) {
        header->setSortIndicator(section, Qt::DescendingOrder);
        model_->sort(section, Qt::DescendingOrder);
    }

    syncSortMenuActions();
}

Qt::SortOrder MainWindow::initialSortOrderForColumn(int column) const
{
    if (!controller_) {
        return Qt::AscendingOrder;
    }

    switch (column) {
        case SearchResultColumn::Name:
        case SearchResultColumn::Path:
            return Qt::AscendingOrder;

        case SearchResultColumn::Size:
            return controller_->sortSizeDescendingFirst()
                ? Qt::DescendingOrder
                : Qt::AscendingOrder;

        case SearchResultColumn::DateModified:
            return controller_->sortDateDescendingFirst()
                ? Qt::DescendingOrder
                : Qt::AscendingOrder;

        default:
            return Qt::AscendingOrder;
    }
}

void MainWindow::applySortColumnFromMenu(int column)
{
    if (!tableView_ || !model_) {
        return;
    }

    auto* header = tableView_->horizontalHeader();
    if (!header) {
        return;
    }

    const int currentColumn = header->sortIndicatorSection();
    const Qt::SortOrder currentOrder = header->sortIndicatorOrder();

    const Qt::SortOrder nextOrder =
        currentColumn == column
            ? (currentOrder == Qt::AscendingOrder ? Qt::DescendingOrder : Qt::AscendingOrder)
            : initialSortOrderForColumn(column);

    lastSortSection_ = column;
    header->setSortIndicator(column, nextOrder);
    model_->sort(column, nextOrder);
    syncSortMenuActions();
}

void MainWindow::applySortOrderFromMenu(Qt::SortOrder order)
{
    if (!tableView_ || !model_) {
        return;
    }

    auto* header = tableView_->horizontalHeader();
    if (!header) {
        return;
    }

    const int column = header->sortIndicatorSection();

    lastSortSection_ = column;
    header->setSortIndicator(column, order);
    model_->sort(column, order);
    syncSortMenuActions();
}

void MainWindow::syncSortMenuActions()
{
    if (!tableView_) {
        return;
    }

    auto* header = tableView_->horizontalHeader();
    if (!header) {
        return;
    }

    const int column = header->sortIndicatorSection();
    const Qt::SortOrder order = header->sortIndicatorOrder();

    auto setCheckedBlocked = [](QAction* action, bool checked) {
        if (!action || action->isChecked() == checked) {
            return;
        }

        const QSignalBlocker blocker(action);
        action->setChecked(checked);
    };

    setCheckedBlocked(sortByNameAct_, column == SearchResultColumn::Name);
    setCheckedBlocked(sortByPathAct_, column == SearchResultColumn::Path);
    setCheckedBlocked(sortBySizeAct_, column == SearchResultColumn::Size);
    setCheckedBlocked(sortByDateModifiedAct_, column == SearchResultColumn::DateModified);
    for (auto* action : sortColumnActionGroup_->actions()) if (action->data().isValid()) setCheckedBlocked(action, action->data().toInt() == column);
    setCheckedBlocked(sortAscendingAct_, order == Qt::AscendingOrder);
    setCheckedBlocked(sortDescendingAct_, order == Qt::DescendingOrder);
}

QString MainWindow::refreshIndexMenuText(const IndexSummary& summary)
{
    QString name = summary.displayName.trimmed();

    if (name.isEmpty()) {
        name = summary.label.trimmed();
    }

    if (name.isEmpty()) {
        name = summary.devNode.trimmed();
    }

    if (name.isEmpty()) {
        name = summary.deviceId.trimmed();
    }

    QString filesystem = summary.fsType.trimmed();
    if (filesystem.isEmpty()) {
        filesystem = QStringLiteral("unknown");
    }

    QString mountPoint = summary.primaryMountPoint.trimmed();
    if (mountPoint.size() > 80) {
        mountPoint = QStringLiteral("…") + mountPoint.right(79);
    }

    if (mountPoint.isEmpty()) {
        const QString text = QStringLiteral("%1 (%2)").arg(name, filesystem);
        return summary.stale
            ? QStringLiteral("%1 — %2").arg(text, staleMenuSuffix(summary))
            : text;
    }

    const QString text = QStringLiteral("%1 (%2) %3").arg(name, filesystem, mountPoint);
    return summary.stale
        ? QStringLiteral("%1 — %2").arg(text, staleMenuSuffix(summary))
        : text;
}

void MainWindow::rebuildIndexMenu()
{
    if (refreshStaleIndexesAct_) {
        const bool hasStale = controller_ && controller_->hasStaleIndexes();

        refreshStaleIndexesAct_->setEnabled(hasStale);
        refreshStaleIndexesAct_->setToolTip(
            hasStale
                ? QStringLiteral("Refresh all stale indexes")
                : QStringLiteral("No stale indexes to refresh")
        );
    }

    if (!refreshIndexMenu_) {
        return;
    }

    refreshIndexMenu_->clear();

    const std::vector<IndexSummary> summaries =
        controller_ ? controller_->refreshableIndexSummaries() : std::vector<IndexSummary>{};

    refreshIndexMenu_->setEnabled(!summaries.empty());

    if (summaries.empty()) {
        auto* unavailableAction = refreshIndexMenu_->addAction(QStringLiteral("No refreshable indexes"));
        unavailableAction->setEnabled(false);
        return;
    }

    for (const IndexSummary& summary : summaries) {
        auto* action = refreshIndexMenu_->addAction(refreshIndexMenuText(summary));
        action->setData(summary.deviceId);
        action->setStatusTip(
            summary.stale
                ? QStringLiteral("Refresh this stale index by rescanning its device")
                : QStringLiteral("Refresh this index by rescanning its device")
        );
        action->setToolTip(
            summary.stale
                ? QStringLiteral(
                    "This index may be stale. Refreshing it will rescan the device."
                )
                : QStringLiteral("Refresh this index by rescanning its device.")
        );

        if (summary.stale) {
            action->setIcon(QIcon::fromTheme(
                QStringLiteral("dialog-warning"),
                QIcon::fromTheme(QStringLiteral("emblem-warning"))
            ));
        }

        connect(action, &QAction::triggered, this, [this, deviceId = summary.deviceId]() {
            if (controller_) {
                controller_->refreshIndex(deviceId);
            }
        });
    }
}

void MainWindow::setMatchCaseEnabled(bool enabled)
{
    if (matchCaseEnabled_ == enabled) {
        return;
    }

    matchCaseEnabled_ = enabled;
    Preferences().setSearchOption("matchCase",enabled);

    if (matchCaseAct_ && matchCaseAct_->isChecked() != enabled) {
        const QSignalBlocker blocker(matchCaseAct_);
        matchCaseAct_->setChecked(enabled);
    }

    updateSearchOptionChips();
    updateSearchMenuTitle();
    updateSearch(searchLine_ ? searchLine_->text() : QString());
}

void MainWindow::setMatchWholeWordEnabled(bool enabled)
{
    if (regexEnabled_ && enabled) {
        return;
    }

    if (matchWholeWordEnabled_ == enabled) {
        return;
    }

    matchWholeWordEnabled_ = enabled;
    Preferences().setSearchOption("wholeWord",enabled);

    if (matchWholeWordAct_ && matchWholeWordAct_->isChecked() != enabled) {
        const QSignalBlocker blocker(matchWholeWordAct_);
        matchWholeWordAct_->setChecked(enabled);
    }

    updateSearchOptionChips();
    updateSearchMenuTitle();
    updateSearch(searchLine_ ? searchLine_->text() : QString());
}

void MainWindow::setRegexEnabled(bool enabled)
{
    if (regexEnabled_ == enabled) {
        return;
    }

    regexEnabled_ = enabled;
    Preferences().setSearchOption("regex",enabled);

    if (regexAct_ && regexAct_->isChecked() != enabled) {
        const QSignalBlocker blocker(regexAct_);
        regexAct_->setChecked(enabled);
    }

    if (regexEnabled_ && matchWholeWordEnabled_) {
        matchWholeWordEnabled_ = false;
        Preferences().setSearchOption("wholeWord", false);

        if (matchWholeWordAct_) {
            const QSignalBlocker blocker(matchWholeWordAct_);
            matchWholeWordAct_->setChecked(false);
        }
    }

    if (matchWholeWordAct_) {
        matchWholeWordAct_->setEnabled(!regexEnabled_);
        matchWholeWordAct_->setStatusTip(
            regexEnabled_
                ? QStringLiteral("Match Whole Word is unavailable while Regex is enabled")
                : QStringLiteral("Match complete words in file names")
        );
    }

    updateSearchOptionChips();
    updateSearchMenuTitle();
    updateSearchLineFilterHint();
    refreshSearchHighlighting();
    updateSearch(searchLine_ ? searchLine_->text() : QString());
}

void MainWindow::showTemporaryStatus(const QString& text, int timeoutMs)
{
    const quint64 id = ++statusMessageId_;
    statusLabel_->setText(text);

    if (timeoutMs > 0) {
        QTimer::singleShot(timeoutMs, this, [this, id]() {
            if (id == statusMessageId_) {
                statusLabel_->clear();
            }
        });
    }
}

void MainWindow::showUnavailableSelectionStatus(const qsizetype selectedCount, const qsizetype mountedCount, const QString& actionText)
{
    Q_UNUSED(mountedCount);

    const QString itemText = selectedCount == 1
        ? QStringLiteral("item is")
        : QStringLiteral("items are");

    showTemporaryStatus(
        QStringLiteral("Cannot %1: selected %2 %3 on unmounted devices.")
            .arg(actionText)
            .arg(selectedCount)
            .arg(itemText),
        5000
    );
}

void MainWindow::showSkippedUnmountedStatus(const qsizetype attemptedCount, const qsizetype completedCount, const QString& actionText)
{
    const qsizetype skippedCount = attemptedCount - completedCount;

    if (skippedCount <= 0) {
        return;
    }

    const QString skippedText = skippedCount == 1
        ? QStringLiteral("1 item")
        : QStringLiteral("%1 items").arg(skippedCount);

    showTemporaryStatus(
        QStringLiteral("%1 %2. Skipped %3 from unmounted devices.")
            .arg(actionText)
            .arg(completedCount)
            .arg(skippedText),
        5000
    );
}

QString MainWindow::actionTextForOpenableCount(
    const QString& singularText,
    const QString& singularCountedText,
    const QString& pluralCountedText,
    qsizetype selectedCount,
    qsizetype openableCount
) {
    if (openableCount <= 0) {
        return singularText;
    }

    if (selectedCount == 1 && openableCount == 1) {
        return singularText;
    }

    if (openableCount == 1) {
        return singularCountedText;
    }

    return pluralCountedText.arg(openableCount);
}

std::vector<FileModel::RecordIdentity> MainWindow::captureSelectedRecordHandles() const
{
    std::vector<FileModel::RecordIdentity> handles;

    if (!tableView_ || !tableView_->selectionModel() || !model_) {
        return handles;
    }

    // Rows come straight from the selection ranges (whole rows: the view
    // selects rows), never a QModelIndexList of every selected cell.
    std::vector<int> rows;
    for (const QItemSelectionRange& range : tableView_->selectionModel()->selection()) {
        if (!range.isValid()) {
            continue;
        }
        for (int row = range.top(); row <= range.bottom(); ++row) {
            rows.push_back(row);
        }
    }
    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());

    // A huge selection keeps only handles, so a live refresh does not build
    // name and path strings for every selected row (see LargeSelectionRows).
    const bool large = rows.size() > FileModel::LargeSelectionRows;
    handles.reserve(rows.size());
    for (const int row : rows) {
        if (auto handle = large ? model_->handleIdentityForRow(row) : model_->recordIdentityForRow(row)) {
            handles.push_back(*handle);
        }
    }

    return handles;
}

std::optional<FileModel::RecordIdentity> MainWindow::captureCurrentRecordHandle() const
{
    if (!tableView_ || !model_) {
        return std::nullopt;
    }

    const QModelIndex currentIndex = tableView_->currentIndex();

    if (!currentIndex.isValid()) {
        return std::nullopt;
    }

    return model_->recordIdentityForRow(currentIndex.row());
}

void MainWindow::restoreSelectedRecordHandles(
    const std::vector<FileModel::RecordIdentity>& selectedHandles,
    const std::optional<FileModel::RecordIdentity>& currentHandle
) {
    if (!tableView_ || !tableView_->selectionModel() || !model_) {
        return;
    }

    auto* selectionModel = tableView_->selectionModel();

    const int verticalScrollValue = tableView_->verticalScrollBar()
        ? tableView_->verticalScrollBar()->value()
        : 0;
    const int horizontalScrollValue = tableView_->horizontalScrollBar()
        ? tableView_->horizontalScrollBar()->value()
        : 0;

    selectionModel->clearSelection();

    if (selectedHandles.empty()) {
        tableView_->setCurrentIndex(QModelIndex());
        return;
    }

    QItemSelection selection;

    // Resolve the current item in the same pass as the selection.
    auto identities = selectedHandles;
    if (currentHandle) identities.push_back(*currentHandle);
    const auto resolvedRows = model_->rowsForIdentities(identities);

    // Contiguous rows become one range, so a huge restored selection stays cheap.
    std::vector<int> rows;
    rows.reserve(selectedHandles.size());
    for (std::size_t i = 0; i < selectedHandles.size(); ++i)
        if (resolvedRows[i] >= 0 && resolvedRows[i] < model_->rowCount()) rows.push_back(resolvedRows[i]);
    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    for (std::size_t i = 0; i < rows.size();) {
        std::size_t j = i;
        while (j + 1 < rows.size() && rows[j + 1] == rows[j] + 1) ++j;
        selection.select(model_->index(rows[i], 0), model_->index(rows[j], model_->columnCount() - 1));
        i = j + 1;
    }

    if (selection.isEmpty()) {
        tableView_->setCurrentIndex(QModelIndex());
        return;
    }

    selectionModel->select(selection, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);

    if (currentHandle) {
        const int currentRow = resolvedRows.back();

        if (currentRow >= 0) {
            const QModelIndex restoredCurrentIndex = model_->index(currentRow, 0);

            if (restoredCurrentIndex.isValid()) {
                selectionModel->setCurrentIndex(
                    restoredCurrentIndex,
                    QItemSelectionModel::NoUpdate
                );
            }
        }
    }

    if (tableView_->verticalScrollBar()) {
        tableView_->verticalScrollBar()->setValue(verticalScrollValue);
    }

    if (tableView_->horizontalScrollBar()) {
        tableView_->horizontalScrollBar()->setValue(horizontalScrollValue);
    }

}

#ifdef KERYTHING_ENABLE_MEMORY_STATS
void MainWindow::showMemoryStats()
{
    auto* dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("Everything Memory Statistics"));
    dialog->resize(1000, 750);

    auto* layout = new QVBoxLayout(dialog);

    auto* textEdit = new QPlainTextEdit(dialog);
    textEdit->setReadOnly(true);
    textEdit->setLineWrapMode(QPlainTextEdit::NoWrap);
    textEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));

    auto buildStatsText = [this]() {
        QString text;
        QTextStream out(&text);

        out << "Everything Memory Statistics\n";
        out << "===========================\n\n";
        out << "Notes:\n";
        out << "  - Vector figures use capacity, not just size.\n";
        out << "  - Hash-map payload figures exclude STL allocator/node overhead.\n";
        out << "  - Hash-map node-overhead estimates are rough what-if ranges, not exact measurements.\n";
        out << "  - glibc mallinfo2 figures describe the allocator, not individual containers.\n";
        out << "  - /proc smaps_rollup is usually the best breakdown of RSS/PSS/private memory.\n";
        out << "  - Process RSS is the best top-level number; category subtotals are attribution aids.\n";
        out << "  - Some temporary allocations from sorting/searching may not be retained here.\n\n";

        if (controller_ && controller_->indexController()) {
            out << controller_->indexController()->memoryStatsText();
        } else {
            out << "IndexController: unavailable\n";
        }

        out << "\n";

        if (model_) {
            out << model_->memoryStatsText();
        } else {
            out << "FileModel: unavailable\n";
        }

        return text;
    };

    textEdit->setPlainText(buildStatsText());

    auto* buttonLayout = new QHBoxLayout();
    buttonLayout->addStretch();

    auto* refreshButton = new QPushButton(QStringLiteral("Refresh"), dialog);
    auto* closeButton = new QPushButton(QStringLiteral("Close"), dialog);

    buttonLayout->addWidget(refreshButton);
    buttonLayout->addWidget(closeButton);

    layout->addWidget(textEdit);
    layout->addLayout(buttonLayout);

    connect(refreshButton, &QPushButton::clicked, dialog, [textEdit, buildStatsText]() {
        textEdit->setPlainText(buildStatsText());
    });

    connect(closeButton, &QPushButton::clicked, dialog, &QDialog::accept);

    dialog->show();
}

void MainWindow::showSearchBenchmark()
{
    auto* dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("Everything Search Benchmark"));
    dialog->resize(1200, 800);

    auto* layout = new QVBoxLayout(dialog);

    auto* textEdit = new QPlainTextEdit(dialog);
    textEdit->setReadOnly(true);
    textEdit->setLineWrapMode(QPlainTextEdit::NoWrap);
    textEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));

    auto* buttonLayout = new QHBoxLayout();
    buttonLayout->addStretch();

    auto* runButton = new QPushButton(QStringLiteral("Run Benchmark"), dialog);
    auto* copyButton = new QPushButton(QStringLiteral("Copy"), dialog);
    auto* closeButton = new QPushButton(QStringLiteral("Close"), dialog);

    buttonLayout->addWidget(runButton);
    buttonLayout->addWidget(copyButton);
    buttonLayout->addWidget(closeButton);

    layout->addWidget(textEdit);
    layout->addLayout(buttonLayout);

    auto runBenchmark = [this, textEdit, runButton, copyButton]() {
        runButton->setEnabled(false);
        copyButton->setEnabled(false);
        textEdit->setPlainText(QStringLiteral("Running search benchmark...\n"));
        QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);

        QString text;
        QTextStream out(&text);

        static constexpr int WarmupIterations = 5;
        static constexpr int MeasuredIterations = 50;

        out << "Everything Search Benchmark\n";
        out << "==========================\n\n";
        out << "Notes:\n";
        out << "  - This benchmark measures search collection only.\n";
        out << "  - It does not update the table model, sort results, render delegates, or repaint the view.\n";
        out << "  - Warmup iterations are excluded from timing statistics.\n";
        out << "  - Timings can still vary with CPU frequency scaling, background IO, allocator state, and live updates.\n";
        out << "  - BiSrc/TriSrc/ExtSrc are candidate-source applications across devices, not unique query tokens.\n";
        out << "  - ExtFlt means the parsed query or regex prefilter contained an extension filter.\n";
        out << "  - ExtSkip means extension candidate materialization was skipped and extension filtering was deferred to refinement.\n";
        out << "  - ExtRawUsed is the raw estimated size of materialized extension sources before deduplication.\n";
        out << "  - ExtRawSkip is the raw estimated size of skipped extension sources.\n";
        out << "  - ExtDedup is the deduplicated size of materialized extension candidate sources.\n";
        out << "  - Refine is the number of records checked by final query refinement.\n";
        out << "  - Cand is the size of the indexed candidate set before refinement; linear scans do not populate Cand.\n\n";

        out << "Settings:\n";
        out << "  warmup iterations: " << WarmupIterations << '\n';
        out << "  measured iterations: " << MeasuredIterations << '\n';
        out << "  sort/model/view update: disabled\n\n";

        if (!controller_ || !controller_->indexController()) {
            out << "IndexController: unavailable\n";
            textEdit->setPlainText(text);
            runButton->setEnabled(true);
            copyButton->setEnabled(true);
            return;
        }

        IndexController* indexController = controller_->indexController();
        const std::vector<SearchBenchmarkCase> benchmarkCases =
            defaultSearchBenchmarkCases();

        std::vector<SearchBenchmarkResult> benchmarkResults;
        benchmarkResults.reserve(benchmarkCases.size());

        QElapsedTimer totalTimer;
        totalTimer.start();

        for (const SearchBenchmarkCase& benchmarkCase : benchmarkCases) {
            QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);

            qsizetype resultCount = 0;
            bool valid = true;
            QString errorText;
            IndexController::SearchDiagnostics finalDiagnostics;

            auto runSearch = [&]() -> qsizetype {
                IndexController::SearchDiagnostics diagnostics;

                if (benchmarkCase.options.useRegex) {
                    IndexController::RegexSearchResult regexResult =
                        indexController->performRegexSearchWithError(
                            benchmarkCase.query.toStdString(),
                            benchmarkCase.options,
                            &diagnostics
                        );

                    if (regexResult.errorText) {
                        valid = false;
                        errorText = *regexResult.errorText;
                    }

                    finalDiagnostics = diagnostics;
                    return static_cast<qsizetype>(regexResult.records.size());
                }

                std::vector<IndexController::RecordHandle> records =
                    indexController->performTrigramSearch(
                        benchmarkCase.query.toStdString(),
                        benchmarkCase.options,
                        &diagnostics
                    );

                finalDiagnostics = diagnostics;
                return static_cast<qsizetype>(records.size());
            };

            for (int i = 0; i < WarmupIterations; ++i) {
                resultCount = runSearch();

                if (!valid) {
                    break;
                }
            }

            std::vector<double> timingsMs;
            timingsMs.reserve(MeasuredIterations);

            if (valid) {
                for (int i = 0; i < MeasuredIterations; ++i) {
                    QElapsedTimer timer;
                    timer.start();

                    resultCount = runSearch();

                    const double elapsedMs =
                        static_cast<double>(timer.nsecsElapsed()) / 1'000'000.0;

                    timingsMs.push_back(elapsedMs);

                    if (!valid) {
                        break;
                    }
                }
            }

            benchmarkResults.push_back(
                summarizeSearchBenchmarkRun(
                    benchmarkCase,
                    std::move(timingsMs),
                    resultCount,
                    valid,
                    errorText,
                    finalDiagnostics
                )
            );
        }

        const double totalElapsedSeconds =
            static_cast<double>(totalTimer.elapsed()) / 1000.0;

        out << "Results:\n";
        out << QStringLiteral("%1  %2  %3  %4  %5  %6  %7  %8  %9  %10  %11  %12  %13  %14  %15  %16\n")
            .arg(QStringLiteral("Query"), -30)
            .arg(QStringLiteral("Mode"), -11)
            .arg(QStringLiteral("Results"), 10)
            .arg(QStringLiteral("P50 ms"), 9)
            .arg(QStringLiteral("Mean ms"), 9)
            .arg(QStringLiteral("Refine"), 10)
            .arg(QStringLiteral("Cand"), 10)
            .arg(QStringLiteral("BiSrc"), 6)
            .arg(QStringLiteral("TriSrc"), 6)
            .arg(QStringLiteral("ExtFlt"), 6)
            .arg(QStringLiteral("ExtSrc"), 6)
            .arg(QStringLiteral("ExtSkip"), 7)
            .arg(QStringLiteral("ExtRawUsed"), 10)
            .arg(QStringLiteral("ExtRawSkip"), 10)
            .arg(QStringLiteral("ExtDedup"), 10)
            .arg(QStringLiteral("Linear"), 6);

        out << QString(30, QLatin1Char('-')) << "  "
            << QString(11, QLatin1Char('-')) << "  "
            << QString(10, QLatin1Char('-')) << "  "
            << QString(9, QLatin1Char('-')) << "  "
            << QString(9, QLatin1Char('-')) << "  "
            << QString(10, QLatin1Char('-')) << "  "
            << QString(10, QLatin1Char('-')) << "  "
            << QString(6, QLatin1Char('-')) << "  "
            << QString(6, QLatin1Char('-')) << "  "
            << QString(6, QLatin1Char('-')) << "  "
            << QString(6, QLatin1Char('-')) << "  "
            << QString(7, QLatin1Char('-')) << "  "
            << QString(10, QLatin1Char('-')) << "  "
            << QString(10, QLatin1Char('-')) << "  "
            << QString(10, QLatin1Char('-')) << "  "
            << QString(6, QLatin1Char('-')) << '\n';

        for (const SearchBenchmarkResult& result : benchmarkResults) {
            if (!result.valid) {
                out << QStringLiteral("%1  %2  %3\n")
                    .arg(result.query, -30)
                    .arg(result.label, -11)
                    .arg(QStringLiteral("ERROR: %1").arg(result.errorText));
                continue;
            }

            const IndexController::SearchDiagnostics& d = result.diagnostics;

            out << QStringLiteral("%1  %2  %3  %4  %5  %6  %7  %8  %9  %10  %11  %12  %13  %14  %15  %16\n")
                .arg(result.query, -30)
                .arg(result.label, -11)
                .arg(QString::number(result.resultCount), 10)
                .arg(formatBenchmarkMs(result.p50Ms), 9)
                .arg(formatBenchmarkMs(result.meanMs), 9)
                .arg(QString::number(d.refinementChecks), 10)
                .arg(QString::number(d.candidateCountBeforeRefine), 10)
                .arg(QString::number(d.bigramSourcesUsed), 6)
                .arg(QString::number(d.trigramSourcesUsed), 6)
                .arg(d.hasExtensionFilter ? QStringLiteral("yes") : QStringLiteral("no"), 6)
                .arg(QString::number(d.extensionSourcesUsed), 6)
                .arg(QString::number(d.extensionSourcesSkipped), 7)
                .arg(QString::number(d.extensionSourceRawCandidateCount), 10)
                .arg(QString::number(d.extensionSourceSkippedRawCandidateCount), 10)
                .arg(QString::number(d.extensionSourceDedupCandidateCount), 10)
                .arg(QString::number(d.linearScanDevices), 6);
        }

        out << "\nTiming details:\n";
        out << QStringLiteral("%1  %2  %3  %4  %5  %6  %7\n")
            .arg(QStringLiteral("Query"), -30)
            .arg(QStringLiteral("Mode"), -11)
            .arg(QStringLiteral("Min ms"), 9)
            .arg(QStringLiteral("P50 ms"), 9)
            .arg(QStringLiteral("P90 ms"), 9)
            .arg(QStringLiteral("P95 ms"), 9)
            .arg(QStringLiteral("Max ms"), 9);

        out << QString(30, QLatin1Char('-')) << "  "
            << QString(11, QLatin1Char('-')) << "  "
            << QString(9, QLatin1Char('-')) << "  "
            << QString(9, QLatin1Char('-')) << "  "
            << QString(9, QLatin1Char('-')) << "  "
            << QString(9, QLatin1Char('-')) << "  "
            << QString(9, QLatin1Char('-')) << '\n';

        for (const SearchBenchmarkResult& result : benchmarkResults) {
            if (!result.valid) {
                continue;
            }

            out << QStringLiteral("%1  %2  %3  %4  %5  %6  %7\n")
                .arg(result.query, -30)
                .arg(result.label, -11)
                .arg(formatBenchmarkMs(result.minMs), 9)
                .arg(formatBenchmarkMs(result.p50Ms), 9)
                .arg(formatBenchmarkMs(result.p90Ms), 9)
                .arg(formatBenchmarkMs(result.p95Ms), 9)
                .arg(formatBenchmarkMs(result.maxMs), 9);
        }

        out << "\n";
        out << "Total benchmark wall time: "
            << QStringLiteral("%1").arg(totalElapsedSeconds, 0, 'f', 2)
            << "s\n";

        textEdit->setPlainText(text);
        runButton->setEnabled(true);
        copyButton->setEnabled(true);
    };

    connect(runButton, &QPushButton::clicked, dialog, runBenchmark);

    connect(copyButton, &QPushButton::clicked, dialog, [textEdit]() {
        QApplication::clipboard()->setText(textEdit->toPlainText());
    });

    connect(closeButton, &QPushButton::clicked, dialog, &QDialog::accept);

    textEdit->setPlainText(
        QStringLiteral(
            "Click \"Run Benchmark\" to run the fixed search-only benchmark suite.\n\n"
            "The benchmark will run synchronously and may briefly make the UI unresponsive."
        )
    );

    dialog->show();
}
#endif

void MainWindow::showAbout()
{
#ifdef KERYTHING_WITH_KF6
    KAboutData aboutData(
        QStringLiteral("kerything"),
        QStringLiteral("Kerything"),
        QApplication::applicationVersion(),
        QStringLiteral("Fast file search for Linux block devices, inspired by the Windows utility \"Everything\" by Voidtools."),
        KAboutLicense::GPL_V3,
        QStringLiteral("Copyright © 2026 Reikooters")
    );

    aboutData.setOtherText(QStringLiteral("Forked from Kerything by Reikooters (release date: %1). Thumbnail handling adapted from Flea (MIT).").arg(KerythingVersion::ReleaseDate));
    aboutData.setHomepage(QStringLiteral("https://github.com/lindsboggs/everything-linux"));
    aboutData.setBugAddress("https://github.com/lindsboggs/everything-linux/issues");
    aboutData.addAuthor(
        QStringLiteral("Reikooters"),
        QStringLiteral("Original Kerything developer"),
        QString(),
        QStringLiteral("https://github.com/Reikooters")
    );
    addContributorCredits(aboutData);

    auto* dialog = new KAboutApplicationDialog(aboutData, this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->show();
#else
    QMessageBox::about(
        this,
        QStringLiteral("About Everything"),
        QStringLiteral(
            "<h3>Everything</h3><p>Forked from <a href=\"https://github.com/Reikooters/kerything\">Kerything</a> by Reikooters.</p>"
            "<p>Thumbnail handling adapted from <a href=\"https://github.com/thisisgm/flea\">Flea</a> (MIT).</p>"
            "<p>Fast file search for Linux block devices, inspired by the Windows utility \"Everything\" by Voidtools.</p>"
            "<p>Version %1<br>"
            "Upstream Kerything release date: %2</p>"
            "<p>Copyright &copy; 2026 Reikooters; Everything for Linux contributors</p>"
            "<p><a href=\"https://github.com/lindsboggs/everything-linux\">"
            "https://github.com/lindsboggs/everything-linux"
            "</a> &middot; <a href=\"https://github.com/lindsboggs/everything-linux/issues\">Report an Issue</a></p>"
            "<p>Licensed under the GNU General Public License v3.0 or later.</p>"
            "%3"
        ).arg(
            QApplication::applicationVersion(),
            KerythingVersion::ReleaseDate,
            contributorsHtml()
        )
    );
#endif
}

void MainWindow::showSearchSyntaxHelp()
{
    // One reusable, non-modal dialog per window, created on first use.
    constexpr auto objectName = "searchSyntaxHelpDialog";
    if (auto* existing = findChild<QDialog*>(QLatin1StringView(objectName), Qt::FindDirectChildrenOnly)) {
        existing->show();
        existing->raise();
        existing->activateWindow();
        return;
    }

    auto* dialog = new QDialog(this);
    dialog->setObjectName(QLatin1StringView(objectName));
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("Search Syntax & Shortcuts"));
    dialog->resize(640, 720);

    auto* text = new QTextBrowser(dialog);
    text->setOpenExternalLinks(false);
    text->setHtml(QStringLiteral(R"HTML(
<h3>Search syntax</h3>
<p>Terms match anywhere in the file name; an empty box shows nothing and <code>*.*</code> shows everything.</p>
<table cellspacing="0" cellpadding="3">
<tr><td><code>holiday photo</code></td><td>both terms (space = AND)</td></tr>
<tr><td><code>mkv|mp4</code></td><td>either term (OR binds tighter than AND)</td></tr>
<tr><td><code>invoice !2024</code></td><td>NOT: exclude names containing 2024</td></tr>
<tr><td><code>&lt;invoice 2024&gt;|vacation</code></td><td>group terms with &lt; &gt;</td></tr>
<tr><td><code>"Program Files"</code></td><td>exact phrase, spaces included; <code>\"</code> is a literal quote</td></tr>
<tr><td><code>*.mkv</code> &nbsp; <code>a?b*</code></td><td>wildcards match the whole name: <code>*</code> any run, <code>?</code> one character</td></tr>
<tr><td><code>/mnt/data/</code></td><td>a term with <code>/</code> matches the full path</td></tr>
<tr><td><code>/mnt/data/**/a*.mkv</code></td><td><code>**</code> crosses folders; <code>*</code> stops at <code>/</code></td></tr>
</table>

<h3>Functions</h3>
<table cellspacing="0" cellpadding="3">
<tr><td><code>ext:jpg;png</code></td><td>extension list</td></tr>
<tr><td><code>file:</code> &nbsp; <code>folder:</code></td><td>files only / folders only</td></tr>
<tr><td><code>size:&gt;1gb</code> &nbsp; <code>size:10mb..100mb</code></td><td>size; compare with = &lt; &lt;= &gt; &gt;= or a range</td></tr>
<tr><td><code>dm:today</code> &nbsp; <code>dm:&gt;=2026-01-01</code></td><td>date modified (today, yesterday, thisweek, lastmonth, thisyear, a month name, 3days, a date or a range)</td></tr>
<tr><td><code>dc:2026-01-01</code></td><td>date created, same values as dm:</td></tr>
<tr><td><code>attrib:h</code></td><td>attributes: d folder, l symlink, h hidden, s system, r read-only</td></tr>
<tr><td><code>parent:/mnt/data/</code></td><td>direct children of a folder (also infolder:, nosubfolders:)</td></tr>
<tr><td><code>path:Windows</code></td><td>match the term against the full path</td></tr>
<tr><td><code>len:&gt;40</code></td><td>name length in characters</td></tr>
<tr><td><code>depth:2</code> &nbsp; <code>root:</code></td><td>folder depth (top level is 1); root: = top level</td></tr>
<tr><td><code>dupe:</code> &nbsp; <code>dupe:size</code> &nbsp; <code>dupe:dm</code></td><td>duplicates by name (default), size or date modified</td></tr>
<tr><td><code>startwith:</code> &nbsp; <code>endwith:</code> &nbsp; <code>wfn:</code></td><td>name starts / ends with, or equals, the value</td></tr>
<tr><td><code>case:</code> &nbsp; <code>regex:</code> &nbsp; <code>ww:</code></td><td>match case, RE2 regex, whole words for one term</td></tr>
<tr><td><code>count:100</code></td><td>at most 100 results</td></tr>
<tr><td><code>content:"some words"</code></td><td>words inside documents, read at search time (needs Search &gt; Words Inside Documents)</td></tr>
<tr><td><code>audio:</code> <code>video:</code> <code>image:</code> <code>doc:</code> <code>zip:</code> <code>exe:</code></td><td>filter macros (editable in Preferences)</td></tr>
</table>

<h3>Shortcuts</h3>
<table cellspacing="0" cellpadding="3">
<tr><td>Ctrl+F, Ctrl+L, Alt+D</td><td>focus the search box</td></tr>
<tr><td>Ctrl+Esc, Shift+Alt+Backspace</td><td>reset search</td></tr>
<tr><td>Ctrl+Space</td><td>search history</td></tr>
<tr><td>Ctrl+I / Ctrl+B / Ctrl+R</td><td>match case / whole word / regex</td></tr>
<tr><td>Enter</td><td>open</td></tr>
<tr><td>Ctrl+Enter</td><td>show in file manager</td></tr>
<tr><td>Ctrl+C</td><td>copy files</td></tr>
<tr><td>Ctrl+Shift+C</td><td>copy name</td></tr>
<tr><td>Ctrl+Alt+C</td><td>copy full path</td></tr>
<tr><td>F2</td><td>rename</td></tr>
<tr><td>Del / Shift+Del</td><td>move to trash / delete permanently</td></tr>
<tr><td>Ctrl+D</td><td>bookmark this search</td></tr>
<tr><td>Ctrl+H</td><td>show hidden files</td></tr>
<tr><td>Ctrl+G</td><td>thumbnail grid / details list</td></tr>
<tr><td>Ctrl+= / Ctrl+- / Ctrl+0</td><td>zoom in / out / reset</td></tr>
<tr><td>Ctrl+1 &hellip; Ctrl+4</td><td>sort by name, path, size, date modified</td></tr>
<tr><td>F5</td><td>refresh indexes</td></tr>
<tr><td>Ctrl+N / Ctrl+W / Ctrl+Q</td><td>new window / close window / quit</td></tr>
</table>
)HTML"));

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::close);

    auto* layout = new QVBoxLayout(dialog);
    layout->addWidget(text);
    layout->addWidget(buttons);

    dialog->show();
}

void MainWindow::contextMenuEvent(QContextMenuEvent *event)
{
    if (!tableView_ || !tableView_->selectionModel()) {
        return;
    }

    auto* view = resultsStack_->currentWidget() == gridView_ ? static_cast<QAbstractItemView*>(gridView_) : tableView_;
    // Only right-clicks on the visible results open the file menu: indexAt() maps any
    // point (status bar, header, kind buttons) to some row, possibly an off-screen one.
    const QPoint viewportPos = view->viewport()->mapFromGlobal(event->globalPos());
    if (!view->viewport()->rect().contains(viewportPos)) return;
    const auto clickIndex = view->indexAt(viewportPos);
    if (!clickIndex.isValid()) return;
    contextRows_ = tableView_->selectionModel()->isSelected(clickIndex)
        ? tableView_->selectionModel()->selectedRows() : QModelIndexList{clickIndex};
    if (updateActionStates_) updateActionStates_();
    const auto selectedRows = contextRows_;
    const qsizetype mountedCount = model_ ? model_->mountedRowCount(selectedRows) : 0;

#ifdef KERYTHING_WITH_KF6
    KFileItemList kdeItems;

    if (model_) {
        for (const QModelIndex& index : selectedRows) {
            if (!index.isValid()) {
                continue;
            }

            const std::optional<QUrl> url = model_->localUrlForRow(index.row());
            if (!url) {
                continue;
            }

            KFileItem item(*url);
            item.determineMimeType();
            kdeItems.append(item);
        }
    }

    KFileItemActions kdeFileActions;
    const bool hasKdeItems = !kdeItems.isEmpty();

    if (hasKdeItems) {
        kdeFileActions.setItemListProperties(KFileItemListProperties(kdeItems));
    }
#endif

    QMenu menu(this);

    menu.addAction(findChild<QAction*>(QStringLiteral("openAction")));
    menu.addAction(findChild<QAction*>(QStringLiteral("openLocationAction")));

#ifdef KERYTHING_WITH_KF6
    if (hasKdeItems) {
        kdeFileActions.insertOpenWithActionsTo(nullptr, &menu, QStringList());
    }
#else
    if (selectedRows.size() == 1 && model_) {
        if (const auto url = model_->localUrlForRow(selectedRows.first().row())) {
            addOpenWithMenu(menu, url->toLocalFile());
        }
    }
#endif

    // Folder drill-down: scope the search to the right-clicked (mounted) folder.
    if (selectedRows.size() == 1 && model_) {
        const int row = selectedRows.first().row();
        const auto info = model_->rowInfo(row);
        const auto url = model_->localUrlForRow(row);
        if (info && info->isDirectory && url) {
            auto* searchHere = menu.addAction(QIcon::fromTheme(QStringLiteral("system-search")),
                                              QStringLiteral("Search in This Folder"));
            searchHere->setStatusTip(QStringLiteral("Limit the search to this folder and its subfolders"));
            connect(searchHere, &QAction::triggered, this,
                    [this, path = url->toLocalFile()] { searchInFolder(path); });
        }
    }

    if (!selectedRows.isEmpty() && mountedCount == 0) {
        menu.addSeparator();

        auto* unavailableAction = menu.addAction(
            QIcon::fromTheme(QStringLiteral("dialog-warning")),
            QStringLiteral("Device not mounted")
        );
        unavailableAction->setEnabled(false);
    }

    menu.addSeparator();
    for (auto name : {"renameAction", "trashAction", "deleteAction"}) menu.addAction(findChild<QAction*>(name));
    menu.addSeparator();

    menu.addAction(findChild<QAction*>(QStringLiteral("copyFilesAction")));
    menu.addAction(findChild<QAction*>(QStringLiteral("copyFileNamesAction")));
    menu.addAction(findChild<QAction*>(QStringLiteral("copyPathsAction")));
    menu.addAction(findChild<QAction*>(QStringLiteral("copyShellPathsAction")));
    menu.addAction(findChild<QAction*>(QStringLiteral("copyParentPathsAction")));

#ifdef KERYTHING_WITH_KF6
    if (hasKdeItems) {
        menu.addSeparator();
        kdeFileActions.addActionsTo(&menu);
    } else if (!selectedRows.isEmpty() && mountedCount == 0) {
        menu.addSeparator();

        auto* kdeUnavailableAction = menu.addAction(
            QIcon::fromTheme(QStringLiteral("dialog-warning")),
            QStringLiteral("KDE file actions unavailable for unmounted results")
        );
        kdeUnavailableAction->setEnabled(false);
    }
#endif

    menu.exec(event->globalPos());
    contextRows_.clear();
    if (updateActionStates_) updateActionStates_();
    refreshDirtyLiveUpdatesIfNeeded();
}

void MainWindow::openFile(const QModelIndex &index) {
    if (!index.isValid()) {
        return;
    }

    tableView_->setCurrentIndex(index);

    if (tableView_->selectionModel()) {
        tableView_->selectionModel()->select(
            index,
            QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows
        );
    }

    if (index.column() == SearchResultColumn::Path &&
        controller_ &&
        controller_->showInFileManagerOnPathDoubleClick()) {
        openSelectedLocation();
        return;
    }

    openSelectedFiles();
}

void MainWindow::openSelectedFiles() {
    if (!tableView_->selectionModel()) {
        return;
    }

    const QModelIndexList selectedRows = actionRows();

    if (selectedRows.isEmpty()) {
        return;
    }

    const qsizetype mountedCount = model_->mountedRowCount(selectedRows);

    if (mountedCount == 0) {
        showUnavailableSelectionStatus(
            selectedRows.size(),
            mountedCount,
            QStringLiteral("open")
        );
        return;
    }

    recordSearchHistory();

    std::vector<FileOperationRequest> captured;
    for(const auto& row:selectedRows)if(auto request=FileOperations::capture(*model_,row.row()))captured.push_back(*request);
    if (mountedCount > OpenManyFilesConfirmationThreshold) {
        const QMessageBox::StandardButton result = QMessageBox::question(
            this,
            QStringLiteral("Open %1 Files?").arg(mountedCount),
            QStringLiteral(
                "You are about to open %1 files.\n\n"
                "This may open many application windows or tabs."
            ).arg(mountedCount),
            QMessageBox::Cancel | QMessageBox::Open,
            QMessageBox::Cancel
        );

        if (result != QMessageBox::Open) {
            return;
        }
    }

    // Opening is not destructive, so the path only has to exist on a mounted device:
    // editors that save atomically replace the inode, and that file is still the one
    // the user wants. Rename/trash/delete keep the inode check in FileOperations.
    QList<QUrl> urls;
    qsizetype missingCount = 0;
    for(const auto& request:captured) {
        struct stat st{};
        if(::lstat(QFile::encodeName(request.path).constData(),&st)==0) urls.append(QUrl::fromLocalFile(request.path));
        else ++missingCount;
    }

#ifdef KERYTHING_WITH_KF6
    QMimeDatabase mimeDatabase;
    QMap<QString, QList<QUrl>> urlsByMimeType;

    for (const QUrl& url : urls) {
        const QMimeType mimeType = mimeDatabase.mimeTypeForUrl(url);
        urlsByMimeType[mimeType.name()].append(url);
    }

    for (auto it = urlsByMimeType.cbegin(); it != urlsByMimeType.cend(); ++it) {
        const QString& mimeType = it.key();
        const QList<QUrl>& mimeUrls = it.value();

        KService::Ptr service = KApplicationTrader::preferredService(mimeType);

        auto* job = service
            ? new KIO::ApplicationLauncherJob(service)
            : new KIO::ApplicationLauncherJob();

        job->setUrls(mimeUrls);
        job->setAutoDelete(true);
        job->setUiDelegate(KIO::createDefaultJobUiDelegate(KJobUiDelegate::AutoHandlingEnabled, this));
        job->start();
    }
#else
    for (const QUrl& url : urls) {
        if (!QDesktopServices::openUrl(url)) {
            statusBar()->showMessage(
                QStringLiteral("Could not open: %1").arg(url.toLocalFile()),
                5000
            );
        }
    }
#endif

    const qsizetype unmountedCount = selectedRows.size() - qsizetype(captured.size());
    if (missingCount > 0) {
        QString message = missingCount == 1
            ? QStringLiteral("1 item no longer exists on disk.")
            : QStringLiteral("%1 items no longer exist on disk.").arg(missingCount);
        if (!urls.isEmpty()) message = QStringLiteral("Opened %1. ").arg(urls.size()) + message;
        if (unmountedCount > 0)
            message += unmountedCount == 1
                ? QStringLiteral(" Skipped 1 item from unmounted devices.")
                : QStringLiteral(" Skipped %1 items from unmounted devices.").arg(unmountedCount);
        showTemporaryStatus(message, 5000);
        return;
    }
    showSkippedUnmountedStatus(
        selectedRows.size(),
        urls.size(),
        QStringLiteral("Opened")
    );
}

void MainWindow::openSelectedLocation()
{
    if (!tableView_->selectionModel()) {
        return;
    }

    const QModelIndexList selectedRows = actionRows();

    if (selectedRows.isEmpty()) {
        return;
    }

    QStringList paths;
    for (const QModelIndex& index : selectedRows) {
        if (const std::optional<QUrl> url = model_->localUrlForRow(index.row())) {
            paths << url->toLocalFile();
        }
    }

    if (paths.isEmpty()) {
        showUnavailableSelectionStatus(
            selectedRows.size(),
            0,
            QStringLiteral("show location")
        );
        return;
    }

    recordSearchHistory();
    // org.freedesktop.FileManager1.ShowItems (items selected), falling back to
    // opening the parent folder when no file manager answers on the session bus.
    FileOperations::showInFileManager(paths);
}

void MainWindow::copyFileNames()
{
    if (!tableView_->selectionModel()) {
        return;
    }

    const QModelIndexList selectedRows = actionRows();

    if (selectedRows.isEmpty()) {
        return;
    }

    QStringList fileNames;
    fileNames.reserve(selectedRows.size());

    for (const QModelIndex& index : selectedRows) {
        const QString fileName = model_->data(
            model_->index(index.row(), SearchResultColumn::Name),
            Qt::DisplayRole
        ).toString();

        if (!fileName.isEmpty()) {
            fileNames.append(fileName);
        }
    }

    if (!fileNames.isEmpty()) {
        QApplication::clipboard()->setText(fileNames.join(QLatin1Char('\n')));
    }
}

void MainWindow::copyPaths()
{
    if (!tableView_->selectionModel()) {
        return;
    }

    const QModelIndexList selectedRows = actionRows();

    if (selectedRows.isEmpty()) {
        return;
    }

    const QStringList paths = fullPathsForRows(selectedRows);

    if (!paths.isEmpty()) {
        QApplication::clipboard()->setText(paths.join(QLatin1Char('\n')));
    }
}

QString MainWindow::fullPathForRow(int row) const
{
    if (const std::optional<QUrl> url = model_->localUrlForRow(row)) {
        return QDir::cleanPath(url->toLocalFile());
    }

    const QString displayPath = model_->data(
        model_->index(row, SearchResultColumn::Path),
        Qt::DisplayRole
    ).toString();

    const QString fileName = model_->data(
        model_->index(row, SearchResultColumn::Name),
        Qt::DisplayRole
    ).toString();

    if (displayPath.isEmpty() || fileName.isEmpty()) {
        return displayPath;
    }

    return displayPath.endsWith(QLatin1Char('/'))
        ? displayPath + fileName
        : displayPath + QStringLiteral("/") + fileName;
}

QStringList MainWindow::fullPathsForRows(const QModelIndexList& rows) const
{
    QStringList paths;
    paths.reserve(rows.size());

    for (const QModelIndex& index : rows) {
        const QString path = fullPathForRow(index.row());

        if (!path.isEmpty()) {
            paths.append(path);
        }
    }

    return paths;
}

void MainWindow::copyParentPaths()
{
    if (!tableView_->selectionModel()) {
        return;
    }

    const QModelIndexList selectedRows = actionRows();

    if (selectedRows.isEmpty()) {
        return;
    }

    QStringList parentPaths;
    parentPaths.reserve(selectedRows.size());

    for (const QModelIndex& index : selectedRows) {
        const std::optional<QUrl> url = model_->localUrlForRow(index.row());

        if (url) {
            const QFileInfo fileInfo(url->toLocalFile());
            parentPaths.append(QDir::cleanPath(
                fileInfo.isDir()
                    ? fileInfo.absoluteFilePath()
                    : fileInfo.absolutePath()
            ));
            continue;
        }

        const QString displayPath = model_->data(
            model_->index(index.row(), SearchResultColumn::Path),
            Qt::DisplayRole
        ).toString();

        if (!displayPath.isEmpty()) {
            parentPaths.append(displayPath);
        }
    }

    if (!parentPaths.isEmpty()) {
        QApplication::clipboard()->setText(parentPaths.join(QLatin1Char('\n')));
    }
}

void MainWindow::copyFiles()
{
    if (!tableView_->selectionModel()) {
        return;
    }

    const QModelIndexList selectedRows = actionRows();

    if (selectedRows.isEmpty()) {
        return;
    }

    QList<QUrl> urls;
    urls.reserve(selectedRows.size());

    for (const QModelIndex& index : selectedRows) {
        const std::optional<QUrl> url = model_->localUrlForRow(index.row());

        if (url) {
            urls.append(*url);
        }
    }

    if (urls.isEmpty()) {
        showUnavailableSelectionStatus(
            selectedRows.size(),
            0,
            QStringLiteral("copy files")
        );
        return;
    }

    auto* mimeData = new QMimeData();
    mimeData->setUrls(urls);
    QApplication::clipboard()->setMimeData(mimeData);

    showSkippedUnmountedStatus(
        selectedRows.size(),
        urls.size(),
        QStringLiteral("Copied")
    );
}

void MainWindow::setGridView(bool grid) {
    const auto current = tableView_->selectionModel()->currentIndex();
    resultsStack_->setCurrentWidget(grid ? static_cast<QWidget*>(gridView_) : tableView_);
    if (gridAct_) { QSignalBlocker b(gridAct_); gridAct_->setChecked(grid); }
    if (auto* button = findChild<QToolButton*>("gridButton")) {
        QSignalBlocker b(button); button->setChecked(grid);
    }
    if (current.isValid()) (grid ? static_cast<QAbstractItemView*>(gridView_) : tableView_)->scrollTo(current);
    for (auto* action : {zoomInAct_, zoomOutAct_, resetZoomAct_})
        if (action) action->setEnabled(grid);
}

void MainWindow::setKind(const QString& macro) {
    activeKind_ = macro;
    for (auto* button : kindButtons_) button->setChecked(button->property("kind").toString() == macro);
    updateSearchOptionChips();
    updateSearch(searchLine_->text());
}

void MainWindow::saveBookmark(const QString& name) {
    if (name.trimmed().isEmpty()) return;
    auto bookmarks = Preferences().bookmarks();
    const auto state = newWindowState();
    BookmarkPreference bookmark{QUuid::createUuid().toString(QUuid::WithoutBraces), name.trimmed(),
        state.searchText, state.kind, state.sortColumn, int(state.sortOrder), state.grid,
        state.thumbnailSize, state.activeSearchFilterId, state.activeSearchFilterName, state.activeSearchFilter};
    bookmark.hasSearchOptions = true;
    bookmark.matchCase = state.matchCaseEnabled;
    bookmark.matchPath = state.matchPathEnabled;
    bookmark.wholeWord = state.matchWholeWordEnabled;
    bookmark.regex = state.regexEnabled;
    bookmark.ignoreAccents = state.ignoreAccentsEnabled;
    bookmark.searchContent = searchContentAct_ && searchContentAct_->isChecked();
    bookmark.columnState = state.columnState;
    bookmarks.push_back(std::move(bookmark));
    Preferences().saveBookmarks(bookmarks);
    rebuildBookmarksMenu();
}

void MainWindow::openBookmark(const QString& id) {
    for (const auto& b : Preferences().bookmarks()) if (b.id == id) {
        auto state = newWindowState();
        state.searchText = b.query; state.kind = b.kind;
        state.sortColumn = b.sortColumn; state.sortOrder = Qt::SortOrder(b.sortOrder);
        state.grid = b.grid; state.thumbnailSize = b.thumbnailSize;
        state.activeSearchFilterId = b.filterId; state.activeSearchFilterName = b.filterName;
        state.activeSearchFilter = b.filterQuery;
        // Bookmarks saved before these fields existed keep the window's options and columns.
        if (b.hasSearchOptions) {
            state.matchCaseEnabled = b.matchCase;
            state.matchPathEnabled = b.matchPath;
            state.matchWholeWordEnabled = b.wholeWord && !b.regex;
            state.regexEnabled = b.regex;
            state.ignoreAccentsEnabled = b.ignoreAccents;
            if (searchContentAct_) {
                const QSignalBlocker blocker(searchContentAct_);
                searchContentAct_->setChecked(b.searchContent);
            }
        }
        if (!b.columnState.isEmpty()) {
            state.columnState = b.columnState;
            state.columnWidths.clear(); // the saved header state carries its own widths
        }
        applyNewWindowState(state); return;
    }
}

void MainWindow::renameBookmark(const QString& id, const QString& name) {
    if (name.trimmed().isEmpty()) return;
    auto bookmarks = Preferences().bookmarks();
    for (auto& b : bookmarks) if (b.id == id) b.name = name.trimmed();
    Preferences().saveBookmarks(bookmarks); rebuildBookmarksMenu();
}

void MainWindow::deleteBookmark(const QString& id) {
    auto bookmarks = Preferences().bookmarks();
    std::erase_if(bookmarks, [&](const auto& b) { return b.id == id; });
    Preferences().saveBookmarks(bookmarks); rebuildBookmarksMenu();
}

void MainWindow::rebuildBookmarksMenu() {
    if (!bookmarksMenu_) return;
    bookmarksMenu_->clear();
    const auto bookmarks = Preferences().bookmarks();
    // menuTextFromUserText: a "&" in a name is shown, not taken as a mnemonic.
    for (const auto& b : bookmarks) {
        auto* a = bookmarksMenu_->addAction(menuTextFromUserText(b.name)); a->setObjectName("bookmark-" + b.id);
        connect(a, &QAction::triggered, this, [this, id = b.id] { openBookmark(id); });
    }
    bookmarksMenu_->addSeparator();
    if (addBookmarkAct_) bookmarksMenu_->addAction(addBookmarkAct_);
    if (organizeBookmarksAct_) bookmarksMenu_->addAction(organizeBookmarksAct_);
    auto* rename = bookmarksMenu_->addMenu("Rename Bookmark");
    auto* remove = bookmarksMenu_->addMenu("Delete Bookmark");
    rename->setEnabled(!bookmarks.empty()); remove->setEnabled(!bookmarks.empty());
    for (const auto& b : bookmarks) {
        connect(rename->addAction(menuTextFromUserText(b.name)), &QAction::triggered, this, [this, b] {
            bool ok = false;
            auto name = QInputDialog::getText(this, "Rename Bookmark", "Name:", QLineEdit::Normal, b.name, &ok);
            if (ok) renameBookmark(b.id, name);
        });
        connect(remove->addAction(menuTextFromUserText(b.name)), &QAction::triggered, this, [this, id = b.id] { deleteBookmark(id); });
    }
}

void MainWindow::deleteSelected(bool permanent) {
    const auto rows = actionRows();
    if (rows.isEmpty() || model_->mountedRowCount(rows) != rows.size()) return;
    std::vector<FileOperationRequest> requests;
    for (const auto& row : rows) if (auto r = FileOperations::capture(*model_, row.row())) {
        r->permanent = permanent; requests.push_back(*r);
    }
    if (requests.empty()) return;
    if (permanent) {
        // Name what will go, and say plainly when whole folders are included.
        constexpr qsizetype SampleNames = 5;
        QStringList names;
        qsizetype folders = 0;
        for (const auto& r : requests) {
            if (r.entry.isDirectory) ++folders;
            if (names.size() < SampleNames) names << (r.entry.isDirectory ? r.entry.name + "/" : r.entry.name);
        }
        const auto count = qsizetype(requests.size());
        QString text = count == 1
            ? QStringLiteral("Permanently delete \"%1\"?").arg(names.first())
            : QStringLiteral("Permanently delete %1 items?").arg(count);
        if (count > 1) {
            text += "\n\n  " + names.join("\n  ");
            if (count > names.size()) text += QStringLiteral("\n  …and %1 more").arg(count - names.size());
        }
        if (count == 1 && folders == 1) text += QStringLiteral("\n\nThis is a folder: everything inside it will be deleted too.");
        else if (folders == 1) text += QStringLiteral("\n\n1 of these is a folder: everything inside it will be deleted too.");
        else if (folders > 1) text += QStringLiteral("\n\n%1 of these are folders: everything inside them will be deleted too.").arg(folders);
        text += "\n\nThis cannot be undone.";
        QMessageBox box(QMessageBox::Warning, "Delete Permanently", text, QMessageBox::Yes | QMessageBox::Cancel, this);
        box.setTextFormat(Qt::PlainText); // filenames are not markup
        box.setDefaultButton(QMessageBox::Cancel);
        if (box.exec() != QMessageBox::Yes) return;
    }
    controller_->performFileOperations(std::move(requests));
}

void MainWindow::updateResultStatus()
{
    if (!resultStatusValid_ || !model_ || !tableView_->selectionModel()) {
        return;
    }

    const QString found = QStringLiteral("%L1 objects").arg(model_->rowCount());
    const QString timing = QStringLiteral("found in %1 ms").arg(lastSearchElapsedMs_, 0, 'f', 2);

    // Straight from the selection ranges: no QModelIndex or row list per selected row.
    const FileModel::SelectionStats stats = model_->selectionStats(tableView_->selectionModel()->selection());
    const qsizetype selected = stats.files + stats.folders;
    if (selected == 0) {
        statusBar()->showMessage(QStringLiteral("%1 %2").arg(found, timing));
        return;
    }
    QString selection = QStringLiteral("%L1 selected").arg(selected);
    // Folder sizes aren't indexed, so the size only counts the selected files.
    if (stats.files > 0) {
        selection += QStringLiteral(", %1").arg(locale().formattedDataSize(
            qint64(stats.totalFileBytes), 1, QLocale::DataSizeTraditionalFormat));
    }
    statusBar()->showMessage(QStringLiteral("%1 (%2) %3").arg(found, selection, timing));
}

void MainWindow::copyShellQuotedPaths()
{
    const QStringList paths = fullPathsForRows(actionRows());

    if (!paths.isEmpty()) {
        QApplication::clipboard()->setText(FileOperations::shellQuotePaths(paths));
    }
}

void MainWindow::copyAllResultPaths()
{
    const int count = model_ ? model_->rowCount() : 0;

    if (count <= 0) {
        return;
    }

    if (count > CopyAllPathsConfirmationThreshold) {
        const auto answer = QMessageBox::question(
            this,
            QStringLiteral("Copy %L1 Paths?").arg(count),
            QStringLiteral(
                "You are about to copy %L1 paths to the clipboard.\n\n"
                "This can use a lot of memory. Export Results… writes them to a file instead."
            ).arg(count),
            QMessageBox::Cancel | QMessageBox::Yes,
            QMessageBox::Cancel
        );

        if (answer != QMessageBox::Yes) {
            return;
        }
    }

    QApplication::setOverrideCursor(Qt::WaitCursor);
    QStringList paths;
    paths.reserve(count);

    for (int row = 0; row < count; ++row) {
        const QString path = fullPathForRow(row);

        if (!path.isEmpty()) {
            paths.append(path);
        }
    }

    QApplication::clipboard()->setText(paths.join(QLatin1Char('\n')));
    QApplication::restoreOverrideCursor();
    showTemporaryStatus(QStringLiteral("Copied %L1 paths").arg(paths.size()), 3000);
}

void MainWindow::exportResults()
{
    if (!model_ || model_->rowCount() <= 0) {
        showTemporaryStatus(QStringLiteral("No results to export"), 3000);
        return;
    }

    const QString csvFilter = QStringLiteral("CSV (*.csv)");
    const QString txtFilter = QStringLiteral("Text, one path per line (*.txt)");
    const QString efuFilter = QStringLiteral("Everything File List (*.efu)");
    QString selectedFilter = csvFilter;
    QString fileName = QFileDialog::getSaveFileName(
        this,
        QStringLiteral("Export Results"),
        QDir::home().filePath(QStringLiteral("results.csv")),
        QStringList{csvFilter, txtFilter, efuFilter}.join(QStringLiteral(";;")),
        &selectedFilter
    );

    if (fileName.isEmpty()) {
        return;
    }

    // A name typed without a known extension takes the chosen filter's.
    if (!FileOperations::exportFormatForFileName(fileName)) {
        fileName += selectedFilter == txtFilter ? QStringLiteral(".txt")
                  : selectedFilter == efuFilter ? QStringLiteral(".efu")
                  : QStringLiteral(".csv");
    }

    const auto format = FileOperations::exportFormatForFileName(fileName);
    if (!format) {
        QMessageBox::warning(this, QStringLiteral("Export Results"),
                             QStringLiteral("Choose a .csv, .txt or .efu file name."));
        return;
    }

    QString error;
    QApplication::setOverrideCursor(Qt::WaitCursor);
    const bool ok = FileOperations::exportResults(fileName, *format, *model_, &error);
    QApplication::restoreOverrideCursor();

    if (!ok) {
        QMessageBox box(QMessageBox::Warning, QStringLiteral("Export Results"),
                        QStringLiteral("Could not export the results to %1.\n\n%2")
                            .arg(QDir::toNativeSeparators(fileName),
                                 error.isEmpty() ? QStringLiteral("Unknown error.") : error),
                        QMessageBox::Ok, this);
        box.setTextFormat(Qt::PlainText);
        box.exec();
        return;
    }

    showTemporaryStatus(QStringLiteral("Exported %L1 results to %2")
                            .arg(model_->rowCount()).arg(QFileInfo(fileName).fileName()), 5000);
}

void MainWindow::searchInFolder(const QString& folderPath)
{
    const QString scope = LaunchArguments::folderScopeQuery(folderPath);

    if (scope.isEmpty() || !searchLine_) {
        return;
    }

    searchLine_->setText(scope + QLatin1Char(' '));
    searchLine_->setFocus();
    searchLine_->setCursorPosition(int(searchLine_->text().size()));
}

void MainWindow::addOpenWithMenu(QMenu& menu, const QString& filePath)
{
    const QList<FileOperations::OpenWithApp> apps = FileOperations::applicationsForFile(filePath);
    auto* openWith = menu.addMenu(QIcon::fromTheme(QStringLiteral("document-open")), QStringLiteral("Open With"));

    if (apps.isEmpty()) {
        openWith->addAction(QStringLiteral("No applications found"))->setEnabled(false);
        return;
    }

    for (const FileOperations::OpenWithApp& app : apps) {
        const QIcon icon = QDir::isAbsolutePath(app.iconName) ? QIcon(app.iconName) : QIcon::fromTheme(app.iconName);
        auto* action = openWith->addAction(icon, menuTextFromUserText(app.name));
        if (app.isDefault) {
            QFont font = action->font();
            font.setBold(true);
            action->setFont(font);
            action->setStatusTip(QStringLiteral("Default application"));
        }
        connect(action, &QAction::triggered, this, [this, id = app.id, name = app.name, filePath] {
            recordSearchHistory();
            QString error;
            if (!FileOperations::launchWithApplication(id, {filePath}, &error)) {
                showTemporaryStatus(error.isEmpty()
                    ? QStringLiteral("Could not open with %1").arg(name)
                    : QStringLiteral("Could not open with %1: %2").arg(name, error), 5000);
            }
        });
        if (app.isDefault && apps.size() > 1) openWith->addSeparator();
    }
}

void MainWindow::recordSearchHistory()
{
    if (!searchLine_) {
        return;
    }

    // Ignored (returns false) while history is off or the text is blank.
    Preferences().addSearchHistoryEntry(searchLine_->text());
}

void MainWindow::showSearchHistoryMenu()
{
    if (!searchLine_) {
        return;
    }

    Preferences preferences;
    const bool enabled = preferences.searchHistoryEnabled();
    const QStringList history = enabled ? preferences.searchHistory() : QStringList{};

    QMenu menu(this);

    if (!enabled) {
        menu.addAction(QStringLiteral("Search history is off (enable in Settings)"))->setEnabled(false);
        connect(menu.addAction(QIcon::fromTheme(QStringLiteral("configure")), QStringLiteral("Open Settings…")),
                &QAction::triggered, this, [this] {
                    if (controller_) controller_->showPreferencesDialog(PreferencesDialogPage::UI);
                });
    } else if (history.isEmpty()) {
        menu.addAction(QStringLiteral("No search history yet"))->setEnabled(false);
    } else {
        const int maxWidth = std::max(240, searchLine_->width());
        for (const QString& query : history) {
            const QString text = searchLine_->fontMetrics().elidedText(query, Qt::ElideMiddle, maxWidth);
            auto* action = menu.addAction(menuTextFromUserText(text));
            action->setToolTip(query);
            connect(action, &QAction::triggered, this, [this, query] {
                searchLine_->setText(query);
                searchLine_->setFocus();
                searchLine_->setCursorPosition(int(query.size()));
            });
        }
        menu.addSeparator();
        connect(menu.addAction(QIcon::fromTheme(QStringLiteral("edit-clear-history")), QStringLiteral("Clear History")),
                &QAction::triggered, this, [] { Preferences().clearSearchHistory(); });
    }

    searchLine_->setFocus();
    menu.exec(searchLine_->mapToGlobal(QPoint(0, searchLine_->height())));
    refreshDirtyLiveUpdatesIfNeeded();
}

void MainWindow::setIndexVisibility(bool includeHidden, bool includeSystem)
{
    if (controller_) {
        // Saves the policy and applies it to every window; indexesChanged then
        // re-syncs these actions (and every other window's) from Preferences.
        controller_->setIndexVisibility(includeHidden, includeSystem);
    }

    showTemporaryStatus(QStringLiteral("Hidden files %1, system files %2")
                            .arg(includeHidden ? QStringLiteral("shown") : QStringLiteral("hidden"),
                                 includeSystem ? QStringLiteral("shown") : QStringLiteral("hidden")), 3000);
}

void MainWindow::syncIndexVisibilityActions()
{
    const IndexPolicy policy = Preferences().indexPolicy();

    for (auto [action, checked] : {std::pair{showHiddenAct_, policy.includeHidden},
                                   std::pair{showSystemAct_, policy.includeSystem}}) {
        if (action && action->isChecked() != checked) {
            const QSignalBlocker blocker(action);
            action->setChecked(checked);
        }
    }
}

void MainWindow::restoreColumnState(const QByteArray& state)
{
    auto* header = tableView_->horizontalHeader();
    const int saved = state.isEmpty() ? 0 : savedHeaderSectionCount(state);
    bool restored = false;
    int knownColumns = 0;

    if (saved > 0 && saved < SearchResultColumn::Count) {
        // Saved before Extension/Type existed.
        restored = restoreShorterHeaderState(header, state, saved);
        knownColumns = restored ? saved : 0;
    } else if (saved != 0) {
        // Current layout, or one we can't read but Qt may: trust what Qt restores.
        restored = header->restoreState(state);
        knownColumns = restored ? int(SearchResultColumn::Count) : 0;
    }

    // Columns added after the state was saved (Extension, Type) start with their defaults.
    for (int column = knownColumns; column < SearchResultColumn::Count; ++column) {
        tableView_->setColumnHidden(column, !SearchResultColumn::isVisibleByDefault(column));
        if (!restored) continue;
        tableView_->setColumnWidth(column, defaultColumnWidth(column));
    }
}

void MainWindow::applyDefaultColumnWidths()
{
    for (int column = 0; column < SearchResultColumn::Count; ++column) {
        tableView_->setColumnWidth(column, defaultColumnWidth(column));
    }
}

void MainWindow::saveColumnState() const
{
    Preferences preferences;
    WindowPreference state = preferences.windowState();
    state.columns = tableView_->horizontalHeader()->saveState();
    preferences.saveWindowState(state);
}

void MainWindow::ensureSortableSortColumn()
{
    auto* header = tableView_->horizontalHeader();

    if (!SearchResultColumn::isIndexSortable(header->sortIndicatorSection())) {
        lastSortSection_ = SearchResultColumn::Name;
        header->setSortIndicator(SearchResultColumn::Name, Qt::AscendingOrder);
    }

    previousSortSection_ = header->sortIndicatorSection();
    previousSortOrder_ = header->sortIndicatorOrder();
}

void MainWindow::promptAddBookmark()
{
    bool ok = false;
    const auto name = QInputDialog::getText(this, "Add Bookmark", "Name:", QLineEdit::Normal, searchLine_->text(), &ok);
    if (ok) saveBookmark(name);
}
