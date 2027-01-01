#pragma once

/// @file SearchPanel.h
/// @brief Search tab panel replicating the MFC Search window layout.
///
/// Layout (matching MFC Search screenshots):
///   - Row 1: "Name:" text field
///   - Row 2: Type dropdown + Method dropdown + Reset button + Feeds button (ext controls)
///   - Right column: Start button, scrollable filter area, Cancel button
///   - Tab bar for multiple concurrent searches
///   - Results tree view with sortable columns
///   - Download button at bottom

#include <optional>
#include <QWidget>

#include "controls/AbstractListView.h"
#include "dialogs/SearchDetailDialog.h"
#include "media/MediaFilter.h"
#include "utils/ViewSelection.h"

#include <QPointer>
#include <QSet>

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

class QCheckBox;
class QComboBox;
class QCompleter;
class QLabel;
class QLineEdit;
class QMenu;
class QProgressBar;
class QPushButton;
class QSortFilterProxyModel;
class QSpinBox;
class QStringListModel;
class QTabBar;
class QTimer;
class QTreeView;

namespace eMule {

class CheckComboBox;
class DownloadListModel;
class FilterEdit;
class IndexerResultsModel;
struct IndexerResultRow;
class IpcClient;
class MetaResultActions;
class SearchResultsModel;
struct SearchResultRef;
struct SearchResultRow;

/// One StartSearch request. Mirrors the daemon's SearchParams field order.
struct SearchRequest : MediaFilter {
    QString expression;
    QString fileType;
    int method = 0;          ///< SearchType value, not the combo index
    qint64 minSize = 0;
    qint64 maxSize = 0;
    int avail = 0;
    QString extension;
    int completeSources = 0;
    QString codec;
    int minBitrate = 0;
    int minLength = 0;
    QString title;
    QString album;
    QString artist;
    QString tabTitle;        ///< empty → use expression (MFC's strSpecialTitle)
    int blendMeta = 0;       ///< kBlendMeta* bits: Meta API networks asked beside ED2K / Kad
    QString targetKeyword;   ///< Kad / ed3k: the word to look up; empty = the longest
    bool ed3kIndexOnly = false; ///< ed3k: the connected index node alone, no Kad walk
    // indexer methods only
    int indexerCategory = 0; ///< newznab top-level id, 0 = any
    int season = 0;          ///< TV: 0 = none
    int episode = 0;
    QString imdbId;          ///< Movies
    QString feedName;        ///< Show Feed: a saved feed's rows, no search behind the tab
};

/// Per-search tab state.
///
/// A tab holds **one** of the two models, never both. An indexer result has no
/// hash, no sources and no ED2K media tags; an ED2K result has no age, category
/// or indexer. Rather than a union model with half its columns always empty, the
/// tab carries whichever shape its search produced and the view swaps models on
/// every tab change — which it already did, one proxy per tab.
struct SearchTab {
    uint32_t searchID = 0;
    QString title;
    int method = 0;  ///< SearchType value: 0=auto, 1=server, 2=global, 3=kad, 5=indexer, 6/7=Usenet/torrent via server

    SearchResultsModel* model = nullptr;          ///< ED2K/Kad tabs only.
    IndexerResultsModel* indexerModel = nullptr;  ///< Usenet indexer tabs only.
    QSortFilterProxyModel* proxy = nullptr;

    /// Set once the daemon reports the fan-out finished, so a tab that produced
    /// nothing can say "no results" instead of looking like it is still running.
    bool finished = false;

    /// A peer's shared file list (MFC bClientSharedFiles), not a keyword search.
    bool clientSharedFiles = false;

    /// Where an ED2K/Kad search stands (daemon SearchRunState): 0 queued, 1 running,
    /// 2 finished, 3 failed. A tab restored from disk has no search behind it.
    int runState = 2;
    QString waitReason;   ///< queued: what it waits for
    QString failure;      ///< failed: why
    /// Finished, and the server holds a further page (eD2K server, Usenet /
    /// torrent via server): More or scrolling to the end fetches it.
    bool hasMore = false;
    /// ed3k rows a filter list hides are shown (filter-list.md §3: on request)
    bool showEd3kHidden = false;

