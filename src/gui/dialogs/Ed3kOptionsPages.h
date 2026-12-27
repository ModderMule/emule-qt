#pragma once

/// @file Ed3kOptionsPages.h
/// @brief The "ed3k" group of the Options dialog: General, Connection, Credits, Names.
///
/// Kept out of OptionsDialog.cpp. The pages own their widgets; OptionsDialog adds them to
/// its stack, fills them from the daemon's preference map and collects them on OK/Apply.
/// No MFC original: laid out like the Usenet and BitTorrent pages.
/// - Credits (credit.md): off by default; switching them on shows the §9/§9.1/§10 notes and
///   asks; the key is made, imported or exported over local IPC only (1020-1022).
/// - Names (name.md): pins, petnames and followed name lists act at once over IPC
///   (1012-1019), not on OK.
/// - Credits → stake (Ed3kStakeGroup, credit.md §6.7) and Filters (Ed3kFilterPage,
///   filter-list.md) act at once over IPC; Connection → chaintube RPC endpoints on OK.
/// - Credits page is built but not in the sidebar for now (OptionsDialog::hasPage).
/// - Auto credits page (in the sidebar as "Credits"): autostart highspeed download, the
///   credit factor bid from a balance threshold down to ~20 credits (Ed3kCredit::AutoBid).
/// - Hoster (hoster.md): downloads from hosters are off by default; switching them on shows
///   what it means (§3, §8, §9). Vouched links are published by default (§4.1). Accounts are sent
///   with their password only when it was typed here; the daemon never sends one back.
///   Tabs: General, Captcha solvers (JD's paid solver plugins) and Multi-hosters (debrid
///   accounts that download other hosters' links); both with the same password rule.
/// - General → "Declined records..." (Ed3kDeclineDialog, Protocol.md §10.3): the core's
///   decline.txt over IPC (1208, 1209), saved at once, not on OK.
/// - Selling (Ed3kSellPage, subscription.md): paid subscriptions sold, passes issued; acts at
///   once over IPC (1033, 1034, 1040, 1041), not on OK.

#include <QCborArray>
#include <QCborMap>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QGroupBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSpinBox;
class QTreeWidget;
class QTreeWidgetItem;
class QVBoxLayout;
class QWidget;

namespace eMule {

class IpcClient;
struct Ed3kCreditPrefs;
struct Ed3kChainPrefs;
struct Ed3kMediaPrefs;
class Ed3kFilterPage;
class Ed3kSellPage;
class Ed3kHidingGroup;
class OptionsTree;
struct Ed3kHosterPrefs;

namespace Ipc {
class IpcMessage;
}

class Ed3kOptionsPages : public QObject {
    Q_OBJECT

public:
    /// Pages are parented to @p parent (the dialog).
    Ed3kOptionsPages(IpcClient* ipc, QWidget* parent);
    ~Ed3kOptionsPages() override;

    /// A solver's or multi-hoster's name ("TorBox" for torbox.app); unknown: @p host.
    [[nodiscard]] static QString serviceName(const QString& host);

    [[nodiscard]] QWidget* generalPage() const { return m_general; }
    [[nodiscard]] QWidget* connectionPage() const { return m_connection; }
    [[nodiscard]] QWidget* creditsPage() const { return m_credits; }
    [[nodiscard]] QWidget* autoCreditsPage() const { return m_autoCredits; }
    [[nodiscard]] QWidget* namesPage() const { return m_names; }
    [[nodiscard]] QWidget* filtersPage() const;
    /// Selling paid subscriptions (Ed3kSellPage): acts at once over IPC.
    [[nodiscard]] QWidget* sellingPage() const;
    [[nodiscard]] QWidget* hosterPage() const { return m_hoster; }
    /// Extended: an MFC-style settings tree (hashing, ...).
    [[nodiscard]] QWidget* extendedPage() const { return m_extended; }
    /// Hoster page "Open .dlc files with eMule Qt": GUI-only (uistate.yml), OptionsDialog
    /// loads and applies it with the other file types.
    [[nodiscard]] QCheckBox* associateDlcCheck() const { return m_associateDlcCheck; }
    /// GUI-only, like associateDlcCheck(): OptionsDialog loads and saves it
    [[nodiscard]] QCheckBox* clickNLoadCheck() const { return m_clickNLoadCheck; }
    [[nodiscard]] QCheckBox* hosterRenewCheck() const { return m_hosterRenewCheck; }

