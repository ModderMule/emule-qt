#pragma once

/// @file StatisticsPanel.h
/// @brief Statistics panel — tree view + oscilloscope graphs.
///
/// Left side: QTreeWidget showing live statistics (transfer, connection,
/// time, clients, servers, shared files, total downloads, Kad, Usenet, BitTorrent).
/// Right side: 3 stacked StatsGraph widgets (Download, Upload, Connections).

#include <array>
#include <QHash>
#include <QIcon>
#include <QList>
#include <QWidget>

#include <span>

class QCborArray;
class QIcon;
class QSplitter;
class QTimer;
class QTreeWidget;
class QTreeWidgetItem;

namespace eMule {

class IpcClient;
class PanelPoller;
class StatsGraph;
class TreeBranchFilter;

/// Statistics panel matching the MFC eMule Statistics tab.
class StatisticsPanel : public QWidget {
    Q_OBJECT

public:
    explicit StatisticsPanel(QWidget* parent = nullptr);

    void setIpcClient(IpcClient* client);

    /// Apply interval, color, and fill settings from preferences to live graphs.
    void applySettings();
    /// "Active connections ratio" from the options: that line is drawn 1:n.
    [[nodiscard]] static int connectionsRatio();

    // Formatting helpers
    static QString formatRate(double kbps);
    static QString formatDuration(qint64 secs);
    static QString formatOverhead(qint64 bytes, qint64 packets);
    static QString formatRatio(qint64 up, qint64 down);
    static QString formatPercent(qint64 part, qint64 whole);

    /// Apply one GetUsenetStats reply to the Usenet branch. Public for tests.
    void applyUsenetStats(const class QCborMap& stats);

    /// Apply one GetKadStats reply to the Kademlia branch. Public for tests.
    void applyKadStats(const class QCborMap& stats);

    /// Apply one GetBtStats reply to the BitTorrent branch. Public for tests.
    void applyBtStats(const class QCborMap& stats);

    /// Apply one GetHosterStats reply to the Hoster branch. Public for tests.
    void applyHosterStats(const class QCborMap& stats);

    /// Apply one GetEd3kStatus map to the ed3k branch (hidden when not built in). Public for tests.
    void applyEd3kStatus(const class QCborMap& status);

    /// Apply one GetClientStats reply to Clients > Session / Cumulative. Public for tests.
    void applyClientStats(const class QCborMap& stats);

    /// Fetch every branch once, also while the panel is hidden (bug report).
    void refreshTree() { requestStats(); }

    /// Apply one GetStats reply to the tree. Public for tests.
    void updateTree(const class QCborMap& stats);

    /// The tree as text — MFC CStatisticsTree::GetText. @p branch null: every top
    /// level node; @p onlyVisible: collapsed nodes keep their children to themselves.
    [[nodiscard]] QString treeText(bool onlyVisible, QTreeWidgetItem* branch = nullptr) const;
    /// The same as an HTML fragment — MFC CStatisticsTree::GetHTML.
    [[nodiscard]] QString treeHtml(bool onlyVisible, QTreeWidgetItem* branch = nullptr) const;
    /// A whole page with a collapsible tree — MFC CStatisticsTree::ExportHTML. The
    /// images are embedded, so the page is the one file.
    [[nodiscard]] QString exportPageHtml() const;
    /// A section header: bold in the tree, in the HTML, and what "Expand Main
    /// Sections" opens (MFC TVIS_BOLD, srchybrid/StatisticsDlg.cpp:2804-2834).
    [[nodiscard]] static bool isSection(const QTreeWidgetItem* item);
    /// MFC CStatisticsTree::ExpandAll(true): collapse all, then open the sections.
    void expandMainSections();

signals:
    /// A graph was double-clicked: MFC opens the Statistics options page.
    void graphOptionsRequested();

private slots:
    void onContextMenu(const QPoint& pos);

private:
    void setupUi();
    void buildTree();
    void requestStats();
    /// Ask the daemon for graph samples newer than m_statsSeq.
    void requestGraphHistory();
    /// Apply one GetStatsHistory reply, clearing the graphs first if what we hold is
    /// no longer a prefix of the daemon's history.
    void applyGraphHistory(const class QCborMap& snapshot);