    /// What was asked; a double click on the tab puts it back into the form.
    SearchRequest request;

    /// The daemon's change stamp of the result list this tab shows (GetSearchResults);
    /// 0 = nothing fetched yet, the next fetch takes the whole list.
    quint64 resultStamp = 0;

    [[nodiscard]] bool isIndexer() const { return indexerModel != nullptr; }
    [[nodiscard]] int resultCount() const;
};

/// Full Search tab page matching the MFC eMule Search window.
class SearchPanel : public QWidget {
    Q_OBJECT

public:
    explicit SearchPanel(QWidget* parent = nullptr);
    ~SearchPanel() override;

    /// Connect this panel to the IPC client for data updates.
    void setIpcClient(IpcClient* client);

    /// Category the "Download" tabs below the results point at, 0 = none (MFC GetSelectedCat)
    [[nodiscard]] int downloadCategory() const;

    /// Start a search from an external panel (e.g., "Search Related Files").
    ///
    /// With no overrides this fills the search box and runs it exactly as if the user had
    /// pressed Start, so the current filter settings apply. Passing any override instead
    /// sends a fresh request that ignores the filter UI and leaves it untouched — the Qt
    /// equivalent of MFC's StartSearch(SSearchParams*), used by "Search Author's
    /// Collections…" so a stale filter cannot silently discard every hit.
    ///
    /// @param fileType  ED2KFTSTR_* value; empty keeps the type combo's choice.
    /// @param method    SearchType value (3 = Kademlia); -1 keeps the method combo's choice.
    /// @param tabTitle  Caption for the results tab; empty uses @p expression.
    ///                  MFC calls this strSpecialTitle.
    /// @param targetKeyword  Kad / ed3k: the word to look up; empty = the longest.
    void startSearchFromExternal(const QString& expression,
                                 const QString& fileType = {},
                                 int method = -1,
                                 const QString& tabTitle = {},
                                 const QString& targetKeyword = {});

    /// Pick a method in the combo by SearchType value. One hidden in Options comes back until
    /// the options are applied again; no-op when its network is off or it is unknown
    void selectMethod(int searchType);

    /// "Search Related Files": ask the connected server what else the sharers of these
    /// files have — MFC CSearchResultsWnd::SearchRelatedFiles.
    void startRelatedSearch(const QStringList& hashes, const QStringList& names);

    /// The connected server answers that search (MFC CanSearchRelatedFiles).
    void setRelatedSearchSupported(bool supported) { m_relatedSearchSupported = supported; }

    /// The "ed3k" search method only while the ed3k node is enabled.
    void setEd3kMethodVisible(bool visible);
    /// Torrent methods and the "Torrent results" box only while btEnabled.
    void setTorrentSearchVisible(bool visible);

    /// Re-apply "Show more controls" to the result columns (Local Folder).
    void applyDisplayOptions();

    /// Show a peer's shared file list in its own tab, creating it on first use and
    /// selecting it. MFC CSearchList::ProcessSearchAnswer(…, sender, …).
    void showClientSharedFiles(uint32_t searchID, const QString& userName, bool activate);

    /// List a saved feed's rows in its own tab (Show Feed), replacing an older one.
    void showIndexerFeed(const QString& name);

    /// Set the stream token for preview streaming (received from daemon GetStats).
    void setStreamToken(const QString& token) { m_streamToken = token; }

    /// Set the download model for preview-eligibility checks and the paused-download
    /// colour (skin Fg_DownloadStopped).
    void setDownloadModel(DownloadListModel* model);

