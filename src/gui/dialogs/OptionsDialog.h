#pragma once

#include <functional>

/// @file OptionsDialog.h
/// @brief Options/Preferences dialog matching the MFC eMule Options window.
///
/// Left sidebar with category icons, right stacked widget for page content,
/// and OK/Cancel/Apply buttons at the bottom.

#include "app/UiState.h"   // kStatsColorCount — the palette this dialog edits
#include "utils/FileAssociation.h"

#include <QCborMap>
#include <QCborValue>
#include <QColor>
#include "dialogs/RememberedSizeDialog.h"
#include <QHash>
#include <QPointer>
#include <QSet>
#include <QIcon>

#include <array>
#include <ctime>
#include <vector>

class QLabel;
class QTabWidget;
class QLineEdit;
class QCheckBox;
class QComboBox;
class QButtonGroup;
class QRadioButton;
class QStackedWidget;
class QPushButton;
class QSlider;
class QSpinBox;
class QPlainTextEdit;
class QDoubleSpinBox;
class QTreeWidget;
class QTreeWidgetItem;
class QTreeView;
class QAbstractItemModel;
class QColorDialog;
class QTimeEdit;
class QProcess;

class TestOptionsDialogSizing;

namespace eMule {

class AccordionSidebar;
class OptionsSearch;
class FolderTreeModel;
class DiskWaitWatch;
class Ed3kOptionsPages;
class BtI2pPage;
class BtSecurityPage;
class IntegrationsPage;
class UploadsPage;
class AutomationPage;
class Ed3kHosterUploadPage;
class IpcClient;
class StatisticsPanel;

class OptionsDialog : public RememberedSizeDialog {
    Q_OBJECT

public:
    explicit OptionsDialog(IpcClient* ipc, StatisticsPanel* statsPanel = nullptr,
                           QWidget* parent = nullptr);
    ~OptionsDialog() override;

    /// Switch to a specific page by index.
    void selectPage(int page);
    /// Theme changed outside (skin applied): show it, not as an unsaved change.
    void syncColorScheme();

    /// Windows only: Qt forces a top-level window with a height-for-width layout up to
    /// the layout's minimumHeightForWidth() on every resize (WM_WINDOWPOSCHANGING), over
    /// the explicit minimum. Behind a scroll area that is the content's *full* height --
    /// taller than the screen, button row under the taskbar (issue #10). The window's
    /// size is DialogSizing's business, so opt out.
    [[nodiscard]] bool hasHeightForWidth() const override { return false; }

    /// Indices into the stacked widget, and the value persisted as
    /// UiState::optionsLastPage(). The sidebar groups these differently and carries
    /// the values as item ids, so this order is free to stay put -- reordering it
    /// would silently repoint every stored index and every numeric --options N.
    enum Page {
        PageGeneral = 0,
        PageDisplay,
        PageConnection,
        PageProxy,
        PageServer,
        PageDirectories,
        PageFiles,
        PageNotifications,
        PageStatistics,
        PageIRC,
        PageMessages,
        PageSecurity,
        PageScheduler,
        PageWebInterface,
        PageUsenet,
        PageIndexers,
        PageFeeds,
        PageExtended,
        PageBitTorrent,     // BT pages: empty slots without EMULE_HAVE_BITTORRENT
        PageBtConnection,
        PageEd3k,           // ed3k group (Ed3kOptionsPages), shown in every build
        PageEd3kConnection,
        PageEd3kCredits,    // built, not in the sidebar for now (hasPage)
        PageEd3kHoster,
        PageEd3kNames,
        PageEd3kFilters,    // filter lists (Ed3kFilterPage)
        PageEd3kAutoCredits, // "Credits" in the sidebar: autostart highspeed download
        PageEd3kSelling,    // selling paid subscriptions (Ed3kSellPage), not in the sidebar for now (hasPage)
        PageBtI2p,          // BitTorrent over I2P (BtI2pPage); empty slot without EMULE_HAVE_BITTORRENT
        PageEd3kExtended,   // ed3k settings tree (Ed3kOptionsPages::extendedPage)
        PageIntegrations,   // Sonarr/Radarr bridge, Gluetun (IntegrationsPage)
        PageUsenetExtended, // engine-wide Usenet settings (was the Usenet "Advanced" tab)
        PageUploads,        // PowerShare (UploadsPage)
        PageEd3kHosterUpload, // uploads to hosters (Ed3kHosterUploadPage); empty slot without EMULE_HAVE_HOSTER_UPLOAD
        PageBtSecurity,     // torrent anti-leech (BtSecurityPage); empty slot without EMULE_HAVE_BITTORRENT
        PageAutomation,     // program run for a finished download (AutomationPage); last: stored indices stay put
        PageCount
    };

    /// Tests: called with the scheduler's action menu instead of showing it.
    std::function<void(QMenu*)> m_schedMenuHook;

signals:
    /// "Test" on the Notifications page: show a pop-up the way these settings
    /// would, saved or not. @p soundFile is empty for "No sound".
    void testNotificationRequested(const QString& soundFile);
    /// "Change Skin..." on the Display page: open the Browse Skins window.
    void changeSkinRequested();
    /// "Show Feed" on the RSS page: the dialog closes, the Search page lists it.
    void showFeedRequested(const QString& name);

protected:
    /// Capture the active sidebar page on every close path (OK, Cancel, Esc,
    /// window close) so the next open restores it.
    void done(int result) override;
    void showEvent(QShowEvent* event) override;

private slots:
    void onPageChanged(int row);
    void onOk();
    void onApply();
    void markDirty();

private:
    friend class ::TestOptionsDialogSizing;

    /// General › Core button: CoreScriptDialog for the core in use
    void createConnectScript();
    /// General › Core button: the code the qDonkey phone app scans (PhonePairDialog)
    void pairPhone();
    /// The token of the core in use; empty: not known here
    [[nodiscard]] QString coreToken() const;
    /// Token shown for the core in preferences.yml
    [[nodiscard]] QString localToken() const;
    /// General › Core › Paired phones from the core (GetTunnelPeers)
    void loadTunnelPeers();
    void editFilenameCleanups();
    /// Files page button: confirm, then have the core rehash every shared file.
    void rehashAllSharedFiles();
    void setUdpOff(bool off);
    [[nodiscard]] int udpPortValue() const;
    /// TCP and UDP (and ed3k) on one number: one "TCP/UDP" field; never split again here.
    void setPortsJoined(bool joined);
    /// Extended page: open the core's preferences.yml with the OS default app (same host only).
    void openPreferencesFile();
    /// Extended page: the core re-reads preferences.yml; the pages refill from it.
    void reloadPreferencesFile();
    void setupSidebar();
    void setupPages();
    void setupButtons();

    /// Whether setupPages() gives a page its scrollbar, or the page brings its own.
    enum class PageScroll {
        Wrap,   ///< wrapped in a ContentScrollArea by addPage()
        Self,   ///< scrolls internally; a second area would mean two scrollbars
    };

    /// Add @p page at stack index @p id. A page left unwrapped sets the minimum
    /// height of *every* page, because QStackedLayout's minimum is the max over all
    /// of them -- so the wrapping is stated here once rather than in 18 builders.
    void addPage(Page id, QWidget* page, PageScroll scroll = PageScroll::Wrap);