    // Context menu actions
    /// Build the tree menu, shared by the right-click and the header-bar button.
    /// Deletes itself when it closes; the caller pops it up.
    class QMenu* buildStatsMenu();
    void copyBranch();
    void copyBranchExpanded();
    void copyAllVisible();
    void copyAllStats();
    void resetStats();
    void restoreStats();
    void copyHtml(bool onlyVisible, bool branchOnly);
    void exportHtml();
    QString itemsText(bool onlyVisible, QTreeWidgetItem* parent, QTreeWidgetItem* only,
                      int level, bool lineBreaks) const;
    QString itemsHtml(bool onlyVisible, QTreeWidgetItem* parent, QTreeWidgetItem* only,
                      int level) const;
    QString itemsExportHtml(QTreeWidgetItem* parent, int level, int& nextId) const;
    QString headerLine() const;

    IpcClient* m_ipc = nullptr;
    PanelPoller* m_treePoller = nullptr;
    PanelPoller* m_graphPoller = nullptr;

    // Which slice of the daemon's sample history the three graphs currently hold.
    quint32 m_statsSeq = 0;
    quint32 m_statsEpoch = 0;
    int m_shownConnRatio = 0;       ///< divisor the plotted connection points carry; 0 = none yet

    /// Set from the last stats poll; gates the Restore Statistics menu item.
    bool m_backupAvailable = false;

    // Layout
    QSplitter* m_hSplitter = nullptr;
    class QToolButton* m_menuButton = nullptr;
    class QLabel* m_labelLastReset = nullptr;
    QTreeWidget* m_tree = nullptr;
    TreeBranchFilter* m_treeFilter = nullptr;
    StatsGraph* m_graphDown = nullptr;
    StatsGraph* m_graphUp = nullptr;
    StatsGraph* m_graphConn = nullptr;

    // --- Tree items ---

    // Transfer ratios
    QTreeWidgetItem* m_itemSessionUlDlRatio = nullptr;
    QTreeWidgetItem* m_itemFriendUlDlRatio = nullptr;
    QTreeWidgetItem* m_itemCumUlDlRatio = nullptr;

    // Uploads — Session
    QTreeWidgetItem* m_itemUpSessionData = nullptr;
    QTreeWidgetItem* m_itemUpSesClient[8]{};    // eMule..eMuleQt
    QTreeWidgetItem* m_itemUpSesPort[2]{};      // 4662, Other
    QTreeWidgetItem* m_itemUpSesSource[2]{};    // File, Partfile
    QTreeWidgetItem* m_itemUpSessionFriendData = nullptr;
    QTreeWidgetItem* m_itemUpActiveUploads = nullptr;
    QTreeWidgetItem* m_itemUpTotalUploads = nullptr;
    QTreeWidgetItem* m_itemUpWaitingUploads = nullptr;
    // Session parents carry the total (MFC up_S[5], down_S[4] and their cumulative twins)
    QTreeWidgetItem* m_itemUpSessions = nullptr;
    QTreeWidgetItem* m_itemUpCumSessions = nullptr;
    QTreeWidgetItem* m_itemDownSessions = nullptr;
    QTreeWidgetItem* m_itemDownCumSessions = nullptr;
    QTreeWidgetItem* m_itemUpSuccessful = nullptr;
    QTreeWidgetItem* m_itemUpFailed = nullptr;
    QTreeWidgetItem* m_itemUpAvgPerSession = nullptr;
    QTreeWidgetItem* m_itemUpAvgTime = nullptr;
    QTreeWidgetItem* m_itemUpOverheadTotal = nullptr;
    QTreeWidgetItem* m_itemUpOverheadFileReq = nullptr;
    QTreeWidgetItem* m_itemUpOverheadSrcExch = nullptr;
    QTreeWidgetItem* m_itemUpOverheadServer = nullptr;
    QTreeWidgetItem* m_itemUpOverheadKad = nullptr;