    /// The ed3k node switch (General): single transfer mode boxes follow it.
    [[nodiscard]] QCheckBox* nodeEnabledCheck() const { return m_enabledCheck; }
    /// "Single transfer mode (ed3k only)" box put right of a network's enable box: hides the
    /// @p windowName window, its jobs joined with ed3k go to Transfers.
    [[nodiscard]] static QCheckBox* singleTransferCheck(const QString& windowName, QWidget* parent);
    /// @p check usable only while ed3k (@p ed3kOn) and its network (@p networkOn) are on.
    static void gateSingleTransfer(QCheckBox* check, bool ed3kOn, bool networkOn);

    /// From the GetPreferences map (keys ed3k*, nick). Signals stay quiet meanwhile.
    void load(const QCborMap& prefs);
    /// Appends key/value pairs of every ed3k preference to a SetPreferences request.
    void appendTo(Ipc::IpcMessage& req) const;
    /// Without a daemon: into thePrefs.
    void saveLocal() const;
    /// The contract address and chain ID are well-formed; else shows why and returns false.
    [[nodiscard]] bool validate();
    /// ed3k on the one eD2K TCP/UDP port (§14.1): no port of its own here; the Connection
    /// page sends ed3kUdpPort with the eD2K ports.
    [[nodiscard]] bool portJoined() const { return m_portJoined; }
    /// The eD2K TCP/UDP port the Connection page shows (note of a joined port).
    void setJoinedPort(int port);

signals:
    /// A setting was edited (OptionsDialog::markDirty).
    void changed();
    /// validate() failed on this page: OptionsDialog shows it.
    void showPage(QWidget* page);
    /// eD2K compat applied: TCP, UDP and ed3k on @p port (the Connection page joins them).
    void portsJoined(int port);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    QWidget* buildGeneral(QWidget* parent);
    QWidget* buildConnection(QWidget* parent);
    QWidget* buildCredits(QWidget* parent);
    QWidget* buildNames(QWidget* parent);
    QWidget* buildHoster(QWidget* parent);
    /// GetEd3kStatus / PushEd3kStatus: running note, credit address, balance, stake.
    void applyStatus(const QCborMap& status);
    void requestStatus();
    /// MigrateEd2kCompat: the plan (apply false) or the switch, after a yes.
    void migrateEd2kCompat();
    void requestCompatPlan();
    void applyCompatPlan(const QCborMap& plan);
    /// The ed3k UDP spin or, joined, the note naming the shared port.
    void showPortJoined();
    /// The user ticked "Use credits": the notes of credit.md §9, §9.1, §10; false: not agreed.
    void newKey();
    void importKey();
    void exportKey();
    void refreshNames();
    void fillNames(const QCborMap& names);
    void addPetname();
    void followList();
    void moveList(int step);
    /// Shows a failed names/credit reply; true when it failed.
    bool failed(const Ipc::IpcMessage& reply, const QString& what);
    [[nodiscard]] QStringList extOff() const;
    [[nodiscard]] Ed3kCreditPrefs creditPrefs() const;
    /// The media server group (chaintube.md §5.6); followsPerMinute, fetchMaxMB are YAML only.
    [[nodiscard]] Ed3kMediaPrefs mediaPrefs() const;
    /// The media server's fields follow its switch.
    void updateMediaEnabled();
    // [[nodiscard]] Ed3kChainPrefs chainPrefs() const;   // ToDo: with the chaintube fields
    [[nodiscard]] bool keyActionsAllowed() const;
    [[nodiscard]] static QString notesText();
    [[nodiscard]] static QString creditsText(qint64 micro);
    /// A solver service's balance as an account status; @p balance -1: none given.
    [[nodiscard]] static QString creditText(double balance, const QString& currency);
    /// An emptied endpoint list takes its built-in default again (OK / Apply).
    void restoreChainUrls();
    /// m_chainSingleNote shown for the endpoints typed.
    void updateChainNote();
    /// The "hoster" map of the ed3k status: Java runtime and resolver.
    void applyHosterStatus(const QCborMap& h);
    /// The Java buttons: only while hoster downloads are on, ticked and applied.
    void updateJavaButtons();
    /// "Hoster downloads need the ed3k node": shown while hosters are ticked and the node is not.
    void updateHosterNodeHint();
    /// Holding links back switched off: what sharing a link means (hoster.md §8); false: kept on.
    [[nodiscard]] bool confirmShareLinks();
    struct AccountList;
    /// The tree and Add/Edit/Remove/Check of @p list, into @p layout.
    /// @p stateKey: uistate.yml key of the list's column layout.
    void buildAccountList(AccountList& list, const QStringList& columns, const QString& stateKey, QVBoxLayout* layout,
                          QWidget* parent);
    /// The "Captcha solvers" tab of the Hoster page.
    void buildSolvers(QVBoxLayout* layout, QWidget* parent);
    /// The "Multi-hosters" tab of the Hoster page.
    void buildDebrid(QVBoxLayout* layout, QWidget* parent);
    /// The "Proxy for others" tab of the Hoster page (proxy.md): cache, seeding, floor.
    void buildProxy(QVBoxLayout* layout, QWidget* parent);
    /// The "Proxy download" tab: mode, price, trust.
    void buildProxyBuy(QVBoxLayout* layout, QWidget* parent);
    /// m_debridHostsTree: the hosters of the selected multi-hoster row, as its last check named them.
    void fillDebridHosts();
    /// A login's status from a check (live or kept): valid, premium/free, until, traffic left; a
    /// multi-hoster its @p hosts (-1: downloads none) and @p working of them (-1: not told).
    [[nodiscard]] static QString accountText(const AccountList& list, const QCborMap& check, int hosts, int working = -1);
    /// A check that gave no answer (ResolverEvent::code).
    [[nodiscard]] static QString accountErrorText(const QString& error);
    /// Hoster page opened: logins not checked for an hour are checked by the core.
    void checkStaleAccounts();
    /// Adds (@p row -1) or edits a login of @p list.
    void editAccount(AccountList& list, int row);
    void checkAccount(AccountList& list);
    /// Asks the core to check row @p row of @p list (its typed password, else the stored one).
    void checkAccountRow(AccountList& list, int row);
    void fillAccounts(AccountList& list);
    /// Sends @p list to the core at once, no Apply: rows without a typed password keep the stored
    /// one. False: no core connected (Apply sends it).
    bool saveAccounts(AccountList& list);
    /// @p list as the core's {host, user, password?} rows: a password only when typed here.
    [[nodiscard]] static QCborArray accountRows(const AccountList& list);
    /// The preference key of @p list.
    [[nodiscard]] static QString accountKey(const AccountList& list);
    /// PushHosterAccount: the status of the rows it names.
    void applyAccountCheck(const QString& host, const QString& user, const QCborMap& result);
    /// @p host waits for a login at @p url in the browser (OAuth device flow): offers to open it.
    void askBrowserLogin(const QString& host, const QUrl& url);
    [[nodiscard]] Ed3kHosterPrefs hosterPrefs() const;
    QWidget* buildAutoCredits(QWidget* parent);
    QWidget* buildExtended(QWidget* parent);
    /// m_autoNoteLabel and the group's enabled state: ed3k on, credits in use, running.
    void updateAutoCredits();