    QWidget* createGeneralPage();
    QWidget* createDisplayPage();
    void refreshDateFormatSamples();   // combo texts show the current time per mode
    /// BitTorrent › New torrents: edit the default trackers (#302)
    void editBtDefaultTrackers();
    void updateBtDefaultTrackersLabel();
    QWidget* createConnectionPage();
    QWidget* createProxyPage();
    QWidget* createServerPage();
    QWidget* createDirectoriesPage();
    QWidget* createFilesPage();
    QWidget* createNotificationsPage();
    QWidget* createIRCPage();
    QWidget* createMessagesPage();
    QWidget* createStatisticsPage();
    QWidget* createSecurityPage();
    QWidget* createSchedulerPage();
    QWidget* createWebInterfacePage();
    QWidget* createUsenetPage();
    QWidget* createIndexersRssPage();   ///< Indexers + RSS feeds tabs
    QWidget* createIndexersPage();
    QWidget* createFeedsPage();
    QWidget* createExtendedPage();
#ifdef EMULE_HAVE_BITTORRENT
    QWidget* createBitTorrentPage();
    QWidget* createBtConnectionPage();
    /// BT hard-cap maxima and the global-limit label follow the Connection page
    void updateBtGlobalLimits();
    /// BT port differs from the other listen ports; warns and shows the page if not
    [[nodiscard]] bool validateBtPort();
#endif
    /// @p page was built: BT pages only with EMULE_HAVE_BITTORRENT
    [[nodiscard]] bool hasPage(int page) const;
    QWidget* createPlaceholderPage(const QString& title);

    /// Enable/disable the Web Interface controls from the two independent
    /// checkboxes (web UI + REST API). Neither checkbox greys the other; this
    /// only greys sub-controls that have no effect for the current selection.
    void updateWebEnabledStates();

    void loadSettings();
    /// False: the core is not connected and has changes to get; they stay in the pages
    [[nodiscard]] bool saveSettings();
    /// SetPreferences with every core setting as shown
    [[nodiscard]] Ipc::IpcMessage coreSettings() const;
    /// saveSettings()'s core part; needs m_ipc
    [[nodiscard]] bool sendCoreSettings();
    [[nodiscard]] bool hasUnsavedCoreChanges();
    /// Fills the pages from a GetPreferences map, which drops edits
    void showCoreValues(const QCborMap& prefs);
    /// On connect: what could not be read when the dialog opened
    void loadMissingCoreValues();
    /// Incoming/temp fields: full paths, distinct, created on request. Fails on the page.
    /// Typed checks now; a local core's folders are looked at (and created) on a
    /// worker, then @p onValid runs. Nothing runs when a check fails.
    void validateDirectories(std::function<void()> onValid);
    /// Asks when folders new to the share list hold files named like keys or passwords
    void checkNewSharedDirs(std::function<void()> onValid);
    /// OK and Apply off while the disk is read for them
    void setChecking(bool on);
    /// State line under the folder field @p edit (available, offline, free space)
    QLabel* addFolderStatus(QLineEdit* edit);
    /// Directories page: asks the core about its folders; the lines follow
    void updateFolderStatus();
    void updateSharedFolderStatus(quint64 check, const QStringList& categoryDirs);
    void showSharedFolderStatus(const QStringList& gone, bool offline);
    /// OK and Apply: checks, then saves; @p close for OK
    void checkAndSave(bool close);
    /// "Options -> group -> page", plus the disk wait while one lasts
    void updateWindowTitle();
    /// The temp rows' folders, in order, no blanks or twins
    [[nodiscard]] QStringList tempDirsFromEdit() const;
    /// One temp row per folder (one empty row for none)
    void setTempDirRows(const QStringList& dirs);
    /// A temp row (path field, Browse, Remove) at the end; its field
    QLineEdit* addTempDirRow(const QString& dir);
    /// Remove buttons only while there are two rows or more
    void updateTempDirRemoveButtons();
    /// The shared-folder tree's checks, local or remote model
    [[nodiscard]] QStringList sharedDirsChecked() const;
    void setSharedDirsChecked(const QStringList& dirs);
    /// Folders never shared: config, incoming and temp (MFC IsShareableDirectory)
    [[nodiscard]] QStringList unshareableDirs() const;
    void showSharedDirsMenu(const QModelIndex& index, const QPoint& globalPos);
    void fillDaemonSettings(const QCborMap& prefs);
    /// Display and Files page options the core keeps for its GUIs
    void fillDisplaySettings(const QCborMap& prefs);
    void fillDaemonSettingsFromPrefs();
    /// Value text for the slot-rate slider and the slot count it yields.
    void updateSlotRateLabel();
    /// Rate to save: 0 = automatic; a YAML value above the slider while it sits at its max.
    [[nodiscard]] quint32 slotRateValue() const;
    /// Slider max: 1024 from a 500 Mbit/s line (limit, else capacity), else 384.
    void updateSlotRateRange();
    /// Holds the limit sliders to the UL:DL ratio while moved; only with both limits on
    void linkLimitSliders(bool downMoved);
    /// Speed and UL:DL ratio at the cursor while @p slider is dragged
    void showLimitTip(const QSlider* slider);
    void applyWizardResult(const QCborMap& applied);
    void loadSchedulerData();
    void saveSchedulerData();

    // -- Usenet -------------------------------------------------------------
    // The server list travels over its own opcodes rather than the generic
    // preference map, because it carries credentials: the daemon never sends a
    // password to the GUI, and an entry saved without one keeps the stored one.
    // Mirrors the core's rule: a secret stored for another address is not used again.
    enum class StoredSecret { None, Kept, NewAddress, AskAgain };
    [[nodiscard]] QCborMap storedNewsServer(const QCborMap& server) const;
    [[nodiscard]] StoredSecret storedPasswordState(const QCborMap& server) const;
    void updateNewsServerPasswordHint();
    [[nodiscard]] QCborMap storedIndexer(const QCborMap& indexer) const;
    [[nodiscard]] StoredSecret storedKeyState(const QCborMap& indexer) const;
    void updateIndexerKeyHint();
    void loadNewsServers();
    void saveNewsServers();
    void refreshNewsServerTable();
    void updateNewsServerRow(int index);
    void selectNewsServer(int index);
    void populateNewsServerDetails(int index);
    void applyNewsServerDetails();
    /// Refresh the "Used" line for the selected account. The figure is the
    /// daemon's measurement and rides read-only on GetNewsServers.
    void updateNewsServerUsageLabel();
    /// Type in what the provider actually says, or 0 to start again.
    void onCorrectNewsServerUsage();
    void addNewsServer();
    void removeNewsServer();
    void testNewsServer();

    // Indexers — the same eight-function shape as the news-server list above,
    // deliberately: they solve the same problem (a list whose secrets the GUI is
    // never given) and diverging would mean two answers to it.
    void loadIndexers();
    void saveIndexers();
    void refreshIndexerTable();
    void updateIndexerRow(int index);
    void selectIndexer(int index);
    void populateIndexerDetails(int index);
    void applyIndexerDetails();
    void addIndexer();
    void removeIndexer();
    void testIndexer();

    // Feeds — the same shape again, for the same reason. The one difference is
    // "Check now" where the indexer page has "Test": a feed is not something you
    // can test, only something you can make run early.
    void loadFeeds();

