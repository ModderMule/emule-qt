#include "pch.h"
/// @file SearchPanel.cpp
/// @brief Search tab panel — implementation.

#include "panels/SearchPanel.h"
#include "utils/Clipboard.h"
#include "utils/AsyncMessageBox.h"

#include "app/IpcClient.h"
#include "app/UiState.h"
#include "controls/CheckComboBox.h"
#include "controls/FilterEdit.h"
#include "controls/SearchResultsProxy.h"
#include "controls/AbstractListView.h"
#include "controls/DownloadListModel.h"
#include "controls/FitTextTabBar.h"
#include "controls/IndexerResultsModel.h"
#include "controls/SearchResultsModel.h"
#include "dialogs/FindInListDialog.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/CountryFlags.h"
#include "utils/IpcFeedback.h"
#include "utils/ListActivation.h"
#include "utils/Log.h"
#include "utils/MenuUtils.h"
#include "utils/StringUtils.h"
#include "utils/ArchiveContentsIpc.h"
#include "utils/MetaResultActions.h"
#include "utils/PreviewLauncher.h"
#include "utils/SearchMethods.h"
#include "utils/StatusBarNotifier.h"
#include "utils/Ed2kLinkImporter.h"
#include "utils/Ed3kLinkMenu.h"
#include "dialogs/PeerPreviewDialog.h"
#include "utils/ViewNavigation.h"
#include "utils/MenuDump.h"
#include "utils/WebServices.h"
#include "media/MediaInfo.h"
#include "prefs/Preferences.h"
#include "search/SearchExprParser.h"
#include "search/SearchParams.h"

#include "IpcMessage.h"
#include "app/Ed3kLiveWatch.h"
#include "app/SkinIcons.h"
#include "utils/ScrollMessageBox.h"
#include "utils/ArgStr.h"

#include <set>
#include <QMouseEvent>
#include <QApplication>
#include <QShortcut>
#include <QPointer>
#include <QTimer>
#include <QComboBox>
#include <QDateTime>
#include <QElapsedTimer>
#include <QCompleter>
#include <QAbstractItemView>
#include <QKeyEvent>
#include <QFile>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QIcon>
#include <QItemSelectionModel>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QLineEdit>
#include <QProcess>
#include <QMenu>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSortFilterProxyModel>
#include <QCheckBox>
#include <QSpinBox>
#include <QStringList>
#include <QStringListModel>
#include <QTabBar>
#include <QScrollBar>
#include <QTreeView>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <utility>

namespace eMule {

using namespace Ipc;

namespace {

QStringList stringsOf(const QCborValue& list)
{
    QStringList out;
    for (const auto& value : list.toArray())
        out.append(value.toString());
    return out;
}

/// The MediaFilter fields of StartSearch and StartIndexerSearch.
void appendMediaFilter(IpcMessage& msg, const MediaFilter& f)
{
    msg.append(QCborArray::fromStringList(f.audioLanguages));
    msg.append(f.allAudioLanguages);
    msg.append(QCborArray::fromStringList(f.subtitleLanguages));
    msg.append(QCborArray::fromStringList(f.videoQuality));
}

/// What MetaResultActions needs of an eNode row.
MetaResultActions::Row metaRow(const SearchResultRow& r)
{
    return {.hash = r.hash, .name = r.fileName, .kind = r.metaKind, .ref = r.metaRef(), .magnet = r.magnet};
}

/// Whether a row has a Details view: the eD2K sheet (also for an ed3k row), a torrent's
/// or NZB's fetched file, or a web row's links. A magnet-only torrent and a link
/// container have none.
bool hasDetails(const SearchResultRow& r)
{
    return !r.isMeta() || r.isEd3k() || r.isUsenet() || r.isWeb() || (r.isTorrent() && !r.isMagnetOnly());
}

/// Rows the eD2K detail sheet serves: eD2K rows, and ed3k rows (their notes and metadata)
bool hasDetailSheet(const SearchResultRow& r)
{
    return !r.isMeta() || r.isEd3k();
}

/// UiState key for the shared search-results header layout (all tabs share it).
const QString kSearchHeaderKey = QStringLiteral("searchResults");

/// Its own key: an indexer tab's columns are Name/Size/Age/Category/Grabs/
/// Indexer, nothing like the ED2K set, and sharing a key would apply one's saved
/// widths to the other.
const QString kIndexerHeaderKey = QStringLiteral("searchResultsIndexer");

/// Torrent (Indexer) tabs: Seeders/Peers shown, Grabs hidden.
const QString kTorrentIndexerHeaderKey = QStringLiteral("searchResultsTorrentIndexer");

/// newznab top-level categories with a typed search mode
constexpr int kIndexerCatMovies = 2000;
constexpr int kIndexerCatTv = 5000;

/// A Torrent (Indexer) tab, as opposed to a Usenet one.
bool isTorrentIndexerTab(const SearchTab& tab)
{
    return tab.isIndexer() && tab.method == static_cast<int>(SearchType::TorrentIndexer);
}

const QString& headerKeyFor(const SearchTab& tab)
{
    if (!tab.isIndexer())
        return kSearchHeaderKey;
    return isTorrentIndexerTab(tab) ? kTorrentIndexerHeaderKey : kIndexerHeaderKey;
}

/// Caption of an indexer search's messages.
QString indexerSearchTitle(bool torrent)
{
    return torrent ? SearchPanel::tr("Torrent search") : SearchPanel::tr("Usenet search");
}

/// Longest a newly arrived result may wait before it shows up in the list.
/// Small enough that the list still fills visibly in real time, large enough
/// that a Kad flood collapses ~1500 full-list refetches into a few dozen.
constexpr int ResultRefreshWindowMs = 400;

} // namespace

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

SearchPanel::SearchPanel(QWidget* parent)
    : QWidget(parent)
{
    setupUi();
    setupAutoComplete();
}

SearchPanel::~SearchPanel()
{
    saveSearches();
}

// ---------------------------------------------------------------------------
// IPC wiring
// ---------------------------------------------------------------------------

void SearchPanel::setIpcClient(IpcClient* client)
{
    m_ipc = client;
    if (!m_ipc)
        return;
    if (MenuDump::level() > 0 && !findChild<QTimer*>(QStringLiteral("menuDump"))) {
        auto* dump = new QTimer(this);
        dump->setObjectName(QStringLiteral("menuDump"));
        connect(dump, &QTimer::timeout, this, &SearchPanel::dumpEd3kMenus);
        dump->start(20'000);
    }

    m_resultRefreshTimer = new QTimer(this);
    m_resultRefreshTimer->setSingleShot(true);
    m_resultRefreshTimer->setInterval(ResultRefreshWindowMs);
    connect(m_resultRefreshTimer, &QTimer::timeout, this, [this] { drainDirtySearches(); });

    connect(m_ipc, &IpcClient::searchResultReceived, this, &SearchPanel::onSearchResultPush);
    connect(m_ipc, &IpcClient::searchPreviewReceived, this, &SearchPanel::onSearchPreviewPush);
    // Download To needs the list before the menu opens, not after a round trip.
    connect(m_ipc, &IpcClient::categoriesChanged, this,
            [this](const Ipc::IpcMessage&) { requestCategories(); });
    // set before the core answers: ask again once connected
    connect(m_ipc, &IpcClient::connected, this, &SearchPanel::requestCategories);
    requestCategories();
    connect(m_ipc, &IpcClient::indexerResultsReceived, this,
            &SearchPanel::onIndexerResultsPush);
    connect(m_ipc, &IpcClient::indexerSearchProgress, this,
            &SearchPanel::onIndexerProgressPush);
    connect(m_ipc, &IpcClient::indexerSearchFinished, this,
            &SearchPanel::onIndexerFinishedPush);
    connect(m_ipc, &IpcClient::downloadAdded, this, [this]{ refreshKnownTypes(); });
    connect(m_ipc, &IpcClient::downloadRemoved, this, [this]{ refreshKnownTypes(); });
    // eNode torrent/web/container rows: their release came or went (#308)
    connect(m_ipc, &IpcClient::torrentAdded, this, [this]{ scheduleKnownTypesRefresh(); });
    connect(m_ipc, &IpcClient::torrentRemoved, this, [this]{ scheduleKnownTypesRefresh(); });
    // hoster items push on every tick: only a new one or one that completed counts
    connect(m_ipc, &IpcClient::hosterItemChanged, this, [this](const IpcMessage& msg) {
        constexpr int kHosterStateComplete = 8;   // Ed3kHosterJoin::State::Complete
        const QCborMap item = msg.fieldMap(0);
        const qint64 id = item.value(QStringLiteral("id")).toInteger();
        const bool complete = item.value(QStringLiteral("state")).toInteger() == kHosterStateComplete;
        const auto it = m_hosterComplete.constFind(id);
        if (it != m_hosterComplete.cend() && *it == complete)
            return;
        m_hosterComplete.insert(id, complete);
        scheduleKnownTypesRefresh();
    });
    connect(m_ipc, &IpcClient::hosterItemRemoved, this, [this](const IpcMessage& msg) {
        if (m_hosterComplete.remove(msg.fieldInt(0)))
            scheduleKnownTypesRefresh();
    });
    // ed3k downloads push on every tick: ask again only when one came, went or changed state
    connect(m_ipc, &IpcClient::ed3kDownloadsChanged, this, [this](const IpcMessage& msg) {
        const qint64 states = msg.fieldMap(0).value(QStringLiteral("states")).toInteger();
        if (std::exchange(m_ed3kDownloadStates, states) != states)
            refreshKnownTypes();
    });
    // Terminal events only. PushUsenetQueueItem fires continuously while a release
    // downloads, and re-asking on every one of those would be a lookup per tick.
    connect(m_ipc, &IpcClient::usenetItemFinished, this,
            [this]{ refreshUsenetKnownTypes(); });
    connect(m_ipc, &IpcClient::usenetItemRemoved, this,
            [this]{ refreshUsenetKnownTypes(); });
    connect(m_ipc, &IpcClient::searchStateChanged, this, &SearchPanel::onSearchStatePush);
    connect(m_ipc, &IpcClient::globalSearchProgress, this, [this](const IpcMessage& msg) {
        const auto searchID = static_cast<uint32_t>(msg.fieldInt(0));
        const bool running = msg.fieldBool(3);
        m_sweepSearchID = running ? searchID : 0;
        m_sweepAsked = static_cast<int>(msg.fieldInt(1));
        m_sweepTotal = static_cast<int>(msg.fieldInt(2));
        updateSweepProgress();
    });

    onMethodChanged();   // the form was built before its filters

    loadSearches();
    refreshKnownTypes();
}

void SearchPanel::setDownloadModel(DownloadListModel* model)
{
    if (m_downloadModel)
        disconnect(m_downloadModel, nullptr, this, nullptr);
    m_downloadModel = model;
    for (const SearchTab& tab : m_tabs) {
        if (tab.model) {
            tab.model->setPausedLookup(pausedLookup());
            tab.model->setFeedLookup(feedLookup());
        }
    }
    if (!model)
        return;
    // a pause or resume recolours rows (MFC Fg_DownloadStopped); colours are taken at paint
    const auto repaint = [this] { m_resultView->viewport()->update(); };
    connect(model, &QAbstractItemModel::dataChanged, this, repaint);
    connect(model, &QAbstractItemModel::modelReset, this, repaint);
    connect(model, &QAbstractItemModel::rowsInserted, this, repaint);
    connect(model, &QAbstractItemModel::rowsRemoved, this, repaint);
}

void SearchPanel::applyDisplayOptions()
{
    m_forcedMethod = -1;
    rebuildMethodCombo();
    m_resultView->applyExtColumns(thePrefs.showExtControls());
    m_feedsBtn->setVisible(thePrefs.showExtControls());
    updateIndexOnlyCheck();
    updateLanguageFilter();
    updateNetworkChecks();   // candidate files may have been switched
    for (SearchTab& tab : m_tabs)
        if (tab.model)
            applyMergeNetworks(*tab.model);
}

void SearchPanel::setEd3kMethodVisible(bool visible)
{
    // ed3k and its live channel search (batch 14: SearchType::Ed3kLive) come and go together
    m_ed3kMethods = visible;
    rebuildMethodCombo();
    updateLanguageFilter();
}

void SearchPanel::setTorrentSearchVisible(bool visible)
{
    m_torrentMethods = visible;
    rebuildMethodCombo();
    if (m_showTorrentCheck && m_showTorrentCheck->isHidden() == visible) {
        m_showTorrentCheck->setVisible(visible);
        for (SearchTab& tab : m_tabs)
            applyNetworkFilter(tab);
    }
}

void SearchPanel::startSearchFromExternal(const QString& expression,
                                          const QString& fileType,
                                          int method,
                                          const QString& tabTitle,
                                          const QString& targetKeyword)
{
    if (fileType.isEmpty() && method < 0 && tabTitle.isEmpty()) {
        // Plain hand-off ("Search Related Files"): behave as if the user typed and pressed
        // Start, so the visible filter settings apply.
        m_nameEdit->setText(expression);
        onStartSearch();
        return;
    }

    // Parameterized hand-off: build the request from the arguments alone and leave the
    // filter UI untouched, so a leftover filter cannot discard every result.
    SearchRequest req;
    req.expression = expression;
    req.fileType   = fileType;
    req.method     = method >= 0 ? method : m_methodCombo->currentData().toInt();
    req.tabTitle   = tabTitle;
    req.targetKeyword = targetKeyword;
    sendSearchRequest(req);
}

void SearchPanel::selectMethod(int searchType)
{
    if (m_methodCombo->findData(searchType) < 0) {
        m_forcedMethod = searchType;
        rebuildMethodCombo();
    }
    if (const int idx = m_methodCombo->findData(searchType); idx >= 0)
        m_methodCombo->setCurrentIndex(idx);
}

void SearchPanel::startRelatedSearch(const QStringList& hashes, const QStringList& names)
{
    if (hashes.isEmpty())
        return;

    // Syntax: related::<file hash>[::<file hash>…] — an ordinary server search
    // (srchybrid/SearchResultsWnd.cpp:1665-1692).
    QString title = tr("Related") + QStringLiteral(": ") + names.join(QStringLiteral(", "));
    if (title.size() > 50)
        title = title.left(47) + QStringLiteral("...");
    startSearchFromExternal(QStringLiteral("related::") + hashes.join(QStringLiteral("::")),
                            {}, /*Ed2k Server*/ 1, title);
}

// ---------------------------------------------------------------------------
// UI setup
// ---------------------------------------------------------------------------

void SearchPanel::setupUi()
{
    auto* mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(4, 4, 4, 4);
    mainLayout->setSpacing(2);

    mainLayout->addWidget(createSearchBar());

    // Tab bar for multiple searches
    // Tabs fit their full "title (count)"; scroll arrows once they overflow
    m_tabBar = new FitTextTabBar(this);
    m_tabBar->setTabsClosable(true);
    m_tabBar->setVisible(false);
    connect(m_tabBar, &QTabBar::currentChanged, this, &SearchPanel::onTabChanged);
    connect(m_tabBar, &QTabBar::tabCloseRequested, this, &SearchPanel::onTabCloseRequested);
    connect(m_tabBar, &QTabBar::tabBarDoubleClicked, this, &SearchPanel::onTabDoubleClicked);
    m_tabBar->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_tabBar, &QTabBar::customContextMenuRequested, this, &SearchPanel::onTabContextMenu);
    m_tabBar->installEventFilter(this);   // middle click closes; show/hide carries the filter box

    // Filter box to the right of the tabs (MFC IDC_FILTER); one filter for every tab
    m_filterEdit = new FilterEdit(this);
    m_filterEdit->setFixedWidth(200);
    m_filterEdit->setVisible(false);
    connect(m_filterEdit, &FilterEdit::filterChanged, this,
            [this](const QStringList& tokens, int column) {
        m_filterTokens = tokens;
        m_filterColumn = column;
        applyTextFilter();
    });

    auto* tabRow = new QHBoxLayout;
    tabRow->setContentsMargins(0, 0, 0, 0);
    tabRow->addWidget(m_tabBar, 0, Qt::AlignLeft);
    tabRow->addStretch(1);
    tabRow->addWidget(m_filterEdit);
    mainLayout->addLayout(tabRow);

    // Results tree view
    m_resultView = new ListTreeView(this);
    // Decorated per tab in setupResultHeader(): eD2K lists expand to a file's names
    m_resultView->setRootIsDecorated(false);
    m_resultView->setAlternatingRowColors(true);
    m_resultView->setSortingEnabled(true);
    m_resultView->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_resultView->setContextMenuPolicy(Qt::CustomContextMenu);
    m_resultView->setAllColumnsShowFocus(true);
    // Type icon + full-size network badge / marks, not squeezed into 16 px
    m_resultView->setItemDelegateForColumn(SearchResultsModel::ColFileName,
                                           new FlagDecorationDelegate(m_resultView));
    m_resultView->setItemDelegateForColumn(SearchResultsModel::ColNetworks,
                                           new FlagDecorationDelegate(m_resultView));
    // both models' Audio column: flags side by side; repainted when flags are switched
    CountryFlags::bindFlagColumn(m_resultView, SearchResultsModel::ColAudioLanguages);
    for (const int column : {int(IndexerResultsModel::ColAudioLanguages), int(IndexerResultsModel::ColSubtitles),
                             int(SearchResultsModel::ColSubtitles)})
        m_resultView->setItemDelegateForColumn(column, new FlagDecorationDelegate(m_resultView));
    connect(m_resultView, &QTreeView::customContextMenuRequested, this, &SearchPanel::onResultContextMenu);
    connect(m_resultView, &QTreeView::doubleClicked, this, &SearchPanel::onResultDoubleClicked);
    connect(m_resultView->verticalScrollBar(), &QScrollBar::valueChanged, this,
            &SearchPanel::loadMoreIfAtEnd);
    // A list short enough to need no scrollbar is at its end too; looked at once
    // the view has laid the rows out.
    m_loadMoreTimer = new QTimer(this);
    m_loadMoreTimer->setSingleShot(true);
    m_loadMoreTimer->setInterval(100);
    connect(m_loadMoreTimer, &QTimer::timeout, this, &SearchPanel::loadMoreIfAtEnd);
    connect(m_resultView->verticalScrollBar(), &QScrollBar::rangeChanged, m_loadMoreTimer,
            qOverload<>(&QTimer::start));

    // MFC CSearchListCtrl (srchybrid/SearchListCtrl.cpp:800, :817): Enter downloads the
    // selection, exactly as a double click does, and Alt+Enter opens the result sheet.
    // Del removes results from the list, Ctrl+C copies eD2K links (SearchListCtrl.cpp:804,
    // :1465), Ctrl+F/F3 find. The tab-level Ctrl+W lives in setupUi's shortcut.
    ListKeyHandlers keys;
    keys.activate = [this](const QModelIndex& index) {
        const auto rows = selectedResultRows();
        downloadResults(rows.isEmpty() ? QModelIndexList{index} : rows);
    };
    keys.details = [this](const QModelIndex& index) { showResultDetails(index); };
    keys.middleClick = keys.details;   // SearchResultsWnd.cpp:184-196
    keys.remove = [this] { removeSelectedResults(); };
    keys.copy = [this] { copySelectedEd2kLinks(); };
    keys.find = true;
    bindListKeys(m_resultView, std::move(keys));

    // MFC CSearchDlg::PreTranslateMessage (SearchDlg.cpp:283): Ctrl+W closes the
    // current search tab. QKeySequence::Close is Cmd+W on macOS.
    auto* closeTabShortcut = new QShortcut(QKeySequence::Close, this);
    closeTabShortcut->setContext(Qt::WidgetWithChildrenShortcut);
    connect(closeTabShortcut, &QShortcut::activated, this, [this] {
        if (m_tabBar->currentIndex() >= 0)
            closeSearch(m_tabBar->currentIndex());
    });
    mainLayout->addWidget(m_resultView, 1);

    // Bottom bar — Download on the left (matches MFC)
    auto* bottomLayout = new QHBoxLayout;
    bottomLayout->setContentsMargins(0, 0, 0, 0);
    m_downloadBtn = new QPushButton(tr("Download"), this);
    m_downloadBtn->setEnabled(false);
    connect(m_downloadBtn, &QPushButton::clicked, this, [this] {
        downloadResults(selectedResultRows());
    });
    bottomLayout->addWidget(m_downloadBtn);
    // The category a download goes to (MFC IDC_STATIC_DLTOof + IDC_CATTAB2, emule.rc:130-132),
    // shown only once there is more than "All".
    m_downloadToLabel = new QLabel(QStringLiteral("->"), this);
    m_downloadToLabel->setVisible(false);
    bottomLayout->addWidget(m_downloadToLabel);
    m_categoryTabs = new QTabBar(this);
    m_categoryTabs->setDrawBase(false);
    m_categoryTabs->setExpanding(false);
    m_categoryTabs->setVisible(false);
    bottomLayout->addWidget(m_categoryTabs);
    m_statusLabel = new QLabel(this);
    bottomLayout->addWidget(m_statusLabel, 1);
    m_closeAllBtn = new QPushButton(tr("Close All Searches"), this);
    connect(m_closeAllBtn, &QPushButton::clicked, this, &SearchPanel::closeAllSearches);
    bottomLayout->addWidget(m_closeAllBtn);
    mainLayout->addLayout(bottomLayout);

    // The header is bound in setupResultHeader() once a tab's model is attached —
    // binding here, with no model and therefore no sections, cannot restore.

    // Context menu
    m_contextMenu = new QMenu(this);
}

QWidget* SearchPanel::createSearchBar()
{
    auto* container = new QWidget(this);
    auto* grid = new QGridLayout(container);
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setHorizontalSpacing(4);
    grid->setVerticalSpacing(2);

    // Row 0: Name label + edit field
    auto* nameRow = new QHBoxLayout;
    nameRow->setSpacing(4);
    auto* nameLabel = new QLabel(tr("&Name:"), container);
    nameRow->addWidget(nameLabel);
    m_nameEdit = new QLineEdit(container);
    nameLabel->setBuddy(m_nameEdit);
    m_nameEdit->setPlaceholderText(tr("Enter search keywords..."));
    connect(m_nameEdit, &QLineEdit::returnPressed, this, &SearchPanel::onStartSearch);
    m_nameEdit->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_nameEdit, &QLineEdit::customContextMenuRequested, this, &SearchPanel::showNameEditContextMenu);
    m_nameEdit->installEventFilter(this);   // focus-in re-reads the history
    nameRow->addWidget(m_nameEdit, 1);
    grid->addLayout(nameRow, 0, 0);

    // Row 1: Type + Method + Reset + Feeds
    auto* typeRow = new QHBoxLayout;
    typeRow->setSpacing(4);
    auto* typeLabel = new QLabel(tr("T&ype:"), container);
    typeRow->addWidget(typeLabel);
    m_typeCombo = new QComboBox(container);
    typeLabel->setBuddy(m_typeCombo);
    fillTypeCombo(false);
    connect(m_typeCombo, &QComboBox::currentIndexChanged, this, &SearchPanel::onTypeChanged);
    typeRow->addWidget(m_typeCombo);
    typeRow->addWidget(new QLabel(tr("Method:"), container));
    m_methodCombo = new QComboBox(container);
    m_ed3kMethods = thePrefs.ed3kEnabled();
    m_torrentMethods = thePrefs.btEnabled();
    rebuildMethodCombo();
    connect(m_methodCombo, &QComboBox::currentIndexChanged, this, &SearchPanel::onMethodChanged);
    typeRow->addWidget(m_methodCombo);
    // ed3k: skip the Kad walk, ask only the index node the eD2K server named (spec §11)
    m_indexOnlyCheck = new QCheckBox(tr("Index node only"), container);
    m_indexOnlyCheck->setToolTip(tr("Ask only the connected ed3k index node, no Kad walk. "
                                    "Finds what was published to that node."));
    typeRow->addWidget(m_indexOnlyCheck);
    updateIndexOnlyCheck();
    m_resetBtn = new QPushButton(tr("&Reset"), container);
    connect(m_resetBtn, &QPushButton::clicked, this, [this] {
        onResetFilters();
        // not in onResetFilters(): a tab double click wipes the form, not the view
        m_showUsenetCheck->setChecked(true);
        m_showKadCheck->setChecked(true);
        m_showTorrentCheck->setChecked(true);
        m_showWebCheck->setChecked(true);
        m_completeOnlyCheck->setChecked(false);
        m_hideRelatedCheck->setChecked(true);
        m_mergeNetworksCheck->setChecked(true);
    });
    typeRow->addWidget(m_resetBtn);
    m_feedsBtn = new QPushButton(tr("Feeds"), container);
    m_feedsBtn->setToolTip(tr("Open the RSS feed options"));
    m_feedsBtn->setVisible(thePrefs.showExtControls());   // advanced mode only
    connect(m_feedsBtn, &QPushButton::clicked, this, &SearchPanel::feedOptionsRequested);
    typeRow->addWidget(m_feedsBtn);
    // here, not with the boxes below: that row is the wide one
    typeRow->addSpacing(8);
    m_mergeNetworksCheck = new QCheckBox(tr("Merge networks"), container);
    m_mergeNetworksCheck->setChecked(theUiState.searchMergeNetworks());
    typeRow->addWidget(m_mergeNetworksCheck);
    connect(m_mergeNetworksCheck, &QCheckBox::toggled, this, &SearchPanel::onNetworkFilterChanged);

    typeRow->addStretch();
    grid->addLayout(typeRow, 1, 0);

    // What the server found on other networks. The protocol cannot leave them
    // out of an answer, so these hide rows. Own row under Reset, not in the filter
    // area: that one scrolls and would bury them. Not beside Reset either: that
    // row set the main window's minimum width.
    auto* networkRow = new QHBoxLayout;
    networkRow->setSpacing(8);
    // blends: the box also asks the servers' catalogues (SearchRequest::blendMeta)
    const auto addNetworkCheck = [&](const QString& text, const QString& icon, bool on, bool blends) {
        auto* check = new QCheckBox(text, container);
        check->setIcon(skinIcon(icon));
        check->setChecked(on);
        check->setToolTip(blends ? tr("Show results the server found on this network. "
                                      "New eD2K and Kad searches also ask the servers' catalogues of it.")
                                 : tr("Show results the server found on this network"));
        networkRow->addWidget(check);
        connect(check, &QCheckBox::toggled, this, &SearchPanel::onNetworkFilterChanged);
        return check;
    };
    m_showUsenetCheck = addNetworkCheck(tr("Usenet results"), QStringLiteral(":/icons/Usenet.ico"),
                                        theUiState.searchShowUsenet(), true);
    m_showKadCheck = addNetworkCheck(tr("Kad results"), QStringLiteral(":/icons/Kad.ico"),
                                     theUiState.searchShowKad(), false);
    m_showTorrentCheck = addNetworkCheck(tr("Torrent results"), QStringLiteral(":/icons/Torrent.ico"),
                                         theUiState.searchShowTorrent(), true);
    m_showWebCheck = addNetworkCheck(tr("Web results"), QStringLiteral(":/icons/Web.ico"),
                                     theUiState.searchShowWeb(), true);
    setTorrentSearchVisible(thePrefs.btEnabled());
    m_completeOnlyCheck = new QCheckBox(tr("Complete files only"), container);
    m_completeOnlyCheck->setChecked(theUiState.searchCompleteOnly());
    m_completeOnlyCheck->setToolTip(tr("Hide files that nobody shares completely: no complete source, or a "
                                       "torrent without seeders. On Kad the count is what publishers last "
                                       "reported. Usenet and web results have no sources and stay."));
    networkRow->addWidget(m_completeOnlyCheck);
    connect(m_completeOnlyCheck, &QCheckBox::toggled, this, &SearchPanel::onNetworkFilterChanged);
    // A torrent, NZB or web page comes with every file in it, matching or not
    m_hideRelatedCheck = new QCheckBox(tr("Hide related folder content"), container);
    m_hideRelatedCheck->setChecked(theUiState.searchHideRelatedContent());
    m_hideRelatedCheck->setToolTip(tr("Hide the files of a torrent, Usenet or web release whose name "
                                      "lacks a search keyword. The release itself stays. Shown anyway "
                                      "when nothing else would be left."));
    networkRow->addWidget(m_hideRelatedCheck);
    connect(m_hideRelatedCheck, &QCheckBox::toggled, this, &SearchPanel::onNetworkFilterChanged);
    networkRow->addStretch();
    grid->addLayout(networkRow, 2, 0);