    QPointer<IpcClient> m_ipc;
    QWidget* m_parent = nullptr;
    bool m_loading = false;

    QWidget* m_general = nullptr;
    QWidget* m_connection = nullptr;
    QWidget* m_credits = nullptr;
    QWidget* m_autoCredits = nullptr;
    QWidget* m_names = nullptr;
    Ed3kFilterPage* m_filters = nullptr;
    Ed3kSellPage* m_selling = nullptr;
    QWidget* m_hoster = nullptr;
    QWidget* m_extended = nullptr;
    OptionsTree* m_extTree = nullptr;
    QTreeWidgetItem* m_hashRamItem = nullptr;
    QTreeWidgetItem* m_lowRamItem = nullptr;
    QTreeWidgetItem* m_lanItem = nullptr;   ///< ed3kLan
    QTreeWidgetItem* m_autoIndexItem = nullptr;   ///< ed3kAutoIndexNode
    QTreeWidgetItem* m_forceOpenItem = nullptr;   ///< ed3kForceOpen
    QTreeWidgetItem* m_kadProofItem = nullptr;   ///< ed3kKadOpenProof
    QTreeWidgetItem* m_lanUnlimitedItem = nullptr;   ///< ed3kLanUnlimited
    QTreeWidgetItem* m_roomStoreItem = nullptr;   ///< ed3kRoomHistoryStore
    QTreeWidgetItem* m_roomGatewayItem = nullptr;   ///< ed3kRoomGateway
    QTreeWidgetItem* m_gatewayPuzzleItem = nullptr;   ///< ed3kRoomGatewayPuzzleBits
    QTreeWidgetItem* m_roomMaxItem = nullptr;     ///< ed3kRoomHistoryMax
    /// Kad publishing (hops.md §1): ed3kAnonEd2k/Torrent/Usenet/Hoster
    QTreeWidgetItem* m_anonEd2kItem = nullptr;
    QTreeWidgetItem* m_anonTorrentItem = nullptr;
    QTreeWidgetItem* m_anonUsenetItem = nullptr;
    QTreeWidgetItem* m_anonHosterItem = nullptr;
    /// Other networks of a download's sets: ed3kJoinAskFiles, ed3kJoinPremiumHostersOnly
    QTreeWidgetItem* m_joinAskFilesItem = nullptr;
    QTreeWidgetItem* m_joinPremiumItem = nullptr;
    QTreeWidgetItem* m_hosterKeepWritesItem = nullptr;   ///< Hoster: ed3kHosterKeepWritesAtStop