    /// Write every search tab to StoredSearches.json (or remove it when off/empty).
    /// Called on close, not only from the destructor: a killed GUI never gets there.
    void saveSearches();

signals:
    /// "Open Indexer Options" in the no-indexer message.
    void indexerOptionsRequested();
    /// The Feeds button.
    void feedOptionsRequested();
    /// Download of an ed3k folder's row: its manifest's root (hex) and size.
    void ed3kFolderRequested(const QString& root, qint64 size, const QString& name, int category);

private slots:
    void onStartSearch();
    void onCancelSearch();
    void onResetFilters();
    void onMethodChanged();
    void onTypeChanged();
    void onNetworkFilterChanged();
    void onTabChanged(int index);
    void onTabCloseRequested(int index);
    void onTabDoubleClicked(int index);
    void onTabContextMenu(const QPoint& pos);
    void onResultContextMenu(const QPoint& pos);
    void dumpEd3kMenus();   ///< dev aid, utils/MenuDump.h
    void onResultDoubleClicked(const QModelIndex& index);
    void onSearchResultPush(const Ipc::IpcMessage& msg);
    void onIndexerResultsPush(const Ipc::IpcMessage& msg);
    void onIndexerProgressPush(const Ipc::IpcMessage& msg);
    void onIndexerFinishedPush(const Ipc::IpcMessage& msg);

protected:
    void showEvent(QShowEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    [[nodiscard]] SearchRequest requestFromUi() const;
    /// MFC SetParameters: wipe the form, then fill it from @p req. The method stays,
    /// unless one side is an indexer search and the other is not (their type lists differ).
    void applyRequestToUi(const SearchRequest& req);
    /// Type combo entries: eD2K file types, or newznab categories for an indexer method.
    void fillTypeCombo(bool indexer);
    void sendSearchRequest(const SearchRequest& req);

    /// StartIndexerSearch instead of StartSearch. A separate path because the two
    /// requests carry different payloads: StartSearch's is ED2K-shaped
    /// (fileType, avail, completeSources) and means nothing to an indexer.
    void sendIndexerSearchRequest(const SearchRequest& req);
    /// No enabled Usenet (or torrent) indexer: explain, offer the Options page.
    void showNoIndexerMessage(bool torrent);

    /// Queue the selected indexer result: the daemon fetches the NZB with its own
    /// API key and hands it to the Usenet queue. The GUI never sees the URL.
    /// Send one indexer grab. @p force means the user was shown the row's Known
    /// column, asked, and said yes.
    void sendIndexerGrab(int proxyRow, bool force, int category = 0);
    /// The grab itself, by row: also the Download of an indexer row's Details.
    /// @p keptFiles: the files checked there (GrabIndexerResult field 6); empty = all.
    void grabIndexerResult(uint32_t searchID, const IndexerResultRow& result,
                           QPointer<IndexerResultsModel> model, bool force, int category = 0,
                           const QList<int>& keptFiles = {}, const QHash<QString, QStringList>& keptEntries = {},
                           const QString& entryPassword = {});

    /// Category titles, index 0 first, for the Download To submenu. Refreshed
    /// from the daemon rather than kept in sync by hand, on the same
    /// categoriesChanged signal CategoryTabBar listens to — a context menu
    /// cannot wait for a round trip, so the list has to be there already.
    void requestCategories();

    /// Refill the "->" category strip beside Download from m_categoryTitles.
    void updateCategoryTabs();

    QStringList m_categoryTitles;

    /// The tab a searchID belongs to, or nullptr. Indexer searches and ED2K
    /// searches number their ids independently, so this is only ever called from
    /// a handler that already knows which kind it has.
    [[nodiscard]] SearchTab* tabForIndexerSearch(uint32_t searchID);

    void setupUi();
    QWidget* createSearchBar();
    void setupResultHeader(const SearchTab& tab);
    /// Fetch what changed in a search's result list since the tab's last fetch.
    /// @p whole takes the full list instead: rows may have left or been re-scored.
    void requestSearchResults(uint32_t searchID, bool whole = false);
    /// One part of the answer: rows after @p cursor are added to @p rows; the last part
    /// updates the tab. @p since is where the first part started.
    void fetchSearchResults(uint32_t searchID, quint64 since, quint64 cursor,
                            std::shared_ptr<std::vector<SearchResultRow>> rows);
    /// Download every selected row, asking once about the ones we already have.
    ///
    /// The entry point for all four ways a download starts here — Enter, the
    /// Download button, the context menu and a double click — so the question is
    /// asked once per action instead of once per selected row. Routes indexer
    /// rows to the grab path, which has no hash to download by.
    /// @p category files the download into that category; -1 takes the "->" strip's
    /// selection (MFC GetSelectedCat). For an indexer grab 0 is "nobody chose", which
    /// lets the daemon auto-categorise.
    /// @p paused starts eD2K downloads paused or not; unset leaves it to the
    /// "add new files paused" option (MFC DownloadSelected).
    void downloadResults(const QModelIndexList& proxyRows, int category = -1,
                         std::optional<bool> paused = std::nullopt);

    /// The eD2K result behind a row of the view; on a name row also that name.
    [[nodiscard]] SearchResultRef refAt(const QModelIndex& proxyIndex) const;
    /// SearchResultsModel::FeedLookup on the Transfers list.
    [[nodiscard]] std::function<QString(const SearchResultRow&)> feedLookup() const;
    /// The merge switch and what it needs (candidate files), to @p model.
    void applyMergeNetworks(SearchResultsModel& model) const;

    /// Selected rows of the view; none before the first search (no selection model yet).
    [[nodiscard]] QModelIndexList selectedResultRows() const;

    /// Send one ED2K download request for a row of the view. A name row downloads
    /// the file under that name (MFC SearchResultsWnd.cpp:516-548).
    void sendDownloadRequest(const QModelIndex& proxyIndex, int category, std::optional<bool> paused);
    /// ed3k rows (metaKind 7): downloaded by their root (Ed3kDownloads, shown in Transfers).
    void downloadEd3kResults(const std::vector<const SearchResultRow*>& rows, int category, bool paused);
    [[nodiscard]] QString buildEd2kLink(const QModelIndex& proxyIndex);
    /// magnet:?xt=urn:ed2k for eD2K rows, the server's magnet for torrents, empty for Usenet.
    [[nodiscard]] QString buildMagnetLink(const QModelIndex& proxyIndex);
    void copyEd2kLink(const QModelIndex& proxyIndex);
    /// Save the selected eNode rows' .nzb (@p nzb) or .torrent files.
    /// Save the metafiles of the selected rows of @p kind (enodemeta::Kind; 1 = any torrent).
    void saveMetaFiles(int kind);
    [[nodiscard]] MetaResultActions* metaActions();
    void closeSearch(int tabIndex);
    void closeAllSearches();
    void switchToTab(int index);
    void updateDownloadButton();
    [[nodiscard]] SearchTab* currentTab();
    /// Paused/stopped check over the download model for the result colours.
    [[nodiscard]] std::function<bool(const QString&)> pausedLookup() const;
    /// Keyed by hash (indexer rows: result id), every selected row.
    [[nodiscard]] ViewSelection saveSelection() const;
    void restoreSelection(const ViewSelection& state);
    [[nodiscard]] QString keyAtViewRow(int viewRow) const;
    void loadSearches();
    /// saveSearches() at most every 2 s, after results or tabs changed
    void scheduleSaveSearches();

    /// Append @p tab with its tab-bar entry; returns the new tab index.
    int addResultTab(SearchTab tab);

    /// Tab-bar icon for @p tab (method or client-list icon), or null.
    [[nodiscard]] static QIcon tabIcon(const SearchTab& tab);
    void setupAutoComplete();
    void addToSearchHistory(const QString& expression);
    /// Store @p history in UiState and the completer model.
    void setSearchHistory(const QStringList& history);
    /// Pick up UiState changes made elsewhere (Options > Reset) + the pref switch.
    void syncSearchHistory();
    /// MFC: Del drops the highlighted suggestion, Ctrl/Alt+Del clears all.
    bool handleHistoryPopupKey(const QKeyEvent* key);
    void showNameEditContextMenu(const QPoint& pos);
    void sendPreview(const QString& hash);
    /// The file name of the first result row of @p hash (any tab, any case); empty: none.
    [[nodiscard]] QString resultFileName(const QString& hash) const;
    /// Ask the peer behind a browsed file for preview frames.
    void requestPeerPreview(uint32_t searchID, const QString& hash);
    void onSearchPreviewPush(const Ipc::IpcMessage& msg);
    void refreshKnownTypes();
    /// refreshKnownTypes() once a burst of pushes settles (torrents, hoster items)
    void scheduleKnownTypesRefresh();

    /// The same question for indexer tabs and eNode Usenet rows, which have no file hash.
    void refreshUsenetKnownTypes();
    /// One indexer tab: torrents by info hash, Usenet rows (and torrents without one) by title.
    void refreshIndexerKnownTypes(const SearchTab& tab);
    /// eNode Usenet rows of an eD2K-model tab: asked by the whole-set row's name,
    /// the answer applied to every row of that NZB.
    void refreshMetaUsenetKnownTypes(const SearchTab& tab);

    /// Open the MFC-style search-result detail sheet for @p hash in tab @p searchID.
    /// Open the result sheet for @p index (proxy coordinates) — the Alt+Enter action.
    void showResultDetails(const QModelIndex& index);
    /// Details of a torrent/Usenet eNode row (fetched file) or a web row (its links).
    void showMetaRowDetails(uint32_t searchID, const SearchResultRow& result,
                            QPointer<SearchResultsModel> model);
    /// Details of an indexer row: the fetched .torrent/.nzb.
    void showIndexerRowDetails(uint32_t searchID, const IndexerResultRow& result,
                               QPointer<IndexerResultsModel> model);

    // MFC CSearchListCtrl commands, shared by the context menu and the list keys.
    void removeSelectedResults();    ///< MP_REMOVE / MPG_DELETE (Del, ⌫)
    void copySelectedEd2kLinks();    ///< MP_GETED2KLINK — also Ctrl+C here (SearchListCtrl.cpp:1465)

    void fetchAndShowSearchDetails(uint32_t searchID, const QString& hash,
                                   SearchDetailDialog::Page page);

    /// Locate @p hash in the results view (proxy coordinates), or an invalid index
    /// when the tab no longer holds it — including after the user switched tabs,
    /// which swaps the view's model out from under an open dialog.
    [[nodiscard]] QModelIndex resultIndexFor(uint32_t searchID, const QString& hash);

    /// GetSearchResultDetails for @p hash; in a restored tab (searchID 0) with the row
    /// itself, as the daemon has no search to look it up in. @p type: another request
    /// of the same [searchID, hash, row] shape.
    [[nodiscard]] Ipc::IpcMessage searchDetailsRequest(
        uint32_t searchID, const QString& hash,
        Ipc::IpcMsgType type = Ipc::IpcMsgType::GetSearchResultDetails);

    /// The detail dialog's Prev/Next walk over one search tab's results.
    [[nodiscard]] DetailWalker makeSearchWalker(uint32_t searchID, const QString& hash);

    /// Refetch every search whose results changed since the last drain. No-op while
    /// the panel is hidden; showEvent() drains what accumulated.
    void drainDirtySearches();

    /// Show the global-sweep progress bar only when the tab on screen is the search
    /// doing the sweeping. Called on progress pushes and on every tab switch.
    void updateSweepProgress();


    /// The footer line for a tab: its result count, or why there are none yet.
    [[nodiscard]] QString tabStatusText(const SearchTab& tab) const;
    void onSearchStatePush(const Ipc::IpcMessage& msg);
    /// Ask for the next page when the current tab has one and its list is at the
    /// end; a list that needs no scrollbar is.
    void loadMoreIfAtEnd();
    /// Ask for the next page of @p tab, when it has one. The More button's way in.
    void requestMore(SearchTab& tab);
    void updateMoreButton();
    /// Grey the result check boxes neither the form's method nor the open tab uses.
    void updateNetworkChecks();
    /// Fill the method combo: network on and not hidden in Options. A dropped current
    /// method falls back to Kad, else to the first entry.
    void rebuildMethodCombo();
    /// "Index node only": ext controls on, an ed3k method picked and an index node up
    void updateIndexOnlyCheck();
    /// Languages with their flags, checks kept.
    void fillLanguageCombo();
    /// Language filters: only where a searched network states them. Audio: ed3k, an indexer, or
    /// All Networks when it asks one of them; subtitles: indexers.
    void updateLanguageFilter();
    /// GetIndexers: is one enabled? Updates the language filter.
    void requestIndexerState();
    /// GetNetworkInfo: is an ed3k index node connected (state 2)? Updates the check box.
    void requestIndexNodeState();
    /// "Torrent results" ticked and not hidden by a switched-off BitTorrent
    [[nodiscard]] bool torrentResultsShown() const;
    /// Hide the rows of unticked networks. A tab that asked for one network shows all.
    void applyNetworkFilter(SearchTab& tab);
    /// The "ed3k Filter" submenu of the result menu (filter-list.md §2, §3).
    void addEd3kFilterMenu(SearchTab& tab);
    /// Watches ed3k channel rows (SearchType::Ed3kLive, live.md §1.2) through the core.
    void watchEd3kLiveResults(const QModelIndexList& rows);
    /// Push the filter box's text to every tab and refresh the tab counts.
    void applyTextFilter();
    /// "title (count)", or "title (shown/total)" while the filter box hides rows.
    [[nodiscard]] QString tabLabel(const SearchTab& tab) const;

    // Search controls
    QLineEdit* m_nameEdit = nullptr;
    QPushButton* m_startBtn = nullptr;
    QPushButton* m_moreBtn = nullptr;     ///< next page of the tab on screen
    QPushButton* m_cancelBtn = nullptr;
    QComboBox* m_typeCombo = nullptr;
    QComboBox* m_methodCombo = nullptr;
    bool m_ed3kMethods = false;           ///< ed3k node on
    bool m_torrentMethods = false;        ///< BitTorrent on
    int m_forcedMethod = -1;              ///< in the combo although hidden, see selectMethod()
    QPushButton* m_resetBtn = nullptr;
    QPushButton* m_feedsBtn = nullptr;    ///< ext controls only
    QCheckBox* m_indexOnlyCheck = nullptr; ///< ext controls + ed3k methods only
    QTimer* m_indexNodeTimer = nullptr;    ///< polls the index node state while the box could show
    bool m_indexNodeUp = false;            ///< an ed3k index node is connected
    QProgressBar* m_sweepProgress = nullptr;

    // Live ED2K global (UDP) sweep, as reported by PushGlobalSearchProgress.
    uint32_t m_sweepSearchID = 0;   ///< 0 = no sweep running
    int m_sweepAsked = 0;
    int m_sweepTotal = 0;

    // Filter area (collapsible)
    QWidget* m_filterWidget = nullptr;
    QSpinBox* m_minSizeSpin = nullptr;
    QSpinBox* m_maxSizeSpin = nullptr;
    QSpinBox* m_availSpin = nullptr;
    QSpinBox* m_completeSpin = nullptr;
    QLineEdit* m_extensionEdit = nullptr;
    QComboBox* m_codecCombo = nullptr;   ///< editable, common ids listed
    QSpinBox* m_minBitrateSpin = nullptr;
    QSpinBox* m_minLengthSpin = nullptr;
    QLineEdit* m_titleEdit = nullptr;
    QLineEdit* m_albumEdit = nullptr;
    QLineEdit* m_artistEdit = nullptr;
    QLabel* m_languageLabel = nullptr;
    CheckComboBox* m_languageCombo = nullptr;   ///< shown where results state languages
    QCheckBox* m_allLanguagesCheck = nullptr;   ///< shown with two or more languages checked
    QLabel* m_subtitleLabel = nullptr;
    CheckComboBox* m_subtitleCombo = nullptr;   ///< shown where an indexer is asked
    CheckComboBox* m_qualityCombo = nullptr;
    bool m_indexersOn = false;                  ///< an enabled indexer account exists
    // indexer methods: TV/movie fields; the type combo lists newznab categories then
    QSpinBox* m_seasonSpin = nullptr;
    QSpinBox* m_episodeSpin = nullptr;
    QLineEdit* m_imdbEdit = nullptr;
    QList<QWidget*> m_ed2kOnlyFilters;      ///< rows hidden for indexer methods
    QList<QWidget*> m_indexerOnlyFilters;   ///< rows shown only for them
    bool m_typeComboIndexer = false;        ///< which list the type combo holds
    int m_ed2kTypeIndex = 0;                ///< selection kept while the other list shows
    int m_indexerTypeIndex = 0;
    // view filters, not part of a request: what a server found on other networks
    QCheckBox* m_showUsenetCheck = nullptr;
    QCheckBox* m_showKadCheck = nullptr;
    QCheckBox* m_showTorrentCheck = nullptr;
    QCheckBox* m_showWebCheck = nullptr;
    QCheckBox* m_completeOnlyCheck = nullptr;  ///< hides files nobody has whole
    QCheckBox* m_hideRelatedCheck = nullptr;   ///< a release's files only when they match
    QCheckBox* m_mergeNetworksCheck = nullptr; ///< one file on several networks: one row

    // Tab bar + results
    QTabBar* m_tabBar = nullptr;
    FilterEdit* m_filterEdit = nullptr;
    QStringList m_filterTokens;
    int m_filterColumn = 0;
    bool m_relatedSearchSupported = false;
    ListTreeView* m_resultView = nullptr;
    QLabel* m_statusLabel = nullptr;
    QPushButton* m_downloadBtn = nullptr;
    QLabel* m_downloadToLabel = nullptr;   ///< MFC IDC_STATIC_DLTOof
    QTabBar* m_categoryTabs = nullptr;     ///< MFC IDC_CATTAB2
    QPushButton* m_closeAllBtn = nullptr;

    // Context menu
    QMenu* m_contextMenu = nullptr;

    // Per-tab state
    std::vector<SearchTab> m_tabs;

    /// True once the results header has columns and is bound to UiState.
    /// All tabs share m_resultView, so the layout is bound only once.
    /// Which UiState key the results header is currently bound to. Two kinds of
    /// tab mean two column sets, and applying one's saved widths to the other
    /// would scramble both — so the binding follows the tab rather than being
    /// done once.
    QString m_boundHeaderKey;

    // IPC
    IpcClient* m_ipc = nullptr;
    /// ed3k downloads as "root:state" from the last push: known types asked again on a change
    qint64 m_ed3kDownloadStates = 0;
    /// hoster items by id → complete, from the pushes: meta rows asked again on a change (#308)
    QHash<qint64, bool> m_hosterComplete;
    bool m_knownTypesQueued = false;   ///< scheduleKnownTypesRefresh() pending
    MetaResultActions* m_metaActions = nullptr;   ///< lazily, once m_ipc is set

    /// Coalescing window for result refreshes. The daemon pushes one event per
    /// arriving result *and* per source-count bump, and a refresh refetches the
    /// tab's entire result list — so refreshing per push is quadratic in the
    /// result count. A Kad search for "video" produced 1500 pushes over a
    /// 1262-result list in ~10s: 363 MB of CBOR and 1500 model resets, which
    /// starved every other reply on the socket for over a second at a time.
    QTimer* m_resultRefreshTimer = nullptr;
    QTimer* m_saveTimer = nullptr;
    qint64 m_lastSaveMs = 0;   ///< what the last saveSearches() took
    QTimer* m_loadMoreTimer = nullptr;   ///< loadMoreIfAtEnd() after the view's layout
    /// saveSearches() is a no-op until loadSearches() ran, or an early quit would
    /// overwrite the stored tabs with an empty list.
    bool m_searchesLoaded = false;

    /// Search IDs that have pending pushes, drained by m_resultRefreshTimer.
    QSet<uint32_t> m_dirtySearchIDs;
    /// Searches whose result list is being fetched right now.
    QSet<uint32_t> m_fetchingSearchIDs;

    // Preview support
    QString m_streamToken;
    DownloadListModel* m_downloadModel = nullptr;

    // Autocomplete
    QCompleter* m_completer = nullptr;
    QStringListModel* m_historyModel = nullptr;
};

} // namespace eMule