    // Column 1: Scrollable filter area spanning all rows
    m_filterWidget = new QWidget(container);
    auto* filterLayout = new QGridLayout(m_filterWidget);
    filterLayout->setContentsMargins(0, 0, 0, 0);
    filterLayout->setHorizontalSpacing(4);
    filterLayout->setVerticalSpacing(1);
    const auto ed2kOnly = [this](auto* widget) {
        m_ed2kOnlyFilters.append(widget);
        return widget;
    };
    const auto indexerOnly = [this](auto* widget) {
        m_indexerOnlyFilters.append(widget);
        return widget;
    };

    filterLayout->addWidget(new QLabel(tr("Min. Size [MB]:"), m_filterWidget), 0, 0);
    m_minSizeSpin = new QSpinBox(m_filterWidget);
    m_minSizeSpin->setRange(0, 999999);
    m_minSizeSpin->setSpecialValueText(QStringLiteral(" "));
    filterLayout->addWidget(m_minSizeSpin, 0, 1);

    filterLayout->addWidget(new QLabel(tr("Max. Size [MB]:"), m_filterWidget), 1, 0);
    m_maxSizeSpin = new QSpinBox(m_filterWidget);
    m_maxSizeSpin->setRange(0, 999999);
    m_maxSizeSpin->setSpecialValueText(QStringLiteral(" "));
    filterLayout->addWidget(m_maxSizeSpin, 1, 1);

    // not MFC, the next four; up here since the area scrolls
    const auto addCheckCombo = [&](const char* objectName, int row) {
        auto* combo = new CheckComboBox(m_filterWidget);
        combo->setObjectName(QLatin1StringView(objectName));
        combo->setMinimumContentsLength(1);
        combo->setFixedWidth(80);
        combo->setSummaryValues(true);
        combo->setEmptyText(tr("Any"));
        filterLayout->addWidget(combo, row, 1);
        return combo;
    };
    // the box is too narrow for its choices: they go before the help
    const auto bindTip = [this](CheckComboBox* combo, const QString& help) {
        const auto updateTip = [combo, help] {
            const QString names = combo->checkedTexts().join(QStringLiteral(", "));
            combo->setToolTip(names.isEmpty() ? help : names + QStringLiteral("\n\n") + help);
        };
        updateTip();
        connect(combo, &CheckComboBox::checkedChanged, this, updateTip);
    };

    filterLayout->addWidget(new QLabel(tr("Video Quality:"), m_filterWidget), 2, 0);
    m_qualityCombo = addCheckCombo("videoQualityFilter", 2);
    for (const char* resolution : {"2160p", "1440p", "1080p", "720p"})
        m_qualityCombo->addCheckItem(QLatin1StringView(resolution));
    m_qualityCombo->addCheckItem(tr("SD (up to 576p)"), kQualitySD);
    m_qualityCombo->addCheckItem(QStringLiteral("HDR"));
    m_qualityCombo->addCheckItem(QStringLiteral("Dolby Vision"), QStringLiteral("DV"));
    bindTip(m_qualityCombo, tr("Only videos with one of these resolutions, and with HDR or Dolby Vision if checked. "
                               "Read from the name of the result, or stated by the indexer. Results that say "
                               "nothing about it are left out."));

    m_languageLabel = new QLabel(tr("Audio Language:"), m_filterWidget);
    filterLayout->addWidget(m_languageLabel, 3, 0);
    m_languageCombo = addCheckCombo("audioLanguageFilter", 3);
    bindTip(m_languageCombo, tr("Only files with one of these audio languages, as stated by the ed3k publisher "
                                "or the indexer. Results without a stated language are left out, so eD2K and "
                                "Kad results are too."));
    m_allLanguagesCheck = new QCheckBox(tr("All selected languages"), m_filterWidget);
    m_allLanguagesCheck->setObjectName(QStringLiteral("allAudioLanguages"));
    m_allLanguagesCheck->setToolTip(tr("Only files that have every selected audio language, not just one of them."));
    filterLayout->addWidget(m_allLanguagesCheck, 4, 0, 1, 2);
    connect(m_languageCombo, &CheckComboBox::checkedChanged, this, &SearchPanel::updateLanguageFilter);

    m_subtitleLabel = new QLabel(tr("Subtitles:"), m_filterWidget);
    filterLayout->addWidget(m_subtitleLabel, 5, 0);
    m_subtitleCombo = addCheckCombo("subtitleLanguageFilter", 5);
    bindTip(m_subtitleCombo, tr("Only files with subtitles in one of these languages, as stated by the ed3k publisher "
                                "or the indexer. Results without stated subtitles are left out, so eD2K and "
                                "Kad results are too."));
    fillLanguageCombo();
    connect(CountryFlagsNotifier::instance(), &CountryFlagsNotifier::changed, this, &SearchPanel::fillLanguageCombo);

    filterLayout->addWidget(ed2kOnly(new QLabel(tr("Availability:"), m_filterWidget)), 6, 0);
    m_availSpin = new QSpinBox(m_filterWidget);
    m_availSpin->setRange(0, 999);
    m_availSpin->setSpecialValueText(QStringLiteral(" "));
    filterLayout->addWidget(ed2kOnly(m_availSpin), 6, 1);

    filterLayout->addWidget(ed2kOnly(new QLabel(tr("Complete Sources:"), m_filterWidget)), 7, 0);
    m_completeSpin = new QSpinBox(m_filterWidget);
    m_completeSpin->setRange(0, 999);
    m_completeSpin->setSpecialValueText(QStringLiteral(" "));
    filterLayout->addWidget(ed2kOnly(m_completeSpin), 7, 1);

    filterLayout->addWidget(ed2kOnly(new QLabel(tr("Extension:"), m_filterWidget)), 8, 0);
    m_extensionEdit = new QLineEdit(m_filterWidget);
    m_extensionEdit->setMaximumWidth(80);
    filterLayout->addWidget(ed2kOnly(m_extensionEdit), 8, 1);

    filterLayout->addWidget(ed2kOnly(new QLabel(tr("Codec:"), m_filterWidget)), 9, 0);
    // the ids files are published under (KnownFile, MFC); anything else can be typed
    m_codecCombo = new QComboBox(m_filterWidget);
    m_codecCombo->setObjectName(QStringLiteral("codecFilter"));
    m_codecCombo->setEditable(true);
    m_codecCombo->setInsertPolicy(QComboBox::NoInsert);
    m_codecCombo->setCompleter(nullptr);
    m_codecCombo->setMinimumContentsLength(1);
    m_codecCombo->setFixedWidth(80);
    for (const auto& [id, name] : {std::pair{"h264", "H.264 / AVC"}, {"hevc", "H.265 / HEVC"}, {"av1", "AV1"}}) {
        m_codecCombo->addItem(QLatin1StringView(id));
        m_codecCombo->setItemData(m_codecCombo->count() - 1, QLatin1StringView(name), Qt::ToolTipRole);
    }
    m_codecCombo->setCurrentIndex(-1);
    filterLayout->addWidget(ed2kOnly(m_codecCombo), 9, 1);

    filterLayout->addWidget(ed2kOnly(new QLabel(tr("Min. Bitrate [Kbit/s]:"), m_filterWidget)), 10, 0);
    m_minBitrateSpin = new QSpinBox(m_filterWidget);
    m_minBitrateSpin->setRange(0, 99999);
    m_minBitrateSpin->setSpecialValueText(QStringLiteral(" "));
    filterLayout->addWidget(ed2kOnly(m_minBitrateSpin), 10, 1);

    filterLayout->addWidget(ed2kOnly(new QLabel(tr("Min. Length [s]:"), m_filterWidget)), 11, 0);
    m_minLengthSpin = new QSpinBox(m_filterWidget);
    m_minLengthSpin->setRange(0, 99999);
    m_minLengthSpin->setSpecialValueText(QStringLiteral(" "));
    filterLayout->addWidget(ed2kOnly(m_minLengthSpin), 11, 1);

    filterLayout->addWidget(ed2kOnly(new QLabel(tr("Title:"), m_filterWidget)), 12, 0);
    m_titleEdit = new QLineEdit(m_filterWidget);
    m_titleEdit->setMaximumWidth(80);
    filterLayout->addWidget(ed2kOnly(m_titleEdit), 12, 1);

    filterLayout->addWidget(ed2kOnly(new QLabel(tr("Album:"), m_filterWidget)), 13, 0);
    m_albumEdit = new QLineEdit(m_filterWidget);
    m_albumEdit->setMaximumWidth(80);
    filterLayout->addWidget(ed2kOnly(m_albumEdit), 13, 1);

    filterLayout->addWidget(ed2kOnly(new QLabel(tr("Artist:"), m_filterWidget)), 14, 0);
    m_artistEdit = new QLineEdit(m_filterWidget);
    m_artistEdit->setMaximumWidth(80);
    filterLayout->addWidget(ed2kOnly(m_artistEdit), 14, 1);

    // indexer methods: typed TV/movie search (t=tvsearch, t=movie)
    filterLayout->addWidget(indexerOnly(new QLabel(tr("Season:"), m_filterWidget)), 15, 0);
    m_seasonSpin = new QSpinBox(m_filterWidget);
    m_seasonSpin->setRange(0, 999);
    m_seasonSpin->setSpecialValueText(QStringLiteral(" "));
    m_seasonSpin->setToolTip(tr("TV only: the season to search for. Indexers without a TV search "
                                "get it added to the keywords as S01."));
    filterLayout->addWidget(indexerOnly(m_seasonSpin), 15, 1);

    filterLayout->addWidget(indexerOnly(new QLabel(tr("Episode:"), m_filterWidget)), 16, 0);
    m_episodeSpin = new QSpinBox(m_filterWidget);
    m_episodeSpin->setRange(0, 9999);
    m_episodeSpin->setSpecialValueText(QStringLiteral(" "));
    m_episodeSpin->setToolTip(tr("TV only: the episode within the season."));
    filterLayout->addWidget(indexerOnly(m_episodeSpin), 16, 1);

    filterLayout->addWidget(indexerOnly(new QLabel(tr("IMDb ID:"), m_filterWidget)), 17, 0);
    m_imdbEdit = new QLineEdit(m_filterWidget);
    m_imdbEdit->setMaximumWidth(80);
    m_imdbEdit->setPlaceholderText(QStringLiteral("tt0133093"));
    m_imdbEdit->setToolTip(tr("Movies only: the film's IMDb ID, from its imdb.com address. "
                              "Finds the film whatever its release is called."));
    filterLayout->addWidget(indexerOnly(m_imdbEdit), 17, 1);

    auto* filterScroll = new QScrollArea(container);
    filterScroll->setWidget(m_filterWidget);
    filterScroll->setWidgetResizable(true);
    filterScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    filterScroll->setFrameShape(QFrame::NoFrame);
    // every row still shown here: the widest, and the scroll bar beside it
    filterScroll->setMinimumWidth(m_filterWidget->minimumSizeHint().width()
                                  + filterScroll->verticalScrollBar()->sizeHint().width() + 2);
    updateLanguageFilter();   // no change signal when the panel starts on its method
    // Column 1: Start, More, Cancel stacked as in MFC (srchybrid/emule.rc:1144-1146)
    auto* buttonCol = new QVBoxLayout;
    buttonCol->setSpacing(2);
    m_startBtn = new QPushButton(tr("Start"), container);
    m_startBtn->setFixedWidth(80);
    connect(m_startBtn, &QPushButton::clicked, this, &SearchPanel::onStartSearch);
    buttonCol->addWidget(m_startBtn);

    // The next page of the tab on screen; scrolling to the end of the list asks
    // for it too (loadMoreIfAtEnd()). MFC: CSearchParamsWnd::OnBnClickedMore.
    m_moreBtn = new QPushButton(tr("More"), container);
    m_moreBtn->setFixedWidth(80);
    m_moreBtn->setEnabled(false);
    m_moreBtn->setToolTip(tr("Ask the server for further results of this search"));
    connect(m_moreBtn, &QPushButton::clicked, this, [this] {
        if (auto* tab = currentTab())
            requestMore(*tab);
    });
    buttonCol->addWidget(m_moreBtn);

    m_cancelBtn = new QPushButton(tr("Cancel"), container);
    m_cancelBtn->setFixedWidth(80);
    m_cancelBtn->setEnabled(false);
    connect(m_cancelBtn, &QPushButton::clicked, this, &SearchPanel::onCancelSearch);
    buttonCol->addWidget(m_cancelBtn);
    buttonCol->addStretch();
    grid->addLayout(buttonCol, 0, 1, 3, 1);

    // Column 2: Scrollable filter area spanning all rows
    grid->addWidget(filterScroll, 0, 2, 3, 1);

    // Row 3: global-search progress, across the whole bar. A paced sweep takes
    // servers × 750ms, so without this the search looks stalled. Hidden unless the
    // tab on screen is the one sweeping. MFC has the same bar at the bottom of its
    // search parameters window.
    m_sweepProgress = new QProgressBar(container);
    m_sweepProgress->setTextVisible(true);
    m_sweepProgress->setMaximumHeight(14);
    m_sweepProgress->setVisible(false);
    grid->addWidget(m_sweepProgress, 3, 0, 1, 3);

    // Left column stretches, buttons+filters are fixed width
    grid->setColumnStretch(0, 1);

    return container;
}

// ---------------------------------------------------------------------------
// Slot: Start Search
// ---------------------------------------------------------------------------

void SearchPanel::onStartSearch()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        StatusBarNotifier::post(tr("Not connected to daemon — search cannot be started."), 4000);
        return;
    }

    const SearchRequest req = requestFromUi();
    // an indexer can search a category or an IMDb id alone
    const bool indexerWithoutText = isIndexerSearchType(static_cast<SearchType>(req.method))
                                    && (req.indexerCategory > 0 || !req.imdbId.isEmpty());
    if (req.expression.isEmpty() && !indexerWithoutText)
        return;

    // Checked here so the message comes in the GUI's language; the daemon checks too
    if (const auto method = static_cast<SearchType>(req.method);
        method == SearchType::Automatic || method == SearchType::Ed2kServer
        || method == SearchType::Ed2kGlobal || method == SearchType::Kademlia
        || method == SearchType::AllNetworks) {
        if (const QString error = searchExpressionError(req.expression, method); !error.isEmpty()) {
            AsyncMessageBox::warning(this, tr("Search"), error);
            return;
        }
    }

    if (!req.expression.isEmpty())
        addToSearchHistory(req.expression);

    // Save last-used method, by type rather than by combo position
    theUiState.setSearchLastMethod(m_methodCombo->currentData().toInt());

    if (isIndexerSearchType(static_cast<SearchType>(req.method))) {
        sendIndexerSearchRequest(req);
        return;
    }
    sendSearchRequest(req);
}

void SearchPanel::sendSearchRequest(const SearchRequest& req)
{
    if (!m_ipc || !m_ipc->isConnected()) {
        StatusBarNotifier::post(tr("Not connected to daemon — search cannot be started."), 4000);
        return;
    }
    if (req.expression.isEmpty())
        return;

    IpcMessage msg(IpcMsgType::StartSearch);
    msg.append(req.expression);          // field 0
    msg.append(req.fileType);            // field 1
    msg.append(static_cast<qint64>(req.method));  // field 2
    msg.append(req.minSize);             // field 3
    msg.append(req.maxSize);             // field 4
    msg.append(static_cast<qint64>(req.avail));   // field 5
    msg.append(req.extension);           // field 6
    msg.append(static_cast<qint64>(req.completeSources)); // field 7
    msg.append(req.codec);                                // field 8
    msg.append(static_cast<qint64>(req.minBitrate));      // field 9
    msg.append(static_cast<qint64>(req.minLength));       // field 10
    msg.append(req.title);                                // field 11
    msg.append(req.album);                                // field 12
    msg.append(req.artist);                               // field 13
    msg.append(static_cast<qint64>(req.blendMeta));       // field 14
    msg.append(req.targetKeyword);                        // field 15
    msg.append(static_cast<qint64>(req.ed3kIndexOnly));   // field 16
    appendMediaFilter(msg, req);                          // fields 17-20

    const QString expression = req.expression;
    const int method = req.method;
    // MFC's strSpecialTitle: the collection search runs on a long author-key hex that
    // would be unreadable as a tab caption, so the caller can name the tab instead.
    const QString tabTitle = req.tabTitle.isEmpty() ? req.expression : req.tabTitle;

    m_ipc->sendRequest(std::move(msg),
                       [this, req, expression, method, tabTitle](const IpcMessage& resp) {
        if (!resp.fieldBool(0)) {
            const QString error = resp.fieldString(1);
            if (!error.isEmpty())
                AsyncMessageBox::warning(this, tr("Search"), error);
            return;
        }

        const auto data = resp.fieldMap(1);
        const auto searchID = static_cast<uint32_t>(data.value(QStringLiteral("searchID")).toInteger());

        // "Automatic" is resolved daemon-side to the network the search actually ran
        // on, so the tab is labelled with that rather than with the request.
        const auto typeValue = data.value(QStringLiteral("type"));
        const int resolvedMethod = typeValue.isInteger() ? static_cast<int>(typeValue.toInteger())
                                                         : method;

        // The same search asked for again while it still waits or runs: the daemon
        // hands back the one it has.
        for (size_t i = 0; i < m_tabs.size(); ++i) {
            if (m_tabs[i].searchID == searchID && !m_tabs[i].isIndexer()) {
                m_tabBar->setCurrentIndex(static_cast<int>(i));
                return;
            }
        }

        // Create new tab
        SearchTab tab;
        tab.searchID = searchID;
        tab.title = tabTitle;
        tab.method = resolvedMethod;
        tab.request = req;
        tab.model = new SearchResultsModel(this);
        // Not connected yet, or another server search is still out: it is queued and
        // sent by the daemon when it can be.
        const auto stateValue = data.value(QStringLiteral("state"));
        tab.runState = stateValue.isInteger() ? static_cast<int>(stateValue.toInteger()) : 1;
        tab.waitReason = data.value(QStringLiteral("reason")).toString();
        m_tabBar->setCurrentIndex(addResultTab(std::move(tab)));
        m_cancelBtn->setEnabled(true);
        m_statusLabel->setText(tabStatusText(m_tabs[static_cast<size_t>(m_tabBar->currentIndex())]));

        // A Kad search is indexed under its longest word; when that one is
        // already busy the daemon falls back to the next longest.
        const QString keyword = data.value(QStringLiteral("keyword")).toString();
        const QString primaryKeyword = data.value(QStringLiteral("primaryKeyword")).toString();
        if (!keyword.isEmpty() && keyword != primaryKeyword) {
            StatusBarNotifier::post(tr("Kad: \"%1\" is already being searched — using \"%2\" as "
                                       "the search target.")
                                        .arg(primaryKeyword, keyword),
                                    6000);
        }
    });
}

QString SearchPanel::tabStatusText(const SearchTab& tab) const
{
    if (tab.isIndexer() || tab.clientSharedFiles)
        return QStringLiteral("%1 results").arg(tab.resultCount());

    switch (tab.runState) {
    case 0:   // queued
        if (tab.waitReason == QLatin1String("waiting-for-server-connection"))
            return tr("Queued — waiting for a server connection");
        if (tab.waitReason == QLatin1String("waiting-for-kad"))
            return tr("Queued — waiting for Kad to connect");
        if (tab.waitReason == QLatin1String("waiting-for-connection"))
            return tr("Queued — waiting for a server or Kad connection");
        if (tab.waitReason == QLatin1String("waiting-for-previous-search"))
            return tr("Queued — waiting for the previous search to finish");
        if (tab.waitReason == QLatin1String("waiting-for-server-info"))
            return tr("Queued — waiting for the server to say what it offers");
        return tr("Queued");
    case 3:   // failed
        return tr("Search failed: %1").arg(tab.failure);
    case 2:   // finished
        if (tab.hasMore)
            return tr("%1 results — scroll down for more").arg(tab.resultCount());
        if (tab.resultCount() == 0 && tab.searchID != 0)
            return tr("No results");
        break;
    default:
        break;
    }
    if (const auto* proxy = qobject_cast<const SearchResultsProxy*>(tab.proxy);
        proxy && proxy->hiddenCount() > 0)
        return tr("%1 of %2 results").arg(proxy->rowCount()).arg(tab.resultCount());
    return QStringLiteral("%1 results").arg(tab.resultCount());
}

void SearchPanel::onSearchStatePush(const IpcMessage& msg)
{
    const auto searchID = static_cast<uint32_t>(msg.fieldInt(0));
    for (size_t i = 0; i < m_tabs.size(); ++i) {
        SearchTab& tab = m_tabs[i];
        // ED2K and indexer searches number their ids independently
        if (tab.searchID != searchID || tab.isIndexer() || tab.clientSharedFiles)
            continue;

        const int before = tab.runState;
        tab.runState = static_cast<int>(msg.fieldInt(1));
        tab.waitReason = msg.fieldString(2);
        tab.failure = msg.fieldString(3);
        tab.hasMore = tab.runState == 2 && msg.fieldBool(7);
        // "Automatic" is resolved when the search is sent, which may be now. Not only
        // on Running: coalesced pushes can skip it and go straight to Finished.
        if (const int method = static_cast<int>(msg.fieldInt(4));
            method != static_cast<int>(SearchType::Automatic)) {
            if (tab.method != method) {
                tab.method = method;
                // Automatic without Merge networks shows the network used
                m_tabBar->setTabIcon(static_cast<int>(i), tabIcon(tab));
            }
            applyNetworkFilter(tab);
        }

        if (tab.runState == 3 && before != 3)
            StatusBarNotifier::post(tr("Search \"%1\" failed: %2").arg(tab.title, tab.failure), 8000);

        // Once at the end: settles anything the deltas could not carry
        if (tab.runState == 2 && before != 2) {
            if (isVisible()) {
                requestSearchResults(searchID, true);
            } else {
                tab.resultStamp = 0;   // showEvent() drains it, as a whole list
                m_dirtySearchIDs.insert(searchID);
            }
        }

        if (m_tabBar->currentIndex() == static_cast<int>(i)) {
            m_statusLabel->setText(tabStatusText(tab));
            m_cancelBtn->setEnabled(tab.runState == 0 || tab.runState == 1);
            updateMoreButton();
            if (tab.hasMore)
                m_loadMoreTimer->start();   // a page that added no row moves no scrollbar
        }
        return;
    }
}

void SearchPanel::showClientSharedFiles(uint32_t searchID, const QString& userName, bool activate)
{
    if (searchID == 0)
        return;

    // Same search-ID space as ED2K/Kad tabs, separate from the indexer's.
    const auto it = std::ranges::find_if(m_tabs, [searchID](const SearchTab& tab) {
        return !tab.isIndexer() && tab.searchID == searchID;
    });
    int idx = static_cast<int>(std::distance(m_tabs.begin(), it));
    if (it == m_tabs.end()) {
        SearchTab tab;
        tab.searchID = searchID;
        tab.title = userName.isEmpty() ? QStringLiteral("-") : userName;
        tab.clientSharedFiles = true;
        tab.finished = true;   // nothing to cancel; answers just land
        tab.model = new SearchResultsModel(this);
        idx = addResultTab(std::move(tab));
    }
    if (activate) {
        m_tabBar->setCurrentIndex(idx);
        requestSearchResults(searchID);
        return;
    }
    // A further directory: the rows come with the next refresh, the user stays where they are
    m_dirtySearchIDs.insert(searchID);
    if (!m_resultRefreshTimer->isActive())
        m_resultRefreshTimer->start();
}

int SearchTab::resultCount() const
{
    if (indexerModel)
        return indexerModel->resultCount();
    return model ? model->resultCount() : 0;
}

void SearchPanel::showIndexerFeed(const QString& name)
{
    if (!m_ipc || !m_ipc->isConnected() || name.isEmpty())
        return;

    IpcMessage msg(IpcMsgType::ShowIndexerFeed);
    msg.append(name);
    m_ipc->sendRequest(std::move(msg), [this, name](const IpcMessage& resp) {
        if (!resp.isValid())
            return;
        if (!resp.fieldBool(0)) {
            AsyncMessageBox::warning(this, tr("Feeds"), resp.fieldString(1).isEmpty()
                                         ? tr("\"%1\" could not be shown.").arg(name) : resp.fieldString(1));
            return;
        }
        const auto old = std::ranges::find_if(m_tabs, [&name](const SearchTab& t) {
            return t.isIndexer() && t.request.feedName.compare(name, Qt::CaseInsensitive) == 0;
        });
        if (old != m_tabs.end())
            closeSearch(static_cast<int>(old - m_tabs.begin()));

        SearchTab tab;
        tab.searchID = static_cast<uint32_t>(resp.fieldInt(1));
        tab.title = name;
        tab.method = static_cast<int>(resp.fieldBool(2) ? SearchType::TorrentIndexer
                                                        : SearchType::UsenetIndexer);
        tab.request.method = tab.method;
        tab.request.feedName = name;
        tab.indexerModel = new IndexerResultsModel(this);
        m_tabBar->setCurrentIndex(addResultTab(std::move(tab)));

        if (resp.fieldInt(3) == 0) {
            const QString error = resp.fieldString(4);
            StatusBarNotifier::post(error.isEmpty() ? tr("Checking \"%1\"…").arg(name)
                                                    : argStr(error), 5000);
        }
    });
}

// ---------------------------------------------------------------------------
// Indexer search — the shared newznab client
//
// A separate request from StartSearch, because StartSearch's payload is
// ED2K-shaped: fileType, availability and complete-source counts mean nothing to
// an indexer, and the daemon would have to guess which network was meant.
// ---------------------------------------------------------------------------