    // General
    QLabel* m_runningLabel = nullptr;
    QCheckBox* m_enabledCheck = nullptr;
    QCheckBox* m_jointDownloadsCheck = nullptr;
    QCheckBox* m_candidatesCheck = nullptr;
    QCheckBox* m_shareUsenetCheck = nullptr;
    QCheckBox* m_archiveContentsCheck = nullptr;
    QCheckBox* m_ownSetsWatchCheck = nullptr;   ///< ed3kOwnSetsWatch
    Ed3kHidingGroup* m_hiding = nullptr;   ///< batch 15: hops.md §1
    QList<QCheckBox*> m_extChecks;   ///< text = the extension name
    QLabel* m_compatLabel = nullptr;
    QPushButton* m_compatBtn = nullptr;

    // Connection
    QSpinBox* m_udpPortSpin = nullptr;
    QLabel* m_udpPortJoinedLabel = nullptr;
    bool m_portJoined = false;
    int m_joinedPort = 0;
    QSpinBox* m_sitePortSpin = nullptr;
    QSpinBox* m_maxConnectionsSpin = nullptr;   ///< ed3kMaxConnections, 0 = no limit
    QSpinBox* m_maxSourcesSpin = nullptr;       ///< ed3kMaxSourcesPerFile, 0 = no limit
    QPlainTextEdit* m_nodeListsEdit = nullptr;
    QCheckBox* m_nodeListAutoCheck = nullptr;
    QSpinBox* m_nodeListAgeSpin = nullptr;
    QCheckBox* m_seedEd2kCheck = nullptr;
    QPlainTextEdit* m_creditRpcEdit = nullptr;   ///< ed3kCreditRpc
    QPlainTextEdit* m_chaintubeRpcEdit = nullptr;
    /// one remote endpoint: no second provider (chaintube.md §4.3, batch 12 #8)
    QLabel* m_chainSingleNote = nullptr;
    /// the last chain read/write the node refused (GetEd3kStatus "chain", batch 12 #6)
    QLabel* m_chainRefusedLabel = nullptr;
    // media server (chaintube.md §5.6): opt-in chaintube host
    QCheckBox* m_mediaEnabledCheck = nullptr;
    QSpinBox* m_mediaPortSpin = nullptr;
    QLineEdit* m_mediaBindEdit = nullptr;
    QPlainTextEdit* m_mediaOriginsEdit = nullptr;   ///< the sites served, one per line
    QLineEdit* m_mediaHostNamesEdit = nullptr;
    QComboBox* m_mediaFetchCombo = nullptr;
    QSpinBox* m_mediaCacheSpin = nullptr;           ///< GiB
    QLineEdit* m_mediaTokenEdit = nullptr;
    // chaintube chain (chaintube.md §4.2). ToDo: decide whether the UI edits it
    // QLineEdit* m_ctChainIdEdit = nullptr;
    // QLineEdit* m_ctContentEdit = nullptr;
    // QLineEdit* m_ctCommentEdit = nullptr;
    // QLineEdit* m_ctVoteEdit = nullptr;
    // QLineEdit* m_ctForwarderEdit = nullptr;