    /// Fill the feed page's download-category combo from the daemon's list.
    /// Index 0 is skipped: "All" is the absence of a category, and the combo
    /// already offers that as "No category".
    void loadDownloadCategories();
    void saveFeeds();
    void refreshFeedTable();
    void updateFeedRow(int index);
    void selectFeed(int index);
    void populateFeedDetails(int index);
    void applyFeedDetails();
    void addFeed();
    void removeFeed();
    void checkFeedNow();
    /// Applies pending edits, closes the dialog and lists the feed in a search tab.
    void showFeed();
    /// A list-only feed queues nothing: grey out what only concerns queueing.
    void updateFeedModeControls();

    /// Apply one PushIndexerFeedStatus report to the table, so a feed that polls
    /// while the dialog is open updates in place.
    void applyFeedStatus(const QCborMap& status);

    /// Scroll a test result into view. Shared by both pages; see the definition for
    /// why the label's own height is a message stale when this is called.
    void revealTestResult(QLabel* result);

    void updateUsenetEnabledStates();
    void refreshScheduleTable();
    void populateScheduleDetails(int index);
    void applyScheduleDetails();
    void storeScheduleActions();
    void scheduleActionsEdited();
    void showScheduleActionsMenu(const QPoint& pos);
    /// Ask for the value of a non-category action (MFC "Configure Action").
    bool promptScheduleValue(int action, const QString& label, QString& value);

    /// Open the web port test for the ports currently entered in the Connection page.
    /// Asks the daemon for its public addresses first, so both address families get a verdict.
    void openPortTest(QPushButton* button);

    /// Open the LAN router's web page in the default browser. Warns first when a
    /// VPN carries the traffic, since router forwards then do not reach us.
    void openRouterPage();

    [[nodiscard]] static QString comboSelection(const QComboBox* combo);
    static void showComboSelection(QComboBox* combo, const QString& selection);
    static void showTextStart(QComboBox* combo);
    void updateBindHint();
    void requestNetworkInterfaces();
    /// Select the saved bind interface in the filled list: matches the old Windows id
    /// too, and adds a "not available" entry for one that is gone (#67).
    void showBindSelection(const QString& selection);
    void requestPortMapStatus();
    void showPortMapStatus(const QCborMap& info);

    /// Country flags group: ask the daemon for the GeoLite2 state / download it now.
    void requestGeoIpStatus();
    void updateGeoIpNow();
    /// Ask the daemon for the country of every news-server host not known yet.
    void lookupNewsServerCountries();
    void showGeoIpStatus(const QCborMap& status, const QString& message = {});
    /// Grey out the MaxMind account inputs unless MaxMind is the selected source.
    void updateGeoIpSourceUi();
    [[nodiscard]] int geoIpSourceSelection() const;
    /// Archives box: one password per line, blank lines dropped
    [[nodiscard]] QStringList archivePasswordLines() const;
    [[nodiscard]] QStringList skippedShareExtensionList() const;
    /// Proxy page DoH combo: Off, the built-in endpoints, then @p custom; selects @p current
    void fillProxyDohCombo(const QString& current, const QStringList& custom);
    /// The combo's URL, "" = Off (not validated)
    [[nodiscard]] QString proxyDohUrlFromCombo() const;
    /// User-added URLs in the combo, plus a valid typed one
    [[nodiscard]] QStringList proxyDohCustomUrls() const;
    void updateProxyDohRemoveButton();

    static QIcon makePadlockIcon();

    IpcClient* m_ipc = nullptr;
    AccordionSidebar* m_sidebar = nullptr;
    QLineEdit*        m_searchEdit = nullptr;
    OptionsSearch*    m_search = nullptr;
    QStackedWidget* m_pages = nullptr;
    QLabel* m_pageHeader = nullptr;
    QPushButton* m_applyBtn = nullptr;
    QPushButton* m_okBtn = nullptr;
    DiskWaitWatch* m_diskWait = nullptr;   ///< slow folder reads show in the title
    bool m_checking = false;               ///< OK/Apply waits for the disk
    bool m_loading = false;              // true while IPC callback populates widgets
    bool m_linkingLimits = false;        // one limit slider is moving the other
    bool m_coreValuesShown = false;      // pages filled by the core, not from the GUI's copy
    QHash<QString, QCborValue> m_savedSettings;   ///< coreSettings() as last loaded or stored
    Ed3kOptionsPages* m_ed3kPages = nullptr;   ///< the ed3k group's pages
    QTabWidget* m_indexerTabs = nullptr;   ///< Indexers/RSS: 0 indexers, 1 feeds
    IntegrationsPage* m_integrationsPage = nullptr;   ///< Advanced > Integrations
    UploadsPage* m_uploadsPage = nullptr;             ///< Advanced > Uploads
    AutomationPage* m_automationPage = nullptr;       ///< Advanced > Automation
    Ed3kHosterUploadPage* m_hosterUploadPage = nullptr;   ///< ed3k > Hoster Upload; null without EMULE_HAVE_HOSTER_UPLOAD

    // General page controls
    QLineEdit* m_nickEdit = nullptr;
    QComboBox* m_langCombo = nullptr;
    QCheckBox* m_promptOnExitCheck = nullptr;
    QCheckBox* m_startMinimizedCheck = nullptr;
    QCheckBox* m_showSplashCheck = nullptr;
    QCheckBox* m_enableOnlineSigCheck = nullptr;
#ifdef Q_OS_WIN
    QCheckBox* m_enableMiniMuleCheck = nullptr;
#endif
    QCheckBox* m_preventStandbyCheck = nullptr;
    QCheckBox* m_startWithOSCheck = nullptr;
    QCheckBox* m_versionCheckBox = nullptr;
    QSpinBox*  m_versionCheckDaysSpin = nullptr;
    QCheckBox* m_bringToFrontCheck = nullptr;

    // Core (IPC) settings
    QLineEdit* m_coreAddressEdit = nullptr;
    QSpinBox*  m_corePortSpin = nullptr;
    QLineEdit* m_coreTokenEdit = nullptr;
    QPushButton* m_shutdownCoreBtn = nullptr;
    /// Remote cores whose TLS certificate is pinned; removals apply on Apply.
    QTreeWidget* m_trustedCoresTree = nullptr;
    QStringList m_trustedCoresRemoved;
    /// qDonkey phones paired for the ed3k tunnel (GetTunnelPeers); removals apply on Apply.
    QTreeWidget* m_tunnelPeersTree = nullptr;
    QStringList m_tunnelPeersRemoved;           ///< node IDs, hex