    // Uploads — Cumulative
    QTreeWidgetItem* m_itemUpCumData = nullptr;
    QTreeWidgetItem* m_itemUpCumClient[8]{};
    QTreeWidgetItem* m_itemUpCumPort[2]{};
    QTreeWidgetItem* m_itemUpCumSource[2]{};

    QTreeWidgetItem* m_itemUpCumSuccessful = nullptr;
    QTreeWidgetItem* m_itemUpCumFailed = nullptr;
    QTreeWidgetItem* m_itemUpCumAvgPerSession = nullptr;
    QTreeWidgetItem* m_itemUpCumAvgTime = nullptr;
    QTreeWidgetItem* m_itemUpCumOverheadTotal = nullptr;
    QTreeWidgetItem* m_itemUpCumOverheadFileReq = nullptr;
    QTreeWidgetItem* m_itemUpCumOverheadSrcExch = nullptr;
    QTreeWidgetItem* m_itemUpCumOverheadServer = nullptr;
    QTreeWidgetItem* m_itemUpCumOverheadKad = nullptr;

    // Downloads — Session
    QTreeWidgetItem* m_itemDownSessionData = nullptr;
    QTreeWidgetItem* m_itemDownSesClient[9]{};  // eMule..eMuleQt, URL
    QTreeWidgetItem* m_itemDownSesPort[2]{};
    QTreeWidgetItem* m_itemDownActiveDownloads = nullptr;
    QTreeWidgetItem* m_itemDownFoundSources = nullptr;
    std::array<QTreeWidgetItem*, 20> m_itemDownSources{};   ///< states, origins, networks
    QTreeWidgetItem* m_itemDownUdpReasks = nullptr;
    QTreeWidgetItem* m_itemDownDeadSources = nullptr;
    QTreeWidgetItem* m_itemDownCompletedSes = nullptr;
    QTreeWidgetItem* m_itemDownSesSuccessful = nullptr;
    QTreeWidgetItem* m_itemDownSesFailed = nullptr;
    QTreeWidgetItem* m_itemDownSesAvgPerSession = nullptr;
    QTreeWidgetItem* m_itemDownSesAvgTime = nullptr;
    QTreeWidgetItem* m_itemDownSesCompression = nullptr;
    QTreeWidgetItem* m_itemDownSesCorruption = nullptr;
    QTreeWidgetItem* m_itemDownSesIchSaved = nullptr;
    QTreeWidgetItem* m_itemDownOverheadTotal = nullptr;
    QTreeWidgetItem* m_itemDownOverheadFileReq = nullptr;
    QTreeWidgetItem* m_itemDownOverheadSrcExch = nullptr;
    QTreeWidgetItem* m_itemDownOverheadServer = nullptr;
    QTreeWidgetItem* m_itemDownOverheadKad = nullptr;

    // Downloads — Cumulative
    QTreeWidgetItem* m_itemDownCumData = nullptr;
    QTreeWidgetItem* m_itemDownCumClient[9]{};
    QTreeWidgetItem* m_itemDownCumPort[2]{};
    QTreeWidgetItem* m_itemDownCumCompleted = nullptr;
    QTreeWidgetItem* m_itemDownCumSuccessful = nullptr;
    QTreeWidgetItem* m_itemDownCumFailed = nullptr;
    QTreeWidgetItem* m_itemDownCumAvgPerSession = nullptr;
    QTreeWidgetItem* m_itemDownCumAvgTime = nullptr;
    QTreeWidgetItem* m_itemDownCumCompression = nullptr;
    QTreeWidgetItem* m_itemDownCumCorruption = nullptr;
    QTreeWidgetItem* m_itemDownCumIchSaved = nullptr;
    QTreeWidgetItem* m_itemDownCumOverheadTotal = nullptr;
    QTreeWidgetItem* m_itemDownCumOverheadFileReq = nullptr;
    QTreeWidgetItem* m_itemDownCumOverheadSrcExch = nullptr;
    QTreeWidgetItem* m_itemDownCumOverheadServer = nullptr;
    QTreeWidgetItem* m_itemDownCumOverheadKad = nullptr;