    // Credits
    QGroupBox* m_ledgerGroup = nullptr;
    QLineEdit* m_chainIdEdit = nullptr;
    QLineEdit* m_contractEdit = nullptr;
    QSpinBox* m_quorumSpin = nullptr;
    QDoubleSpinBox* m_bidSpin = nullptr;
    QDoubleSpinBox* m_sellFloorSpin = nullptr;
    QSpinBox* m_sellSlotsSpin = nullptr;
    QLabel* m_addressLabel = nullptr;
    QPushButton* m_newKeyBtn = nullptr;
    QPushButton* m_importKeyBtn = nullptr;
    QPushButton* m_exportKeyBtn = nullptr;
    QLabel* m_accountLabel = nullptr;

    // Auto credits
    QCheckBox* m_autoBidCheck = nullptr;
    QGroupBox* m_autoBidGroup = nullptr;   ///< enabled by m_autoBidCheck
    QDoubleSpinBox* m_autoFactorSpin = nullptr;
    QSpinBox* m_autoThresholdSpin = nullptr;
    QLabel* m_autoNoteLabel = nullptr;
    QCborMap m_creditStatus;   ///< the "credit" map of the last ed3k status

    // Names
    QLabel* m_namesNote = nullptr;
    QTreeWidget* m_pinsTree = nullptr;
    QTreeWidget* m_petnamesTree = nullptr;
    QTreeWidget* m_listsTree = nullptr;