void SearchPanel::sendIndexerSearchRequest(const SearchRequest& req)
{
    if (!m_ipc || !m_ipc->isConnected()) {
        StatusBarNotifier::post(tr("Not connected to daemon — search cannot be started."), 4000);
        return;
    }
    if (req.expression.isEmpty() && req.indexerCategory <= 0 && req.imdbId.isEmpty())
        return;

    // typed mode only when its field is set; the daemon falls back per indexer
    QString mode;
    QString tag;   // for the tab title
    if (req.indexerCategory == kIndexerCatTv && req.season > 0) {
        mode = QStringLiteral("tvsearch");
        tag = QStringLiteral("S%1").arg(req.season, 2, 10, QLatin1Char('0'));
        if (req.episode > 0)
            tag += QStringLiteral("E%1").arg(req.episode, 2, 10, QLatin1Char('0'));
    } else if (req.indexerCategory == kIndexerCatMovies && !req.imdbId.isEmpty()) {
        mode = QStringLiteral("movie");
        tag = req.imdbId;
    }

    IpcMessage msg(IpcMsgType::StartIndexerSearch);
    msg.append(req.expression);      // field 0 — the keywords
    QCborArray categories;
    if (req.indexerCategory > 0)
        categories.append(req.indexerCategory);
    msg.append(categories);          // field 1 — newznab category ids
    msg.append(mode);                // field 2 — mode; empty means plain "search"
    msg.append(QCborArray{});        // field 3 — indexers; empty means all enabled
    const bool torrent = req.method == static_cast<int>(SearchType::TorrentIndexer);
    msg.append(qint64(torrent ? 1 : 0));   // field 4 — kind: 0 Usenet, 1 torrent
    msg.append(req.season > 0 ? QString::number(req.season) : QString{});     // field 5
    msg.append(req.episode > 0 ? QString::number(req.episode) : QString{});   // field 6
    msg.append(req.imdbId);          // field 7
    msg.append(req.minSize);         // field 8 — bytes, 0 = none
    msg.append(req.maxSize);         // field 9
    appendMediaFilter(msg, req);     // fields 10-13

    QString tabTitle = req.tabTitle;
    if (tabTitle.isEmpty()) {
        tabTitle = req.expression;
        if (!tag.isEmpty())
            tabTitle = tabTitle.isEmpty() ? tag : tabTitle + u' ' + tag;
        if (tabTitle.isEmpty())
            tabTitle = m_typeCombo->findData(req.indexerCategory) >= 0
                           ? m_typeCombo->itemText(m_typeCombo->findData(req.indexerCategory))
                           : tr("Search");
    }

    m_ipc->sendRequest(std::move(msg), [this, req, tabTitle, torrent](const IpcMessage& resp) {
        if (!resp.isValid())
            return;
        if (!resp.fieldBool(0)) {
            // "No search indexer is configured" is the common case here, and it
            // has to be said out loud — an empty result list reads as "nothing
            // matched" when the truth is that nothing was asked.
            if (resp.fieldString(2) == QLatin1String("noIndexer")) {
                showNoIndexerMessage(torrent);
                return;
            }
            const QString error = resp.fieldString(1);
            if (!error.isEmpty())
                AsyncMessageBox::warning(this, indexerSearchTitle(torrent), error);
            return;
        }

        const auto searchID = static_cast<uint32_t>(resp.fieldInt(1));

        SearchTab tab;
        tab.searchID = searchID;
        tab.title = tabTitle;
        tab.method = req.method;
        tab.request = req;
        tab.indexerModel = new IndexerResultsModel(this);
        m_tabBar->setCurrentIndex(addResultTab(std::move(tab)));
        m_cancelBtn->setEnabled(true);
    });
}

void SearchPanel::showNoIndexerMessage(bool torrent)
{
    // next turn, not inside the IPC read (see grabIndexerResult)
    QPointer<SearchPanel> self(this);
    QTimer::singleShot(0, qApp, [self, torrent] {
        if (!self)
            return;
        QMessageBox box(QMessageBox::Information, indexerSearchTitle(torrent),
                        torrent ? tr("No torrent indexer is configured.")
                                : tr("No Usenet indexer is configured."),
                        QMessageBox::NoButton, self);
        box.setInformativeText(
            torrent ? tr("Torrent (Indexer) searches the torrent sites of a Torznab indexer such as "
                         "Jackett or Prowlarr. Run one, then add its Torznab feed URL and API key "
                         "under Options › Indexers with the type \"Torznab\" or \"Both\".")
                    : tr("Usenet (Indexer) searches a Newznab indexer, usually a paid account at a "
                         "Usenet indexing site, or an aggregator such as Prowlarr or NZBHydra2. Add "
                         "its API URL and key under Options › Indexers with the type \"Newznab\" "
                         "or \"Both\"."));
        QPushButton* open = box.addButton(tr("Open Indexer Options"), QMessageBox::AcceptRole);
        box.addButton(QMessageBox::Close);
        box.setDefaultButton(open);
        box.exec();
        if (self && box.clickedButton() == open)
            emit self->indexerOptionsRequested();
    });
}

SearchTab* SearchPanel::tabForIndexerSearch(uint32_t searchID)
{
    // Both kinds number their searches from their own counter, so an id alone is
    // ambiguous — an ED2K search and an indexer search can both be #1. Matching
    // the kind as well is what keeps an ED2K push from refreshing an indexer tab
    // through a model it does not have.
    for (auto& tab : m_tabs) {
        if (tab.isIndexer() && tab.searchID == searchID)
            return &tab;
    }
    return nullptr;
}

void SearchPanel::onIndexerResultsPush(const IpcMessage& msg)
{
    const auto searchID = static_cast<uint32_t>(msg.fieldInt(0));
    SearchTab* tab = tabForIndexerSearch(searchID);
    if (!tab)
        return;

    std::vector<IndexerResultRow> rows;
    const auto arr = msg.fieldArray(1);
    rows.reserve(static_cast<size_t>(arr.size()));

    for (const auto& value : arr) {
        if (!value.isMap())
            continue;
        const auto map = value.toMap();

        IndexerResultRow row;
        row.id          = map.value(QStringLiteral("id")).toString();
        row.indexerName = map.value(QStringLiteral("indexer")).toString();
        row.title       = map.value(QStringLiteral("title")).toString();
        row.size        = map.value(QStringLiteral("size")).toInteger();
        row.published   = map.value(QStringLiteral("published")).toInteger();
        row.ageDays     = static_cast<int>(map.value(QStringLiteral("ageDays")).toInteger(-1));
        row.category    = map.value(QStringLiteral("category")).toString();
        row.audioLanguages    = stringsOf(map.value(QStringLiteral("audioLanguages")));
        row.subtitleLanguages = stringsOf(map.value(QStringLiteral("subtitleLanguages")));
        row.videoQuality      = stringsOf(map.value(QStringLiteral("videoQuality")));
        row.grabs       = static_cast<int>(map.value(QStringLiteral("grabs")).toInteger(-1));
        row.files       = static_cast<int>(map.value(QStringLiteral("files")).toInteger(-1));
        row.passwordProtected = map.value(QStringLiteral("password")).toBool(false);
        row.seeders     = static_cast<int>(map.value(QStringLiteral("seeders")).toInteger(-1));
        row.peers       = static_cast<int>(map.value(QStringLiteral("peers")).toInteger(-1));
        row.isUsenet    = map.value(QStringLiteral("isUsenet")).toBool(true);
        row.torrentId   = map.value(QStringLiteral("torrentId")).toString();
        row.hasFile     = map.value(QStringLiteral("hasFile")).toBool(true);
        row.confidence  = map.value(QStringLiteral("confidence")).toString();
        row.fakeScore   = static_cast<int>(map.value(QStringLiteral("fakeScore")).toInteger());
        for (const auto& reason : map.value(QStringLiteral("fakeReasons")).toArray())
            row.fakeReasons.push_back(reason.toString());
        rows.push_back(row);
    }

    // Append rather than reset: rows arrive per indexer, and a reset on every
    // batch would throw away the user's selection each time another one replied.
    const bool firstRows = tab->indexerModel->resultCount() == 0 && !rows.empty();
    tab->indexerModel->addResults(rows);
    refreshIndexerKnownTypes(*tab);   // now, not at the end: one slow indexer holds that up
    scheduleSaveSearches();

    const int tabIndex = int(tab - m_tabs.data());
    // A feed shown while empty did not know yet what it lists: columns and icon follow the rows
    if (firstRows && !tab->request.feedName.isEmpty()) {
        const auto usenet = std::ranges::count_if(rows, &IndexerResultRow::isUsenet);
        const auto method = static_cast<int>(usenet * 2 < static_cast<qsizetype>(rows.size())
                                                 ? SearchType::TorrentIndexer : SearchType::UsenetIndexer);
        if (tab->method != method) {
            tab->method = method;
            tab->request.method = method;
            m_tabBar->setTabIcon(tabIndex, tabIcon(*tab));
            if (tabIndex == m_tabBar->currentIndex())
                switchToTab(tabIndex);
        }
    }
    m_tabBar->setTabText(tabIndex, tabLabel(*tab));
    if (tabIndex == m_tabBar->currentIndex()) {
        m_statusLabel->setText(QStringLiteral("%1 results")
                                   .arg(tab->indexerModel->resultCount()));
    }
}

void SearchPanel::onIndexerProgressPush(const IpcMessage& msg)
{
    const auto searchID = static_cast<uint32_t>(msg.fieldInt(0));
    const SearchTab* tab = tabForIndexerSearch(searchID);
    if (!tab || m_tabBar->currentIndex() != int(tab - m_tabs.data()))
        return;

    const int done = static_cast<int>(msg.fieldInt(1));
    const int total = static_cast<int>(msg.fieldInt(2));
    if (done >= total)
        return;

    m_statusLabel->setText(tr("%1 results — %2 of %3 indexers")
                               .arg(tab->resultCount()).arg(done).arg(total));
}

void SearchPanel::onIndexerFinishedPush(const IpcMessage& msg)
{
    const auto searchID = static_cast<uint32_t>(msg.fieldInt(0));
    SearchTab* tab = tabForIndexerSearch(searchID);
    if (!tab)
        return;

    tab->finished = true;
    m_cancelBtn->setEnabled(false);
    refreshIndexerKnownTypes(*tab);   // a feed's rows are kept for days: also what came meanwhile

    // An error here is per-indexer and rarely fatal — with three configured, one
    // being down still leaves two thirds of the results — so it goes to the
    // status bar rather than into a modal the user has to dismiss.
    if (const QString error = msg.fieldString(1); !error.isEmpty())
        StatusBarNotifier::post(isTorrentIndexerTab(*tab) ? tr("Torrent search: %1").arg(error)
                                                          : tr("Usenet search: %1").arg(error),
                                8000);

    if (m_tabBar->currentIndex() == int(tab - m_tabs.data())) {
        m_statusLabel->setText(tab->resultCount() == 0
                                   ? tr("No results")
                                   : QStringLiteral("%1 results").arg(tab->resultCount()));
    }
}

int SearchPanel::downloadCategory() const
{
    return m_categoryTabs->count() > 1 ? std::max(m_categoryTabs->currentIndex(), 0) : 0;
}

void SearchPanel::requestCategories()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    m_ipc->sendRequest(IpcMessage(IpcMsgType::GetCategories), [this](const IpcMessage& resp) {
        if (!resp.fieldBool(0))
            return;
        m_categoryTitles.clear();
        for (const auto& value : resp.fieldArray(1)) {
            if (value.isMap())
                m_categoryTitles.append(value.toMap().value(QStringLiteral("title")).toString());
        }
        m_categoryTitles = uniqueCategoryTitles(m_categoryTitles);
        updateCategoryTabs();
    });
}

void SearchPanel::sendIndexerGrab(int proxyRow, bool force, int category)
{
    auto* tab = currentTab();
    if (!tab || !tab->isIndexer())
        return;

    const auto srcIdx = tab->proxy->mapToSource(tab->proxy->index(proxyRow, 0));
    if (const auto* result = tab->indexerModel->resultAt(srcIdx.row()))
        grabIndexerResult(tab->searchID, *result, QPointer(tab->indexerModel), force, category);
}

void SearchPanel::grabIndexerResult(uint32_t searchID, const IndexerResultRow& result,
                                    QPointer<IndexerResultsModel> model, bool force, int category,
                                    const QList<int>& keptFiles, const QHash<QString, QStringList>& keptEntries,
                                    const QString& entryPassword)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    IpcMessage msg(IpcMsgType::GrabIndexerResult);
    msg.append(static_cast<qint64>(searchID));
    msg.append(result.id);
    // Asked and answered. Carried through the fetch so a yes does not spend a
    // second of the indexer's daily grabs re-asking the same question.
    msg.append(force);
    // Download To picked one; plain Download sends 0, which the daemon reads as
    // "nobody chose" and auto-categorises.
    msg.append(qint64(category));
    const bool entries = !keptEntries.isEmpty() || !entryPassword.isEmpty();
    if (!keptFiles.isEmpty() || entries) {
        // fields 4-5 at their defaults to reach field 6
        msg.append(qint64(0));   // priority
        msg.append(false);       // paused
        QCborArray kept;
        for (const int f : keptFiles)
            kept.append(f);
        msg.append(QCborValue(kept));
    }
    if (entries) {
        msg.append(ArchiveContentsIpc::entriesToCbor(keptEntries));   // field 7
        msg.append(entryPassword);                                   // field 8
    }

    const QString title = result.title;
    const bool torrent = !result.isUsenet;
    // The model, not the tab index and row: tabs close and results refresh while the
    // reply is out, and a stale index marks some other row — or no model at all.
    m_ipc->sendRequest(std::move(msg), [this, title, model, torrent](const IpcMessage& resp) {
        if (!resp.isValid())
            return;   // connection dropped: nothing was queued, and nothing refused
        if (!resp.fieldBool(0)) {
            // The daemon has already decided; a refusal reaching here is a real
            // failure, because everything the user could have been asked about was
            // asked before the grab was sent.
            //
            // One event-loop turn first: a modal opened inside the stack that
            // delivered this reply spins a nested loop, and a quit arriving during
            // it unwinds every loop at once — main() destroys the IpcClient and its
            // socket while the socket read is still below us. Same rule, and same
            // reason, as Ed2kLinkImporter's.
            const QString reason = resp.fieldString(1);
            QPointer<SearchPanel> self(this);
            QTimer::singleShot(0, qApp, [self, title, reason, torrent] {
                if (self) {
                    QMessageBox::warning(self, indexerSearchTitle(torrent),
                                         tr("Could not queue \"%1\": %2").arg(title, reason));
                }
            });
            return;
        }
        // a Torznab row's .torrent went to the Torrents tab
        if (resp.fieldString(2) == QLatin1String("torrent")) {
            StatusBarNotifier::post(tr("Added \"%1\" to the Torrents tab.").arg(title), 5000);
            return;
        }
        if (model)
            model->updateKnownTypes({{title, 2}});   // Downloading
        // a feed's ed2k/ed3k link
        if (const QString kind = resp.fieldString(2); kind == QLatin1String("ed2k") || kind == QLatin1String("ed3k")) {
            StatusBarNotifier::post(tr("Added \"%1\" to the downloads.").arg(title), 5000);
            return;
        }
        StatusBarNotifier::post(tr("Queued \"%1\" for download from Usenet.").arg(title), 5000);
    });
}

// ---------------------------------------------------------------------------
// Slot: Cancel Search
// ---------------------------------------------------------------------------

void SearchPanel::onCancelSearch()
{
    auto* tab = currentTab();
    if (!tab || !m_ipc)
        return;

    IpcMessage msg(tab->isIndexer() ? IpcMsgType::StopIndexerSearch
                                    : IpcMsgType::StopSearch);
    msg.append(static_cast<qint64>(tab->searchID));
    m_ipc->sendRequest(std::move(msg));
    m_cancelBtn->setEnabled(false);
}

// ---------------------------------------------------------------------------
// Slot: Reset Filters
// ---------------------------------------------------------------------------

void SearchPanel::onResetFilters()
{
    m_nameEdit->clear();
    m_typeCombo->setCurrentIndex(0);
    m_minSizeSpin->setValue(0);
    m_maxSizeSpin->setValue(0);
    m_availSpin->setValue(0);
    m_completeSpin->setValue(0);
    m_extensionEdit->clear();
    m_codecCombo->setCurrentIndex(-1);
    m_codecCombo->clearEditText();
    m_minBitrateSpin->setValue(0);
    m_minLengthSpin->setValue(0);
    m_titleEdit->clear();
    m_albumEdit->clear();
    m_artistEdit->clear();
    m_seasonSpin->setValue(0);
    m_episodeSpin->setValue(0);
    m_imdbEdit->clear();
    m_languageCombo->setCheckedValues({});
    m_allLanguagesCheck->setChecked(false);
    m_subtitleCombo->setCheckedValues({});
    m_qualityCombo->setCheckedValues({});
    updateLanguageFilter();
    if (m_indexOnlyCheck)
        m_indexOnlyCheck->setChecked(false);
}

void SearchPanel::onMethodChanged()
{
    const auto method = static_cast<SearchType>(m_methodCombo->currentData().toInt());
    const bool indexer = isIndexerSearchType(method);
    if (indexer != m_typeComboIndexer)
        fillTypeCombo(indexer);
    for (QWidget* w : std::as_const(m_ed2kOnlyFilters))
        w->setVisible(!indexer);
    for (QWidget* w : std::as_const(m_indexerOnlyFilters))
        w->setVisible(indexer);
    updateNetworkChecks();
    updateIndexOnlyCheck();
    updateLanguageFilter();
    requestIndexerState();
    onTypeChanged();
}

void SearchPanel::onTypeChanged()
{
    if (!m_seasonSpin)
        return;   // still building the form
    const int category = m_typeComboIndexer ? m_typeCombo->currentData().toInt() : 0;
    m_seasonSpin->setEnabled(category == kIndexerCatTv);
    m_episodeSpin->setEnabled(category == kIndexerCatTv);
    m_imdbEdit->setEnabled(category == kIndexerCatMovies);
}

void SearchPanel::fillTypeCombo(bool indexer)
{
    const QSignalBlocker blocker(m_typeCombo);
    if (m_typeCombo->count() > 0)
        (m_typeComboIndexer ? m_indexerTypeIndex : m_ed2kTypeIndex) = m_typeCombo->currentIndex();
    m_typeCombo->clear();
    m_typeComboIndexer = indexer;

    const auto icon = [](const char* name) { return skinIcon(QStringLiteral(":/icons/") + QLatin1String(name)); };
    if (indexer) {
        // newznab/torznab top-level categories, the same ids in both trees
        m_typeCombo->addItem(icon("FileTypeAny.ico"),      tr("Any"),          0);
        m_typeCombo->addItem(icon("FileTypeVideo.ico"),    tr("Movies"),       kIndexerCatMovies);
        m_typeCombo->addItem(icon("FileTypeVideo.ico"),    tr("TV"),           kIndexerCatTv);
        m_typeCombo->addItem(icon("FileTypeAudio.ico"),    tr("Audio"),        3000);
        m_typeCombo->addItem(icon("FileTypeProgram.ico"),  tr("PC / Software"), 4000);
        m_typeCombo->addItem(icon("FileTypeDocument.ico"), tr("Books"),        7000);
        m_typeCombo->addItem(icon("FileTypeCDImage.ico"),  tr("Console"),      1000);
        m_typeCombo->addItem(icon("FileTypeArchive.ico"),  tr("Other"),        8000);
    } else {
        m_typeCombo->addItem(icon("FileTypeAny.ico"),      tr("Any"),        QString{});
        m_typeCombo->addItem(icon("FileTypeAudio.ico"),    tr("Audio"),      QStringLiteral("Audio"));
        m_typeCombo->addItem(icon("FileTypeVideo.ico"),    tr("Video"),      QStringLiteral("Video"));
        m_typeCombo->addItem(icon("FileTypePicture.ico"),  tr("Image"),      QStringLiteral("Image"));
        m_typeCombo->addItem(icon("FileTypeDocument.ico"), tr("Document"),   QStringLiteral("Doc"));
        m_typeCombo->addItem(icon("FileTypeProgram.ico"),  tr("Program"),    QStringLiteral("Pro"));
        m_typeCombo->addItem(icon("FileTypeArchive.ico"),  tr("Archive"),    QStringLiteral("Arc"));
        m_typeCombo->addItem(icon("FileTypeCDImage.ico"),  tr("CD-Image"),   QStringLiteral("Iso"));
        m_typeCombo->addItem(icon("emuleCollectionFileType.ico"), tr("Collection"), QStringLiteral("EmuleCollection"));
    }
    const int keep = indexer ? m_indexerTypeIndex : m_ed2kTypeIndex;
    m_typeCombo->setCurrentIndex(keep < m_typeCombo->count() ? keep : 0);
}

void SearchPanel::onNetworkFilterChanged()
{
    theUiState.setSearchShowNetworks(m_showUsenetCheck->isChecked(), m_showKadCheck->isChecked(),
                                     m_showTorrentCheck->isChecked(), m_showWebCheck->isChecked());
    theUiState.setSearchCompleteOnly(m_completeOnlyCheck->isChecked());
    theUiState.setSearchHideRelatedContent(m_hideRelatedCheck->isChecked());
    theUiState.setSearchMergeNetworks(m_mergeNetworksCheck->isChecked());
    for (SearchTab& tab : m_tabs) {
        if (tab.model)
            applyMergeNetworks(*tab.model);
        applyNetworkFilter(tab);
    }
    // an Automatic tab's icon follows Merge networks
    for (size_t i = 0; i < m_tabs.size(); ++i)
        m_tabBar->setTabIcon(static_cast<int>(i), tabIcon(m_tabs[i]));
    if (const auto* tab = currentTab()) {
        m_statusLabel->setText(tabStatusText(*tab));
        updateDownloadButton();
    }
}

// ---------------------------------------------------------------------------
// Slot: Tab changed
// ---------------------------------------------------------------------------

void SearchPanel::onTabChanged(int index)
{
    switchToTab(index);
    updateNetworkChecks();
    // The sweep belongs to one search; arriving at another tab must not show its bar.
    updateSweepProgress();
}

// ---------------------------------------------------------------------------
// Slot: Tab close requested
// ---------------------------------------------------------------------------

void SearchPanel::onTabCloseRequested(int index)
{
    closeSearch(index);
}

// ---------------------------------------------------------------------------
// Slot: Tab double-clicked (MFC OnDblClickTab)
// ---------------------------------------------------------------------------

void SearchPanel::onTabDoubleClicked(int index)
{
    if (index < 0 || index >= static_cast<int>(m_tabs.size()))
        return;
    const SearchTab& tab = m_tabs[static_cast<size_t>(index)];
    // a peer's file list was not a search: MFC leaves the form wiped. Nor is a feed
    if (tab.clientSharedFiles || !tab.request.feedName.isEmpty()) {
        applyRequestToUi(SearchRequest{});
        return;
    }
    SearchRequest req = tab.request;
    req.method = tab.method;   // restored tabs keep it on the tab, not the request
    applyRequestToUi(req);
}

void SearchPanel::onTabContextMenu(const QPoint& pos)
{
    // MFC CSearchResultsWnd::OnContextMenu (SearchResultsWnd.cpp:1719-1736)
    const int index = m_tabBar->tabAt(pos);
    if (index < 0)
        return;

    QMenu menu(this);
    // Advanced mode only; a double-click on the tab does the same
    if (thePrefs.showExtControls()) {
        auto* restoreAct = menu.addAction(tr("Restore Search Parameters"), this,
                                          [this, index] { onTabDoubleClicked(index); });
        setMenuDefaultAction(&menu, restoreAct);
    }
    menu.addAction(tr("Close"), this, [this, index] { closeSearch(index); });
    // Advanced mode only
    if (thePrefs.showExtControls() && m_tabBar->count() > 1) {
        menu.addAction(tr("Close Other Tabs"), this, [this, index] {
            // Back to front, so the indices still to visit stay valid
            for (int i = m_tabBar->count() - 1; i >= 0; --i)
                if (i != index)
                    closeSearch(i);
        });
    }
    menu.exec(m_tabBar->mapToGlobal(pos));
}

bool SearchPanel::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_tabBar) {
        // MFC CClosableTabCtrl: a middle click closes the tab under it
        if (event->type() == QEvent::MouseButtonRelease) {
            const auto* mouse = static_cast<QMouseEvent*>(event);
            if (mouse->button() == Qt::MiddleButton) {
                if (const int index = m_tabBar->tabAt(mouse->position().toPoint()); index >= 0) {
                    closeSearch(index);
                    return true;
                }
            }
        } else if (event->type() == QEvent::ShowToParent || event->type() == QEvent::HideToParent) {
            m_filterEdit->setVisible(event->type() == QEvent::ShowToParent);
        }
    } else if (watched == m_nameEdit) {
        if (event->type() == QEvent::FocusIn)
            syncSearchHistory();
    } else if (m_completer && watched == m_completer->popup()) {
        // Runs before QCompleter's own popup filter (installed earlier)
        if (event->type() == QEvent::KeyPress && handleHistoryPopupKey(static_cast<QKeyEvent*>(event)))
            return true;
    }
    return QWidget::eventFilter(watched, event);
}

QString SearchPanel::tabLabel(const SearchTab& tab) const
{
    // MFC shows "title (shown/total)" while the filter box hides rows
    // (SearchListCtrl.cpp:421-424).
    const int total = tab.resultCount();
    if (!m_filterTokens.isEmpty() && tab.proxy && tab.proxy->rowCount() != total)
        return QStringLiteral("%1 (%2/%3)").arg(argStr(tab.title), argStr(tab.proxy->rowCount()), argStr(total));
    return QStringLiteral("%1 (%2)").arg(argStr(tab.title), argStr(total));
}

void SearchPanel::applyTextFilter()
{
    for (size_t i = 0; i < m_tabs.size(); ++i) {
        auto& tab = m_tabs[i];
        auto* proxy = qobject_cast<SearchResultsProxy*>(tab.proxy);
        if (!proxy || !proxy->sourceModel())
            continue;
        // The column is one of the list on screen; another kind of list filters its first
        const bool sameKind = currentTab() && currentTab()->isIndexer() == tab.isIndexer();
        const int column = sameKind && m_filterColumn < proxy->sourceModel()->columnCount()
            ? m_filterColumn : 0;
        proxy->setTextFilter(m_filterTokens, column);
        m_tabBar->setTabText(static_cast<int>(i), tabLabel(tab));
    }
    if (auto* tab = currentTab())
        m_statusLabel->setText(tabStatusText(*tab));
}

// ---------------------------------------------------------------------------
// Slot: Push event — search result arrived
// ---------------------------------------------------------------------------

void SearchPanel::onSearchResultPush(const IpcMessage& msg)
{
    // Field 0 is the search this result belongs to; only that tab is stale.
    // A push with no field (0) predates that and means "refresh everything".
    const auto searchID = static_cast<uint32_t>(msg.fieldInt(0));
    if (searchID != 0) {
        m_dirtySearchIDs.insert(searchID);
    } else {
        for (const auto& tab : m_tabs) {
            if (tab.searchID != 0)
                m_dirtySearchIDs.insert(tab.searchID);
        }
    }

    // Fixed-window rate limit, not a restart-on-every-event debounce: during a
    // burst the latter would never fire until the search went quiet.
    if (!m_resultRefreshTimer->isActive())
        m_resultRefreshTimer->start();
}

// ---------------------------------------------------------------------------
// Slot: Context menu
// ---------------------------------------------------------------------------