    // Connection — Session
    QTreeWidgetItem* m_itemConnActive = nullptr;
    QTreeWidgetItem* m_itemConnPeak = nullptr;
    QTreeWidgetItem* m_itemConnMaxReached = nullptr;
    QTreeWidgetItem* m_itemConnReconnects = nullptr;
    QTreeWidgetItem* m_itemConnAverage = nullptr;
    QTreeWidgetItem* m_itemConnSesUpSpeed = nullptr;
    QTreeWidgetItem* m_itemConnSesMaxUp = nullptr;
    QTreeWidgetItem* m_itemConnSesMaxAvgUp = nullptr;
    QTreeWidgetItem* m_itemConnSesDownSpeed = nullptr;
    QTreeWidgetItem* m_itemConnSesMaxDown = nullptr;
    QTreeWidgetItem* m_itemConnSesMaxAvgDown = nullptr;
    QTreeWidgetItem* m_itemConnSesAvgUp = nullptr;
    QTreeWidgetItem* m_itemConnSesAvgDown = nullptr;
    QTreeWidgetItem* m_itemConnCumAverage = nullptr;
    qint64 m_lastMaxConnReached = 0;    ///< MFC m_ilastMaxConnReached: stamps the row on a change

    // Connection — Cumulative
    QTreeWidgetItem* m_itemConnCumReconnects = nullptr;
    QTreeWidgetItem* m_itemConnCumPeak = nullptr;
    QTreeWidgetItem* m_itemConnCumMaxReached = nullptr;
    QTreeWidgetItem* m_itemConnCumAvgUp = nullptr;
    QTreeWidgetItem* m_itemConnCumMaxUp = nullptr;
    QTreeWidgetItem* m_itemConnCumMaxAvgUp = nullptr;
    QTreeWidgetItem* m_itemConnCumAvgDown = nullptr;
    QTreeWidgetItem* m_itemConnCumMaxDown = nullptr;
    QTreeWidgetItem* m_itemConnCumMaxAvgDown = nullptr;

    // Time Statistics
    QTreeWidgetItem* m_itemTimeHeader = nullptr;
    QTreeWidgetItem* m_itemStatsLastReset = nullptr;
    QTreeWidgetItem* m_itemTimeSinceReset = nullptr;

    // Time Statistics > Projected Averages (MFC StatisticsDlg.cpp:1616-1958): the
    // cumulative transfer figures scaled to a day, a month and a year.
    struct ProjectedRow {
        enum Kind { Bytes, BytesShare, Count, Overhead };
        QTreeWidgetItem* item = nullptr;
        Kind kind = Bytes;
        QString label;
        QStringList keys;       ///< summed
        QString second;         ///< share-of key, or the packet count's
    };
    std::array<std::vector<ProjectedRow>, 3> m_projectedRows;
    void buildProjectedAverages();
    void updateProjectedAverages(const QCborMap& stats);

public:
    /// Seconds a projection covers: a day, 1/12 of a Gregorian year, a Gregorian year.
    static constexpr std::array<qint64, 3> kProjectionPeriods = {86400, 2629746, 31556952};
    /// @p value as it would be after @p period at the pace of @p sinceReset seconds.
    [[nodiscard]] static double projected(qint64 value, qint64 period, qint64 sinceReset);

private:
    // Session
    QTreeWidgetItem* m_itemRuntime = nullptr;
    QTreeWidgetItem* m_itemTransferTime = nullptr;
    QTreeWidgetItem* m_itemUploadTime = nullptr;
    QTreeWidgetItem* m_itemDownloadTime = nullptr;
    QTreeWidgetItem* m_itemCurrentServerDuration = nullptr;
    QTreeWidgetItem* m_itemServerDuration = nullptr;
    // Cumulative
    QTreeWidgetItem* m_itemCumRuntime = nullptr;
    QTreeWidgetItem* m_itemCumTransferTime = nullptr;
    QTreeWidgetItem* m_itemCumUploadTime = nullptr;
    QTreeWidgetItem* m_itemCumDownloadTime = nullptr;
    QTreeWidgetItem* m_itemCumServerDuration = nullptr;