    // Hoster
    struct HosterAccountRow {
        QString host;
        QString user;
        QString password{};    ///< typed here; empty: the daemon keeps the stored one
        bool passwordSet = false;
        QString uploadKey{};       ///< typed here (hoster uploads); empty with uploadKeySet: clear it
        bool uploadKeySet = false;
        bool hasUploadKey = false; ///< the daemon holds one
        bool chunkedUpload = false; ///< upload in chunks where the hoster supports it
        QString status{};
        bool checking = false;   ///< status is of a running check
        QCborArray hosts{};    ///< a multi-hoster: the hosters its last check named
        qint64 checked = 0;    ///< when status was found (s); 0: not a check
        // hoster proxy for others (proxy.md §2, §3): hoster accounts only
        bool proxy = true;
        int proxyShare = 50;                     ///< percent of trafficMax
        qint64 proxyReserve = 0;                 ///< bytes
        qint64 proxyFallbackCap = 40LL << 30;    ///< bytes per day
    };
    QCheckBox* m_hosterEnabledCheck = nullptr;
    QCheckBox* m_hosterSingleCheck = nullptr;   ///< ed3kHosterSingleTransfer
    QLabel* m_hosterNodeLabel = nullptr;
    QLabel* m_resolverLabel = nullptr;
    QSpinBox* m_hosterStreamsSpin = nullptr;
    QSpinBox* m_hosterPerHosterSpin = nullptr;   ///< 0 = off
    QSpinBox* m_hosterDownShareSpin = nullptr;   ///< % of the download limit
    QSpinBox* m_hosterDownMaxSpin = nullptr;     ///< KB/s, 0 = no limit
    QCheckBox* m_hosterPuzzlesCheck = nullptr;
    QCheckBox* m_hosterGenericCheck = nullptr;          ///< ed3kHosterGenericHttp
    QCheckBox* m_hosterDirectCheck = nullptr;           ///< ed3kHosterDirect
    QCheckBox* m_hosterPeersCheck = nullptr;
    QCheckBox* m_hosterCheckLinksCheck = nullptr;
    QCheckBox* m_hosterExtractCheck = nullptr;
    QCheckBox* m_hosterDeleteArchivesCheck = nullptr;   ///< greyed out while extraction is off
    QCheckBox* m_hosterShareCheck = nullptr;            ///< ed3kHosterShareFiles
    QCheckBox* m_associateDlcCheck = nullptr;
    QCheckBox* m_clickNLoadCheck = nullptr;
    QCheckBox* m_hosterRenewCheck = nullptr;   ///< GUI-only (uistate.yml), like the Desktop group
    QCheckBox* m_hosterClipboardCheck = nullptr;
    QCheckBox* m_linkGrabberCheck = nullptr;
    QCheckBox* m_grabAllCheck = nullptr;      ///< greyed out while the Link Grabber is off
    QCheckBox* m_publishLinksCheck = nullptr;
    QLabel* m_javaLabel = nullptr;
    QLabel* m_jdVersionLabel = nullptr;   ///< the resolver engine's JD revision
    QCheckBox* m_resolverAutoUpdateCheck = nullptr;
    QLineEdit* m_javaEdit = nullptr;
    QCheckBox* m_autoJavaCheck = nullptr;
    QPushButton* m_javaDownloadBtn = nullptr;
    QPushButton* m_javaLocateBtn = nullptr;
    int m_javaState = 0;          ///< Ed3kJavaRuntime::State from the status
    bool m_hosterOnInCore = false; ///< the saved switch, as the core runs it
    /// a login list: hoster accounts or captcha solver services
    struct AccountList {
        QTreeWidget* tree = nullptr;
        QList<HosterAccountRow> rows;
        bool solvers = false;   ///< solver services: user optional, credit as status
        bool debrid = false;    ///< multi-hosters: user optional, hosters as status
        /// a service list (solvers, multi-hosters) rather than a hoster typed in
        [[nodiscard]] bool services() const { return solvers || debrid; }
    };
    AccountList m_hosterAccounts;
    AccountList m_solverAccounts{.solvers = true};
    AccountList m_debridAccounts{.debrid = true};
    QCheckBox* m_debridCheck = nullptr;    ///< ed3kHosterDebridEnabled
    QGroupBox* m_debridGroup = nullptr;    ///< enabled by m_debridCheck
    QTreeWidget* m_debridHostsTree = nullptr;
    QCheckBox* m_solversCheck = nullptr;   ///< ed3kHosterSolversEnabled
    QGroupBox* m_solversGroup = nullptr;   ///< enabled by m_solversCheck
    QCheckBox* m_localOcrCheck = nullptr;  ///< ed3kHosterLocalOcr; shown when the core has the local OCR
    // the "Proxy download" tab
    QComboBox* m_proxyBuyCombo = nullptr;              ///< ed3kHosterProxyBuy
    QDoubleSpinBox* m_proxyBuyPriceSpin = nullptr;     ///< ed3kHosterProxyBuyMaxPrice, credits per MiB
    QSpinBox* m_proxyBuyRootlessSpin = nullptr;        ///< ed3kHosterProxyBuyRootlessCap, GiB
    QCheckBox* m_proxyBuySamplesCheck = nullptr;       ///< ed3kHosterProxyBuySamples
    // hoster proxy (proxy.md §10.1): the "Proxy for others" tab
    QSpinBox* m_proxyCacheSpin = nullptr;      ///< ed3kHosterProxyCache, GiB
    QCheckBox* m_proxySeedCheck = nullptr;     ///< ed3kHosterProxyCacheSeed
    QDoubleSpinBox* m_proxyFloorSpin = nullptr;   ///< ed3kHosterProxyFloor, credits per MiB
    QLineEdit* m_proxyDenyEdit = nullptr;      ///< ed3kHosterProxyDeny
    QSpinBox* m_proxyMaxSizeSpin = nullptr;    ///< ed3kHosterProxyMaxSize, GiB
    QLineEdit* m_proxyDirEdit = nullptr;       ///< ed3kHosterProxyCacheDir
};

} // namespace eMule