void SearchPanel::onResultContextMenu(const QPoint& pos)
{
    const auto selection = selectedResultRows();
    const bool hasSelection = !selection.isEmpty();
    const bool singleSel    = (selection.size() == 1);
    m_contextMenu->clear();

    // An indexer tab gets its own short menu. Almost nothing below applies: an
    // indexer row has no ED2K hash, so there is no link to copy, no spam flag to
    // set, no source count to ask about and no detail sheet to open.
    if (auto* indexerTab = currentTab(); indexerTab && indexerTab->isIndexer()) {
        QAction* grab = showListKey(m_contextMenu->addAction(tr("&Download")), ListKey::Activate);
        grab->setEnabled(hasSelection);
        // read at trigger time: a result push may reset the model while the menu is up
        connect(grab, &QAction::triggered, this,
                [this] { downloadResults(selectedResultRows()); });

        // One click for "just download it", one submenu for "and file it there".
        // Priority and paused are not offered here: the queue's own menu covers
        // both a click later, and a grab is usually something you want now.
        if (m_categoryTitles.size() > 1) {
            QMenu* toMenu = m_contextMenu->addMenu(tr("Download &To"));
            toMenu->setEnabled(hasSelection);
            for (int i = 1; i < m_categoryTitles.size(); ++i) {
                const QString title = m_categoryTitles.at(i);
                connect(toMenu->addAction(title), &QAction::triggered, this,
                        [this, i] { downloadResults(selectedResultRows(), i); });
            }
        }

        // the file for another client, as on eNode rows: .nzb, .torrent, or a magnet-only row's magnet
        bool anyNzb = false, anyTorrentFile = false, anyMagnetOnly = false;
        for (const auto& idx : selection) {
            const auto src = indexerTab->proxy->mapToSource(idx);
            if (const auto* row = indexerTab->indexerModel->resultAt(src.row())) {
                anyNzb |= row->isUsenet;
                anyTorrentFile |= !row->isUsenet && row->hasFile;
                anyMagnetOnly |= !row->isUsenet && !row->hasFile;
            }
        }
        const auto saveIndexer = [this](int which) {   // 3 nzb, 1 torrent
            auto* tab = currentTab();
            if (!tab || !tab->isIndexer())
                return;
            QList<MetaResultActions::IndexerFile> rows;
            for (const auto& idx : selectedResultRows()) {
                const auto* r = tab->indexerModel->resultAt(tab->proxy->mapToSource(idx).row());
                if (!r)
                    continue;
                const int kind = r->isUsenet ? 3 : r->hasFile ? 1 : 0;
                if (kind == which)
                    rows.append({r->id, r->title, r->isUsenet});
            }
            metaActions()->saveIndexerFiles(tab->searchID, rows);
        };
        if (anyNzb)
            connect(m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/Usenet.ico")), tr("Save NZB File...")),
                    &QAction::triggered, this, [saveIndexer] { saveIndexer(3); });
        if (anyTorrentFile)
            connect(m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/Torrent.ico")),
                                             tr("Save Torrent File...")),
                    &QAction::triggered, this, [saveIndexer] { saveIndexer(1); });
        // any torrent row: a magnet-only one's magnet, else the .torrent's info hash
        if (anyTorrentFile || anyMagnetOnly)
            connect(m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/Torrent.ico")), tr("Copy Magnet Link")),
                    &QAction::triggered, this, [this] {
                        auto* tab = currentTab();
                        if (!tab || !tab->isIndexer())
                            return;
                        QList<MetaResultActions::IndexerFile> rows;
                        for (const auto& idx : selectedResultRows())
                            if (const auto* r = tab->indexerModel->resultAt(tab->proxy->mapToSource(idx).row());
                                r && !r->isUsenet)
                                rows.append({r->id, r->title, false});
                        metaActions()->copyIndexerMagnets(tab->searchID, rows);
                    });

        // Details: the fetched .torrent/.nzb. Always shown, like the eD2K sheet.
        {
            bool hasFile = false;
            if (singleSel) {
                const auto src = indexerTab->proxy->mapToSource(selection.first());
                if (const auto* row = indexerTab->indexerModel->resultAt(src.row()))
                    hasFile = row->hasFile;
            }
            QAction* details = showListKey(m_contextMenu->addAction(menuIcon("FileInfo.ico"), tr("&Details...")), ListKey::Details);
            // a magnet-only Torznab row has no file to show
            details->setEnabled(singleSel && hasFile);
            connect(details, &QAction::triggered, this, [this] {
                const auto rows = selectedResultRows();
                if (rows.size() == 1)
                    showResultDetails(rows.first());
            });
        }

        QAction* copyName = m_contextMenu->addAction(tr("Copy &Name"));
        copyName->setEnabled(singleSel);
        connect(copyName, &QAction::triggered, this, [this] {
            auto* tab = currentTab();
            const auto selection = selectedResultRows();
            if (!tab || !tab->isIndexer() || selection.isEmpty())
                return;
            const auto src = tab->proxy->mapToSource(selection.first());
            if (const auto* row = tab->indexerModel->resultAt(src.row()))
                eMule::Clipboard::setText(row->title);
        });

        m_contextMenu->popup(m_resultView->viewport()->mapToGlobal(pos));
        return;
    }

    // Walk the selection once, as MFC does (SearchListCtrl.cpp:680-693): whether
    // anything is still downloadable, and whether anything is not yet spam — the
    // latter decides which way the spam item reads.
    auto* tab = currentTab();
    bool anyNotSpam    = false;
    bool anyDownloadable = false;
    bool anyEd2k = false;
    bool anyEd2kLink = false;   ///< eD2K rows, ed3k rows with their MD4
    bool anyEd3k = false;
    bool anyUsenet = false;
    bool anyTorrent = false;    ///< with a .torrent to fetch
    bool anyTorrentMagnet = false;   ///< torrent rows with a magnet
    bool allWeb = !selection.isEmpty();
    bool anyContainer = false;
    bool anyMagnet = false;
    bool singleMeta = false;
    bool singleSheet = false;   ///< the eD2K detail sheet serves it (hasDetailSheet)
    QString singleEd2kHash;
    QString singleEd3kRoot;
    bool singleHasDetails = false;
    QString singleHash;
    QString singleName;
    int64_t singleSize = 0;
    int peerPreviews = 0;
    QString peerPreviewHash;
    for (const auto& idx : selection) {
        if (!tab)
            break;
        const auto* result = refAt(idx).row;
        if (!result)
            continue;
        if (!result->isSpam)
            anyNotSpam = true;
        if (result->previewPossible) {
            ++peerPreviews;
            peerPreviewHash = result->hash;
        }
        anyEd2k |= !result->isMeta();
        anyEd3k |= result->isEd3k();
        anyEd2kLink |= !result->ed2kHash().isEmpty();
        anyUsenet |= result->isUsenet();
        anyTorrent |= result->isTorrent() && !result->isMagnetOnly();
        anyTorrentMagnet |= result->isTorrent() && !result->magnet.isEmpty();
        allWeb &= result->isWeb();
        anyContainer |= result->isContainer();
        anyMagnet |= !result->ed2kHash().isEmpty() || !result->magnet.isEmpty();
        // eD2K rows: not already in the transfer list. Usenet rows: the daemon asks.
        // Torrent, web and container rows always: their tab, else the external fallback.
        if ((result->isEd3k() && (!m_downloadModel || !m_downloadModel->findByHash(result->ed3kRoot)))
            || result->isUsenet() || result->isContainer() || result->isWeb()
            || (result->isMagnetOnly() && !result->magnet.isEmpty())
            || (result->isTorrent() && !result->isMagnetOnly())
            || (!result->isMeta() && (!m_downloadModel || !m_downloadModel->findByHash(result->hash))))
            anyDownloadable = true;
        if (singleSel) {
            singleHash = result->hash;
            singleName = result->fileName;
            singleSize = result->fileSize;
            singleMeta = result->isMeta();
            singleSheet = hasDetailSheet(*result);
            singleEd2kHash = result->ed2kHash();
            singleEd3kRoot = result->isEd3k() ? result->ed3kRoot : QString();
            singleHasDetails = hasDetails(*result);
        }
    }

    // Download — the default action, bold, as in MFC (SetDefaultItem at :731).
    // Queues eD2K rows and Usenet rows (eMuleQt's Usenet downloader).
    auto* downloadAction = showListKey(m_contextMenu->addAction(menuIcon("Download.ico"), tr("Download")), ListKey::Activate);
    downloadAction->setEnabled(hasSelection && anyDownloadable);
    // Advanced mode: Download starts it running, "Download (Paused)" paused, and the
    // bold one is what the option says. Otherwise the option decides alone
    // (MFC SearchListCtrl.cpp:727, :791-796, :907-911).
    const bool ext = thePrefs.showExtControls();
    connect(downloadAction, &QAction::triggered, this, [this, ext] {
        downloadResults(selectedResultRows(), -1,
                        ext ? std::optional<bool>(false) : std::nullopt);
    });
    QAction* defaultAction = downloadAction->isEnabled() ? downloadAction : nullptr;
    // ed3k channel rows (SearchType::Ed3kLive, batch 14): watched, the default
    if (tab && tab->method == static_cast<int>(SearchType::Ed3kLive)) {
        auto* watchAction = m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/Ed3k.ico")), tr("Watch"));
        watchAction->setEnabled(hasSelection);
        connect(watchAction, &QAction::triggered, this,
                [this] { watchEd3kLiveResults(selectedResultRows()); });
        defaultAction = watchAction;
    }
    if (ext && (anyEd2k || anyEd3k)) {
        auto* pausedAction = m_contextMenu->addAction(
            menuIcon("Download.ico"), tr("%1 (%2)").arg(tr("Download"), tr("Paused")));
        pausedAction->setEnabled(downloadAction->isEnabled());
        connect(pausedAction, &QAction::triggered, this, [this] {
            downloadResults(selectedResultRows(), -1, true);
        });
        if (pausedAction->isEnabled() && thePrefs.addNewFilesPaused())
            defaultAction = pausedAction;
    }

    // Every network alike: Download (bold) hands the rows to eMuleQt's own tab, falling
    // back to the external action while that tab is off; the item per network below
    // is always the external one (a file to save, a magnet to copy, links to show).
    if (anyUsenet) {
        auto* nzbAction = m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/Usenet.ico")),
                                                   tr("Save NZB File..."));
        connect(nzbAction, &QAction::triggered, this, [this] { saveMetaFiles(3); });
    }
    if (anyTorrent) {
        auto* torrentAction = m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/Torrent.ico")),
                                                       tr("Save Torrent File..."));
        connect(torrentAction, &QAction::triggered, this, [this] { saveMetaFiles(1); });
    }
    // any torrent row with a magnet, with or without a .torrent
    if (anyTorrentMagnet) {
        auto* copyAction = m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/Torrent.ico")),
                                                    tr("Copy Magnet Link"));
        connect(copyAction, &QAction::triggered, this, [this] {
            QList<MetaResultActions::Row> rows;
            for (const auto& idx : selectedResultRows())
                if (const auto* r = refAt(idx).row; r && r->isTorrent() && !r->magnet.isEmpty())
                    rows.append(metaRow(*r));
            MetaResultActions::copyMagnets(rows);
        });
    }
    // eNode link containers: the .dlc/.ccf/.rsdf as the page served it
    if (anyContainer) {
        auto* containerAction = m_contextMenu->addAction(skinIcon(QStringLiteral(":/icons/DLC.ico")),
                                                         tr("Save Container File..."));
        connect(containerAction, &QAction::triggered, this, [this] { saveMetaFiles(6); });
    }
    setMenuDefaultAction(m_contextMenu, defaultAction);

    // Details... — always shown (MFC: extended controls only; deliberate, 2026-12),
    // with every sheet page. Torrent and Usenet rows show their fetched file, web
    // rows their links (one window per selected row); a magnet-only torrent or a
    // link container has nothing to show.
    {
        auto* detailsAction = showListKey(m_contextMenu->addAction(menuIcon("FileInfo.ico"), tr("&Details...")), ListKey::Details);
        detailsAction->setEnabled(tab && ((singleSel && singleHasDetails) || allWeb));
        connect(detailsAction, &QAction::triggered, this, [this] {
            auto* tab = currentTab();
            const auto rows = selectedResultRows();
            if (!tab || rows.isEmpty())
                return;
            if (rows.size() == 1) {
                showResultDetails(rows.first());
                return;
            }
            QList<MetaResultActions::Row> web;
            for (const auto& idx : rows)
                if (const auto* r = refAt(idx).row; r && r->isWeb())
                    web.append(metaRow(*r));
            metaActions()->showWebLinks(tab->searchID, web);
        });
    }

    // Comments... — the same sheet, forced onto its Comments page (MFC passes
    // IDD_COMMENTLST for MP_CMT, SearchListCtrl.cpp:817-824). ed3k rows: their NOTE records.
    // Advanced mode only: without it the Comments tab is reached from Details...
    if (thePrefs.showExtControls()) {
        auto* commentsAction = m_contextMenu->addAction(menuIcon("FileComments.ico"), tr("Comm&ents..."));
        commentsAction->setEnabled(singleSel && tab && singleSheet);
        const uint32_t searchID = tab ? tab->searchID : 0;
        connect(commentsAction, &QAction::triggered, this, [this, searchID, singleHash] {
            fetchAndShowSearchDetails(searchID, singleHash, SearchDetailDialog::Comments);
        });
    }

    m_contextMenu->addSeparator();

    // Copy Name — one per line, view order (report 83)
    auto* copyNameAction = m_contextMenu->addAction(menuIcon("Copy.ico"), tr("Copy &Name"));
    copyNameAction->setEnabled(hasSelection);
    connect(copyNameAction, &QAction::triggered, this, [this] {
        QModelIndexList rows = selectedResultRows();
        std::ranges::sort(rows, {}, &QModelIndex::row);
        QStringList names;
        for (const auto& i : rows)
            if (const SearchResultRef ref = refAt(i); ref && !ref.fileName().isEmpty())
                names << ref.fileName();
        if (!names.isEmpty())
            eMule::Clipboard::setText(names.join(QLatin1Char('\n')));
    });

    // Copy eD2K Links
    // meta rows have no eD2K link to give (never mint ed2k:// for a pseudo-hash)
    auto* copyLinkAction = showListKey(m_contextMenu->addAction(menuIcon("eD2kLink.ico"), tr("Copy eD2K &Links")), ListKey::Copy);
    copyLinkAction->setEnabled(hasSelection && anyEd2kLink);
    connect(copyLinkAction, &QAction::triggered, this, &SearchPanel::copySelectedEd2kLinks);

    // Copy eD2K Links (HTML)
    auto* copyHtmlAction = m_contextMenu->addAction(menuIcon("Copy.ico"), tr("Copy eD2K Links (&HTML)"));
    copyHtmlAction->setEnabled(hasSelection && anyEd2kLink);
    copyHtmlAction->setVisible(thePrefs.showExtControls());   // advanced mode only
    connect(copyHtmlAction, &QAction::triggered, this, [this] {
        QStringList links;
        for (const auto& i : selectedResultRows()) {
            const QString link = buildEd2kLink(i);
            if (link.isEmpty()) continue;
            if (const SearchResultRef ref = refAt(i))
                links << QStringLiteral("<a href=\"%1\">%2</a>").arg(link, ref.fileName().toHtmlEscaped());
        }
        if (!links.isEmpty())
            eMule::Clipboard::setText(links.join(QStringLiteral("<br>\n")));
    });

    // Copy Magnet Links — eD2K rows as urn:ed2k, torrents their own; Usenet has none
    auto* copyMagnetAction = m_contextMenu->addAction(menuIcon("eD2kLink.ico"), tr("Copy Magnet Links"));
    copyMagnetAction->setEnabled(hasSelection && anyMagnet);
    connect(copyMagnetAction, &QAction::triggered, this, [this] {
        QStringList links;
        for (const auto& i : selectedResultRows())
            if (const QString link = buildMagnetLink(i); !link.isEmpty())
                links << link;
        if (!links.isEmpty())
            eMule::Clipboard::setText(links.join(QLatin1Char('\n')));
    });

    // Copy ed3k Links / ed3k Links... (only while ed3k is on): ed3k rows by their root,
    // eD2K rows by their MD4 once the daemon knows a root for it (shared or downloading)
    {
        // the view has no selection model before the first search
        QList<Ed3kLinkMenu::File> files;
        for (const auto& i : selection) {
            const SearchResultRef ref = refAt(i);
            if (!ref)
                continue;
            const SearchResultRow* r = ref.row;
            if (r->isEd3k() && !r->ed3kRoot.isEmpty())
                files.append({r->ed3kRoot, ref.fileName(), r->fileSize});
            else if (!r->isMeta())
                files.append({r->hash, ref.fileName(), r->fileSize});
        }
        Ed3kLinkMenu::addActions(m_contextMenu, this, m_ipc, files);
    }

    // Mark as Spam / Mark as not Spam — MFC inserts this right before Remove, with
    // no separator of its own, and only when the search spam filter is enabled
    // (SearchListCtrl.cpp:716-720). The label points at what the click will do.
    if (thePrefs.enableSearchResultFilter()) {
        const bool markAsSpam = anyNotSpam || !hasSelection;
        auto* spamAction = m_contextMenu->addAction(
            menuIcon("Spam.ico"), markAsSpam ? tr("Mark as Spam") : tr("Mark as not Spam"));
        spamAction->setEnabled(hasSelection);
        connect(spamAction, &QAction::triggered, this, [this, markAsSpam] {
            auto* tab = currentTab();
            if (!tab || !m_ipc) return;
            for (const auto& i : selectedResultRows()) {
                const auto srcIdx = tab->proxy->mapToSource(i);
                const auto* result = tab->model->resultAt(srcIdx).row;
                if (!result) continue;
                IpcMessage msg(IpcMsgType::MarkSearchSpam);
                msg.append(static_cast<qint64>(tab->searchID));
                msg.append(result->hash);
                msg.append(markAsSpam);
                if (tab->searchID != 0) {
                    m_ipc->sendRequest(std::move(msg), [this](const IpcMessage& resp) {
                        IpcFeedback::checkOrWarn(resp, this, tr("Mark as Spam"));
                    });
                    continue;
                }
                // A restored tab: no search to re-fetch, so the row goes along and
                // takes the flag here once the daemon has filed it.
                msg.append(result->fileRef());
                m_ipc->sendRequest(std::move(msg),
                    [this, model = QPointer(tab->model), hash = result->hash,
                     markAsSpam](const IpcMessage& resp) {
                        if (IpcFeedback::checkOrWarn(resp, this, tr("Mark as Spam")) && model) {
                            model->setSpam(hash, markAsSpam);
                            scheduleSaveSearches();
                        }
                    });
            }
            if (tab->searchID != 0)
                requestSearchResults(tab->searchID, true);   // spam re-scoring changed the rows
        });
    }

    // ed3k filter lists (filter-list.md §2, §3): own verdicts, "show anyway", hidden rows
    if (tab && !tab->isIndexer())
        addEd3kFilterMenu(*tab);

    // Remove (remove from local results list)
    auto* removeAction = showListKey(m_contextMenu->addAction(menuIcon("ListRemove.ico"), tr("Remove")), ListKey::Remove);
    removeAction->setEnabled(hasSelection);
    connect(removeAction, &QAction::triggered, this, &SearchPanel::removeSelectedResults);

    m_contextMenu->addSeparator();

    // Close Search Results
    auto* closeAction = m_contextMenu->addAction(menuIcon("CloseTab.ico"), tr("Close Search Results"));
    closeAction->setEnabled(m_tabBar->currentIndex() >= 0);
    connect(closeAction, &QAction::triggered, this, [this] {
        if (m_tabBar->currentIndex() >= 0)
            closeSearch(m_tabBar->currentIndex());
    });

    // Close All Search Results
    auto* closeAllAction = m_contextMenu->addAction(menuIcon("DeleteAll.ico"), tr("C&lose All Search Results"));
    closeAllAction->setEnabled(!m_tabs.empty());
    connect(closeAllAction, &QAction::triggered, this, &SearchPanel::closeAllSearches);

    m_contextMenu->addSeparator();

    // Preview — MFC inserts it here, immediately above Find, and only when exactly
    // one previewable file is selected (SearchListCtrl.cpp:710-713).
    bool streamPreview = false;
    if (singleSel && m_downloadModel && !m_streamToken.isEmpty()) {
        const auto* dl = m_downloadModel->findByHash(singleHash);
        if (dl && dl->isPreviewPossible) {
            streamPreview = true;
            connect(m_contextMenu->addAction(menuIcon("Preview.ico"), tr("Pre&view")),
                    &QAction::triggered, this, [this, singleHash] { sendPreview(singleHash); });
        }
    }
    // A browsed peer's file: ask the peer for a few frames.
    if (!streamPreview && tab && peerPreviews == 1) {
        const uint32_t searchID = tab->searchID;
        connect(m_contextMenu->addAction(menuIcon("Preview.ico"), tr("Pre&view")),
                &QAction::triggered, this,
                [this, searchID, peerPreviewHash] { requestPeerPreview(searchID, peerPreviewHash); });
    }

    // Find... — over the whole result list, so selection is irrelevant.
    auto* findAction = showListKey(m_contextMenu->addAction(menuIcon("Search.ico"), tr("Find...")), ListKey::Find);
    findAction->setEnabled(tab && tab->proxy->rowCount() > 0);
    connect(findAction, &QAction::triggered, this,
            [this] { showFindInListDialog(this, m_resultView); });

    // Search Related Files — the whole selection, when the server answers it
    // (MFC SearchListCtrl / CanSearchRelatedFiles).
    auto* relatedAction = m_contextMenu->addAction(menuIcon("KadFileSearch.ico"),
                                                   tr("Search Related Files"));
    // Without a server that answers it, one file can still be searched by name (an ed3k
    // row always: the server knows no root)
    relatedAction->setEnabled(hasSelection && ((anyEd2k && m_relatedSearchSupported)
                                               || (singleSel && (!singleMeta || anyEd3k))));
    relatedAction->setVisible(thePrefs.showExtControls());    // advanced mode only
    const bool relatedByName = !m_relatedSearchSupported || !anyEd2k;
    connect(relatedAction, &QAction::triggered, this, [this, singleName, relatedByName] {
        if (relatedByName) {
            const qsizetype dotIdx = singleName.lastIndexOf(QLatin1Char('.'));
            startSearchFromExternal(dotIdx > 0 ? singleName.left(dotIdx) : singleName);
            return;
        }
        QStringList hashes;
        QStringList names;
        for (const auto& i : selectedResultRows()) {
            const SearchResultRef ref = refAt(i);
            if (ref && !ref.row->isMeta() && !hashes.contains(ref.row->hash)) {
                hashes << ref.row->hash;
                names << ref.row->fileName;
            }
        }
        startRelatedSearch(hashes, names);
    });

    // Web Services — greyed when webservices.dat is empty or the selection is not
    // exactly one file, matching MFC's flag2 (SearchListCtrl.cpp:724-727).
    auto* webMenu = m_contextMenu->addMenu(menuIcon("Web.ico"), tr("&Web Services"));
    if (singleSel && (!singleEd2kHash.isEmpty() || !singleEd3kRoot.isEmpty()))
        WebServices::instance().populateFileMenu(webMenu, singleEd2kHash, singleName,
                                                 static_cast<uint64_t>(singleSize), singleEd3kRoot);
    webMenu->setEnabled(!webMenu->isEmpty());
    webMenu->menuAction()->setVisible(thePrefs.showExtControls());   // advanced mode only

    m_contextMenu->popup(m_resultView->viewport()->mapToGlobal(pos));
}

// ---------------------------------------------------------------------------
// Slot: Double-click to download
// ---------------------------------------------------------------------------

void SearchPanel::showResultDetails(const QModelIndex& index)
{
    auto* tab = currentTab();
    if (!tab || !index.isValid())
        return;

    // An indexer row has no SearchFile: its Details is the fetched file
    if (tab->isIndexer()) {
        const auto src = tab->proxy->mapToSource(tab->proxy->index(index.row(), 0));
        if (const auto* row = tab->indexerModel->resultAt(src.row()); row && row->hasFile)
            showIndexerRowDetails(tab->searchID, *row, QPointer(tab->indexerModel));
        return;
    }

    const auto* result = refAt(index).row;
    if (!result || !hasDetails(*result))
        return;
    if (!hasDetailSheet(*result)) {
        showMetaRowDetails(tab->searchID, *result, QPointer(tab->model));
        return;
    }

    fetchAndShowSearchDetails(tab->searchID, result->hash,
                              result->isEd3kFolder() ? SearchDetailDialog::Files : SearchDetailDialog::Metadata);
}

void SearchPanel::showMetaRowDetails(uint32_t searchID, const SearchResultRow& result,
                                     QPointer<SearchResultsModel> model)
{
    const MetaResultActions::Row row = metaRow(result);
    if (result.isWeb()) {
        metaActions()->showWebLinks(searchID, {row});
        return;
    }
    MetaResultDetailDialog::RowInfo info;
    info.name = result.fileName;
    info.torrent = result.isTorrent();
    info.size = result.fileSize;
    info.source = result.metaIndexer;
    info.ageDays = result.metaAgeDays > 0 ? int(result.metaAgeDays) : -1;
    info.chooseFiles = result.isUsenet() || result.isTorrent();
    // a file row: only that file starts checked, as the option of its network says
    info.selectedFileOnly = result.isTorrent() ? thePrefs.btMetaSelectedFileOnly()
                                               : thePrefs.usenetMetaSelectedFileOnly();
    QPointer<SearchPanel> self(this);
    metaActions()->showDetails(searchID, row, info, [self, searchID, row, model](const QList<int>& unchecked,
                                                                                const QList<int>& kept,
                                                                                const QHash<QString, QStringList>& entries,
                                                                                const QString& password) {
        if (!self)
            return;
        // the daemon still has the file: no second fetch
        if (row.isNzb()) {
            MetaResultActions::Row chosen = row;
            chosen.unchecked = unchecked;   // the check boxes decide, not the option
            chosen.keptEntries = entries;
            chosen.entryPassword = password;
            // MFC DownloadSelected → GetSelectedCat, as downloadResults()
            const int category = self->downloadCategory();
            self->metaActions()->downloadUsenet(searchID, {chosen}, category, model);
        }
        else {
            MetaResultActions::Row chosen = row;
            chosen.keptFiles = kept;   // the check boxes decide, not the row
            self->metaActions()->addTorrents(searchID, {chosen});   // BitTorrent off: saved
        }
    });
}

void SearchPanel::showIndexerRowDetails(uint32_t searchID, const IndexerResultRow& result,
                                        QPointer<IndexerResultsModel> model)
{
    MetaResultDetailDialog::RowInfo info;
    info.name = result.title;
    info.torrent = !result.isUsenet;
    info.size = result.size;
    info.source = result.indexerName;
    info.seeders = result.seeders;
    info.peers = result.peers;
    info.ageDays = result.ageDays;
    info.category = result.category;
    info.chooseFiles = true;
    QPointer<SearchPanel> self(this);
    metaActions()->showIndexerDetails(searchID, result.id, info, [self, searchID, result, model](const QList<int>&,
                                                                                                 const QList<int>& kept,
                                                                                                 const QHash<QString, QStringList>& entries,
                                                                                                 const QString& password) {
        if (self)
            self->grabIndexerResult(searchID, result, model, false, 0, kept, entries, password);
    });
}

void SearchPanel::onResultDoubleClicked(const QModelIndex& index)
{
    // an ed3k channel row (SearchType::Ed3kLive) is watched (batch 14)
    if (const auto* tab = currentTab(); index.isValid() && tab && tab->method == static_cast<int>(SearchType::Ed3kLive)) {
        watchEd3kLiveResults({index});
        return;
    }
    if (index.isValid())
        downloadResults({index});
}

// ---------------------------------------------------------------------------
// Request search results via IPC
// ---------------------------------------------------------------------------