    // Clients
    QTreeWidgetItem* m_itemKnownClients = nullptr;
    QTreeWidgetItem* m_itemClientSoftware = nullptr;  // dynamic subtree root
    QTreeWidgetItem* m_itemLowIDClients = nullptr;
    std::array<QTreeWidgetItem*, 4> m_itemCliNetwork{};    ///< eD2K, Kad, eD2K/Kad, Unknown
    std::array<QTreeWidgetItem*, 2> m_itemCliPort{};       ///< default, other
    QTreeWidgetItem* m_itemSecureIdent = nullptr;
    QTreeWidgetItem* m_itemProblematic = nullptr;
    QTreeWidgetItem* m_itemBannedClients = nullptr;
    QTreeWidgetItem* m_itemFilteredClients = nullptr;
    // Distinct clients by user hash (GetClientStats): [0] session, [1] cumulative.
    struct ClientSeenItems {
        QTreeWidgetItem* scope = nullptr;
        QTreeWidgetItem* seen = nullptr;
        QTreeWidgetItem* identified = nullptr;
        QTreeWidgetItem* countries = nullptr;
    };
    ClientSeenItems m_clientSeen[2];

    // Servers
    QTreeWidgetItem* m_itemSrvWorking = nullptr;
    QTreeWidgetItem* m_itemSrvFailed = nullptr;
    QTreeWidgetItem* m_itemSrvTotal = nullptr;
    QTreeWidgetItem* m_itemSrvUsers = nullptr;
    QTreeWidgetItem* m_itemSrvFiles = nullptr;
    QTreeWidgetItem* m_itemSrvWorkUsers = nullptr;
    QTreeWidgetItem* m_itemSrvWorkFiles = nullptr;
    QTreeWidgetItem* m_itemSrvOccupation = nullptr;
    QTreeWidgetItem* m_itemSrvDeleted = nullptr;
    QTreeWidgetItem* m_itemSrvRecWorking = nullptr;
    QTreeWidgetItem* m_itemSrvRecUsers = nullptr;
    QTreeWidgetItem* m_itemSrvRecFiles = nullptr;

    // Shared Files
    QTreeWidgetItem* m_itemSharedCount = nullptr;
    QTreeWidgetItem* m_itemSharedSize = nullptr;
    QTreeWidgetItem* m_itemSharedAvgSize = nullptr;
    QTreeWidgetItem* m_itemSharedLargest = nullptr;
    QTreeWidgetItem* m_itemSharedRecCount = nullptr;
    QTreeWidgetItem* m_itemSharedRecSize = nullptr;
    QTreeWidgetItem* m_itemSharedRecAvg = nullptr;
    QTreeWidgetItem* m_itemSharedRecLargest = nullptr;

    // Total Downloads
    QTreeWidgetItem* m_itemTotalDownCount = nullptr;
    QTreeWidgetItem* m_itemTotalDownSize = nullptr;
    QTreeWidgetItem* m_itemTotalDownDone = nullptr;
    QTreeWidgetItem* m_itemTotalDownLeft = nullptr;
    QTreeWidgetItem* m_itemTotalDownFreeSpace = nullptr;
    QTreeWidgetItem* m_itemTotalDownNeeded = nullptr;
    /// free space per network's save folder (#165): incoming, torrent, usenet, hoster
    std::array<QTreeWidgetItem*, 4> m_itemSaveFolderSpace{};