    // Display page controls
    QSlider* m_depth3DSlider = nullptr;
    QSpinBox* m_tooltipDelaySpin = nullptr;
    QCheckBox* m_showTrayIconCheck = nullptr;
    QCheckBox* m_minimizeToTrayCheck = nullptr;
    QCheckBox* m_closeToTrayCheck = nullptr;
    QCheckBox* m_transferDoubleClickCheck = nullptr;
    QCheckBox* m_showDwlPercentageCheck = nullptr;
    QComboBox* m_downloadBarModeCombo = nullptr;
    QCheckBox* m_simpleUploadBarCheck = nullptr;
    QCheckBox* m_showNetworkNamesCheck = nullptr;
    QComboBox* m_dateFormatCombo = nullptr;   // index = DateFormatMode
    QCheckBox* m_showActiveDownloadsBoldCheck = nullptr;
    QCheckBox* m_showRatesInTitleCheck = nullptr;
    QCheckBox* m_showStatusBarFreeSpaceCheck = nullptr;
    QCheckBox* m_showStatusBarSessionTotalsCheck = nullptr;
    QCheckBox* m_showCatTabInfosCheck = nullptr;
    QCheckBox* m_categoryListCheck = nullptr;   ///< off: categoryTabLimit 0
    QSpinBox* m_categoryTabLimitSpin = nullptr;
    QCheckBox* m_categoryListGroupsCheck = nullptr;
    QCheckBox* m_autoRemoveFinishedCheck = nullptr;
    QCheckBox* m_showTransToolbarCheck = nullptr;
    QCheckBox* m_downloadSortHistoryCheck = nullptr;   ///< downloads: earlier sort columns break ties
    QCheckBox* m_downloadStatusFilterCheck = nullptr;   ///< status filter rows: Transfers, Torrents, Hoster
    QCheckBox* m_torrentStatusFilterCheck = nullptr;
    QCheckBox* m_hosterStatusFilterCheck = nullptr;
    QCheckBox* m_showSpeedGraphCheck = nullptr;
    QSpinBox*  m_speedGraphTimeSpin = nullptr;
    QCheckBox* m_storeSearchesCheck = nullptr;
    QCheckBox* m_showTaskbarProgressCheck = nullptr;
    QCheckBox* m_disableKnownClientListCheck = nullptr;
    QCheckBox* m_disableQueueListCheck = nullptr;
    QCheckBox* m_useAutoCompletionCheck = nullptr;
    QCheckBox* m_useOriginalIconsCheck = nullptr;
    bool m_initialUseOriginalIcons = false;
    QCheckBox* m_systemFileIconsCheck = nullptr;
    int  m_initialColorScheme = 0;   ///< theme shown at load / last sync
    QCheckBox* m_showCountryFlagsCheck = nullptr;
    QComboBox* m_geoIpSourceCombo = nullptr;
    QLabel* m_geoIpAccountLabel = nullptr;
    QLabel* m_geoIpLicenseLabel = nullptr;
    QLabel* m_geoIpInfoLabel = nullptr;
    QLineEdit* m_geoIpAccountEdit = nullptr;
    QLineEdit* m_geoIpLicenseEdit = nullptr;
    QCheckBox* m_geoIpAutoUpdateCheck = nullptr;
    QPushButton* m_geoIpUpdateBtn = nullptr;
    QLabel* m_geoIpStatusLabel = nullptr;
    QComboBox* m_colorSchemeCombo = nullptr;
    QComboBox* m_fontScaleCombo = nullptr;
    QComboBox* m_speedGraphBgCombo = nullptr;
    QPushButton* m_selectFontBtn = nullptr;
    QLabel* m_fontPreviewLabel = nullptr;
    QString m_currentLogFont;

    // Connection page controls
    QSpinBox*  m_capacityDownloadSpin = nullptr;
    QSpinBox*  m_capacityUploadSpin = nullptr;
    QCheckBox* m_downloadLimitCheck = nullptr;
    QCheckBox* m_uploadLimitCheck = nullptr;
    QLabel*    m_downloadLimitLabel = nullptr;
    QLabel*    m_uploadLimitLabel = nullptr;
    QSlider*   m_downloadLimitSlider = nullptr;
    QSlider*   m_uploadLimitSlider = nullptr;
    QCheckBox* m_limitUsenetCheck = nullptr;   // the limits hold these networks too
    QCheckBox* m_limitBtCheck = nullptr;
    QCheckBox* m_limitHosterCheck = nullptr;
    QCheckBox* m_slotRateCheck = nullptr;
    QLabel*    m_slotRateLabel = nullptr;
    QSlider*   m_slotRateSlider = nullptr;
    quint32    m_slotRateAboveGui = 0;   // stored rate above kMaxUploadSlotTargetRateGui, else 0
    QCheckBox* m_underfillSlotsCheck = nullptr;
    QLabel*    m_slotCountLabel = nullptr;
    QSpinBox*  m_tcpPortSpin = nullptr;
    QCheckBox* m_randomPortsCheck = nullptr;
    QSpinBox*  m_randomPortMinSpin = nullptr;
    QSpinBox*  m_randomPortMaxSpin = nullptr;
    QSpinBox*  m_udpPortSpin = nullptr;
    bool       m_udpOff = false;   ///< udpPort 0 in the config file
    QLabel*    m_tcpPortLabel = nullptr;
    QLabel*    m_udpPortLabel = nullptr;
    bool       m_portsJoined = false;
    /// Bitmask for the portMapProtocols pref: 1 = PCP, 2 = NAT-PMP, 4 = UPnP.
    [[nodiscard]] quint32 portMapProtocolMask() const;

    QCheckBox* m_upnpCheck = nullptr;
    QLabel*    m_portMapStatusLabel = nullptr;
    QComboBox* m_bindInterfaceCombo = nullptr;
    QLabel* m_bindHint = nullptr;   ///< fail-closed note, or the no-default-route warning
    QSpinBox*  m_maxSourcesSpin = nullptr;
    QSpinBox*  m_maxConnectionsSpin = nullptr;
    QCheckBox* m_autoConnectCheck = nullptr;
    QCheckBox* m_reconnectCheck = nullptr;
    QCheckBox* m_connCheckerCheck = nullptr;   ///< ext controls: hold networks while offline
    QLineEdit* m_connCheckerUrlEdit = nullptr;
    QLabel*    m_connCheckerHint = nullptr;
    QCheckBox* m_overheadCheck = nullptr;
    QCheckBox* m_kadEnabledCheck = nullptr;
    QCheckBox* m_ed2kEnabledCheck = nullptr;
    QCheckBox* m_ipv6PrivacyAddressCheck = nullptr;

    // Proxy page controls
    QCheckBox*  m_proxyEnableCheck = nullptr;
    QComboBox*  m_proxyTypeCombo = nullptr;
    QLineEdit*  m_proxyHostEdit = nullptr;
    QSpinBox*   m_proxyPortSpin = nullptr;
    QCheckBox*  m_proxyAuthCheck = nullptr;
    QLineEdit*  m_proxyUserEdit = nullptr;
    QLineEdit*  m_proxyPasswordEdit = nullptr;
    QCheckBox*  m_proxyUsenetCheck = nullptr;
    QLabel*     m_proxyDohLabel = nullptr;
    QComboBox*  m_proxyDohCombo = nullptr;
    QPushButton* m_proxyDohRemoveBtn = nullptr;