void SearchPanel::requestSearchResults(uint32_t searchID, bool whole)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    // Only what changed since the last answer: a running Kad search pushes several
    // times a second, and the whole list each time stalls both ends.
    quint64 since = 0;
    if (!whole) {
        for (const SearchTab& tab : m_tabs) {
            if (tab.searchID == searchID && !tab.isIndexer()) {
                since = tab.resultStamp;
                break;
            }
        }
    }

    fetchSearchResults(searchID, since, since, std::make_shared<std::vector<SearchResultRow>>());
}

void SearchPanel::fetchSearchResults(uint32_t searchID, quint64 since, quint64 cursor,
                                     std::shared_ptr<std::vector<SearchResultRow>> collected)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    IpcMessage msg(IpcMsgType::GetSearchResults);
    msg.append(static_cast<qint64>(searchID));
    msg.append(static_cast<qint64>(cursor));

    m_fetchingSearchIDs.insert(searchID);
    m_ipc->sendRequest(std::move(msg), [this, searchID, since, cursor, collected](const IpcMessage& resp) {
        m_fetchingSearchIDs.remove(searchID);
        if (!resp.isValid() || !resp.fieldBool(0))
            return;

        const auto arr = resp.fieldArray(1);
        std::vector<SearchResultRow>& rows = *collected;
        rows.reserve(rows.size() + static_cast<size_t>(arr.size()));

        for (const auto& val : arr) {
            const auto m = val.toMap();
            SearchResultRow row;
            row.hash               = m.value(QStringLiteral("hash")).toString();
            row.fileName           = m.value(QStringLiteral("fileName")).toString();
            row.fileSize           = m.value(QStringLiteral("fileSize")).toInteger();
            row.sourceCount        = m.value(QStringLiteral("sourceCount")).toInteger();
            row.completeSourceCount = m.value(QStringLiteral("completeSourceCount")).toInteger();
            row.isKad              = m.value(QStringLiteral("isKad")).toBool();
            row.kadOrigin          = m.value(QStringLiteral("kadOrigin")).toBool();
            row.webOrigin          = m.value(QStringLiteral("webOrigin")).toBool();
            row.origins            = static_cast<int>(m.value(QStringLiteral("origins")).toInteger());
            row.inDirectory        = m.value(QStringLiteral("inDirectory")).toBool();
            row.fileType           = m.value(QStringLiteral("fileType")).toString();
            row.knownType          = static_cast<int>(m.value(QStringLiteral("knownType")).toInteger());
            row.localFolder        = m.value(QStringLiteral("localFolder")).toString();
            row.seenBefore         = m.value(QStringLiteral("seenBefore")).toBool();
            row.seenNames          = static_cast<int>(m.value(QStringLiteral("seenNames")).toInteger());
            row.firstSeen          = m.value(QStringLiteral("firstSeen")).toInteger();
            row.isSpam             = m.value(QStringLiteral("isSpam")).toBool();
            row.hasComment         = m.value(QStringLiteral("hasComment")).toBool();
            row.previewPossible    = m.value(QStringLiteral("previewPossible")).toBool();
            row.userRating         = static_cast<int>(m.value(QStringLiteral("userRating")).toInteger());
            row.confidence         = m.value(QStringLiteral("confidence")).toString();
            row.fakeScore          = static_cast<int>(m.value(QStringLiteral("fakeScore")).toInteger());
            for (const auto& reason : m.value(QStringLiteral("fakeReasons")).toArray())
                row.fakeReasons.push_back(reason.toString());
            row.artist             = m.value(QStringLiteral("artist")).toString();
            row.album              = m.value(QStringLiteral("album")).toString();
            row.title              = m.value(QStringLiteral("title")).toString();
            row.length             = m.value(QStringLiteral("length")).toInteger();
            row.bitrate            = m.value(QStringLiteral("bitrate")).toInteger();
            row.codec              = m.value(QStringLiteral("codec")).toString();
            row.audioLanguages     = stringsOf(m.value(QStringLiteral("audioLanguages")));
            row.subtitleLanguages  = stringsOf(m.value(QStringLiteral("subtitleLanguages")));
            row.videoQuality       = stringsOf(m.value(QStringLiteral("videoQuality")));
            row.audioLanguagesOwn  = m.value(QStringLiteral("audioLanguagesOwn")).toBool();
            row.subtitleLanguagesOwn = m.value(QStringLiteral("subtitleLanguagesOwn")).toBool();
            row.metaKind           = static_cast<int>(m.value(QStringLiteral("metaKind")).toInteger());
            row.magnet             = m.value(QStringLiteral("magnet")).toString();
            row.metaFlags          = m.value(QStringLiteral("metaFlags")).toInteger();
            row.metaAgeDays        = m.value(QStringLiteral("metaAge")).toInteger();
            row.metaIndexer        = m.value(QStringLiteral("metaIndexer")).toString();
            row.metaCatalogId      = m.value(QStringLiteral("metaCatalogId")).toString();
            row.metaIndexerResult  = m.value(QStringLiteral("metaIndexerResult")).toString();
            row.metaServers        = m.value(QStringLiteral("metaServers")).toArray();
            row.ed3kRoot           = m.value(QStringLiteral("ed3kRoot")).toString();
            row.ed3kEd2k           = m.value(QStringLiteral("ed3kEd2k")).toString();
            row.ed3kSetFiles       = static_cast<int>(m.value(QStringLiteral("ed3kSetFiles")).toInteger());
            row.ed3kSetSize        = m.value(QStringLiteral("ed3kSetSize")).toInteger();
            row.ed3kAuthor         = m.value(QStringLiteral("ed3kAuthor")).toString();
            row.ed3kVerdict        = static_cast<int>(m.value(QStringLiteral("ed3kVerdict")).toInteger());
            row.ed3kHidden         = m.value(QStringLiteral("ed3kHidden")).toBool();
            row.ed3kOwn            = m.value(QStringLiteral("ed3kOwn")).toBool();
            row.ed3kShown          = m.value(QStringLiteral("ed3kShown")).toBool();
            row.ed3kDisagree       = m.value(QStringLiteral("ed3kDisagree")).toBool();
            row.ed3kBy             = m.value(QStringLiteral("ed3kBy")).toString();
            row.ed3kReason         = m.value(QStringLiteral("ed3kReason")).toString();
            row.directory          = m.value(QStringLiteral("directory")).toString();
            row.aichHash           = m.value(QStringLiteral("aichHash")).toString();
            row.kadPublishers      = static_cast<int>(m.value(QStringLiteral("kadPublishers")).toInteger());
            row.clientCount        = static_cast<int>(m.value(QStringLiteral("clientCount")).toInteger());
            row.clients            = m.value(QStringLiteral("clients")).toArray();
            row.aichSeed           = m.value(QStringLiteral("aichSeed")).toString();
            row.aichVouched        = m.value(QStringLiteral("aichVouched")).toBool();
            row.aichVoters         = m.value(QStringLiteral("aichVoters")).toArray();
            for (const auto& childVal : m.value(QStringLiteral("children")).toArray()) {
                const auto c = childVal.toMap();
                SearchChildRow child;
                child.fileName    = c.value(QStringLiteral("fileName")).toString();
                child.sourceCount = c.value(QStringLiteral("sourceCount")).toInteger();
                child.directory   = c.value(QStringLiteral("directory")).toString();
                child.aichHash    = c.value(QStringLiteral("aichHash")).toString();
                child.artist      = c.value(QStringLiteral("artist")).toString();
                child.album       = c.value(QStringLiteral("album")).toString();
                child.title       = c.value(QStringLiteral("title")).toString();
                child.length      = c.value(QStringLiteral("length")).toInteger();
                child.bitrate     = c.value(QStringLiteral("bitrate")).toInteger();
                child.codec       = c.value(QStringLiteral("codec")).toString();
                row.children.push_back(std::move(child));
            }
            rows.push_back(std::move(row));
        }

        if (resp.fieldBool(4)) {
            fetchSearchResults(searchID, since, static_cast<quint64>(resp.fieldInt(2)), collected);
            return;
        }
        // A row that changed between two parts is in both: the later one counts
        if (cursor != since) {
            QSet<QString> seen;
            seen.reserve(static_cast<qsizetype>(rows.size()));
            std::vector<SearchResultRow> latest;
            latest.reserve(rows.size());
            for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
                if (seen.contains(it->hash))
                    continue;
                seen.insert(it->hash);
                latest.push_back(std::move(*it));
            }
            std::ranges::reverse(latest);
            rows = std::move(latest);
        }

        // Find the matching tab and update
        for (size_t i = 0; i < m_tabs.size(); ++i) {
            // ED2K and indexer searches number their ids independently
            if (m_tabs[i].searchID == searchID && !m_tabs[i].isIndexer()) {
                // Matched by hash inside the model: selection and expanded files stay
                if (since == 0) {
                    m_tabs[i].model->setResults(std::move(rows));
                } else if (!m_tabs[i].model->mergeResults(std::move(rows))) {
                    requestSearchResults(searchID, true);
                    return;
                }
                m_tabs[i].resultStamp = static_cast<quint64>(resp.fieldInt(2));
                // A delta cannot name a row that left; the total gives it away
                if (since != 0 && m_tabs[i].model->resultCount() != resp.fieldInt(3))
                    requestSearchResults(searchID, true);

                // Update tab text with result count
                m_tabBar->setTabText(static_cast<int>(i), tabLabel(m_tabs[i]));
                // The footer only refreshed on tab switch, so it lagged behind the rows
                if (m_tabBar->currentIndex() == static_cast<int>(i)) {
                    m_statusLabel->setText(tabStatusText(m_tabs[i]));
                    m_loadMoreTimer->start();
                }

                scheduleSaveSearches();
                break;
            }
        }
    });
}

// ---------------------------------------------------------------------------
// Download a result
// ---------------------------------------------------------------------------

SearchResultRef SearchPanel::refAt(const QModelIndex& proxyIndex) const
{
    auto* tab = const_cast<SearchPanel*>(this)->currentTab();
    if (!tab || tab->isIndexer() || !tab->model || !proxyIndex.isValid())
        return {};
    return tab->model->resultAt(tab->proxy->mapToSource(proxyIndex.siblingAtColumn(0)));
}

void SearchPanel::downloadResults(const QModelIndexList& proxyRows, int category,
                                  std::optional<bool> paused)
{
    if (!m_ipc || !m_ipc->isConnected() || proxyRows.isEmpty())
        return;

    auto* tab = currentTab();
    if (!tab)
        return;

    // MFC DownloadSelected → GetSelectedCat (SearchResultsWnd.cpp:542)
    if (category < 0)
        category = downloadCategory();

    // eNode rows leave here, each to its own tab: Usenet to the Usenet queue, a torrent
    // to the Torrents tab, a web row's links and a link container to the Hoster tab.
    // That tab off or not built: the external fallback (.torrent / container saved,
    // magnet copied, links shown), the same as the menu's own item for it
    QModelIndexList ed2kRows;
    if (!tab->isIndexer() && tab->model) {
        QList<MetaResultActions::Row> usenet;
        QList<MetaResultActions::Row> containers;
        QList<MetaResultActions::Row> magnets;
        QList<MetaResultActions::Row> torrents;
        QList<MetaResultActions::Row> web;
        std::vector<const SearchResultRow*> ed3k;
        for (const auto& idx : proxyRows) {
            const auto* r = refAt(idx).row;
            if (!r || !r->isMeta())
                ed2kRows.append(idx);
            else if (r->isEd3k())
                ed3k.push_back(r);
            else if (r->isUsenet())
                usenet.append(metaRow(*r));
            else if (r->isMagnetOnly())
                magnets.append(metaRow(*r));
            else if (r->isTorrent())
                torrents.append(metaRow(*r));
            else if (r->isWeb())
                web.append(metaRow(*r));
            else if (r->isContainer())
                containers.append(metaRow(*r));
        }
        if (!usenet.isEmpty())
            metaActions()->downloadUsenet(tab->searchID, usenet, category, QPointer(tab->model));
        if (!containers.isEmpty())
            metaActions()->openContainers(tab->searchID, containers);
        if (!magnets.isEmpty())
            metaActions()->handOverMagnets(magnets);
        if (!torrents.isEmpty())
            metaActions()->addTorrents(tab->searchID, torrents);
        if (!web.isEmpty())
            metaActions()->downloadWebLinks(tab->searchID, web);
        if (!ed3k.empty())
            downloadEd3kResults(ed3k, category, paused.value_or(thePrefs.addNewFilesPaused()));
        if (ed2kRows.isEmpty())
            return;
    } else {
        ed2kRows = proxyRows;
    }

    // Triaged once for the whole action, not once per row: selecting twenty rows
    // of which three are already downloaded must raise one question, not three.
    QModelIndexList plain;
    QModelIndexList known;
    QStringList knownNames;
    for (const auto& idx : std::as_const(ed2kRows)) {
        int knownType = 0;
        QString name;
        if (tab->isIndexer()) {
            const int srcRow = tab->proxy->mapToSource(tab->proxy->index(idx.row(), 0)).row();
            if (const auto* r = tab->indexerModel->resultAt(srcRow)) {
                knownType = r->knownType;
                name = r->title;
            }
        } else if (const SearchResultRef ref = refAt(idx)) {
            knownType = ref.row->knownType;
            name = ref.fileName();
        }

        // 3 downloaded, 4 cancelled — both mean it is gone from the transfer list
        // and asking again is a legitimate thing to want. Shared and downloading
        // are not asked about: re-adding those can never do anything useful.
        if (knownType == 3 || knownType == 4) {
            known.append(idx);
            knownNames.append(name);
        } else {
            plain.append(idx);
        }
    }

    bool downloadKnown = false;
    if (!known.isEmpty()) {
        // Called from a UI event rather than an IPC reply, so a direct modal is
        // safe here — unlike the reply handlers, which must defer one event-loop
        // turn (see Ed2kLinkImporter's note on nested loops).
        downloadKnown =
            ScrollMessageBox::question(
                this, tr("Download"),
                tr("You have already downloaded the following file(s). "
                   "Download them again?\n\n%1")
                    .arg(knownNames.join(QLatin1Char('\n'))),
                QMessageBox::Yes | QMessageBox::No) == QMessageBox::Yes;
    }

    for (const QModelIndex& idx : std::as_const(plain)) {
        if (tab->isIndexer())
            sendIndexerGrab(idx.row(), /*force*/ false, category);
        else
            sendDownloadRequest(idx, category, paused);
    }
    if (!downloadKnown)
        return;
    for (const QModelIndex& idx : std::as_const(known)) {
        if (tab->isIndexer())
            sendIndexerGrab(idx.row(), /*force*/ true, category);
        else
            sendDownloadRequest(idx, category, paused);
    }
}

void SearchPanel::sendDownloadRequest(const QModelIndex& proxyIndex, int category,
                                      std::optional<bool> paused)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    auto* tab = currentTab();
    const SearchResultRef ref = refAt(proxyIndex);
    if (!tab || !ref)
        return;
    const SearchResultRow* result = ref.row;

    IpcMessage msg(IpcMsgType::DownloadSearchFile);
    msg.append(result->hash);
    msg.append(ref.fileName());   // a name row: that name, the file's data
    msg.append(static_cast<qint64>(result->fileSize));
    msg.append(QString());   // no link: the daemon builds one
    msg.append(static_cast<qint64>(category));
    msg.append(static_cast<qint64>(tab->searchID));   // daemon seeds sources + AICH from the result
    // null: the "add new files paused" option decides
    msg.append(paused ? QCborValue(*paused) : QCborValue());
    if (tab->searchID == 0)
        msg.append(result->fileRef());   // restored tab: the row is all there is to seed from
    // Model and hash, not tab index and row: the tab at that index can be another
    // search by the time the reply lands (an indexer one has no model at all), and
    // the rows move with every result push.
    const QPointer<SearchResultsModel> model(tab->model);
    m_ipc->sendRequest(std::move(msg), [model, hash = result->hash](const IpcMessage& resp) {
        if (resp.fieldBool(0) && model)
            model->updateKnownTypes({{hash, 2}});   // Downloading
    });
}

// ---------------------------------------------------------------------------
// Copy eD2k link to clipboard
// ---------------------------------------------------------------------------

QString SearchPanel::buildEd2kLink(const QModelIndex& proxyIndex)
{
    const SearchResultRef ref = refAt(proxyIndex);
    return ref ? ref.row->ed2kLink(ref.fileName()) : QString();
}

void SearchPanel::copyEd2kLink(const QModelIndex& proxyIndex)
{
    const QString link = buildEd2kLink(proxyIndex);
    if (!link.isEmpty())
        eMule::Clipboard::setText(link);
}

void SearchPanel::saveMetaFiles(int kind)
{
    auto* tab = currentTab();
    if (!tab || tab->isIndexer() || !tab->model)
        return;
    QList<MetaResultActions::Row> rows;
    for (const auto& idx : selectedResultRows()) {
        const auto* r = refAt(idx).row;
        // a magnet-only torrent has no .torrent to fetch
        const bool match = r && (kind == 1 ? r->isTorrent() && !r->isMagnetOnly() : r->metaKind == kind);
        if (match)
            rows.append(metaRow(*r));
    }
    metaActions()->saveMetaFiles(tab->searchID, rows);
}

MetaResultActions* SearchPanel::metaActions()
{
    if (!m_metaActions)
        m_metaActions = new MetaResultActions(m_ipc, this);
    return m_metaActions;
}

QString SearchPanel::buildMagnetLink(const QModelIndex& proxyIndex)
{
    const SearchResultRef ref = refAt(proxyIndex);
    return ref ? ref.row->magnetLink(ref.fileName()) : QString();
}

// ---------------------------------------------------------------------------
// Close a search tab
// ---------------------------------------------------------------------------

void SearchPanel::closeSearch(int tabIndex)
{
    if (tabIndex < 0 || tabIndex >= static_cast<int>(m_tabs.size()))
        return;

    auto& tab = m_tabs[static_cast<size_t>(tabIndex)];

    // Send remove request to daemon (skip for stored/passive searches with ID 0)
    if (m_ipc && m_ipc->isConnected() && tab.searchID != 0) {
        IpcMessage msg(tab.isIndexer() ? IpcMsgType::RemoveIndexerSearch
                                       : IpcMsgType::RemoveSearch);
        msg.append(static_cast<qint64>(tab.searchID));
        m_ipc->sendRequest(std::move(msg));
    }

    // Clean up model/proxy. A tab holds one model or the other, never both.
    delete tab.proxy;
    delete tab.model;
    delete tab.indexerModel;
    m_tabs.erase(m_tabs.begin() + tabIndex);
    m_tabBar->removeTab(tabIndex);

    if (m_tabs.empty()) {
        m_tabBar->setVisible(false);
        // setModel(nullptr) wipes every section; UiState keeps the cached layout
        // and switchToTab() re-applies it once a model is attached again.
        m_resultView->setModel(nullptr);
        m_statusLabel->clear();
        m_cancelBtn->setEnabled(false);
        m_moreBtn->setEnabled(false);
    }
    scheduleSaveSearches();
}

// ---------------------------------------------------------------------------
// Close all search tabs
// ---------------------------------------------------------------------------

void SearchPanel::closeAllSearches()
{
    if (m_ipc && m_ipc->isConnected()) {
        IpcMessage msg(IpcMsgType::ClearAllSearches);
        m_ipc->sendRequest(std::move(msg));
    }

    for (auto& tab : m_tabs) {
        // ClearAllSearches above only reaches the ED2K side; the indexer searches
        // are a separate registry and each needs its own removal.
        if (tab.isIndexer() && m_ipc && m_ipc->isConnected() && tab.searchID != 0) {
            IpcMessage msg(IpcMsgType::RemoveIndexerSearch);
            msg.append(static_cast<qint64>(tab.searchID));
            m_ipc->sendRequest(std::move(msg));
        }
        delete tab.proxy;
        delete tab.model;
        delete tab.indexerModel;
    }
    m_tabs.clear();

    while (m_tabBar->count() > 0)
        m_tabBar->removeTab(0);
    m_tabBar->setVisible(false);
    m_resultView->setModel(nullptr);
    m_statusLabel->clear();
    m_cancelBtn->setEnabled(false);
    m_moreBtn->setEnabled(false);
    scheduleSaveSearches();
}

// ---------------------------------------------------------------------------
// Switch to a tab
// ---------------------------------------------------------------------------

void SearchPanel::switchToTab(int index)
{
    if (index < 0 || index >= static_cast<int>(m_tabs.size())) {
        m_resultView->setModel(nullptr);
        m_downloadBtn->setEnabled(false);
        m_moreBtn->setEnabled(false);
        return;
    }

    auto& tab = m_tabs[static_cast<size_t>(index)];
    m_resultView->setModel(tab.proxy);
    // setModel() clears every section, so the layout has to be pushed back each
    // time. The first call also binds the header, now that the columns exist.
    setupResultHeader(tab);
    theUiState.applyHeaderState(m_resultView->header(), headerKeyFor(tab));
    // Every tab has its own proxy, so re-guard the selection on the new model.
    theUiState.guardSelectionOnReset(m_resultView);
    connect(m_resultView->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, &SearchPanel::updateDownloadButton);
    updateDownloadButton();
    m_filterEdit->setHeader(m_resultView->header());
    m_filterColumn = m_filterEdit->filterColumn();
    applyTextFilter();
    m_statusLabel->setText(tabStatusText(tab));
    updateMoreButton();
    m_loadMoreTimer->start();
}

// ---------------------------------------------------------------------------
// Get current tab
// ---------------------------------------------------------------------------

SearchTab* SearchPanel::currentTab()
{
    const int idx = m_tabBar->currentIndex();
    if (idx < 0 || idx >= static_cast<int>(m_tabs.size()))
        return nullptr;
    return &m_tabs[static_cast<size_t>(idx)];
}

// ---------------------------------------------------------------------------
// Selection preservation
// ---------------------------------------------------------------------------

ViewSelection SearchPanel::saveSelection() const
{
    return captureViewSelection(m_resultView, [this](int row) { return keyAtViewRow(row); });
}

void SearchPanel::restoreSelection(const ViewSelection& state)
{
    restoreViewSelection(m_resultView, state, [this](int row) { return keyAtViewRow(row); });
}

QString SearchPanel::keyAtViewRow(int viewRow) const
{
    auto* tab = const_cast<SearchPanel*>(this)->currentTab();
    if (!tab)
        return {};
    const int srcRow = tab->proxy->mapToSource(tab->proxy->index(viewRow, 0)).row();
    // an indexer row has no hash
    if (tab->isIndexer())
        return tab->indexerModel->idAt(srcRow);
    return tab->model ? tab->model->hashAt(srcRow) : QString{};
}

// ---------------------------------------------------------------------------
// Update Download button enabled state based on selection
// ---------------------------------------------------------------------------

void SearchPanel::updateDownloadButton()
{
    auto* sm = m_resultView->selectionModel();
    m_downloadBtn->setEnabled(sm && sm->hasSelection());
}

// ---------------------------------------------------------------------------
// Autocomplete setup
// ---------------------------------------------------------------------------

void SearchPanel::setupAutoComplete()
{
    m_historyModel = new QStringListModel(this);

    m_historyModel->setStringList(theUiState.searchHistory());

    m_completer = new QCompleter(m_historyModel, this);
    m_completer->setCaseSensitivity(Qt::CaseInsensitive);
    m_completer->setFilterMode(Qt::MatchContains);
    m_completer->popup()->installEventFilter(this);

    if (thePrefs.useAutoCompletion())
        m_nameEdit->setCompleter(m_completer);
    m_nameEdit->setToolTip(tr("Del removes the highlighted history entry, Ctrl+Del clears the history"));
}

void SearchPanel::addToSearchHistory(const QString& expression)
{
    if (!thePrefs.useAutoCompletion() || expression.isEmpty())
        return;

    // From UiState, not the model: Options > Reset may have cleared it since
    QStringList list = theUiState.searchHistory();
    list.removeAll(expression);
    list.prepend(expression);
    if (list.size() > 50)
        list = list.mid(0, 50);

    setSearchHistory(list);
}

void SearchPanel::setSearchHistory(const QStringList& history)
{
    m_historyModel->setStringList(history);
    theUiState.setSearchHistory(history);
}

void SearchPanel::syncSearchHistory()
{
    if (!m_historyModel)
        return;
    if (m_historyModel->stringList() != theUiState.searchHistory())
        m_historyModel->setStringList(theUiState.searchHistory());

    // Options can switch auto completion on/off while the panel lives
    const bool wanted = thePrefs.useAutoCompletion();
    if (wanted != (m_nameEdit->completer() == m_completer))
        m_nameEdit->setCompleter(wanted ? m_completer : nullptr);
}

bool SearchPanel::handleHistoryPopupKey(const QKeyEvent* key)
{
    if (key->key() != Qt::Key_Delete)
        return false;

    // Ctrl (Cmd on macOS), Control on macOS (Meta) or Alt: whole history, like MFC
    if (key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) {
        m_completer->popup()->hide();
        setSearchHistory({});
        return true;
    }

    // Plain Del with no highlighted row edits the text as usual
    const QModelIndex current = m_completer->popup()->currentIndex();
    if (!current.isValid())
        return false;

    // Highlighting wrote the entry into the box: go back to what was typed
    const QString prefix = m_completer->completionPrefix();
    QStringList list = theUiState.searchHistory();
    list.removeAll(current.data(Qt::DisplayRole).toString());
    setSearchHistory(list);
    m_nameEdit->setText(prefix);

    // Re-open on what is left for the typed prefix
    m_completer->setCompletionPrefix(prefix);
    if (m_completer->completionCount() > 0)
        m_completer->complete();
    else
        m_completer->popup()->hide();
    return true;
}

void SearchPanel::showNameEditContextMenu(const QPoint& pos)
{
    syncSearchHistory();
    std::unique_ptr<QMenu> menu(m_nameEdit->createStandardContextMenu());
    menu->addSeparator();

    const QString text = m_nameEdit->text().trimmed();
    const QStringList& history = theUiState.searchHistory();
    if (!text.isEmpty() && history.contains(text)) {
        menu->addAction(tr("Remove \"%1\" from Search History").arg(menu->fontMetrics().elidedText(text, Qt::ElideMiddle, 200)),
                        this, [this, text] {
                            QStringList list = theUiState.searchHistory();
                            list.removeAll(text);
                            setSearchHistory(list);
                        });
    }
    QAction* clear = menu->addAction(tr("Clear Search History"), this, [this] { setSearchHistory({}); });
    clear->setEnabled(!history.isEmpty());
    menu->exec(m_nameEdit->mapToGlobal(pos));
}

// ---------------------------------------------------------------------------
// Search persistence
// ---------------------------------------------------------------------------