    // Memory (not in MFC): the core process and what holds the most of it
    QTreeWidgetItem* m_itemMemProcess = nullptr;
    QTreeWidgetItem* m_itemMemUpload = nullptr;
    QTreeWidgetItem* m_itemMemDownload = nullptr;
    QTreeWidgetItem* m_itemMemEd3kHashes = nullptr;   ///< from applyEd3kStatus()
    QTreeWidgetItem* m_itemMemEd3kRecords = nullptr;
    QTreeWidgetItem* m_itemMemEd3kHeap = nullptr;
    QTreeWidgetItem* m_itemMemHeap = nullptr;
    QTreeWidgetItem* m_itemMemReadAhead = nullptr;
    QTreeWidgetItem* m_itemMemSockets = nullptr;
    QTreeWidgetItem* m_itemMemKnownFiles = nullptr;
    QTreeWidgetItem* m_itemMemShareList = nullptr;
    QTreeWidgetItem* m_itemMemEd3kShares = nullptr;
    QTreeWidgetItem* m_itemMemHosterRows = nullptr;
    QTreeWidgetItem* m_itemMemClients = nullptr;
    QTreeWidgetItem* m_itemMemCredits = nullptr;
    QTreeWidgetItem* m_itemMemKadIndex = nullptr;
    QTreeWidgetItem* m_itemMemIpFilter = nullptr;

    // --- Usenet ---
    //
    // Data-driven rather than a member per row: the branch shows the same
    // ~70 rows under Session and Cumulative, and the table is what keeps the
    // two scopes, the IPC keys and the labels in one place.

    enum class RowFormat : quint8 { Count, Bytes, Rate, DurationMs };

    struct CounterRow {
        const char* pattern;   ///< QT_TR_NOOP; "%1", or "%1 %2" when shareOf is set
        const char* key;       ///< value key; null for a group heading
        RowFormat format = RowFormat::Count;
        const char* shareOf = nullptr;   ///< key of the 100% figure
        quint8 depth = 0;                ///< nesting below the scope node
        bool liveOnly = false;           ///< a current figure: Session only
        bool needsSamples = false;       ///< "n/a" while the shareOf figure is 0
    };

    struct CounterItem {
        const CounterRow* row = nullptr;
        QTreeWidgetItem* item = nullptr;
    };

    [[nodiscard]] static std::span<const CounterRow> usenetCounterRows();
    [[nodiscard]] static std::span<const CounterRow> usenetQueueRows();
    [[nodiscard]] static std::span<const CounterRow> httpCacheUploadRows();
    [[nodiscard]] static std::span<const CounterRow> httpCacheDownloadRows();
    [[nodiscard]] static std::span<const CounterRow> nattCounterRows();
    /// Clients by address family and transport (eD2K), Connection › … › Clients Reached
    [[nodiscard]] static std::span<const CounterRow> ed2kRouteRows();
    /// Derived keys of any block with RouteCensus counts: the shares' 100 % figures.
    static void addRouteTotals(QHash<QString, qint64>& v);
    /// Derived keys of a NattCounters CBOR block: the shares' 100 % figures.
    [[nodiscard]] static QHash<QString, qint64> nattValues(const QCborMap& block);
    void buildUsenetBranch(const QIcon& detailIcon, const QIcon& cumulativeIcon);
    void buildHttpCacheBranch(QTreeWidgetItem* transfer, const QIcon& detailIcon,
                              const QIcon& cumulativeIcon);
    static void buildCounterRows(QTreeWidgetItem* parent, std::span<const CounterRow> rows,
                                 bool includeLive, QList<CounterItem>& out);
    static void fillCounterRows(const QList<CounterItem>& items,
                                const QHash<QString, qint64>& values);
    /// One counter block's CBOR map as a lookup table for fillCounterRows().
    [[nodiscard]] static QHash<QString, qint64> counterValues(const QCborMap& block);
    void updateNewsServers(const QCborArray& servers, qint64 sessionWireBytes);

    QTreeWidgetItem* m_itemUsenet = nullptr;
    QTreeWidgetItem* m_itemUsenetServers = nullptr;
    QList<CounterItem> m_usenetSessionRows;
    QList<CounterItem> m_usenetCumulativeRows;
    QList<CounterItem> m_usenetQueueRows;

    // HTTP Cache: the same two scopes for each direction.
    QList<CounterItem> m_hcUpSessionRows;
    QList<CounterItem> m_hcUpCumulativeRows;
    QList<CounterItem> m_hcDownSessionRows;
    QList<CounterItem> m_hcDownCumulativeRows;
    QList<CounterItem> m_nattSessionRows;      ///< Connection › Session › NAT Traversal (eD2K)
    QList<CounterItem> m_nattCumulativeRows;
    QList<CounterItem> m_ed2kRouteSessionRows;
    QList<CounterItem> m_ed2kRouteCumulativeRows;