    // Server page controls
    QSpinBox*  m_deadServerRetriesSpin = nullptr;
    QCheckBox* m_removeDeadServersCheck = nullptr;
    QSpinBox*  m_globalSearchMaxFilesSpin = nullptr;
    QCheckBox* m_autoUpdateServerListCheck = nullptr;
    QPushButton* m_listUrlBtn = nullptr;
    QStringList m_serverListURLs;   ///< serverListURLs, edited in TrackerListDialog
    QCheckBox* m_addServersFromServerCheck = nullptr;
    QCheckBox* m_addServersFromClientsCheck = nullptr;
    QCheckBox* m_smartLowIdCheck = nullptr;
    QCheckBox* m_serverPreferIPv6Check = nullptr;
    QCheckBox* m_reachabilityWatchCheck = nullptr;
    QCheckBox* m_safeServerConnectCheck = nullptr;
    QCheckBox* m_natTraversalCheck = nullptr;
    QCheckBox* m_natDialUnlistedCheck = nullptr;
    QCheckBox* m_autoConnectStaticOnlyCheck = nullptr;
    QCheckBox* m_useServerPrioritiesCheck = nullptr;
    QCheckBox* m_useUserSortedServerListCheck = nullptr;
    QCheckBox* m_manualHighPrioCheck = nullptr;

    // Directories page controls
    QLineEdit* m_incomingDirEdit = nullptr;
    QVBoxLayout* m_tempDirRows = nullptr;   ///< one row per temp folder (MFC: one field, "|")
    QList<QLineEdit*> m_tempDirEdits;
    QHash<const QLineEdit*, QLabel*> m_folderStatus;   ///< incoming and temp fields
    QLabel* m_sharedDirsStatus = nullptr;              ///< shared and category folders not there
    QTimer* m_folderStatusTimer = nullptr;             ///< re-asks while the page shows
    quint64 m_folderStatusCheck = 0;                   ///< newest question; older answers drop
    QTreeView* m_sharedDirsTree = nullptr;
    FolderTreeModel* m_folderTreeModel = nullptr;   ///< the core's folders, read off the GUI thread

    // Files page controls
    QCheckBox* m_addFilesPausedCheck = nullptr;
    QCheckBox* m_saveLoadSourcesCheck = nullptr;
    QCheckBox* m_autoSharedFilesPrioCheck = nullptr;
    QCheckBox* m_autoDownloadPrioCheck = nullptr;
    QCheckBox* m_autoCleanupFilenamesCheck = nullptr;
    QString m_filenameCleanups;   // '|'-separated, edited via editFilenameCleanups()
    QCheckBox* m_transferFullChunksCheck = nullptr;
    QCheckBox* m_previewPrioCheck = nullptr;
    QCheckBox* m_downloadSeekingCheck = nullptr;
    QCheckBox* m_watchClipboardCheck = nullptr;
    QCheckBox* m_knownLinkPopupCheck = nullptr;
    QCheckBox* m_advancedCalcRemainingCheck = nullptr;
    QCheckBox* m_startNextPausedCheck = nullptr;
    QCheckBox* m_preferSameCatCheck = nullptr;
    QCheckBox* m_onlySameCatCheck = nullptr;
    QCheckBox* m_rememberDownloadedCheck = nullptr;
    QCheckBox* m_rememberCancelledCheck = nullptr;
    QCheckBox* m_autoRenameMajorityCheck = nullptr;
    QCheckBox* m_watchSharedDirsCheck = nullptr;
    QSpinBox* m_sharedDirsPollSpin = nullptr;
    QCheckBox* m_seenFileIndexCheck = nullptr;
    QPlainTextEdit* m_archivePasswordsEdit = nullptr;
    QLineEdit* m_skippedShareExtsEdit = nullptr;
    QCheckBox* m_archiveRecursiveCheck = nullptr;
    QPushButton* m_rehashAllBtn = nullptr;
    QLineEdit* m_videoPlayerCmdEdit = nullptr;
    QLineEdit* m_videoPlayerArgsEdit = nullptr;
    QCheckBox* m_previewSkipsGapsCheck = nullptr;   // daemon-side

    // Notifications page controls
    QRadioButton* m_noSoundRadio = nullptr;
    QRadioButton* m_playSoundRadio = nullptr;
    QRadioButton* m_speakRadio = nullptr;
    QButtonGroup* m_soundGroup = nullptr;
    QLineEdit* m_soundFileEdit = nullptr;
    QPushButton* m_soundBrowseBtn = nullptr;
    QPushButton* m_testSoundBtn = nullptr;
    QCheckBox* m_notifyLogCheck = nullptr;
    QCheckBox* m_notifyChatCheck = nullptr;
    QCheckBox* m_notifyChatMsgCheck = nullptr;
    QCheckBox* m_notifyDownloadAddedCheck = nullptr;
    QCheckBox* m_notifyDownloadFinishedCheck = nullptr;
    QCheckBox* m_notifyOpenFinishedCheck = nullptr;
    QCheckBox* m_notifyNewVersionCheck = nullptr;
    QCheckBox* m_notifyUrgentCheck = nullptr;
    QCheckBox* m_emailEnabledCheck = nullptr;
    QPushButton* m_smtpServerBtn = nullptr;
    QLineEdit* m_emailRecipientEdit = nullptr;
    QLineEdit* m_emailSenderEdit = nullptr;

    // IRC page controls
    QLineEdit* m_ircServerEdit = nullptr;
    QLineEdit* m_ircNickEdit = nullptr;
    QCheckBox* m_ircUseChannelFilterCheck = nullptr;
    QLineEdit* m_ircChannelFilterNameEdit = nullptr;
    QSpinBox*  m_ircChannelFilterUsersSpin = nullptr;
    QCheckBox* m_ircUsePerformCheck = nullptr;
    QLineEdit* m_ircPerformEdit = nullptr;
    QTreeWidget* m_ircMiscTree = nullptr;
    /// The line of the IRC option tree that stands for @p key (see kIrcTreeOptions).
    [[nodiscard]] QTreeWidgetItem* ircTreeItem(const char* key) const;

    // Messages and Comments page controls
    QLineEdit* m_messageFilterEdit = nullptr;
    QCheckBox* m_msgFriendsOnlyCheck = nullptr;
    QCheckBox* m_advancedSpamFilterCheck = nullptr;
    QCheckBox* m_requireCaptchaCheck = nullptr;
    QCheckBox* m_showSmileysCheck = nullptr;
    QLineEdit* m_commentFilterEdit = nullptr;
    QCheckBox* m_indicateRatingsCheck = nullptr;
    QCheckBox* m_chatSoundCheck = nullptr;
    QComboBox* m_chatAlertCombo = nullptr;
    QCheckBox* m_chatUnreadBadgeCheck = nullptr;
    QCheckBox* m_chatWebLinksCheck = nullptr;
    QCheckBox* m_chatModStarCheck = nullptr;
    QCheckBox* m_chatRoomPrivateCheck = nullptr;   ///< chatRoomPrivateMessages
    QCheckBox* m_chatRoomMediaCheck = nullptr;
    QCheckBox* m_chatRoomVideosCheck = nullptr;