namespace {

/// Subtitles and video quality of a row or a request.
template <typename T>
void mediaToJson(QJsonObject& o, const T& from)
{
    if (!from.subtitleLanguages.isEmpty())
        o[QStringLiteral("subtitleLanguages")] = QJsonArray::fromStringList(from.subtitleLanguages);
    if (!from.videoQuality.isEmpty())
        o[QStringLiteral("videoQuality")] = QJsonArray::fromStringList(from.videoQuality);
}

/// @p name: read for the quality when none is stored (tabs saved before the column).
template <typename T>
void mediaFromJson(const QJsonObject& o, T& to, const QString& name)
{
    to.subtitleLanguages = stringsOf(QCborValue::fromJsonValue(o[QStringLiteral("subtitleLanguages")]));
    to.videoQuality = stringsOf(QCborValue::fromJsonValue(o[QStringLiteral("videoQuality")]));
    if (to.videoQuality.isEmpty() && !name.isEmpty())
        to.videoQuality = videoQualityOfName(name);
}

QJsonObject ed2kRowToJson(const SearchResultRow& row)
{
    QJsonObject o;
    o[QStringLiteral("hash")]                = row.hash;
    o[QStringLiteral("fileName")]            = row.fileName;
    o[QStringLiteral("fileType")]            = row.fileType;
    o[QStringLiteral("fileSize")]            = static_cast<qint64>(row.fileSize);
    o[QStringLiteral("sourceCount")]         = static_cast<qint64>(row.sourceCount);
    o[QStringLiteral("completeSourceCount")] = static_cast<qint64>(row.completeSourceCount);
    o[QStringLiteral("isKad")]               = row.isKad;
    o[QStringLiteral("kadOrigin")]           = row.kadOrigin;
    o[QStringLiteral("webOrigin")]           = row.webOrigin;
    if (row.origins != 0)
        o[QStringLiteral("origins")]         = row.origins;
    o[QStringLiteral("inDirectory")]         = row.inDirectory;
    o[QStringLiteral("artist")]              = row.artist;
    o[QStringLiteral("album")]               = row.album;
    o[QStringLiteral("title")]               = row.title;
    o[QStringLiteral("codec")]               = row.codec;
    if (!row.audioLanguages.isEmpty()) {
        o[QStringLiteral("audioLanguages")]    = QJsonArray::fromStringList(row.audioLanguages);
        o[QStringLiteral("audioLanguagesOwn")] = row.audioLanguagesOwn;
    }
    mediaToJson(o, row);
    if (row.subtitleLanguagesOwn)
        o[QStringLiteral("subtitleLanguagesOwn")] = true;
    o[QStringLiteral("length")]              = static_cast<qint64>(row.length);
    o[QStringLiteral("bitrate")]             = static_cast<qint64>(row.bitrate);
    o[QStringLiteral("knownType")]           = row.knownType;
    o[QStringLiteral("seenBefore")]          = row.seenBefore;
    o[QStringLiteral("seenNames")]           = row.seenNames;
    o[QStringLiteral("firstSeen")]           = static_cast<qint64>(row.firstSeen);
    o[QStringLiteral("isSpam")]              = row.isSpam;
    o[QStringLiteral("confidence")]          = row.confidence;
    o[QStringLiteral("fakeScore")]           = row.fakeScore;
    o[QStringLiteral("fakeReasons")]         = QJsonArray::fromStringList(row.fakeReasons);
    if (!row.directory.isEmpty())
        o[QStringLiteral("directory")]       = row.directory;
    if (!row.aichHash.isEmpty())
        o[QStringLiteral("aichHash")]        = row.aichHash;
    o[QStringLiteral("kadPublishers")]       = row.kadPublishers;
    o[QStringLiteral("clientCount")]         = row.clientCount;
    // a restored row's download and peer preview start from these
    if (row.previewPossible)
        o[QStringLiteral("previewPossible")] = true;
    if (!row.clients.isEmpty())
        o[QStringLiteral("clients")]         = row.clients.toJsonArray();
    if (!row.aichSeed.isEmpty()) {
        o[QStringLiteral("aichSeed")]        = row.aichSeed;
        o[QStringLiteral("aichVouched")]     = row.aichVouched;
        if (!row.aichVoters.isEmpty())
            o[QStringLiteral("aichVoters")]  = row.aichVoters.toJsonArray();
    }
    if (!row.children.empty()) {
        QJsonArray children;
        for (const SearchChildRow& c : row.children) {
            children.append(QJsonObject{
                {QStringLiteral("fileName"), c.fileName},
                {QStringLiteral("sourceCount"), static_cast<qint64>(c.sourceCount)},
                {QStringLiteral("directory"), c.directory},
                {QStringLiteral("aichHash"), c.aichHash},
                {QStringLiteral("artist"), c.artist},
                {QStringLiteral("album"), c.album},
                {QStringLiteral("title"), c.title},
                {QStringLiteral("codec"), c.codec},
                {QStringLiteral("length"), static_cast<qint64>(c.length)},
                {QStringLiteral("bitrate"), static_cast<qint64>(c.bitrate)}});
        }
        o[QStringLiteral("children")] = children;
    }
    if (row.isMeta()) {
        // torrent/Usenet/web rows: the daemon refetches their metafile by this
        o[QStringLiteral("metaKind")]      = row.metaKind;
        o[QStringLiteral("magnet")]        = row.magnet;
        o[QStringLiteral("metaFlags")]     = static_cast<qint64>(row.metaFlags);
        o[QStringLiteral("metaAge")]       = static_cast<qint64>(row.metaAgeDays);
        o[QStringLiteral("metaIndexer")]   = row.metaIndexer;
        o[QStringLiteral("metaCatalogId")] = row.metaCatalogId;
        if (!row.metaIndexerResult.isEmpty())
            o[QStringLiteral("metaIndexerResult")] = row.metaIndexerResult;
        if (row.isEd3k()) {
            o[QStringLiteral("ed3kRoot")] = row.ed3kRoot;
            if (!row.ed3kEd2k.isEmpty())
                o[QStringLiteral("ed3kEd2k")] = row.ed3kEd2k;
            if (row.isEd3kFolder()) {
                o[QStringLiteral("ed3kSetFiles")] = row.ed3kSetFiles;
                o[QStringLiteral("ed3kSetSize")] = static_cast<qint64>(row.ed3kSetSize);
            }
        }
        o[QStringLiteral("metaServers")]   = row.metaServers.toJsonArray();
    }
    return o;
}

SearchResultRow ed2kRowFromJson(const QJsonObject& r)
{
    SearchResultRow row;
    row.hash                = r[QStringLiteral("hash")].toString();
    row.fileName            = r[QStringLiteral("fileName")].toString();
    row.fileType            = r[QStringLiteral("fileType")].toString();
    row.fileSize            = static_cast<qint64>(r[QStringLiteral("fileSize")].toDouble());
    row.sourceCount         = static_cast<qint64>(r[QStringLiteral("sourceCount")].toDouble());
    row.completeSourceCount = static_cast<qint64>(r[QStringLiteral("completeSourceCount")].toDouble());
    row.isKad               = r[QStringLiteral("isKad")].toBool();
    row.kadOrigin           = r[QStringLiteral("kadOrigin")].toBool();
    row.webOrigin           = r[QStringLiteral("webOrigin")].toBool();
    row.origins             = r[QStringLiteral("origins")].toInt();
    row.inDirectory         = r[QStringLiteral("inDirectory")].toBool();
    row.artist              = r[QStringLiteral("artist")].toString();
    row.album               = r[QStringLiteral("album")].toString();
    row.title               = r[QStringLiteral("title")].toString();
    row.codec               = r[QStringLiteral("codec")].toString();
    for (const auto& lang : r[QStringLiteral("audioLanguages")].toArray())
        row.audioLanguages.append(lang.toString());
    row.audioLanguagesOwn   = r[QStringLiteral("audioLanguagesOwn")].toBool();
    mediaFromJson(r, row, row.fileName);
    row.subtitleLanguagesOwn = r[QStringLiteral("subtitleLanguagesOwn")].toBool();
    row.length              = static_cast<qint64>(r[QStringLiteral("length")].toDouble());
    row.bitrate             = static_cast<qint64>(r[QStringLiteral("bitrate")].toDouble());
    row.knownType           = r[QStringLiteral("knownType")].toInt();
    row.seenBefore          = r[QStringLiteral("seenBefore")].toBool();
    row.seenNames           = r[QStringLiteral("seenNames")].toInt();
    row.firstSeen           = static_cast<qint64>(r[QStringLiteral("firstSeen")].toDouble());
    row.isSpam              = r[QStringLiteral("isSpam")].toBool();
    row.confidence          = r[QStringLiteral("confidence")].toString();
    row.fakeScore           = r[QStringLiteral("fakeScore")].toInt();
    row.directory           = r[QStringLiteral("directory")].toString();
    row.aichHash            = r[QStringLiteral("aichHash")].toString();
    row.kadPublishers       = r[QStringLiteral("kadPublishers")].toInt();
    row.clientCount         = r[QStringLiteral("clientCount")].toInt();
    row.previewPossible     = r[QStringLiteral("previewPossible")].toBool();
    row.clients             = QCborArray::fromJsonArray(r[QStringLiteral("clients")].toArray());
    row.aichSeed            = r[QStringLiteral("aichSeed")].toString();
    row.aichVouched         = r[QStringLiteral("aichVouched")].toBool();
    row.aichVoters          = QCborArray::fromJsonArray(r[QStringLiteral("aichVoters")].toArray());
    for (const auto& childVal : r[QStringLiteral("children")].toArray()) {
        const QJsonObject c = childVal.toObject();
        SearchChildRow child;
        child.fileName    = c[QStringLiteral("fileName")].toString();
        child.sourceCount = static_cast<qint64>(c[QStringLiteral("sourceCount")].toDouble());
        child.directory   = c[QStringLiteral("directory")].toString();
        child.aichHash    = c[QStringLiteral("aichHash")].toString();
        child.artist      = c[QStringLiteral("artist")].toString();
        child.album       = c[QStringLiteral("album")].toString();
        child.title       = c[QStringLiteral("title")].toString();
        child.codec       = c[QStringLiteral("codec")].toString();
        child.length      = static_cast<qint64>(c[QStringLiteral("length")].toDouble());
        child.bitrate     = static_cast<qint64>(c[QStringLiteral("bitrate")].toDouble());
        row.children.push_back(std::move(child));
    }
    for (const auto& reason : r[QStringLiteral("fakeReasons")].toArray())
        row.fakeReasons.push_back(reason.toString());
    row.metaKind            = r[QStringLiteral("metaKind")].toInt();
    row.ed3kRoot            = r[QStringLiteral("ed3kRoot")].toString();
    row.ed3kEd2k            = r[QStringLiteral("ed3kEd2k")].toString();
    row.ed3kSetFiles        = r[QStringLiteral("ed3kSetFiles")].toInt();
    row.ed3kSetSize         = static_cast<qint64>(r[QStringLiteral("ed3kSetSize")].toDouble());
    row.magnet              = r[QStringLiteral("magnet")].toString();
    row.metaFlags           = static_cast<qint64>(r[QStringLiteral("metaFlags")].toDouble());
    row.metaAgeDays         = static_cast<qint64>(r[QStringLiteral("metaAge")].toDouble());
    row.metaIndexer         = r[QStringLiteral("metaIndexer")].toString();
    row.metaCatalogId       = r[QStringLiteral("metaCatalogId")].toString();
    row.metaIndexerResult   = r[QStringLiteral("metaIndexerResult")].toString();
    row.metaServers         = QCborArray::fromJsonArray(r[QStringLiteral("metaServers")].toArray());
    return row;
}

// No download URL here: the daemon keeps it and grabs a restored row by `id`.
QJsonObject requestToJson(const SearchRequest& req)
{
    QJsonObject o;
    o[QStringLiteral("expression")] = req.expression;
    o[QStringLiteral("method")] = req.method;
    o[QStringLiteral("fileType")] = req.fileType;
    o[QStringLiteral("minSize")] = req.minSize;
    o[QStringLiteral("maxSize")] = req.maxSize;
    o[QStringLiteral("avail")] = req.avail;
    o[QStringLiteral("extension")] = req.extension;
    o[QStringLiteral("completeSources")] = req.completeSources;
    o[QStringLiteral("codec")] = req.codec;
    o[QStringLiteral("minBitrate")] = req.minBitrate;
    o[QStringLiteral("minLength")] = req.minLength;
    o[QStringLiteral("title")] = req.title;
    o[QStringLiteral("album")] = req.album;
    o[QStringLiteral("artist")] = req.artist;
    if (req.indexerCategory > 0)
        o[QStringLiteral("indexerCategory")] = req.indexerCategory;
    if (req.season > 0)
        o[QStringLiteral("season")] = req.season;
    if (req.episode > 0)
        o[QStringLiteral("episode")] = req.episode;
    if (!req.imdbId.isEmpty())
        o[QStringLiteral("imdbId")] = req.imdbId;
    if (!req.audioLanguages.isEmpty())
        o[QStringLiteral("audioLanguages")] = QJsonArray::fromStringList(req.audioLanguages);
    if (req.allAudioLanguages)
        o[QStringLiteral("allAudioLanguages")] = true;
    mediaToJson(o, req);
    if (req.ed3kIndexOnly)
        o[QStringLiteral("ed3kIndexOnly")] = true;
    return o;
}

SearchRequest requestFromJson(const QJsonObject& o)
{
    SearchRequest req;
    req.expression = o[QStringLiteral("expression")].toString();
    req.fileType = o[QStringLiteral("fileType")].toString();
    req.minSize = o[QStringLiteral("minSize")].toInteger();
    req.maxSize = o[QStringLiteral("maxSize")].toInteger();
    req.avail = o[QStringLiteral("avail")].toInt();
    req.extension = o[QStringLiteral("extension")].toString();
    req.completeSources = o[QStringLiteral("completeSources")].toInt();
    req.codec = o[QStringLiteral("codec")].toString();
    req.minBitrate = o[QStringLiteral("minBitrate")].toInt();
    req.minLength = o[QStringLiteral("minLength")].toInt();
    req.title = o[QStringLiteral("title")].toString();
    req.album = o[QStringLiteral("album")].toString();
    req.artist = o[QStringLiteral("artist")].toString();
    req.indexerCategory = o[QStringLiteral("indexerCategory")].toInt();
    req.season = o[QStringLiteral("season")].toInt();
    req.episode = o[QStringLiteral("episode")].toInt();
    req.imdbId = o[QStringLiteral("imdbId")].toString();
    req.ed3kIndexOnly = o[QStringLiteral("ed3kIndexOnly")].toBool();
    for (const auto& lang : o[QStringLiteral("audioLanguages")].toArray())
        req.audioLanguages.append(lang.toString());
    req.allAudioLanguages = o[QStringLiteral("allAudioLanguages")].toBool();
    mediaFromJson(o, req, {});
    return req;
}

QJsonObject indexerRowToJson(const IndexerResultRow& row)
{
    QJsonObject o;
    o[QStringLiteral("id")]                = row.id;
    o[QStringLiteral("indexerName")]       = row.indexerName;
    o[QStringLiteral("title")]             = row.title;
    o[QStringLiteral("size")]              = static_cast<qint64>(row.size);
    o[QStringLiteral("published")]         = static_cast<qint64>(row.published);
    o[QStringLiteral("category")]          = row.category;
    if (!row.audioLanguages.isEmpty())
        o[QStringLiteral("audioLanguages")] = QJsonArray::fromStringList(row.audioLanguages);
    mediaToJson(o, row);
    o[QStringLiteral("grabs")]             = row.grabs;
    o[QStringLiteral("files")]             = row.files;
    o[QStringLiteral("passwordProtected")] = row.passwordProtected;
    o[QStringLiteral("seeders")]           = row.seeders;
    o[QStringLiteral("peers")]             = row.peers;
    o[QStringLiteral("isUsenet")]          = row.isUsenet;
    o[QStringLiteral("torrentId")]         = row.torrentId;
    o[QStringLiteral("hasFile")]           = row.hasFile;
    o[QStringLiteral("knownType")]         = row.knownType;
    o[QStringLiteral("confidence")]        = row.confidence;
    o[QStringLiteral("fakeScore")]         = row.fakeScore;
    o[QStringLiteral("fakeReasons")]       = QJsonArray::fromStringList(row.fakeReasons);
    return o;
}

IndexerResultRow indexerRowFromJson(const QJsonObject& r)
{
    IndexerResultRow row;
    row.id                = r[QStringLiteral("id")].toString();
    row.indexerName       = r[QStringLiteral("indexerName")].toString();
    row.title             = r[QStringLiteral("title")].toString();
    row.size              = static_cast<qint64>(r[QStringLiteral("size")].toDouble());
    row.published         = static_cast<qint64>(r[QStringLiteral("published")].toDouble());
    row.category          = r[QStringLiteral("category")].toString();
    for (const auto& lang : r[QStringLiteral("audioLanguages")].toArray())
        row.audioLanguages.append(lang.toString());
    mediaFromJson(r, row, row.title);
    row.grabs             = r[QStringLiteral("grabs")].toInt(-1);
    row.files             = r[QStringLiteral("files")].toInt(-1);
    row.passwordProtected = r[QStringLiteral("passwordProtected")].toBool();
    row.seeders           = r[QStringLiteral("seeders")].toInt(-1);
    row.peers             = r[QStringLiteral("peers")].toInt(-1);
    row.isUsenet          = r[QStringLiteral("isUsenet")].toBool(true);
    row.torrentId         = r[QStringLiteral("torrentId")].toString();
    row.hasFile           = r[QStringLiteral("hasFile")].toBool(true);
    row.knownType         = r[QStringLiteral("knownType")].toInt();
    row.confidence        = r[QStringLiteral("confidence")].toString();
    row.fakeScore         = r[QStringLiteral("fakeScore")].toInt();
    for (const auto& reason : r[QStringLiteral("fakeReasons")].toArray())
        row.fakeReasons.push_back(reason.toString());
    // age moves on while the tab sits on disk
    if (row.published > 0)
        row.ageDays = static_cast<int>((QDateTime::currentSecsSinceEpoch() - row.published) / 86400);
    return row;
}

bool repairField(QString& value)
{
    if (value.isEmpty())
        return false;
    const QString repaired = repairUtf8Mojibake(value);
    if (repaired == value)
        return false;
    value = repaired;
    return true;
}

bool normalizeStoredSearchRow(SearchResultRow& row)
{
    bool changed = false;
    changed |= repairField(row.fileName);
    changed |= repairField(row.directory);
    changed |= repairField(row.artist);
    changed |= repairField(row.album);
    changed |= repairField(row.title);

    if (row.children.empty())
        return changed;

    std::vector<SearchChildRow> merged;
    merged.reserve(row.children.size());
    for (SearchChildRow& child : row.children) {
        changed |= repairField(child.fileName);
        changed |= repairField(child.directory);
        changed |= repairField(child.artist);
        changed |= repairField(child.album);
        changed |= repairField(child.title);

        const auto existing = std::ranges::find_if(merged, [&child](const SearchChildRow& m) {
            return m.fileName.compare(child.fileName, Qt::CaseInsensitive) == 0;
        });
        if (existing != merged.end()) {
            if (row.isKad || row.isMeta())
                existing->sourceCount = std::max(existing->sourceCount, child.sourceCount);
            else
                existing->sourceCount += child.sourceCount;
            if (existing->directory.isEmpty() && !child.directory.isEmpty())
                existing->directory = child.directory;
            if (existing->aichHash.isEmpty() && !child.aichHash.isEmpty())
                existing->aichHash = child.aichHash;
            if (existing->artist.isEmpty() && !child.artist.isEmpty())
                existing->artist = child.artist;
            if (existing->album.isEmpty() && !child.album.isEmpty())
                existing->album = child.album;
            if (existing->title.isEmpty() && !child.title.isEmpty())
                existing->title = child.title;
            if (existing->codec.isEmpty() && !child.codec.isEmpty())
                existing->codec = child.codec;
            if (existing->length == 0 && child.length != 0)
                existing->length = child.length;
            if (existing->bitrate == 0 && child.bitrate != 0)
                existing->bitrate = child.bitrate;
            changed = true;
            continue;
        }
        merged.push_back(std::move(child));
    }

    if (merged.size() == 1) {
        if (!merged[0].fileName.isEmpty() && row.fileName != merged[0].fileName)
            row.fileName = merged[0].fileName;
        if (row.directory.isEmpty() && !merged[0].directory.isEmpty())
            row.directory = merged[0].directory;
        row.children.clear();
        changed = true;
    } else {
        std::vector<FileNameCandidate> candidates;
        candidates.reserve(merged.size());
        std::size_t preferredIndex = 0;
        for (std::size_t i = 0; i < merged.size(); ++i) {
            const auto& c = merged[i];
            if (preferredIndex == 0 && c.fileName.compare(row.fileName, Qt::CaseInsensitive) == 0)
                preferredIndex = i;
            candidates.push_back({c.fileName, static_cast<uint32>(std::clamp<int64_t>(c.sourceCount, 0, UINT32_MAX))});
        }
        const SearchChildRow& best = merged[selectBestFileNameCandidate(candidates, preferredIndex)];
        if (row.fileName != best.fileName) {
            row.fileName = best.fileName;
            changed = true;
        }
        if (row.directory.isEmpty() && !best.directory.isEmpty()) {
            row.directory = best.directory;
            changed = true;
        }
        row.children = std::move(merged);
    }

    return changed;
}

bool normalizeStoredIndexerRow(IndexerResultRow& row)
{
    return repairField(row.title);
}

} // namespace

void SearchPanel::saveSearches()
{
    if (!m_searchesLoaded || theUiState.savesHeld())   // held: a config restore brought its own
        return;
    const QString path = thePrefs.configDir() + QStringLiteral("/StoredSearches.json");

    if (!thePrefs.storeSearches() || m_tabs.empty()) {
        BackgroundFileWriter::instance().discard(path);
        QFile::remove(path);
        return;
    }

    QElapsedTimer took;
    took.start();
    // Every kind is stored. Rows that download through the daemon (torrent/Usenet
    // meta rows, indexer rows) stay downloadable after a restart: meta rows carry
    // their catalog id + servers, indexer rows are grabbed from the daemon's grab
    // cache by id.
    QJsonArray searchesArr;
    for (const auto& tab : m_tabs) {
        if (!tab.request.feedName.isEmpty())
            continue;   // the core keeps the rows: Show Feed lists them again
        QJsonObject searchObj;
        searchObj[QStringLiteral("title")] = tab.title;
        searchObj[QStringLiteral("method")] = tab.method;
        searchObj[QStringLiteral("clientSharedFiles")] = tab.clientSharedFiles;
        searchObj[QStringLiteral("indexer")] = tab.isIndexer();
        searchObj[QStringLiteral("request")] = requestToJson(tab.request);

        QJsonArray resultsArr;
        if (tab.isIndexer()) {
            for (int r = 0; r < tab.indexerModel->resultCount(); ++r)
                if (const auto* row = tab.indexerModel->resultAt(r))
                    resultsArr.append(indexerRowToJson(*row));
        } else {
            for (int r = 0; r < tab.model->resultCount(); ++r)
                if (const auto* row = tab.model->resultAt(r))
                    resultsArr.append(ed2kRowToJson(*row));
        }
        searchObj[QStringLiteral("results")] = resultsArr;
        searchesArr.append(searchObj);
    }

    QJsonObject root;
    root[QStringLiteral("version")] = 1;
    root[QStringLiteral("searches")] = searchesArr;

    const QByteArray json = QJsonDocument(root).toJson(QJsonDocument::Compact);
    m_lastSaveMs = took.elapsed();

    // atomic, off the GUI thread: a commit waits for the disk (report 43); the writer logs a failure
    BackgroundFileWriter::instance().write(path, json, {});
    logDebug([&]() -> QString { return QStringLiteral("Stored %1 searches to %2").arg(searchesArr.size()).arg(path); });
}

void SearchPanel::loadSearches()
{
    m_searchesLoaded = true;
    if (!thePrefs.storeSearches())
        return;

    const QString path = thePrefs.configDir() + QStringLiteral("/StoredSearches.json");
    const auto raw = BackgroundFileWriter::readFile(path);   // a queued save is newer
    if (!raw)
        return;

    const auto doc = QJsonDocument::fromJson(*raw);
    if (!doc.isObject())
        return;

    const auto root = doc.object();
    if (root[QStringLiteral("version")].toInt() != 1)
        return;

    const auto searches = root[QStringLiteral("searches")].toArray();
    bool repairedAny = false;
    for (const auto& searchVal : searches) {
        const auto searchObj = searchVal.toObject();
        QString title = searchObj[QStringLiteral("title")].toString();
        if (title.isEmpty()) continue;
        repairedAny |= repairField(title);

        const auto resultsArr = searchObj[QStringLiteral("results")].toArray();

        SearchTab tab;
        tab.searchID = 0;
        tab.title = title;
        tab.method = searchObj[QStringLiteral("method")].toInt();
        tab.clientSharedFiles = searchObj[QStringLiteral("clientSharedFiles")].toBool();
        tab.finished = true;
        tab.request = requestFromJson(searchObj[QStringLiteral("request")].toObject());
        tab.request.method = searchObj[QStringLiteral("request")].toObject()[QStringLiteral("method")].toInt(tab.method);
        repairedAny |= repairField(tab.request.expression);
        repairedAny |= repairField(tab.request.title);
        repairedAny |= repairField(tab.request.album);
        repairedAny |= repairField(tab.request.artist);
        // stored before the request was kept: the title is the expression
        // not for a category-only indexer search: its title is no keyword
        if (tab.request.expression.isEmpty() && !tab.clientSharedFiles
            && tab.request.indexerCategory <= 0 && tab.request.imdbId.isEmpty())
            tab.request.expression = title;

        if (searchObj[QStringLiteral("indexer")].toBool()) {
            std::vector<IndexerResultRow> rows;
            rows.reserve(static_cast<size_t>(resultsArr.size()));
            for (const auto& rVal : resultsArr) {
                IndexerResultRow row = indexerRowFromJson(rVal.toObject());
                repairedAny |= normalizeStoredIndexerRow(row);
                rows.push_back(std::move(row));
            }
            tab.indexerModel = new IndexerResultsModel(this);
            tab.indexerModel->addResults(rows);
        } else {
            std::vector<SearchResultRow> rows;
            rows.reserve(static_cast<size_t>(resultsArr.size()));
            for (const auto& rVal : resultsArr) {
                SearchResultRow row = ed2kRowFromJson(rVal.toObject());
                repairedAny |= normalizeStoredSearchRow(row);
                rows.push_back(std::move(row));
            }
            tab.model = new SearchResultsModel(this);
            tab.model->setResults(std::move(rows));
        }
        addResultTab(std::move(tab));
    }

    if (repairedAny)
        scheduleSaveSearches();

    if (!m_tabs.empty()) {
        m_tabBar->setVisible(true);
        m_tabBar->setCurrentIndex(0);
    }
}