    // --- Kademlia ---
    //
    // The same tables under Session and Cumulative; the routing table as it
    // stands (liveOnly rows) is Session only. Versions and countries are
    // dynamic children, updated in place by key.

    [[nodiscard]] static std::span<const CounterRow> kadTableRows();
    [[nodiscard]] static std::span<const CounterRow> kadNodeRows();
    [[nodiscard]] static std::span<const CounterRow> kadNetworkRows();
    [[nodiscard]] static std::span<const CounterRow> kadActivityRows();
    void buildKademliaBranch(const QIcon& detailIcon, const QIcon& cumulativeIcon);
    void updateKadVersions(const QCborArray& versions, qint64 contacts);
    static void updateCountryRows(QTreeWidgetItem* parent, const QCborArray& countries);

    struct KeyedRow {
        QString key;
        QString text;
        QIcon icon;
    };
    /// Make @p parent's children exactly @p rows, in order, reusing items by key
    /// so expansion and selection survive the poll.
    static void syncKeyedChildren(QTreeWidgetItem* parent, const QList<KeyedRow>& rows);

    QTreeWidgetItem* m_itemKad = nullptr;
    QTreeWidgetItem* m_itemKadStatus = nullptr;
    QTreeWidgetItem* m_itemKadVersions = nullptr;
    QTreeWidgetItem* m_itemKadSesCountries = nullptr;
    QTreeWidgetItem* m_itemKadCumCountries = nullptr;
    QList<CounterItem> m_kadSessionRows;
    QList<CounterItem> m_kadCumulativeRows;

    // --- BitTorrent --- (Usenet's layout: Session, Cumulative, Torrents)

    [[nodiscard]] static std::span<const CounterRow> btCounterRows();
    [[nodiscard]] static std::span<const CounterRow> btTorrentRows();
    void buildBtBranch(const QIcon& detailIcon, const QIcon& cumulativeIcon);

    QTreeWidgetItem* m_itemBt = nullptr;
    QList<CounterItem> m_btSessionRows;
    QList<CounterItem> m_btCumulativeRows;
    QList<CounterItem> m_btTorrentRows;

    // --- Hoster --- (BitTorrent's layout: Session, Cumulative, Links)

    [[nodiscard]] static std::span<const CounterRow> hosterCounterRows();
    [[nodiscard]] static std::span<const CounterRow> hosterItemRows();
    void buildHosterBranch(const QIcon& detailIcon, const QIcon& cumulativeIcon);

    QTreeWidgetItem* m_itemHoster = nullptr;
    QList<CounterItem> m_hosterSessionRows;
    QList<CounterItem> m_hosterCumulativeRows;
    QList<CounterItem> m_hosterItemRows;

    // --- ed3k --- (no MFC original; GetEd3kStatus: live figures, Session and Cumulative counters)

    [[nodiscard]] static std::span<const CounterRow> ed3kCounterRows();
    void buildEd3kBranch(const QIcon& detailIcon, const QIcon& cumulativeIcon);

    QTreeWidgetItem* m_itemEd3k = nullptr;
    QTreeWidgetItem* m_itemEd3kStatus = nullptr;
    QTreeWidgetItem* m_itemEd3kNode = nullptr;
    QTreeWidgetItem* m_itemEd3kClass = nullptr;
    QTreeWidgetItem* m_itemEd3kRouter = nullptr;
    QList<CounterItem> m_ed3kRows;
    QList<CounterItem> m_ed3kCumulativeRows;
    /// Credits: state, address, balance, account, receipts, priority turns, stake
    QTreeWidgetItem* m_itemEd3kCredit = nullptr;
    std::array<QTreeWidgetItem*, 7> m_ed3kCreditItems{};

    // From the last GetStats: what Usenet's download time is a share of.
    qint64 m_sessionUptime = 0;
    qint64 m_cumRunTime = 0;
};

} // namespace eMule