    // Security page controls
    QPushButton*  m_reloadIPFilterBtn = nullptr;
    QCheckBox*    m_ipFilterEnabledCheck = nullptr;
    QCheckBox*    m_filterServersByIPCheck = nullptr;
    QSpinBox*     m_ipFilterLevelSpin = nullptr;
    QButtonGroup* m_ed3kBrowseGroup = nullptr;   ///< ed3kBrowseAccess
    QCheckBox* m_ed3kBrowseAnonCheck = nullptr;  ///< ed3kBrowseAnon
    QButtonGroup* m_viewSharedGroup = nullptr;
    QCheckBox*    m_cryptLayerRequestedCheck = nullptr;
    QCheckBox*    m_cryptLayerRequiredCheck = nullptr;
    QCheckBox*    m_natTraversalStrictObfuscationCheck = nullptr;
    QCheckBox*    m_cryptLayerDisableCheck = nullptr;
    QCheckBox*    m_useSecureIdentCheck = nullptr;
    QCheckBox*    m_enableSearchResultFilterCheck = nullptr;
    QLineEdit*    m_ipFilterUpdateUrlEdit = nullptr;
    QCheckBox*    m_ipFilterAutoUpdateCheck = nullptr;
    QSpinBox*     m_ipFilterUpdateDaysSpin = nullptr;
    QCheckBox*    m_antiLeecherCheck = nullptr;
    QComboBox*    m_antiLeecherLevelCombo = nullptr;
    QLabel*       m_antiLeecherStatusLabel = nullptr;
    QCheckBox*    m_clientAnalyzerCheck = nullptr;

    // Scheduler page controls
    // -- Usenet page --------------------------------------------------------
    QWidget*      m_usenetExtendedPage = nullptr;   ///< Usenet > Extended, built by createUsenetPage()
    QCheckBox*    m_usenetEnabledCheck = nullptr;
    QCheckBox*    m_usenetSingleCheck = nullptr;   ///< usenetSingleTransfer
    QSpinBox*     m_usenetRetrySpin = nullptr;
    QSpinBox*     m_usenetShareSpin = nullptr;
    QSpinBox*     m_usenetMaxDownSpin = nullptr;
    QCheckBox*    m_usenetPar2Check = nullptr;
    QCheckBox*    m_usenetRenameCheck = nullptr;
    QCheckBox*    m_usenetUnpackCheck = nullptr;
    QCheckBox*    m_usenetDirectUnpackCheck = nullptr;
    QCheckBox*    m_usenetEncryptedPreviewCheck = nullptr;
    QLineEdit*    m_usenetUnpackerEdit = nullptr;
    QComboBox*    m_usenetHealthCombo = nullptr;
    QSpinBox*     m_usenetHealthMinSpin = nullptr;
    QCheckBox*    m_usenetAutoPausedCheck = nullptr;
    QCheckBox*    m_usenetSelectedFileOnlyCheck = nullptr;
    QLineEdit*    m_usenetWatchDirEdit = nullptr;
    QPushButton*  m_usenetWatchDirBrowse = nullptr;
    QLineEdit*    m_usenetDownloadDirEdit = nullptr;   ///< usenetDownloadDir
    QPushButton*  m_usenetDownloadDirBrowse = nullptr;
    QCheckBox*    m_associateNzbCheck = nullptr;
    QCheckBox*    m_associateTorrentCheck = nullptr;
    QCheckBox*    m_associateEd2kCheck = nullptr;   // macOS only
    QCheckBox*    m_portableCheck = nullptr;  // not on macOS
    QCheckBox*    m_addLinksDirectCheck = nullptr;
    gui::FileAssociation::FileTypes m_claimedTypes;  // the file type boxes as loaded: switched on and ours now
    QCheckBox*    m_usenetCleanupCheck = nullptr;
    QCheckBox*    m_usenetSfvCheck = nullptr;
    QCheckBox*    m_usenetDirectCheck = nullptr;   ///< usenetDirect
    QCheckBox*    m_usenetShareCheck = nullptr;   ///< usenetShareFiles
    QCheckBox*    m_usenetDeobfuscateCheck = nullptr;
    QSpinBox*     m_usenetPropagationSpin = nullptr;
    QComboBox*    m_usenetEpisodeDupesCombo = nullptr;
    QComboBox*    m_usenetUnrepairableCombo = nullptr;
    QComboBox*    m_usenetUnwantedCombo = nullptr;
    QLineEdit*    m_usenetUnwantedEdit = nullptr;
    QTreeWidget*  m_usenetServerTable = nullptr;
    QPushButton*  m_usenetAddBtn = nullptr;
    QPushButton*  m_usenetRemoveBtn = nullptr;
    QPushButton*  m_usenetTestBtn = nullptr;
    QLineEdit*    m_usenetNameEdit = nullptr;
    QLineEdit*    m_usenetHostEdit = nullptr;
    QSpinBox*     m_usenetPortSpin = nullptr;
    QComboBox*    m_usenetTlsCombo = nullptr;
    QComboBox*    m_usenetCertCombo = nullptr;
    QLineEdit*    m_usenetUserEdit = nullptr;
    QLineEdit*    m_usenetPassEdit = nullptr;
    QSpinBox*     m_usenetLevelSpin = nullptr;
    QSpinBox*     m_usenetConnSpin = nullptr;
    QSpinBox*     m_usenetRetentionSpin = nullptr;
    QSpinBox*     m_usenetGroupSpin = nullptr;
    QCheckBox*    m_usenetEntryEnabledCheck = nullptr;
    QCheckBox*    m_usenetOptionalCheck = nullptr;
    QCheckBox*    m_usenetJoinGroupCheck = nullptr;
    QComboBox*    m_usenetQuotaKindCombo = nullptr;
    QDoubleSpinBox* m_usenetQuotaSpin = nullptr;
    QSpinBox*     m_usenetQuotaDaySpin = nullptr;
    QCheckBox*    m_usenetQuotaFallThroughCheck = nullptr;
    QLabel*       m_usenetUsageLabel = nullptr;
    QPushButton*  m_usenetUsageEditBtn = nullptr;
    QLabel*       m_usenetTestResult = nullptr;

    // -- BitTorrent page ----------------------------------------------------
    QCheckBox*      m_btEnabledCheck = nullptr;
    QCheckBox*      m_btSingleCheck = nullptr;   ///< btSingleTransfer
    QCheckBox*      m_btPeersCheck = nullptr;    ///< btPeersInTransfers
    QSpinBox*       m_btPortSpin = nullptr;
    QLineEdit*      m_btDownloadDirEdit = nullptr;
    QCheckBox*      m_btStopAfterMetadataCheck = nullptr;
    QCheckBox*      m_btSelectedFileOnlyCheck = nullptr;
    QLabel*         m_btDefaultTrackersLabel = nullptr;
    QLineEdit*      m_btWatchDirEdit = nullptr;
    QStringList     m_btDefaultTrackers;   ///< btDefaultTrackers, edited in TrackerListDialog
    QButtonGroup*   m_btShareGroup = nullptr;   ///< btShareMode: ids 0 none, 1 public, 2 all
    QPushButton*    m_btDownloadDirBrowse = nullptr;
    QSpinBox*       m_btMaxDownSpin = nullptr;
    QSpinBox*       m_btMaxUpSpin = nullptr;
    QCheckBox*      m_btDhtCheck = nullptr;
    QCheckBox*      m_btLsdCheck = nullptr;
    QCheckBox*      m_btPexCheck = nullptr;
    QCheckBox*      m_btAnnounceToAllCheck = nullptr;
    BtI2pPage*      m_btI2pPage = nullptr;
    BtSecurityPage* m_btSecurityPage = nullptr;
    QButtonGroup*   m_btEncryptionGroup = nullptr; // id = btEncryption
    QSpinBox*       m_btMaxActiveDownSpin = nullptr;
    QSpinBox*       m_btMaxActiveSeedSpin = nullptr;
    QDoubleSpinBox* m_btSeedRatioSpin = nullptr;
    QSpinBox*       m_btSeedTimeSpin = nullptr;
    QSpinBox*       m_btSeedMinSeedsSpin = nullptr;
    QPushButton*    m_btRandomPortBtn = nullptr;
    QCheckBox*      m_btPortMappingCheck = nullptr;
    QSpinBox*       m_btMaxConnSpin = nullptr;
    QSpinBox*       m_btMaxConnPerTorrentSpin = nullptr;
    QSpinBox*       m_btMaxUploadsSpin = nullptr;
    QSpinBox*       m_btMaxUploadsPerTorrentSpin = nullptr;
    QSpinBox*       m_btDownShareSpin = nullptr;
    QSpinBox*       m_btUpShareSpin = nullptr;
    QLabel*         m_btGlobalLimitsLabel = nullptr;