void SearchPanel::scheduleSaveSearches()
{
    if (!m_saveTimer) {
        m_saveTimer = new QTimer(this);
        m_saveTimer->setSingleShot(true);
        m_saveTimer->setInterval(2000);
        connect(m_saveTimer, &QTimer::timeout, this, &SearchPanel::saveSearches);
    }
    // Not restarted: a running search pushes steadily and must still get written
    // big tabs wait longer: making the JSON may take 1/50 of the time at most
    if (!m_saveTimer->isActive())
        m_saveTimer->start(static_cast<int>(std::clamp<qint64>(m_lastSaveMs * 50, 2000, 60'000)));
}

// ---------------------------------------------------------------------------
// Preview a search result via HTTP streaming
// ---------------------------------------------------------------------------

void SearchPanel::requestPeerPreview(uint32_t searchID, const QString& hash)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    // Same shape as the details request: [searchID, hash, row of a restored tab]
    IpcMessage msg = searchDetailsRequest(searchID, hash, IpcMsgType::RequestSearchPreview);
    m_ipc->sendRequest(std::move(msg), [this](const IpcMessage& resp) {
        if (IpcFeedback::checkOrWarn(resp, this, tr("Preview")))
            StatusBarNotifier::post(tr("Preview requested - please wait"), 4000);
    });
}

void SearchPanel::onSearchPreviewPush(const IpcMessage& msg)
{
    // [hash, userName, frames: bytes[]]
    const QString hash = msg.fieldString(0);
    const QString userName = msg.fieldString(1);

    std::vector<QImage> frames;
    for (const QCborValue& value : msg.field(2).toArray()) {
        if (QImage image = QImage::fromData(value.toByteArray(), "PNG"); !image.isNull())
            frames.push_back(std::move(image));
    }
    if (frames.empty()) {
        StatusBarNotifier::post(tr("%1 sent no preview").arg(userName), 4000);
        return;
    }

    // The name comes from the row; the daemon's hash text and ours differ in case.
    const QString fileName = resultFileName(hash);
    auto* dialog = new PeerPreviewDialog(fileName.isEmpty() ? userName : fileName,
                                         std::move(frames), this);
    dialog->show();
}

void SearchPanel::sendPreview(const QString& hash)
{
    if (!m_ipc || !m_ipc->isConnected() || hash.isEmpty())
        return;

    if (m_streamToken.isEmpty()) {
        QMessageBox::warning(this, tr("Preview"),
            tr("Preview not available — web server is not running or stream token not received."));
        return;
    }

    launchPreview(daemonStreamUrl(m_ipc, hash, m_streamToken), resultFileName(hash));
}

// ---------------------------------------------------------------------------
// Search-result details (MFC CSearchResultFileDetailSheet)
// ---------------------------------------------------------------------------

void SearchPanel::fetchAndShowSearchDetails(uint32_t searchID, const QString& hash,
                                            SearchDetailDialog::Page page)
{
    if (!m_ipc || !m_ipc->isConnected() || hash.isEmpty())
        return;

    m_ipc->sendRequest(searchDetailsRequest(searchID, hash),
        [this, page, searchID, hash](const IpcMessage& resp) {
            if (!resp.fieldBool(0))
                return;
            auto* dlg = new SearchDetailDialog(resp.field(1).toMap(), page, this);
            dlg->setIpc(m_ipc);   // Similar Files tab

            // Multi-field request, hence the factory overload rather than the opcode
            // one. The dialog is our child, so `this` outlives every use.
            const auto makeRequest = [this, searchID](const QString& key) {
                return searchDetailsRequest(searchID, key);
            };
            connectKadNotesSearch(dlg, m_ipc, makeRequest);
            connectCommentFilter(dlg, m_ipc);
            // No connectCommentPosting() here on purpose: a search hit is a file on
            // someone else's disk, so its Comments page is the read-only one — as it
            // is in MFC's CSearchResultFileDetailSheet, which hosts CCommentDialogLst.
            dlg->setWalker(makeSearchWalker(searchID, hash));
            connectDetailNavigation(dlg, m_ipc, makeRequest);
            dlg->show();
        });
}

IpcMessage SearchPanel::searchDetailsRequest(uint32_t searchID, const QString& hash,
                                             IpcMsgType type)
{
    IpcMessage req(type);
    req.append(static_cast<qint64>(searchID));
    req.append(hash);
    if (searchID != 0)
        return req;

    // A restored tab: the daemon has no such search, so the row goes along. The hash
    // may be the daemon's spelling (upper case) when the dialog asks again.
    const auto* tab = currentTab();
    if (!tab || tab->isIndexer() || !tab->model)
        return req;
    for (int row = 0; row < tab->model->resultCount(); ++row) {
        const auto* result = tab->model->resultAt(row);
        if (result && result->hash.compare(hash, Qt::CaseInsensitive) == 0) {
            req.append(result->fileRef());
            break;
        }
    }
    return req;
}

QModelIndex SearchPanel::resultIndexFor(uint32_t searchID, const QString& hash)
{
    // Bail out when the user has switched tabs: switchToTab() swaps the view's
    // model, so walking would silently step through a different search's results.
    const auto* tab = currentTab();
    if (!tab || tab->searchID != searchID || hash.isEmpty())
        return {};

    for (int row = 0; row < tab->model->rowCount(); ++row) {
        const auto* result = tab->model->resultAt(row);
        if (result && result->hash == hash)
            return ViewNav::fromSource(m_resultView, tab->model->index(row, 0));
    }
    return {};
}

DetailWalker SearchPanel::makeSearchWalker(uint32_t searchID, const QString& hash)
{
    auto anchor = std::make_shared<QString>(hash);

    DetailWalker walker;
    walker.step = [this, searchID, anchor](int delta) -> QString {
        auto* tab = currentTab();
        if (!tab || tab->searchID != searchID)
            return {};
        const QModelIndex to =
            ViewNav::step(m_resultView, resultIndexFor(searchID, *anchor), delta);
        if (!to.isValid())
            return {};
        const auto* result = tab->model->resultAt(ViewNav::toSource(to)).row;
        if (!result)
            return {};
        *anchor = result->hash;
        return *anchor;
    };
    walker.canStep = [this, searchID, anchor](int delta) {
        return ViewNav::peekStep(m_resultView, resultIndexFor(searchID, *anchor),
                                 delta).isValid();
    };
    return walker;
}

// ---------------------------------------------------------------------------
// Refresh knownType for all results in all tabs via daemon lookup
// ---------------------------------------------------------------------------

void SearchPanel::refreshKnownTypes()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    for (const SearchTab& tab : m_tabs) {
        // An indexer tab carries indexerModel and leaves model null, so this loop
        // would dereference nothing at all. It runs on every downloadAdded /
        // downloadRemoved, which is why one ED2K download starting while a Usenet
        // search tab was open used to take the whole GUI down. Their own pass is
        // refreshUsenetKnownTypes(), below.
        if (tab.isIndexer() || !tab.model)
            continue;
        const int count = tab.model->resultCount();
        if (count == 0)
            continue;

        // The reply is one type per hash *sent*. Pair it with this list, never with
        // the model's rows at reply time — a result push resets them in between.
        // Usenet rows skipped: their hash is no MD4, the daemon would answer
        // Unknown and wipe the queue's answer (refreshUsenetKnownTypes()).
        // An ed3k row's hash is half its root, no MD4: asked by root (and MD4 alias).
        QStringList sent;
        QStringList asked;
        sent.reserve(count);
        asked.reserve(count);
        for (int r = 0; r < count; ++r) {
            const auto* row = tab.model->resultAt(r);
            if (!row || row->isUsenet())
                continue;
            sent.append(row->hash);
            if (row->isEd3k() && row->ed3kRoot.size() == 64)
                asked.append(row->ed3kEd2k.size() == 32 ? row->ed3kRoot + u':' + row->ed3kEd2k : row->ed3kRoot);
            else
                asked.append(row->hash);
        }
        if (sent.isEmpty())
            continue;

        IpcMessage msg(IpcMsgType::GetKnownTypes);
        msg.append(QCborValue(QCborArray::fromStringList(asked)));

        const QPointer<SearchResultsModel> model(tab.model);
        m_ipc->sendRequest(std::move(msg), [model, sent](const IpcMessage& resp) {
            if (!resp.fieldBool(0) || !model)
                return;
            const auto types = resp.fieldArray(1);
            const qsizetype n = std::min(types.size(), sent.size());
            QHash<QString, int> typesByHash;
            for (qsizetype i = 0; i < n; ++i)
                typesByHash.insert(sent.at(i), static_cast<int>(types.at(i).toInteger()));
            model->updateKnownTypes(typesByHash);
            // Folders in the same order, one per hash sent
            const auto folders = resp.fieldArray(2);
            QHash<QString, QString> foldersByHash;
            for (qsizetype i = 0; i < std::min(folders.size(), sent.size()); ++i)
                foldersByHash.insert(sent.at(i), folders.at(i).toString());
            model->updateLocalFolders(foldersByHash);
        });
    }

    refreshUsenetKnownTypes();
}

void SearchPanel::scheduleKnownTypesRefresh()
{
    if (m_knownTypesQueued)
        return;
    m_knownTypesQueued = true;
    QTimer::singleShot(500, this, [this] {
        m_knownTypesQueued = false;
        refreshKnownTypes();
    });
}

void SearchPanel::refreshUsenetKnownTypes()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    for (const SearchTab& tab : m_tabs) {
        if (tab.isIndexer())
            refreshIndexerKnownTypes(tab);
        else
            refreshMetaUsenetKnownTypes(tab);
    }
}

// ---------------------------------------------------------------------------
// Results header — bound once, on the first tab that attaches a model
// ---------------------------------------------------------------------------

void SearchPanel::setupResultHeader(const SearchTab& tab)
{
    const bool forIndexer = tab.isIndexer();
    m_resultView->setRootIsDecorated(!forIndexer);

    const QString& key = headerKeyFor(tab);
    if (m_boundHeaderKey == key)
        return;
    m_boundHeaderKey = key;

    // New columns (#360): a layout saved before has them at the end, moved once to their place
    const int savedCount = theUiState.headerStateSectionCount(key);
    const auto placeNew = [this, savedCount](int column, int after) {
        if (savedCount > column)
            return;
        auto* header = m_resultView->header();
        const int from = header->visualIndex(column);
        const int to = header->visualIndex(after);
        header->moveSection(from, from < to ? to : to + 1);
    };

    if (isTorrentIndexerTab(tab)) {
        // torznab: Seeders/Peers instead of Grabs
        m_resultView->setDescendingFirst({IndexerResultsModel::ColSeeders, IndexerResultsModel::ColPeers});
        if (!theUiState.hasHeaderState(kTorrentIndexerHeaderKey)) {
            auto* header = m_resultView->header();
            header->moveSection(header->visualIndex(IndexerResultsModel::ColConfidence),
                                header->visualIndex(IndexerResultsModel::ColSize) + 1);
        }
        m_resultView->setDefaultSort(IndexerResultsModel::ColSeeders, Qt::DescendingOrder);
        m_resultView->bindColumns(kTorrentIndexerHeaderKey, {380, 80, 70, 120, 60, 110, 60, 60, 80, 100, 120, 100, 90, 100},
                                  {IndexerResultsModel::ColGrabs, IndexerResultsModel::ColNetworks});
        placeNew(IndexerResultsModel::ColAudioLanguages, IndexerResultsModel::ColCategory);
        placeNew(IndexerResultsModel::ColVideoQuality, IndexerResultsModel::ColCategory);
        placeNew(IndexerResultsModel::ColSubtitles, IndexerResultsModel::ColAudioLanguages);
        m_resultView->setExtColumns({}, thePrefs.showExtControls());
        return;
    }

    if (forIndexer) {
        // Name, Size, Age, Category, Grabs, Indexer, the two torznab columns hidden
        // below until a BitTorrent module can populate them, then Known and Confidence.
        // A layout saved before a column existed has a different column count, so Qt
        // rejects it and these defaults apply — the indexer header resets once, then sticks.
        m_resultView->setDescendingFirst({});   // other columns than the eD2K model's
        if (!theUiState.hasHeaderState(kIndexerHeaderKey)) {
            // Fresh layout: Confidence next to Size, where the eD2K list has it
            auto* header = m_resultView->header();
            header->moveSection(header->visualIndex(IndexerResultsModel::ColConfidence),
                                header->visualIndex(IndexerResultsModel::ColSize) + 1);
        }
        m_resultView->bindColumns(kIndexerHeaderKey, {380, 80, 70, 120, 60, 110, 60, 60, 80, 100, 120, 100, 90, 100},
                                  {IndexerResultsModel::ColNetworks});
        placeNew(IndexerResultsModel::ColAudioLanguages, IndexerResultsModel::ColCategory);
        placeNew(IndexerResultsModel::ColVideoQuality, IndexerResultsModel::ColCategory);
        placeNew(IndexerResultsModel::ColSubtitles, IndexerResultsModel::ColAudioLanguages);
        m_resultView->setColumnHidden(IndexerResultsModel::ColSeeders, true);
        m_resultView->setColumnHidden(IndexerResultsModel::ColPeers, true);
        m_resultView->setLockedColumns({IndexerResultsModel::ColSeeders, IndexerResultsModel::ColPeers});
        m_resultView->setExtColumns({}, thePrefs.showExtControls());   // eD2K's indexes mean other columns here
        return;
    }

    // File Name, Size, Availability, Confidence, Complete, Type, Artist, Album, Title,
    // Length, Bitrate, Codec, Known, Seen, File ID, Folder, AICH Hash (these three hidden
    // by default as in MFC), Local Folder, Networks, Audio, Video Quality, Subtitles. A saved layout overrides these.
    if (!theUiState.hasHeaderState(kSearchHeaderKey)) {
        // Fresh layout: where MFC has them (SearchListCtrl.cpp:267-276)
        auto* header = m_resultView->header();
        const auto placeAfter = [header](int column, int after) {
            header->moveSection(header->visualIndex(column), header->visualIndex(after) + 1);
        };
        placeAfter(SearchResultsModel::ColFileID, SearchResultsModel::ColType);
        placeAfter(SearchResultsModel::ColFolder, SearchResultsModel::ColCodec);
        placeAfter(SearchResultsModel::ColAichHash, SearchResultsModel::ColKnown);
    }
    // MFC SearchListCtrl.cpp:543-547
    m_resultView->setDescendingFirst({SearchResultsModel::ColAvailability,
                                      SearchResultsModel::ColComplete});
    m_resultView->setDefaultSort(SearchResultsModel::ColAvailability, Qt::DescendingOrder);
    m_resultView->bindColumns(kSearchHeaderKey,
        {300, 80, 70, 100, 70, 70, 100, 100, 100, 60, 60, 60, 60, 110, 230, 150, 240, 240, 80, 100, 90, 100},
        {SearchResultsModel::ColFileID, SearchResultsModel::ColFolder,
         SearchResultsModel::ColAichHash});
    placeNew(SearchResultsModel::ColAudioLanguages, SearchResultsModel::ColCodec);
    placeNew(SearchResultsModel::ColVideoQuality, SearchResultsModel::ColCodec);
    placeNew(SearchResultsModel::ColSubtitles, SearchResultsModel::ColAudioLanguages);
    // once: after Complete Sources; a layout saved before has it hidden at the end
    if (!theUiState.searchNetworksShown()) {
        theUiState.setSearchNetworksShown();
        auto* header = m_resultView->header();
        m_resultView->setColumnHidden(SearchResultsModel::ColNetworks, false);
        const int from  = header->visualIndex(SearchResultsModel::ColNetworks);
        const int after = header->visualIndex(SearchResultsModel::ColComplete);
        header->moveSection(from, from < after ? after : after + 1);
    }
    // Not MFC: where we keep the file, advanced mode only (#114)
    m_resultView->setExtColumns({SearchResultsModel::ColLocalFolder}, thePrefs.showExtControls());
}

SearchRequest SearchPanel::requestFromUi() const
{
    SearchRequest req;
    req.expression = m_nameEdit->text().trimmed();
    req.method     = m_methodCombo->currentData().toInt();
    if (m_typeComboIndexer) {
        req.indexerCategory = m_typeCombo->currentData().toInt();
        if (req.indexerCategory == kIndexerCatTv) {
            req.season  = m_seasonSpin->value();
            req.episode = req.season > 0 ? m_episodeSpin->value() : 0;
        } else if (req.indexerCategory == kIndexerCatMovies) {
            req.imdbId = m_imdbEdit->text().trimmed();
        }
    } else {
        req.fileType = m_typeCombo->currentData().toString();
    }
    req.minSize    = m_minSizeSpin->value() > 0
        ? static_cast<qint64>(m_minSizeSpin->value()) * 1024 * 1024 : 0;
    req.maxSize    = m_maxSizeSpin->value() > 0
        ? static_cast<qint64>(m_maxSizeSpin->value()) * 1024 * 1024 : 0;
    req.avail           = m_availSpin->value();
    req.extension       = m_extensionEdit->text().trimmed();
    req.completeSources = m_completeSpin->value();
    req.codec           = m_codecCombo->currentText().trimmed();
    req.minBitrate      = m_minBitrateSpin->value();
    req.minLength       = m_minLengthSpin->value();
    req.title           = m_titleEdit->text().trimmed();
    req.album           = m_albumEdit->text().trimmed();
    req.artist          = m_artistEdit->text().trimmed();
    // what the result check boxes show is also asked of the servers' catalogues
    if (canBlendMetaSearch(static_cast<SearchType>(req.method))) {
        req.blendMeta = (m_showUsenetCheck->isChecked() ? kBlendMetaUsenet : 0)
                      | (torrentResultsShown() ? kBlendMetaTorrent : 0)
                      | (m_showWebCheck->isChecked() ? kBlendMetaWeb : 0);
    }
    // hidden: never sent, also when ticked before the method or ext controls changed
    req.ed3kIndexOnly = m_indexOnlyCheck->isVisibleTo(this) && m_indexOnlyCheck->isChecked();
    if (!m_languageCombo->isHidden())
        req.audioLanguages = m_languageCombo->checkedValues();
    req.allAudioLanguages = req.audioLanguages.size() > 1 && m_allLanguagesCheck->isChecked();
    if (!m_subtitleCombo->isHidden())
        req.subtitleLanguages = m_subtitleCombo->checkedValues();
    req.videoQuality = m_qualityCombo->checkedValues();
    return req;
}

void SearchPanel::applyRequestToUi(const SearchRequest& req)
{
    constexpr qint64 kMiB = 1024 * 1024;
    // the two kinds have different type lists: switch the method when they differ
    if (const bool indexer = isIndexerSearchType(static_cast<SearchType>(req.method));
        indexer != m_typeComboIndexer) {
        selectMethod(req.method);
    }
    onResetFilters();
    m_nameEdit->setText(req.expression);
    if (m_typeComboIndexer)
        m_typeCombo->setCurrentIndex(std::max(0, m_typeCombo->findData(req.indexerCategory)));
    else
        m_typeCombo->setCurrentIndex(std::max(0, m_typeCombo->findData(req.fileType)));
    m_seasonSpin->setValue(req.season);
    m_episodeSpin->setValue(req.episode);
    m_imdbEdit->setText(req.imdbId);
    m_minSizeSpin->setValue(static_cast<int>(req.minSize / kMiB));
    m_maxSizeSpin->setValue(static_cast<int>(req.maxSize / kMiB));
    m_availSpin->setValue(req.avail);
    m_extensionEdit->setText(req.extension);
    m_completeSpin->setValue(req.completeSources);
    m_codecCombo->setEditText(req.codec);
    m_minBitrateSpin->setValue(req.minBitrate);
    m_minLengthSpin->setValue(req.minLength);
    m_titleEdit->setText(req.title);
    m_albumEdit->setText(req.album);
    m_artistEdit->setText(req.artist);
    m_indexOnlyCheck->setChecked(req.ed3kIndexOnly);
    m_languageCombo->setCheckedValues(req.audioLanguages);
    m_allLanguagesCheck->setChecked(req.allAudioLanguages);
    m_subtitleCombo->setCheckedValues(req.subtitleLanguages);
    m_qualityCombo->setCheckedValues(req.videoQuality);
    updateLanguageFilter();
}

void SearchPanel::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);

    // Results that arrived while this tab was hidden are still marked dirty; fetch
    // them now so the list is current the moment it comes back on screen.
    drainDirtySearches();
    m_loadMoreTimer->start();
    updateLanguageFilter();   // hiding or the indexers may have been switched
    requestIndexerState();
    // the index node may have come or gone while hidden
    if (m_indexNodeTimer && m_indexNodeTimer->isActive())
        requestIndexNodeState();
}

void SearchPanel::updateSweepProgress()
{
    if (!m_sweepProgress)
        return;

    const auto* tab = currentTab();
    const bool show = m_sweepSearchID != 0 && m_sweepTotal > 0
                      && tab != nullptr && tab->searchID == m_sweepSearchID;
    if (show) {
        m_sweepProgress->setRange(0, m_sweepTotal);
        m_sweepProgress->setValue(m_sweepAsked);
        m_sweepProgress->setFormat(tr("Asking servers: %1 / %2")
                                       .arg(m_sweepAsked)
                                       .arg(m_sweepTotal));
    }
    m_sweepProgress->setVisible(show);
}

void SearchPanel::drainDirtySearches()
{
    // A hidden panel fetches nothing — a Kad search left running while the user
    // works in Transfers would otherwise keep refetching a list nobody can see.
    // The IDs stay dirty and showEvent() picks them up.
    if (!isVisible())
        return;

    // Take a copy: requestSearchResults() replies asynchronously, and more
    // pushes for the same search may arrive before those replies land.
    const auto dirty = std::exchange(m_dirtySearchIDs, {});
    for (const uint32_t searchID : dirty) {
        // A big list may still be on its way: one fetch at a time
        if (m_fetchingSearchIDs.contains(searchID)) {
            m_dirtySearchIDs.insert(searchID);
            if (!m_resultRefreshTimer->isActive())
                m_resultRefreshTimer->start();
            continue;
        }
        // !isIndexer matters: the two kinds number their searches independently,
        // so an ED2K push for #1 would otherwise refresh an indexer tab #1 —
        // through a SearchResultsModel it does not have.
        const bool stillOpen = std::ranges::any_of(m_tabs,
            [searchID](const SearchTab& tab) {
                return !tab.isIndexer() && tab.searchID == searchID;
            });
        if (stillOpen)
            requestSearchResults(searchID);
    }
}

void SearchPanel::updateCategoryTabs()
{
    // MFC CSearchResultsWnd::UpdateCatTabs (SearchResultsWnd.cpp:1570-1586)
    const int previous = m_categoryTabs->currentIndex();
    const QSignalBlocker blocker(m_categoryTabs);
    while (m_categoryTabs->count() > 0)
        m_categoryTabs->removeTab(0);
    for (qsizetype i = 0; i < m_categoryTitles.size(); ++i) {
        QString label = i == 0 ? tr("All") : m_categoryTitles.at(i);
        m_categoryTabs->addTab(label.replace(QLatin1Char('&'), QStringLiteral("&&")));
    }
    m_categoryTabs->setCurrentIndex(previous > 0 && previous < m_categoryTabs->count() ? previous : 0);
    const bool show = m_categoryTabs->count() > 1;
    m_downloadToLabel->setVisible(show);
    m_categoryTabs->setVisible(show);
}

// ---------------------------------------------------------------------------
// Result list commands — context menu and list keys
// ---------------------------------------------------------------------------

void SearchPanel::removeSelectedResults()
{
    // MFC searchlist->RemoveResult: a file row goes with its names, a name row alone.
    // The daemon drops it as well, or its next snapshot would bring the row back; a
    // restored tab (no daemon search behind it) is local only.
    auto* tab = currentTab();
    if (!tab || !m_resultView->selectionModel())
        return;
    // Last row first, so the indexes still to go stay valid
    std::set<int, std::greater<>> fileRows;
    std::set<std::pair<int, int>, std::greater<>> nameRows;
    for (const auto& i : selectedResultRows()) {
        const QModelIndex src = tab->proxy->mapToSource(i);
        if (const int parRow = tab->model ? tab->model->linkedChildSourceRow(src) : -1; parRow >= 0)
            fileRows.insert(parRow);   // a PAR2 or merged row under its main row is a file
        else if (src.parent().isValid())
            nameRows.insert({src.parent().row(), src.row()});
        else
            fileRows.insert(src.row());
    }
    // a file goes with the PAR2 and merged rows shown under it
    if (tab->model)
        for (const int r : std::set<int>(fileRows.begin(), fileRows.end()))
            for (const int parRow : tab->model->linkedRows(r))
                fileRows.insert(parRow);
    if (fileRows.empty() && nameRows.empty())
        return;

    const auto tellDaemon = [this, tab](const QString& hash, const QString& name) {
        if (!m_ipc || tab->searchID == 0 || hash.isEmpty())
            return;
        IpcMessage msg(IpcMsgType::RemoveSearchResult);
        msg.append(static_cast<qint64>(tab->searchID));
        msg.append(hash);
        msg.append(name);
        m_ipc->sendRequest(std::move(msg));
    };
    for (const auto& [row, childRow] : nameRows) {
        if (fileRows.contains(row))
            continue;   // goes with its file
        const SearchResultRow* file = tab->model->resultAt(row);
        if (!file || childRow >= static_cast<int>(file->children.size()))
            continue;
        tellDaemon(file->hash, file->children[static_cast<size_t>(childRow)].fileName);
        tab->model->removeChild(row, childRow);
    }
    for (int r : fileRows) {
        tellDaemon(tab->model->hashAt(r), {});
        tab->model->removeRow(r);
    }
    m_tabBar->setTabText(m_tabBar->currentIndex(), tabLabel(*tab));
    scheduleSaveSearches();
}

void SearchPanel::copySelectedEd2kLinks()
{
    if (!m_resultView->selectionModel())
        return;
    // selectedRows() is click order; the clipboard wants view order.
    QModelIndexList rows = selectedResultRows();
    std::ranges::sort(rows, {}, &QModelIndex::row);
    QStringList links;
    for (const auto& i : rows)
        if (const QString link = buildEd2kLink(i); !link.isEmpty())
            links << link;
    if (!links.isEmpty())
        eMule::Clipboard::setText(links.join(QLatin1Char('\n')));
}

// ---------------------------------------------------------------------------
// Tab creation helpers
// ---------------------------------------------------------------------------

int SearchPanel::addResultTab(SearchTab tab)
{
    if (tab.model) {
        tab.model->setPausedLookup(pausedLookup());
        tab.model->setFeedLookup(feedLookup());
        applyMergeNetworks(*tab.model);
    }
    auto* resultsProxy = new SearchResultsProxy(this);
    tab.proxy = resultsProxy;
    // hiding the related folder content would leave nothing: say why it shows
    connect(resultsProxy, &SearchResultsProxy::relatedFallbackChanged, this, [this, resultsProxy](bool on) {
        if (!on)
            return;
        const auto it = std::ranges::find(m_tabs, static_cast<QSortFilterProxyModel*>(resultsProxy), &SearchTab::proxy);
        const QString title = it != m_tabs.end() ? it->title : QString();
        StatusBarNotifier::post(tr("Search \"%1\": no file matches every keyword - showing related folder content.")
                                    .arg(title), 6000);
    });
    if (tab.isIndexer())
        tab.proxy->setSourceModel(tab.indexerModel);
    else
        tab.proxy->setSourceModel(tab.model);
    tab.proxy->setSortRole(Qt::UserRole);
    applyNetworkFilter(tab);

    if (auto* proxy = qobject_cast<SearchResultsProxy*>(tab.proxy))
        proxy->setTextFilter(m_filterTokens, tab.isIndexer() ? 0 : m_filterColumn);

    const QString label = tabLabel(tab);
    const QIcon icon = tabIcon(tab);
    m_tabs.push_back(std::move(tab));

    const int idx = icon.isNull() ? m_tabBar->addTab(label) : m_tabBar->addTab(icon, label);
    m_tabBar->setVisible(true);
    return idx;
}

QIcon SearchPanel::tabIcon(const SearchTab& tab)
{
    if (!thePrefs.useOriginalIcons())
        return {};
    if (isTorrentIndexerTab(tab))
        return skinIcon(QStringLiteral(":/icons/Torrent.ico"));
    if (tab.isIndexer())
        return skinIcon(QStringLiteral(":/icons/UsenetSearch.ico"));
    // MFC SearchResultsWnd.cpp:1367 — sriClient ("StatsClients" = User.ico)
    if (tab.clientSharedFiles)
        return skinIcon(QStringLiteral(":/icons/User.ico"));

    // the networks' rows are one list: not the icon of the one Automatic picked
    const bool automatic = tab.request.method == static_cast<int>(SearchType::Automatic) && theUiState.searchMergeNetworks();
    switch (automatic ? static_cast<int>(SearchType::Automatic) : tab.method) {
    case 1:  return skinIcon(QStringLiteral(":/icons/Server.ico"));      // Ed2k Server
    case 2:  return skinIcon(QStringLiteral(":/icons/Global.ico"));      // Ed2k Global
    case 3:  return skinIcon(QStringLiteral(":/icons/SearchKad.ico"));   // Kademlia
    case 6:  return skinIcon(QStringLiteral(":/icons/Usenet.ico"));      // Usenet (Server)
    case 7:  return skinIcon(QStringLiteral(":/icons/Torrent.ico"));     // Torrent (Server)
    case 8:  return skinIcon(QStringLiteral(":/icons/Web.ico"));         // Web (Server)
    case 9:  return skinIcon(QStringLiteral(":/icons/Ed3k.ico"));        // ed3k
    case 10: return skinIcon(QStringLiteral(":/icons/Ed3k.ico"));        // ed3k Channel (live)
    case 12: return skinIcon(QStringLiteral(":/icons/Global.ico"));      // All Networks
    default: return skinIcon(QStringLiteral(":/icons/KadServer.ico"));   // Automatic
    }
}

void SearchPanel::loadMoreIfAtEnd()
{
    auto* tab = currentTab();
    const QScrollBar* bar = m_resultView->verticalScrollBar();
    if (!tab || !tab->hasMore || !isVisible() || bar->value() < bar->maximum())
        return;
    // rows of the last page are still on their way: the list is not at its end yet
    if (m_dirtySearchIDs.contains(tab->searchID) || m_fetchingSearchIDs.contains(tab->searchID))
        return;
    requestMore(*tab);
}

void SearchPanel::requestMore(SearchTab& tab)
{
    if (!m_ipc || !tab.hasMore || tab.isIndexer() || tab.searchID == 0)
        return;
    tab.hasMore = false;   // once a page; the next state push says whether another follows
    IpcMessage msg(IpcMsgType::SearchMore);
    msg.append(static_cast<qint64>(tab.searchID));
    m_ipc->sendRequest(std::move(msg));
    if (&tab == currentTab()) {
        m_statusLabel->setText(tabStatusText(tab));
        updateMoreButton();
    }
}

void SearchPanel::updateNetworkChecks()
{
    if (!m_mergeNetworksCheck)
        return;   // still building the form
    // live filters: the open tab's method counts as much as the form's next search
    const auto formMethod = static_cast<SearchType>(m_methodCombo->currentData().toInt());
    const auto* tab = currentTab();
    const auto tabMethod = tab ? std::optional(static_cast<SearchType>(tab->method)) : std::nullopt;
    const auto uses = [&](auto pred) { return pred(formMethod) || (tabMethod && pred(*tabMethod)); };
    const bool blends = uses(canBlendMetaSearch);
    for (QCheckBox* c : {m_showUsenetCheck, m_showKadCheck, m_showTorrentCheck, m_showWebCheck})
        c->setEnabled(blends);
    // a Usenet release has no sources
    m_completeOnlyCheck->setEnabled(uses([](SearchType t) {
        return t != SearchType::UsenetIndexer && t != SearchType::MetaUsenet;
    }));
    // release files come from server catalogues only
    m_hideRelatedCheck->setEnabled(blends || uses(isMetaSearchType));
    // a merged row promises that its download takes the other networks' bytes
    const bool candidates = thePrefs.ed3kEnabled() && thePrefs.ed3kCandidates();
    m_mergeNetworksCheck->setEnabled(candidates);
    m_mergeNetworksCheck->setToolTip(candidates
        ? tr("Show a file found on several networks as one row: same eD2K hash, or same size and a like name. "
             "Expand it to see each network. Its download takes data of all of them, checked by its own hash.")
        : tr("Needs ed3k and its candidate files (Options, ed3k): without them a download "
             "does not take the other networks' data."));
}

void SearchPanel::updateMoreButton()
{
    const auto* tab = currentTab();
    const bool on = tab && tab->hasMore && !tab->isIndexer() && tab->searchID != 0;
    // a button that goes grey must not keep the focus (MFC OnBnClickedMore)
    if (!on && m_moreBtn->hasFocus())
        m_nameEdit->setFocus();
    m_moreBtn->setEnabled(on);
}

void SearchPanel::applyNetworkFilter(SearchTab& tab)
{
    auto* proxy = qobject_cast<SearchResultsProxy*>(tab.proxy);
    if (!proxy)
        return;
    SearchResultsProxy::NetworkFilter filter;
    // Usenet / torrent / web via server: that network was asked for, and an emptied
    // list would have loadMoreIfAtEnd() pull every page
    if (canBlendMetaSearch(static_cast<SearchType>(tab.method)) && m_showUsenetCheck) {
        filter.usenet = m_showUsenetCheck->isChecked();
        filter.kad = m_showKadCheck->isChecked();
        filter.torrent = torrentResultsShown();
        filter.web = m_showWebCheck->isChecked();
    }
    filter.ed3kHidden = tab.showEd3kHidden;
    filter.completeOnly = m_completeOnlyCheck && m_completeOnlyCheck->isChecked();
    filter.hideRelatedContent = m_hideRelatedCheck && m_hideRelatedCheck->isChecked();
    proxy->setKeywords(SearchResultsProxy::keywordsOf(tab.request.expression));
    proxy->setNetworkFilter(filter);
}

void SearchPanel::downloadEd3kResults(const std::vector<const SearchResultRow*>& rows, int category, bool paused)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    QPointer<SearchPanel> self(this);
    // PushEd3kDownloads is a Transfers-group push: not sent while Search shows, so the
    // reply marks the row, as sendDownloadRequest() does for eD2K
    const QPointer<SearchResultsModel> model(currentTab() ? currentTab()->model : nullptr);
    for (const SearchResultRow* r : rows) {
        if (r->ed3kRoot.size() != 64)
            continue;
        // 1 shared, 2 downloading: as for eD2K rows, re-adding those does nothing useful
        if (r->knownType == 1 || r->knownType == 2) {
            StatusBarNotifier::post(r->knownType == 1 ? tr("You share \"%1\" already.").arg(r->fileName)
                                                      : tr("\"%1\" is downloading already.").arg(r->fileName), 4000);
            continue;
        }
        // a folder: its files are ticked first, as a torrent's
        if (r->isEd3kFolder()) {
            emit ed3kFolderRequested(r->ed3kRoot, r->fileSize, r->fileName, category);
            continue;
        }
        const QString name = r->fileName;
        m_ipc->addEd3kDownload(r->ed3kRoot, r->fileSize, name, category, paused,
                               [self, model, name, hash = r->hash](const IpcMessage& reply) {
            if (!self)
                return;
            if (reply.type() == IpcMsgType::Result && reply.fieldBool(0)) {
                if (model)
                    model->updateKnownTypes({{hash, 2}});   // Downloading
                // §14.4: a known eD2K hash makes it one eD2K download fed from ed3k too
                if (reply.fieldMap(1).contains(QStringLiteral("ed2k")))
                    StatusBarNotifier::post(tr("Download added (eD2K + ed3k): %1").arg(name), 4000);
                else
                    StatusBarNotifier::post(tr("ed3k download added: %1").arg(name), 4000);
                return;
            }
            const QString why = reply.fieldMap(1).value(QStringLiteral("error")).toString();
            StatusBarNotifier::post(why.isEmpty() ? tr("The ed3k download could not be added.") : why, 6000);
        }, r->ed3kEd2k);
    }
}

// ed3k rows: the own verdict on the file or its publisher (the own list overrules every
// list), "show anyway" of a row a list hides, and the tab's hidden rows on request (§3)
void SearchPanel::addEd3kFilterMenu(SearchTab& tab)
{
    std::vector<const SearchResultRow*> rows;
    bool anyHidden = false;
    bool anyShown = false;
    bool anyAuthor = false;
    for (const auto& idx : selectedResultRows())
        if (const auto* r = refAt(idx).row; r && r->isEd3k() && r->ed3kRoot.size() == 64) {
            rows.push_back(r);
            anyHidden |= r->ed3kHidden;
            anyShown |= r->ed3kShown;
            anyAuthor |= r->ed3kAuthor.size() == 32;
        }
    const bool ed3kTab = isEd3kSearchType(static_cast<SearchType>(tab.method)) || !rows.empty();
    if (!ed3kTab || !m_ipc)
        return;
    QMenu* menu = m_contextMenu->addMenu(skinIcon(QStringLiteral(":/icons/Ed3k.ico")), tr("ed3k Filter"));
    const quint32 searchID = tab.searchID;
    // each sends one request per row; the rows come again once the last one is answered
    const auto send = [this, searchID](std::vector<IpcMessage> msgs, const QString& what) {
        auto left = std::make_shared<std::size_t>(msgs.size());
        for (auto& m : msgs)
            m_ipc->sendRequest(std::move(m), [self = QPointer<SearchPanel>(this), left, what, searchID](const IpcMessage& r) {
                if (!self)
                    return;
                IpcFeedback::checkOrWarn(r, self, what);
                if (--*left == 0 && searchID != 0)
                    self->requestSearchResults(searchID, true);   // judged again in the core
            });
    };
    const auto own = [rows](int subject, int verdict) {
        std::vector<IpcMessage> msgs;
        for (const auto* r : rows) {
            // a FILE entry is the root's first 16 bytes (filter-list.md §1)
            const QString id = subject == 1 ? r->ed3kRoot.left(32) : r->ed3kAuthor;
            if (id.size() != 32)
                continue;
            IpcMessage m(IpcMsgType::SetEd3kFilterOwn);
            m.append(qint64(subject));
            m.append(id.toLower());
            m.append(qint64(verdict));
            m.append(QString());
            msgs.push_back(std::move(m));
        }
        return msgs;
    };
    QMenu* mark = menu->addMenu(tr("Mark File As"));
    mark->setEnabled(!rows.empty());
    const std::pair<int, QString> verdicts[] = {{1, tr("Fake")}, {3, tr("Spam")}, {2, tr("Harmful")}, {4, tr("Good")}};
    for (const auto& [v, text] : verdicts)
        connect(mark->addAction(text), &QAction::triggered, this, [send, own, v, what = tr("Mark File As")] { send(own(1, v), what); });
    mark->addSeparator();
    connect(mark->addAction(tr("Clear")), &QAction::triggered, this, [send, own, what = tr("Mark File As")] { send(own(1, 0), what); });
    QMenu* author = menu->addMenu(tr("Mark Publisher As"));
    author->setEnabled(anyAuthor);
    connect(author->addAction(tr("Spam")), &QAction::triggered, this, [send, own, what = tr("Mark Publisher As")] { send(own(3, 3), what); });
    author->addSeparator();
    connect(author->addAction(tr("Clear")), &QAction::triggered, this, [send, own, what = tr("Mark Publisher As")] { send(own(3, 0), what); });
    menu->addSeparator();
    // §3: the user's local choice overrules every list
    auto* show = menu->addAction(anyShown && !anyHidden ? tr("Hide Again") : tr("Show Anyway"));
    show->setEnabled(anyHidden || anyShown);
    connect(show, &QAction::triggered, this, [send, rows, on = anyHidden || !anyShown, what = tr("Show Anyway")] {
        std::vector<IpcMessage> msgs;
        for (const auto* r : rows) {
            if (on ? !r->ed3kHidden : !r->ed3kShown)
                continue;
            IpcMessage m(IpcMsgType::ShowEd3kFilterAnyway);
            m.append(r->ed3kRoot);
            m.append(on);
            msgs.push_back(std::move(m));
        }
        send(std::move(msgs), what);
    });
    auto* showHidden = menu->addAction(tr("Show Rows Hidden by Filter Lists"));
    showHidden->setCheckable(true);
    showHidden->setChecked(tab.showEd3kHidden);
    connect(showHidden, &QAction::toggled, this, [this, searchID](bool on) {
        for (SearchTab& t : m_tabs)
            if (t.searchID == searchID) {
                t.showEd3kHidden = on;
                applyNetworkFilter(t);
            }
        if (const auto* cur = currentTab())
            m_statusLabel->setText(tabStatusText(*cur));
    });
}


void SearchPanel::refreshIndexerKnownTypes(const SearchTab& tab)
{
    if (!tab.indexerModel || !m_ipc || !m_ipc->isConnected())
        return;

    // Titles, not titles and sizes. An indexer's size is its own arithmetic
    // over the NZB and disagrees with ours often enough that matching on it
    // would silently leave rows unmarked, which is the wrong way to be wrong.
    QStringList titles;
    QStringList torrentIds;
    for (int r = 0; r < tab.indexerModel->resultCount(); ++r) {
        if (const auto* row = tab.indexerModel->resultAt(r))
            (row->torrentId.isEmpty() ? titles : torrentIds).append(row->torrentId.isEmpty() ? row->title
                                                                                            : row->torrentId);
    }

    const QPointer<IndexerResultsModel> model(tab.indexerModel);
    const auto ask = [this, model](IpcMsgType type, const QStringList& sent, auto apply) {
        if (sent.isEmpty())
            return;
        IpcMessage msg(type);
        msg.append(QCborValue(QCborArray::fromStringList(sent)));
        // one type per key sent: kept as sent, rows come in between
        m_ipc->sendRequest(std::move(msg), [model, sent, apply](const IpcMessage& resp) {
            if (!resp.fieldBool(0) || !model)
                return;
            const auto types = resp.fieldArray(1);
            const qsizetype n = std::min(types.size(), sent.size());
            QHash<QString, int> typesByKey;
            for (qsizetype i = 0; i < n; ++i)
                typesByKey.insert(sent.at(i), static_cast<int>(types.at(i).toInteger()));
            apply(*model, typesByKey);
        });
    };
    ask(IpcMsgType::GetUsenetKnownTypes, titles,
        [](IndexerResultsModel& m, const QHash<QString, int>& types) { m.updateKnownTypes(types); });
    ask(IpcMsgType::GetKnownTypes, torrentIds,
        [](IndexerResultsModel& m, const QHash<QString, int>& types) { m.updateTorrentKnownTypes(types); });
}

void SearchPanel::refreshMetaUsenetKnownTypes(const SearchTab& tab)
{
    if (!tab.model)
        return;
    const QHash<QString, QString> titles = tab.model->usenetReleaseTitles();
    if (titles.isEmpty())
        return;

    QStringList keys;
    QStringList sent;
    for (auto it = titles.cbegin(); it != titles.cend(); ++it) {
        keys.append(it.key());
        sent.append(it.value());
    }

    IpcMessage msg(IpcMsgType::GetUsenetKnownTypes);
    msg.append(QCborValue(QCborArray::fromStringList(sent)));

    const QPointer<SearchResultsModel> model(tab.model);
    m_ipc->sendRequest(std::move(msg), [model, keys](const IpcMessage& resp) {
        if (!resp.fieldBool(0) || !model)
            return;
        const auto types = resp.fieldArray(1);
        const qsizetype n = std::min(types.size(), keys.size());
        QHash<QString, int> typesByRelease;
        for (qsizetype i = 0; i < n; ++i)
            typesByRelease.insert(keys.at(i), static_cast<int>(types.at(i).toInteger()));
        model->updateUsenetKnownTypes(typesByRelease);
    });
}

void SearchPanel::watchEd3kLiveResults(const QModelIndexList& rows)
{
    for (const QModelIndex& idx : rows) {
        const auto* r = refAt(idx).row;
        if (r && r->isEd3k() && r->ed3kRoot.size() == 64)
            Ed3kLiveWatch::watchFound(window(), m_ipc, r->ed3kRoot, quint64(r->fileSize));
    }
}

std::function<bool(const QString&)> SearchPanel::pausedLookup() const
{
    if (!m_downloadModel)
        return {};
    // MFC PS_PAUSED covers stopped files too
    return [model = QPointer<DownloadListModel>(m_downloadModel)](const QString& hash) {
        const DownloadRow* dl = model ? model->findByHash(hash) : nullptr;
        return dl && (dl->isPaused || dl->isStopped);
    };
}

std::function<QString(const SearchResultRow&)> SearchPanel::feedLookup() const
{
    if (!m_downloadModel)
        return {};
    return [model = QPointer<DownloadListModel>(m_downloadModel)](const SearchResultRow& r) -> QString {
        if (!model || !thePrefs.ed3kEnabled() || !thePrefs.ed3kCandidates() || r.inDirectory || r.isEd3kFolder())
            return {};
        // Usenet, hoster and web rows are no candidates
        if (r.isTorrent())
            return model->candidateTarget(CandidateNet::Torrent, r.fileSize, r.fileName, {});
        if (r.isEd3k())
            return model->candidateTarget(CandidateNet::Ed3k, r.fileSize, r.fileName, r.ed3kEd2k);
        return r.isMeta() ? QString() : model->candidateTarget(CandidateNet::Ed2k, r.fileSize, r.fileName, r.hash);
    };
}

void SearchPanel::applyMergeNetworks(SearchResultsModel& model) const
{
    model.setMergeNetworks(theUiState.searchMergeNetworks());
    model.refreshMerged();
}

void SearchPanel::rebuildMethodCombo()
{
    const QList<int> hidden = theUiState.hiddenSearchMethods();
    QList<SearchMethodEntry> available;
    QList<SearchMethodEntry> shown;
    for (const SearchMethodEntry& e : searchMethodEntries()) {
        if (isEd3kSearchType(e.type) && !m_ed3kMethods)
            continue;
        if ((e.type == SearchType::TorrentIndexer || e.type == SearchType::MetaTorrent) && !m_torrentMethods)
            continue;
        available.append(e);
        const int id = static_cast<int>(e.type);
        if (id == m_forcedMethod || !hidden.contains(id))
            shown.append(e);
    }
    if (shown.isEmpty())
        shown = available;   // the only methods left belong to a switched-off network

    QList<int> before;
    for (int i = 0; i < m_methodCombo->count(); ++i)
        before.append(m_methodCombo->itemData(i).toInt());
    QList<int> after;
    for (const SearchMethodEntry& e : std::as_const(shown))
        after.append(static_cast<int>(e.type));
    if (before == after)
        return;

    const int current = before.isEmpty() ? -1 : m_methodCombo->currentData().toInt();
    // the last used one, when it just appeared: daemon prefs land after the ctor
    const int last = theUiState.searchLastMethod(static_cast<int>(SearchType::Kademlia));
    int pick = after.first();
    if (after.contains(last) && !before.contains(last))
        pick = last;
    else if (after.contains(current))
        pick = current;
    else if (after.contains(static_cast<int>(SearchType::Kademlia)))
        pick = static_cast<int>(SearchType::Kademlia);

    {
        const QSignalBlocker blocker(m_methodCombo);
        m_methodCombo->clear();
        for (const SearchMethodEntry& e : std::as_const(shown))
            m_methodCombo->addItem(skinIcon(e.icon), e.text, static_cast<int>(e.type));
        m_methodCombo->setCurrentIndex(static_cast<int>(after.indexOf(pick)));
    }
    if (pick != current && !before.isEmpty())
        onMethodChanged();
}

bool SearchPanel::torrentResultsShown() const
{
    return m_showTorrentCheck && !m_showTorrentCheck->isHidden() && m_showTorrentCheck->isChecked();
}


void SearchPanel::dumpEd3kMenus()
{
    // dev aid (EMULE_DUMP_ED3K_MENUS): the menu of the open tab's ed3k results (first 3);
    // level 2 first runs one ed3k search for EMULE_DUMP_SEARCH; EMULE_DUMP_SEARCH_TYPE=n
    // another SearchType, its rows count too
    static bool searched = false;
    bool typeOk = false;
    const int type = qEnvironmentVariableIntValue("EMULE_DUMP_SEARCH_TYPE", &typeOk);
    if (const QString words = qEnvironmentVariable("EMULE_DUMP_SEARCH");
        MenuDump::level() >= 2 && !words.isEmpty() && !std::exchange(searched, true)) {
        startSearchFromExternal(words, {}, typeOk ? type : static_cast<int>(SearchType::Ed3k), {});
        return;
    }
    if (!m_resultView->model() || !m_resultView->selectionModel())
        return;
    int shown = 0;
    for (int i = 0; i < m_resultView->model()->rowCount() && shown < 3; ++i) {
        const QModelIndex idx = m_resultView->model()->index(i, 0);
        const SearchResultRef ref = refAt(idx);
        if (!ref || (!typeOk && !ref.row->isEd3k()))
            continue;
        ++shown;
        m_resultView->selectionModel()->select(idx, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        onResultContextMenu(QPoint(-1, -1));
        m_contextMenu->hide();
        logInfo(QStringLiteral("ed3k menu Search %1: %2").arg(ref.row->fileName, MenuDump::text(m_contextMenu)));
        // level 2: the menu's Download on the first row named EMULE_DUMP_DOWNLOAD, once;
        // EMULE_DUMP_DOWNLOAD_PAUSED=1 picks "Download (Paused)", EMULE_DUMP_DOWNLOAD_CAT=n
        // the category tab first
        static bool downloaded = false;
        if (const QString pick = qEnvironmentVariable("EMULE_DUMP_DOWNLOAD");
            MenuDump::level() >= 2 && !pick.isEmpty() && !downloaded
            && ref.row->fileName.contains(pick, Qt::CaseInsensitive)) {
            const QString label = qEnvironmentVariableIntValue("EMULE_DUMP_DOWNLOAD_PAUSED")
                ? tr("%1 (%2)").arg(tr("Download"), tr("Paused")) : tr("Download");
            const auto actions = m_contextMenu->actions();
            const auto it = std::ranges::find(actions, label, &QAction::text);
            if (it != actions.end() && (*it)->isEnabled()) {
                downloaded = true;
                if (const int cat = qEnvironmentVariableIntValue("EMULE_DUMP_DOWNLOAD_CAT");
                    cat > 0 && cat < m_categoryTabs->count())
                    m_categoryTabs->setCurrentIndex(cat);
                logInfo(QStringLiteral("ed3k menu Search: %1 %2 (category %3)")
                            .arg(argStr(label), argStr(ref.row->fileName), argStr(downloadCategory())));
                (*it)->trigger();
            }
        }
    }
    // ed3k link actions arrive async: the last menu again once they could have
    if (shown)
        QTimer::singleShot(1500, m_contextMenu, [menu = m_contextMenu] {
            logInfo(QStringLiteral("ed3k menu Search (1.5 s later): %1").arg(MenuDump::text(menu)));
        });
}

QString SearchPanel::resultFileName(const QString& hash) const
{
    for (const auto& tab : m_tabs) {
        if (!tab.model)
            continue;
        for (int row = 0; row < tab.model->rowCount(); ++row) {
            const auto* result = tab.model->resultAt(row);
            if (result && result->hash.compare(hash, Qt::CaseInsensitive) == 0)
                return result->fileName;
        }
    }
    return {};
}

QModelIndexList SearchPanel::selectedResultRows() const
{
    const auto* sm = m_resultView->selectionModel();
    return sm ? sm->selectedRows() : QModelIndexList{};
}

void SearchPanel::updateIndexOnlyCheck()
{
    if (!m_indexOnlyCheck || !m_methodCombo)
        return;
    const auto method = static_cast<SearchType>(m_methodCombo->currentData().toInt());
    const bool wanted = thePrefs.showExtControls() && isEd3kSearchType(method);
    // no index node: the box would only refuse every search
    m_indexOnlyCheck->setVisible(wanted && m_indexNodeUp);
    if (!wanted) {
        if (m_indexNodeTimer)
            m_indexNodeTimer->stop();
        return;
    }
    if (!m_indexNodeTimer) {
        m_indexNodeTimer = new QTimer(this);
        m_indexNodeTimer->setInterval(15'000);
        connect(m_indexNodeTimer, &QTimer::timeout, this, [this] {
            if (isVisible())
                requestIndexNodeState();
        });
    }
    if (!m_indexNodeTimer->isActive()) {
        m_indexNodeTimer->start();
        requestIndexNodeState();
    }
}

void SearchPanel::fillLanguageCombo()
{
    // at most 128 B joined: more would not fit the ed3k query (Protocol.md §10.3)
    static const QStringList kTags = QStringLiteral(
        "ar bg bn cs da de el en es et fa fi fr he hi hr hu id it ja ko lt lv ms nb nl pl pt pt-BR ro ru "
        "sk sl sr sv ta te th tr uk vi zh").split(u' ');
    QList<std::pair<QString, QString>> byName;
    for (const QString& tag : kTags)
        byName.emplaceBack(mediaLanguageName(tag), tag);
    std::ranges::sort(byName);

    for (CheckComboBox* combo : {m_languageCombo, m_subtitleCombo}) {
        const QStringList checked = combo->checkedValues();
        combo->clearCheckItems();
        for (const auto& [name, tag] : std::as_const(byName))
            combo->addCheckItem(name, tag, {}, CountryFlags::withFlag({}, CountryFlags::languageCountry(tag)));
        combo->setCheckedValues(checked);
    }
}

void SearchPanel::updateLanguageFilter()
{
    if (!m_languageCombo)
        return;
    const auto method = static_cast<SearchType>(m_methodCombo->currentData().toInt());
    // All Networks leaves ed3k out while hiding; Automatic asks eD2K or Kad only
    const bool shown = isEd3kSearchType(method) || isIndexerSearchType(method)
                    || (method == SearchType::AllNetworks
                        && ((m_ed3kMethods && !thePrefs.ed3kHide()) || m_indexersOn));
    m_languageLabel->setVisible(shown);
    m_languageCombo->setVisible(shown);
    m_allLanguagesCheck->setVisible(shown && m_languageCombo->checkedValues().size() > 1);
    const bool subtitles = shown && method != SearchType::Ed3kLive;   // a channel states none
    m_subtitleLabel->setVisible(subtitles);
    m_subtitleCombo->setVisible(subtitles);
}

void SearchPanel::requestIndexerState()
{
    if (!m_ipc || !m_ipc->isConnected()
        || m_methodCombo->currentData().toInt() != static_cast<int>(SearchType::AllNetworks))
        return;
    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetIndexers),
                       [self = QPointer<SearchPanel>(this)](const Ipc::IpcMessage& resp) {
        if (!self || resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0))
            return;
        const QCborArray rows = resp.fieldArray(1);
        self->m_indexersOn = std::ranges::any_of(rows, [](const QCborValue& v) {
            return v.toMap().value(QStringLiteral("enabled")).toBool();
        });
        self->updateLanguageFilter();
    });
}

void SearchPanel::requestIndexNodeState()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetNetworkInfo),
                       [self = QPointer<SearchPanel>(this)](const Ipc::IpcMessage& resp) {
        if (!self || resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0))
            return;
        const QCborMap ed3k = resp.fieldMap(1).value(QStringLiteral("ed3k")).toMap();
        bool up = false;
        for (const auto& v : ed3k.value(QStringLiteral("indexNodes")).toArray())
            up = up || v.toMap().value(QStringLiteral("state")).toInteger() == 2;
        if (up == self->m_indexNodeUp)
            return;
        self->m_indexNodeUp = up;
        self->updateIndexOnlyCheck();
    });
}

} // namespace eMule