    /// Working copy of the server list. `password` is only set on an entry the
    /// user actually retyped; every other entry is sent without the field so the
    /// daemon keeps what it has.
    QList<QCborMap> m_newsServers;
    QList<QCborMap> m_storedNewsServers;   ///< as the core has them, secrets as flags only
    int m_currentNewsServer = -1;
    QHash<QString, QString> m_newsServerCountries;   ///< host -> cc, from LookupHostCountries
    QSet<QString> m_newsServerLookups;               ///< hosts with a lookup in flight

    // Indexers page
    QTreeWidget*  m_indexerTable = nullptr;
    QPushButton* m_indexerAddBtn = nullptr;
    QPushButton* m_indexerRemoveBtn = nullptr;
    QPushButton* m_indexerTestBtn = nullptr;
    QLabel* m_indexerTestResult = nullptr;
    QCheckBox* m_indexerEntryEnabledCheck = nullptr;
    QLineEdit* m_indexerNameEdit = nullptr;
    QLineEdit* m_indexerUrlEdit = nullptr;
    QLineEdit* m_indexerApiKeyEdit = nullptr;
    QComboBox* m_indexerKindCombo = nullptr;
    QSpinBox* m_indexerLimitSpin = nullptr;
    QSpinBox* m_indexerPagesSpin = nullptr;
    QSpinBox* m_indexerTimeoutSpin = nullptr;
    QSpinBox* m_indexerCapsRefreshSpin = nullptr;
    QCheckBox* m_usenetRetryOtherNzbCheck = nullptr;

    QList<QCborMap> m_indexers;
    QList<QCborMap> m_storedIndexers;   ///< as the core has them
    int m_currentIndexer = -1;

    // Feeds page
    QCheckBox* m_feedEnhanceCheck = nullptr;     ///< indexerEnhanceFeed
    QCheckBox* m_feedFileLinksCheck = nullptr;   ///< indexerFeedFileLinks
    QTreeWidget* m_feedTable = nullptr;
    QPushButton* m_feedAddBtn = nullptr;
    QPushButton* m_feedRemoveBtn = nullptr;
    QPushButton* m_feedCheckBtn = nullptr;
    QPushButton* m_feedShowBtn = nullptr;
    QComboBox* m_feedActionCombo = nullptr;   ///< 0 download, 1 list only
    QSpinBox* m_feedHistorySpin = nullptr;
    QLabel* m_feedStatusLabel = nullptr;
    QCheckBox* m_feedEnabledCheck = nullptr;
    QLineEdit* m_feedNameEdit = nullptr;
    QComboBox* m_feedKindCombo = nullptr;
    QLineEdit* m_feedQueryEdit = nullptr;
    QLineEdit* m_feedCategoriesEdit = nullptr;
    QLineEdit* m_feedIndexersEdit = nullptr;
    QLineEdit* m_feedUrlEdit = nullptr;
    QComboBox* m_feedNetworkCombo = nullptr;
    QLineEdit* m_feedAcceptEdit = nullptr;
    QLineEdit* m_feedRejectEdit = nullptr;
    QSpinBox* m_feedMinSizeSpin = nullptr;
    QSpinBox* m_feedMaxSizeSpin = nullptr;
    QSpinBox* m_feedMaxAgeSpin = nullptr;
    QSpinBox* m_feedIntervalSpin = nullptr;
    QCheckBox* m_feedGrabExistingCheck = nullptr;
    QComboBox* m_feedDownloadCategoryCombo = nullptr;

    QList<QCborMap> m_feeds;
    int m_currentFeed = -1;

    QCheckBox*    m_schedEnabledCheck = nullptr;
    QTreeWidget*  m_schedTable = nullptr;
    QPushButton*  m_schedRemoveBtn = nullptr;
    QPushButton*  m_schedNewBtn = nullptr;
    QCheckBox*    m_schedEntryEnabledCheck = nullptr;
    QLineEdit*    m_schedTitleEdit = nullptr;
    QComboBox*    m_schedDayCombo = nullptr;
    QTimeEdit*    m_schedStartTime = nullptr;
    QTimeEdit*    m_schedEndTime = nullptr;
    QCheckBox*    m_schedNoEndTimeCheck = nullptr;
    QTreeWidget*  m_schedActionsTable = nullptr;
    QPushButton*  m_schedApplyBtn = nullptr;

    struct SchedUiEntry {
        QString title;
        time_t startTime = 0;
        time_t endTime = 0;
        int day = 0;
        bool enabled = false;
        struct Action {
            int type = 0;
            QString value;
            bool operator==(const Action&) const = default;
        };
        std::vector<Action> actions;
        bool operator==(const SchedUiEntry&) const = default;
    };
    std::vector<SchedUiEntry> m_schedEntries;
    int m_schedSelectedIndex = -1;

    /// The lists that travel over their own opcodes
    struct CoreLists {
        bool scheduler = false;
        std::vector<SchedUiEntry> schedules;
        QList<QCborMap> newsServers;
        QList<QCborMap> indexers;
        QList<QCborMap> feeds;
        bool operator==(const CoreLists&) const = default;
    };
    [[nodiscard]] CoreLists coreLists();   ///< as shown, open rows included
    CoreLists m_savedLists;                ///< as last loaded or stored
    // A list the core never sent is not saved either: it would wipe the core's
    bool m_schedulesLoaded = false;
    bool m_newsServersLoaded = false;
    bool m_indexersLoaded = false;
    bool m_feedsLoaded = false;

    // Statistics page controls
    QSlider*     m_statsGraphUpdateSlider = nullptr;
    QLabel*      m_statsGraphUpdateLabel = nullptr;
    QSlider*     m_statsAvgTimeSlider = nullptr;
    QLabel*      m_statsAvgTimeLabel = nullptr;
    QComboBox*   m_statsColorSelector = nullptr;
    QPushButton* m_statsColorBtn = nullptr;
    QCheckBox*   m_statsFillGraphsCheck = nullptr;
    QSpinBox*    m_statsYScaleSpin = nullptr;
    QComboBox*   m_statsRatioCombo = nullptr;
    QSlider*     m_statsTreeUpdateSlider = nullptr;
    QLabel*      m_statsTreeUpdateLabel = nullptr;
    /// Working copy of the graph palette; committed to theUiState on Apply.
    std::array<QColor, UiState::kStatsColorCount> m_statsColors;
    StatisticsPanel* m_statsPanel = nullptr;

    // Extended page controls
    QSpinBox*     m_maxConPerFiveSpin = nullptr;
    QSpinBox*     m_maxHalfOpenSpin = nullptr;
    QSpinBox*     m_maxServedBuddiesSpin = nullptr;
    QSpinBox*     m_serverKeepAliveSpin = nullptr;
    QList<std::pair<int, QCheckBox*>> m_searchMethodChecks;   ///< SearchType value → box
    QSpinBox*     m_minFreeDiskSpaceSpin = nullptr;
    QCheckBox*    m_useCreditSystemCheck = nullptr;
    QCheckBox*    m_rememberUploadQueueCheck = nullptr;
    QCheckBox*    m_filterLANIPsCheck = nullptr;
    QCheckBox*    m_a4afSaveCpuCheck = nullptr;
    QCheckBox*    m_disableEd2kCheck = nullptr;
    QCheckBox*    m_disableArchPreviewCheck = nullptr;
    QCheckBox*    m_showExtControlsCheck = nullptr;
    QLineEdit*    m_ed2kHostnameEdit = nullptr;
    QCheckBox*    m_ed2kLinkAdvertiseIPv6Check = nullptr;
    QCheckBox*    m_checkDiskspaceCheck = nullptr;
    QCheckBox*    m_logToDiskCoreCheck = nullptr;
    QCheckBox*    m_logToDiskGuiCheck = nullptr;
    QCheckBox*    m_verboseCheck = nullptr;
    QCheckBox*    m_logSourceExchangeCheck = nullptr;
    QCheckBox*    m_serverVerboseCheck = nullptr;
    QCheckBox*    m_btVerboseCheck = nullptr;
    QCheckBox*    m_btPeerConnectCheck = nullptr;
    QCheckBox*    m_hosterVerboseCheck = nullptr;
    QCheckBox*    m_ed3kVerboseCheck = nullptr;
    QCheckBox*    m_usenetVerboseCheck = nullptr;
    QCheckBox*    m_sharedFilesVerboseCheck = nullptr;
    QCheckBox*    m_ussVerboseCheck = nullptr;
    QCheckBox*    m_logBannedClientsCheck = nullptr;
    QCheckBox*    m_logRatingDescCheck = nullptr;
    QCheckBox*    m_logSecureIdentCheck = nullptr;
    QCheckBox*    m_logFilteredIPsCheck = nullptr;
    QCheckBox*    m_logFileSavingCheck = nullptr;
    QCheckBox*    m_logA4AFCheck = nullptr;
    QCheckBox*    m_logUlDlEventsCheck = nullptr;
    QCheckBox*    m_logRawSocketPacketsCheck = nullptr;
    QCheckBox*    m_logMemoryUsageCheck = nullptr;
    QCheckBox*    m_logWebServerCheck = nullptr;
    QCheckBox*    m_logPublicIPCheck = nullptr;
    QCheckBox*    m_logFakeCheckSharedCheck = nullptr;
    QCheckBox*    m_enableIpcLogCheck = nullptr;
    QCheckBox*    m_showUsenetLogCheck = nullptr;
    QCheckBox*    m_startCoreWithConsoleCheck = nullptr;
    QCheckBox*    m_closeUPnPCheck = nullptr;
    QCheckBox*    m_portMapPcpCheck = nullptr;
    QCheckBox*    m_portMapNatPmpCheck = nullptr;
    QCheckBox*    m_portMapUPnPCheck = nullptr;
    QCheckBox*    m_portMapIPv6Check = nullptr;
    QSpinBox*     m_portMapLeaseSpin = nullptr;
    QSpinBox* m_hashingDiskLoadSpin = nullptr;
    QButtonGroup* m_commitFilesGroup = nullptr;
    QButtonGroup* m_extractMetaDataGroup = nullptr;
    QSlider*      m_fileBufferSlider = nullptr;
    QSlider*      m_queueSizeSlider = nullptr;
    QLabel*       m_fileBufferLabel = nullptr;
    QLabel*       m_queueSizeLabel = nullptr;
    QPushButton*  m_openPrefsFileBtn = nullptr;
    QPushButton*  m_reloadPrefsFileBtn = nullptr;

    // USS (Upload SpeedSense) controls
    QCheckBox*    m_dynUpEnabledCheck = nullptr;
    QSpinBox*     m_dynUpMinUploadSpin = nullptr;
    QSpinBox*     m_dynUpPingToleranceSpin = nullptr;
    QSpinBox*     m_dynUpPingToleranceMsSpin = nullptr;
    QRadioButton* m_dynUpRadioPercent = nullptr;
    QRadioButton* m_dynUpRadioMs = nullptr;
    QSpinBox*     m_dynUpGoingUpSpin = nullptr;
    QSpinBox*     m_dynUpGoingDownSpin = nullptr;
    QSpinBox*     m_dynUpNumPingsSpin = nullptr;

    QCheckBox*    m_allocFullFileCheck = nullptr;
#ifdef Q_OS_WIN
    // Windows-only Extended page controls
    QCheckBox*    m_sparsePartFilesCheck = nullptr;
    QCheckBox*    m_resolveShellLinksCheck = nullptr;
    QButtonGroup* m_multiUserSharingGroup = nullptr;
#endif

    // Web Interface page controls
    QCheckBox*    m_webEnabledCheck = nullptr;
    QCheckBox*    m_webRestApiCheck = nullptr;
    QCheckBox*    m_webMcpCheck = nullptr;
    QCheckBox*    m_webMcpReadOnlyCheck = nullptr;
    QCheckBox*    m_webPlaygroundCheck = nullptr;
    QCheckBox*    m_webGzipCheck = nullptr;
    QCheckBox*    m_webUPnPCheck = nullptr;
    QSpinBox*     m_webPortSpin = nullptr;
    QLineEdit*    m_webTemplateEdit = nullptr;
    QPushButton*  m_webTemplateBrowseBtn = nullptr;
    QPushButton*  m_webTemplateReloadBtn = nullptr;
    QSpinBox*     m_webSessionTimeoutSpin = nullptr;
    QCheckBox*    m_webHttpsCheck = nullptr;
    QPushButton*  m_webCreateCertBtn = nullptr;
    QPointer<QProcess> m_webCertProcess;   ///< openssl makes the key; none: not running
    QLineEdit*    m_webCertEdit = nullptr;
    QPushButton*  m_webCertBrowseBtn = nullptr;
    QLineEdit*    m_webKeyEdit = nullptr;
    QPushButton*  m_webKeyBrowseBtn = nullptr;
    QLineEdit*    m_webApiKeyEdit = nullptr;
    QComboBox*    m_webListenCombo = nullptr;
    QLineEdit*    m_webAdminPasswordEdit = nullptr;
    QCheckBox*    m_webAdminHiLevCheck = nullptr;
    QCheckBox*    m_webGuestEnabledCheck = nullptr;
    QLineEdit*    m_webGuestPasswordEdit = nullptr;

    // SMTP dialog state (not persisted as controls, stored transiently)
    QString m_smtpServer;
    int m_smtpPort = 25;
    int m_smtpAuth = 0;
    int m_smtpSecurity = 0;   ///< SmtpSecurity
    QString m_smtpUser;
    QString m_smtpPassword;
    /// Single transfer mode boxes: usable only while ed3k and their network are ticked.
    void updateSingleTransferChecks();
};

} // namespace eMule
