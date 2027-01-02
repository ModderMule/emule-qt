#pragma once

/// @file MainWindow.h
/// @brief Main application window with toolbar navigation and status bar.
///
/// Replicates the MFC eMule main window layout: large icon toolbar at the top
/// for switching between tab pages (Kad, Servers, Transfers, etc.),
/// a stacked widget holding the page content, and a status bar at the bottom.

#include "app/CoreStartWatch.h"
#include "app/SkinEngine.h"
#include "app/ToolbarSkin.h"
#include "app/ToolbarButtons.h"
#include "app/UiState.h"

#include "dialogs/AddEd3kFolderDialog.h"
#include "utils/Ed2kLinkImporter.h"

#include <QCborMap>
#include <QCloseEvent>
#include <QElapsedTimer>
#include <QSet>
#include <QMainWindow>
#include <QMap>
#include <QMessageBox>
#include <QWidget>
#include <QPainter>
#include <QPointer>
#include <QMouseEvent>
#include <QSystemTrayIcon>

#include <functional>
#include <memory>

class QAction;
class QActionGroup;
class QLabel;
class QMenu;
class QMimeData;
class QSoundEffect;
class QStackedWidget;
class QTimer;
class QToolBar;

namespace eMule {

#ifdef Q_OS_WIN
class MiniMuleWidget;
#endif

namespace Ipc { class IpcMessage; }

class FirstStartWizard;
class IpcClient;
class IrcPanel;
class SpeedGraph;
class SpeedLimitPopup;
class ToolbarButtonSizer;
class TrayMenuManager;
class VersionChecker;
class SkinBrowserDialog;
class SkinInstaller;
class ClickNLoadServer;
class KadPanel;
class MessagesPanel;
class SearchPanel;
class ServerPanel;
class SharedFilesPanel;
class StatisticsPanel;
class TaskbarProgress;
class TorrentPanel;
class HosterPanel;
class TransferPanel;
class UsenetPanel;

/// Small status bar widget showing a world globe with two arrows:
/// left arrow = eD2K status, right arrow = Kad status.
/// Colors: red = disconnected, yellow = firewalled, green = open/connected,
/// blue (Kad only, not MFC) = firewalled without a buddy.
class ConnectionStatusWidget : public QWidget {
    Q_OBJECT

public:
    enum State { Disconnected, Firewalled, Connected, NoBuddy };

    explicit ConnectionStatusWidget(QWidget* parent = nullptr);

    void setEd2kState(State s);
    void setKadState(State s);

    static QColor colorForState(State s);

    [[nodiscard]] QSize sizeHint() const override { return {16, 16}; }
    [[nodiscard]] QSize minimumSizeHint() const override { return {16, 16}; }

signals:
    void doubleClicked();

protected:
    void paintEvent(QPaintEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;

private:
    State m_ed2kState = Disconnected;
    State m_kadState  = Disconnected;
};

/// ed3k globe/donkey icon with one state arrow, same colours as the eD2K/Kad one.
class Ed3kStatusIcon : public QWidget {
    Q_OBJECT

public:
    explicit Ed3kStatusIcon(QWidget* parent = nullptr);

    void setState(ConnectionStatusWidget::State s);
    void refreshSkin() { m_base = {}; update(); }

    [[nodiscard]] QSize sizeHint() const override { return {16, 16}; }
    [[nodiscard]] QSize minimumSizeHint() const override { return {16, 16}; }

signals:
    void doubleClicked();

protected:
    void paintEvent(QPaintEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;

private:
    ConnectionStatusWidget::State m_state = ConnectionStatusWidget::Disconnected;
    QPixmap m_base;   ///< cached Ed3k.ico at widget size
};

/// Main application window matching the MFC eMule look & feel.
class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    /// Tab indices matching toolbar button order.
    enum Tab {
        TabKad = 0,
        TabServers,
        TabTransfers,
        TabSearch,
        TabSharedFiles,
        TabMessages,
        TabIRC,
        TabStatistics,
        // Appended, never inserted: kAllButtons stores tabIndex as a literal and
        // setupPages() adds pages positionally, so a new page anywhere but the
        // end silently renumbers both.
        TabUsenet,
        TabTorrents,    // no page without EMULE_HAVE_BITTORRENT; kept so ids stay put
        TabHoster,      // no page without EMULE_HAVE_HOSTER_JD
        TabCount
    };

    void switchToTab(Tab tab);

    /// Usenet / Torrents / Hoster buttons follow usenetEnabled / btEnabled / hosterDownloadsOn;
    /// a hidden current tab falls back to Transfers. After a toolbar rebuild and a prefs change.
    void applyFeatureTabs();
    /// applyFeatureTabs() plus what else follows a network switch. After Options and
    /// once the core's values arrive.
    void applyFeatureSwitches();
    /// Toolbar, panels, title and status bar follow the display options. After Options and
    /// once the core's values arrive.
    void applyDisplayPrefs();
    /// A torrent or magnet arrived: true while btEnabled, else says so and offers Options
    [[nodiscard]] bool requireBitTorrent();
    /// An NZB (file, URL, drop) arrived: true while usenetEnabled, else says so and offers Options
    [[nodiscard]] bool requireUsenet();
    /// A link container (.dlc) arrived: true while hosterDownloadsOn, else says so and offers Options
    [[nodiscard]] bool requireHoster();

    /// Open the Options dialog, optionally at a specific page index.
    void showOptionsDialog(int page = -1);
    /// Options asked for from outside the window (tray, MiniMule, speed pop-up): the app
    /// and its window come to the front first, else macOS only bounces the Dock icon.
    void showOptionsFromOutside(int page = -1);
    /// Status bar speed icon tooltip: the limits in force
    void updateSpeedLimitTip();

    /// Set the IPC client (needed for Options dialog).
    void setIpcClient(IpcClient* ipc);

    /// Whether the first start wizard may open by itself. Off for --screenshot runs.
    void setFirstStartWizardAllowed(bool allowed) { m_firstStartWizardAllowed = allowed; }

    /// The connected client, or null when IPC is disabled. Exposed so
    /// --screenshot can open the Options dialog against a live daemon; without
    /// it every daemon-owned list — news servers, indexers — shoots empty.
    [[nodiscard]] IpcClient* ipcClient() const { return m_ipc; }

    [[nodiscard]] bool isEd2kConnected() const { return m_ed2kConnected; }
    [[nodiscard]] bool isKadConnected() const { return m_kadConnected; }

    [[nodiscard]] KadPanel* kadPanel() const { return m_kadPanel; }
    [[nodiscard]] ServerPanel* serverPanel() const { return m_serverPanel; }
    [[nodiscard]] TransferPanel* transferPanel() const { return m_transferPanel; }
    /// For AddEd3kFolderDialog: the categories of Transfers, which shows once it is taken.
    [[nodiscard]] AddEd3kFolderDialog::Context ed3kFolderContext();
    [[nodiscard]] SearchPanel* searchPanel() const { return m_searchPanel; }
    [[nodiscard]] SharedFilesPanel* sharedFilesPanel() const { return m_sharedFilesPanel; }
    [[nodiscard]] MessagesPanel* messagesPanel() const { return m_messagesPanel; }
    [[nodiscard]] IrcPanel* ircPanel() const { return m_ircPanel; }
    [[nodiscard]] StatisticsPanel* statisticsPanel() const { return m_statsPanel; }
    [[nodiscard]] UsenetPanel* usenetPanel() const { return m_usenetPanel; }
    /// nullptr in a build without EMULE_HAVE_BITTORRENT: no Torrents tab
    [[nodiscard]] TorrentPanel* torrentPanel() const { return m_torrentPanel; }
    /// Null without EMULE_HAVE_HOSTER_JD.
    [[nodiscard]] HosterPanel* hosterPanel() const { return m_hosterPanel; }

    /// Hand the daemon's stream token to everything that builds a URL from it.
    /// One entry point rather than four: the token arrives with every stats
    /// reply, and a panel added later must not need a second wiring site.
    void setStreamToken(const QString& token);

    /// Update the eD2K status label in the footer. \p firewalled is the combined
    /// ed2k+kad state (tray icon), \p lowID the per-network eD2K LowID (label colour).
    void setEd2kStatus(bool connected, bool connecting, bool firewalled, bool lowID);
    /// The connected server, for the eD2K pane's tooltip. Call before setEd2kStatus().
    void setEd2kServer(const QString& name, qint64 users);
    /// Upload SpeedSense pane (MFC SBarUSS): hidden while the option is off.
    /// @p state as eMule::UssState: 1 preparing, 2 waiting, 3 error, 4 active.
    void setUssStatus(bool enabled, int state, qint64 limitBytes, qint64 latencyMs,
                      qint64 lowestMs, bool msTolerance);

    /// The daemon's selected network interface is missing: nothing can connect.
    /// Shown in place of "Disconnected", with @p reason as the tooltip. Call before
    /// setEd2kStatus(), which redraws the label.
    void setNetworkBlocked(bool blocked, const QString& reason);
    /// The core's bindAddress holds for this process too, unless the core runs elsewhere.
    void updateBindScope();
    /// Connection checker (#115): internet down, the daemon holds eD2K.
    void setConnectionOffline(bool offline, const QString& reason);

    /// Update the Kad status label in the footer.
    void setKadStatus(bool running, bool kadConnected, bool firewalled,
                      bool firewalledVerified = false, bool buddyMissing = false);

    /// The eD2K ports of a server or Kad push (listenTcpPort / listenUdpPort) and whether it
    /// proves them open: a change of open ports brings the Low ID hint back.
    void noteEd2kPorts(const QCborMap& info, bool open);

    /// The ed3k label next to Kad's (GetEd3kStatus / PushEd3kStatus map). Hidden while
    /// the node does not run: ed3k is opt-in and has no MFC original.
    void setEd3kStatus(const QCborMap& status);

    /// The connected server answers "related::" searches (MFC CanSearchRelatedFiles).
    void setRelatedSearchSupported(bool supported);

    /// First show with "Start minimized": in the tray when minimizing goes there,
    /// otherwise minimized. @p maximized is the state the first restore returns to.
    void startMinimized(bool maximized);

    /// Bring the window back from the tray or the taskbar in the state it was left
    /// in (normal, maximized, fullscreen), raised and active.
    /// @param activationToken Wayland xdg-activation token of the launch that asked
    ///        (a second start from the dock); empty: none
    void restoreWindow(const QString& activationToken = {});
    /// Pin the main window above other apps' windows (saved in uistate.yml)
    void setAlwaysOnTop(bool on);
    /// Pin in force: saved choice, ext controls on, platform can pin (not Wayland)
    [[nodiscard]] static bool alwaysOnTopEffective();
    /// Click'n'Load listens while its switch (Options) and hoster downloads are on.
    void updateClickNLoad();

    /// Update the Users/Files label in the footer with Kad network estimates.
    /// MFC status bar counts: eD2K working servers and Kad estimate
    void setNetworkStats(quint32 ed2kUsers, quint32 ed2kFiles, quint32 kadUsers, quint32 kadFiles);

    /// Update the Up/Down rate labels in the status bar (values in KB/s).
    void updateTransferRates(double upKBs, double downKBs,
                             double upOverheadKBs, double downOverheadKBs);

    /// GetStats' sessionTotals: per-network {down, up} bytes this session (#223)
    void setSessionTotals(const QCborMap& totals);

    /// Replace the free-text message on the left of the status bar; it goes after
    /// Preferences::statusMessageSecs, each call starts that time anew.
    void setStatusMessage(const QString& text);

    /// Show a system tray notification popup (with optional sound).
    void showNotification(const QString& title, const QString& message);
    /// The same with the sound given instead of read from the preferences; an
    /// empty @p soundFile is silent.
    void showNotification(const QString& title, const QString& message, const QString& soundFile);
    /// The same with what a click on the pop-up does; empty restores the window
    /// (MFC OnTaskbarNotifierClicked).
    void showNotification(const QString& title, const QString& message,
                          std::function<void()> onClick);

    /// Update MiniMule popup stats (called from rate polling timer).
    void updateMiniMule(int completedCount, qint64 freeBytes);

    /// GetStats "saveFolderSpace": free space per network's save folder (#165).
    /// Empty (core gone) hides the status bar read-out.
    void setSaveFolderSpace(const QCborMap& space);

    /// Overall download progress on the taskbar button / Dock / launcher (MFC
    /// UpdateStatusBarProgress). Totals are over the whole download queue.
    void updateTaskbarProgress(qint64 totalSize, qint64 totalDone,
                               qint64 transferring, qint64 errors);
    /// Hide it, e.g. when the core connection is lost.
    void clearTaskbarProgress();

    /// Close and quit — the tray menu's Exit and Cmd+Q. promptOnExit still asks.
    void forceQuit();

    /// Quitting on a signal (SIGTERM, SIGINT, SIGHUP): no Confirm Exit box. A box
    /// left open then gets a second terminate from inside its modal loop, which
    /// crashes AppKit on macOS.
    static void quitWithoutPrompt();
    /// Exit confirmed (close accepted): the quit is on its way, the window stays closed.
    /// A later close (Qt closing all windows at the final quit) asks no second time.
    [[nodiscard]] static bool exitConfirmed();

    /// The core is not coming up: say which way, and offer Retry / Open Log / Quit.
    /// Never blocks. Problem::None takes the box down again.
    void showCoreStartProblem(eMule::CoreStartWatch::Problem problem);

    /// A log line worth a tray pop-up. At most one every few seconds: a core in
    /// trouble logs warnings by the hundred, and a balloon each froze the window.
    void notifyLogEntry(const QString& text);

    /// Run a version check. \p manual reports the "up to date" and "check failed"
    /// outcomes too, which the automatic background check stays silent about, and
    /// ignores both the versionCheckEnabled setting and the interval.
    void checkForUpdates(bool manual);

    /// Start the automatic check: one now if due, then hourly. Idempotent, so the
    /// IPC connected handler can call it again on every reconnect.
    void startVersionChecks();

    /// The core was updated and left this GUI behind (remote, other folder): say so,
    /// once per core version. No request to anyone.
    void checkCoreVersion();

    /// newerPeersNotice: no request to anyone, reads the core's ed3k routing table.
    void checkPeerVersions();

signals:
    /// "Retry" in the box showCoreStartProblem() puts up.
    void coreRetryRequested();
    /// Reconnect icon in the status bar double-clicked: the connect dialog (address, port, token).
    void coreConnectRequested();
    /// Dropped on the window: a link (or lines of eD2K links) / an .emulecollection file.
    /// For ExternalLinkHandler, as a clicked link or a double-clicked file.
    void linkDropped(const QString& link);
    /// Clicked in the Network Information window
    void linkActivated(const QString& link);
    void fileDropped(const QString& path);

protected:
    void closeEvent(QCloseEvent* event) override;
    /// Minimize-to-tray lives here. Closing hides to the tray only with closeToTray (off, as MFC).
    void changeEvent(QEvent* event) override;
    /// Wayland: hooks the QWindow minimize request (see onWaylandWindowStateChanged)
    void showEvent(QShowEvent* event) override;

    // A .nzb dropped anywhere on the window switches to the Usenet tab and is
    // queued there. A .torrent drop goes to the Torrents tab the same way, a
    // .dlc/.rsdf/.ccf to the Hoster tab. Links and collections: linkDropped/fileDropped.
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dropEvent(QDropEvent* event) override;
    bool eventFilter(QObject* obj, QEvent* event) override;
#ifdef Q_OS_WIN
    bool nativeEvent(const QByteArray& eventType, void* message, qintptr* result) override;
#endif

private slots:
    void onToolbarAction(QAction* action);
    void onConnectToggle();
    /// eD2K server, Kad and ed3k; @p torrents: DHT and trackers too (toolbar, tray).
    void toggleNetworks(bool torrents);
    void onTrayIconClicked(QSystemTrayIcon::ActivationReason reason);
    void onOptionsClicked();
    void showNetworkInfo();
    void showEd3kNetworkInfo();
    void onClipboardChanged();
    /// http(s) hoster links in the clipboard (ed3kHosterClipboard): the Hoster tab crawls them
    void checkHosterClipboard(const QString& text);
    void buildToolsMenu();
    void onOpenIncomingFolder();
    void onOpenDownloadsFolderInBrowser();
    void onOpenWebUi();
    void onImportDownloads();
    /// serverlist / nodeslist / search / server links (MFC ProcessED2KLink).
    void handleOtherEd2kLinks(const Ed2kLinkImporter::OtherLinks& links, QWidget* parent);
    void onFirstTimeWizard();
    void maybeShowFirstStartWizard();
    void onIPFilter();
    /// Tools › Backup Config (#268): the core copies its config folder to a folder picked
    void onBackupConfig();
    /// Tools › Backup Config into @p dir; asks first where others could read the copy.
    void requestConfigBackup(const QString& dir, bool allowReadable);
    /// Tools › Restore Config (#371): picks a backup folder on the core's disk, shows what is in it
    void onRestoreConfig();
    void confirmConfigRestore(const QCborMap& info);
    void requestConfigRestore(const QString& folder);
    /// The core is back after a restore: what its start did
    void showRestoreResult();
    void onPasteLinks();
    void onSchedulerToggle();
    void onToolbarContextMenu(const QPoint& pos);
    void onSubmitBugReport();
    void onClientSharedFilesReceived(const eMule::Ipc::IpcMessage& msg);
    void onCoreLinkChanged();
    void raiseBlockingDialog();

private:
    /// Push alwaysOnTopEffective() to the window; no-op when unchanged
    void applyAlwaysOnTop();
    /// Give @p w the pin too (or take back one we gave), so it isn't hidden behind us
    static void liftAbovePinned(QWidget* w, bool on);
    void updateNetworkStatsLabel();
    /// Status bar text for the load stage the core reports.
    [[nodiscard]] QString coreLoadingText() const;
    void rebuildToolbar();
    /// Ctrl+Tab / Ctrl+Shift+Tab: next / previous window button in toolbar order
    /// (MFC CemuleDlg::GetNextWindowToolbarButton, EmuleDlg.cpp:2975).
    void cycleTab(int direction);
    /// Tab of a switched-off feature (Usenet without usenetEnabled, Torrents without btEnabled,
    /// Hoster without hosterDownloadsOn), or of a network in single transfer mode
    [[nodiscard]] static bool isTabHidden(int tab);
    /// Details / Preview of a torrent, Usenet or hoster row in Transfers: its panel does it.
    void showNetworkDetails(const QString& network, const QString& id);
    void previewNetworkJob(const QString& network, const QString& id);
    /// requireUsenet/BitTorrent/Hoster: true when @p on, else an info box offering Options @p page
    [[nodiscard]] bool requireFeature(bool on, const QString& title, const QString& text, int page);
    /// Tab hidden by single transfer mode (ed3k only): its jobs joined with ed3k are in Transfers.
    [[nodiscard]] static bool singleTransferHides(int tab);
    /// Puts a feature button back into a customized toolbar order when its feature
    /// was just switched on. True when the order changed (caller rebuilds).
    bool restoreToolbarButton(ToolbarButtonId id);
    void loadToolbarSkin(const QString& path);
    /// Skinned icon of @p tile, else the built-in one of @p def.
    [[nodiscard]] QIcon toolbarIcon(std::optional<ToolbarTile> tile, const ToolbarButtonDef& def) const;
    /// [Bitmaps] MainToolBarBk of the skin profile, or the style's own background.
    void applyToolbarBackground();
    void clearToolbarSkin();
    QString skinsDir() const;
    /// @p userChoice: also adopt the profile's [Skin] Theme=; otherwise only when it changed
    void applySkinProfile(const QString& path, bool userChoice = true);
    /// Theme after switching from a profile drawn for @p previous to one drawn for @p next
    void adoptSkinTheme(ThemeChoice previous, ThemeChoice next, bool isDefault);
    /// Browse Skins window (toolbar context menu)
    void openSkinBrowser();
    /// Installed manifest skin @p id: its profile + toolbar strip
    void applyInstalledSkin(const QString& id);
    /// @p userChoice false = re-applied after an update, see applySkinProfile
    void loadInstalledSkin(const QString& id, bool userChoice);
    /// No profile, no toolbar strip
    void restoreDefaultSkin();
    /// SkinInstaller done: an updated active skin is applied again
    void onSkinInstalled(const QString& id, bool ok);
    void setupStatusBar();
    /// A status bar pane: 16 px icon and @p label (made here)
    QWidget* addStatusPane(const QString& icon, QLabel*& label);
    /// Info pane text: clipped once the network panes are down to their short names
    static void shrinkableStatusLabel(QLabel* label);
    /// eD2K/Kad/ed3k panes: full state while the info panes fit unclipped, else the network name
    void updateNetworkPaneTexts();
    /// m_statusFreeSpace for the current page: torrent, Usenet, hoster or incoming folder
    void updateFreeSpaceLabel();
    /// Double click on the free space pane: its save folder in the file manager, local core only
    void openFreeSpaceDisk();
    /// m_statusSessionTotals from m_sessionTotals, hidden while the option is off
    void updateSessionTotalsLabel();
    void updateAttachIndicator();   ///< status bar core attach/detach icon
    /// GetEd3kStatus once per connection; pushes keep it current.
    void requestEd3kStatus();
    /// Web Services menus from the core's webservices.dat
    void loadCoreWebServices();
    /// Every 5 s: a HighSpeed Credits counter on screen sends WatchEd3kCredits (at once, then every 30 s).
    void checkCreditsWatch();
    void setupPages();
    void addPage(QWidget* page);
    void updateConnectButton();
    /// MFC ShowConnectionState: Disconnect when eD2K or Kad is connected, Cancel while
    /// either connects, else Connect. Other networks don't count yet.
    enum class ConnectButtonState { Connect, Cancel, Disconnect };
    [[nodiscard]] ConnectButtonState connectButtonState() const;

    /// Low ID on eD2K or Kad's check found us firewalled, and Kad did not find us open:
    /// from the third start on, offer help once per session after it held for a while.
    /// ed3k counts only after its port was changed from an open one.
    [[nodiscard]] bool lowIdHintDue() const;
    [[nodiscard]] bool kadFirewalledVerified() const;
    /// Remembers the ports; changed from open ones: the hint may show again.
    void notePorts(UiState::PortNetwork network, int tcp, int udp, bool open);
    void watchEd3kPort(const QCborMap& status);
    void scheduleLowIdHint();
    void showLowIdHint();

    /// Redraw the tray icon: connection-state base plus MFC's download-rate meter bar.
    /// Cheap to call at 1 Hz — it returns early unless the picture would change.
    /// @param force repaint even then (startup, and after a settings change).
    void updateTrayIcon(bool force = false);

    /// Tray icon exists and the user wants it shown (showTrayIcon).
    [[nodiscard]] bool trayInUse() const;

    /// Show or hide the tray icon per showTrayIcon. Hiding it brings a tray-hidden window back.
    void applyTrayIconVisibility();

    /// trayInUse() and the shell really shows the icon; re-adds it once if not.
    /// False = don't hide the window, there'd be no way back in.
    [[nodiscard]] bool ensureTrayIconShown();

    /// Wayland never reports minimized: Qt's own decoration minimize button only
    /// shows up as a QWindow state request. Hides to the tray from there.
    void onWaylandWindowStateChanged(Qt::WindowState state);

    /// Colour of the meter bar: stats colour 11, or the system scheme when that is
    /// left on "auto".
    [[nodiscard]] QColor trayMeterColor() const;

    /// Colours a status bar label by TextRole (-1: default text); kept so a theme
    /// switch can recolour it.
    static void setStatusRole(QLabel* label, int role);

    /// The links of a drop we take now: ed3k ones only while ed3k is on.
    [[nodiscard]] static QStringList droppedLinks(const QMimeData* mime);
    /// A drop the window takes: links, collections, .nzb, .ed3kset, containers, .torrent.
    [[nodiscard]] static bool isOurDrop(const QMimeData* mime);

    /// Version, connection state and both rates, as MFC's tray tooltip carries.
    void updateTrayToolTip();
    /// "Show transfer rates on title"; "[Core vX]" while the core runs another version.
    void updateWindowTitle();
    void updateTransferStateIcon(bool uploading, bool downloading);
    /// Skin profile [Icons] changed: redraw what holds a copy of an icon.
    void refreshSkinIcons();
    void showChatState(int state);
    /// Unread chat messages on @p tab (Messages, IRC): the red "!" on its toolbar button.
    void setChatUnread(Tab tab, bool unread);
    /// Paints or clears the "!" of every button after a rebuild or an Options change.
    void applyToolbarBadges();
    /// Toolbar tooltips name the Alt+letter key (extended controls only)
    void applyToolbarKeyTips();
    /// A chat message arrived while not on screen: sound and taskbar/dock alert per prefs.
    /// @p mention: private, a friend's, or naming my nick. @p soundDone: a pop-up played one.
    void chatAttention(bool mention, bool soundDone = false);
    /// Status bar speed pop-up, made on first use
    void showSpeedPopup();

    /// Ask the daemon for toolbar-graph samples newer than m_speedSeq.
    void pollSpeedHistory();
    /// Apply one GetSpeedHistory reply, clearing the widget first if what we hold is
    /// no longer a prefix of the daemon's history.
    void applySpeedHistory(const QCborMap& snapshot);

    QStackedWidget* m_pages = nullptr;
    QToolBar* m_toolbar = nullptr;
    ToolbarButtonSizer* m_toolbarSizer = nullptr;   ///< even widths, owned by m_toolbar
    QAction* m_connectAction = nullptr;
    QActionGroup* m_tabGroup = nullptr;
    IpcClient* m_ipc = nullptr;
    QMenu* m_toolsMenu = nullptr;
    QMap<ToolbarButtonId, QAction*> m_toolbarActions;
    QString m_streamToken;

    // Tab panels
    KadPanel* m_kadPanel = nullptr;
    ServerPanel* m_serverPanel = nullptr;
    TransferPanel* m_transferPanel = nullptr;
    SearchPanel* m_searchPanel = nullptr;
    SharedFilesPanel* m_sharedFilesPanel = nullptr;
    MessagesPanel* m_messagesPanel = nullptr;
    IrcPanel* m_ircPanel = nullptr;
    StatisticsPanel* m_statsPanel = nullptr;
    UsenetPanel* m_usenetPanel = nullptr;
    TorrentPanel* m_torrentPanel = nullptr;
    HosterPanel* m_hosterPanel = nullptr;
    ClickNLoadServer* m_clickNLoad = nullptr;   ///< port 9666 while UiState::clickNLoad and hosters are on

    // Status bar labels
    QLabel* m_statusMsg = nullptr;
    QTimer* m_statusMsgExpiry = nullptr;      ///< hides m_statusMsg, frees its width
    QWidget* m_statusUsersWidget = nullptr;   // container for user icon + label
    QLabel* m_statusUsersLabel = nullptr;
    quint32 m_ed2kUsers = 0, m_ed2kFiles = 0, m_kadUsers = 0, m_kadFiles = 0;
    QWidget* m_statusUpDownWidget = nullptr;  // container for up/down icon + labels
    QLabel* m_statusUpDownIcon = nullptr;     // Up[01]down[01] state icon
    int m_transferStateIcon = -1;             // last index shown, -1 = none
    QLabel* m_statusUpLabel = nullptr;
    QLabel* m_statusDownLabel = nullptr;
    QLabel* m_statusEd2k = nullptr;
    QLabel* m_statusVpn = nullptr;    ///< VpnPromo link while eD2K is connected
    bool m_vpnLogShown = false;       ///< VpnPromo line written to Server Info once
    QLabel* m_statusUss = nullptr;    ///< Upload SpeedSense ping, MFC SBarUSS
    QWidget* m_statusFreeSpaceWidget = nullptr;       ///< icon + m_statusFreeSpace
    QWidget* m_statusSessionTotalsWidget = nullptr;   ///< icon + m_statusSessionTotals
    QLabel* m_statusFreeSpace = nullptr;   ///< free space of the current window's save folder (#165)
    QCborMap m_saveFolderSpace;
    QString m_statusFreeSpacePath;         ///< folder m_statusFreeSpace shows; double click opens it
    QLabel* m_statusSessionTotals = nullptr;   ///< session down/up of all networks (#223)
    QCborMap m_sessionTotals;
    QString m_ed2kServerName;
    qint64 m_ed2kServerUsers = 0;
    QLabel* m_statusKad = nullptr;
    QLabel* m_statusEd3k = nullptr;   ///< ed3k node, hidden while off
    Ed3kStatusIcon* m_statusEd3kIcon = nullptr;   ///< globe + arrow in front of m_statusEd3k
    QString m_ed2kPaneText, m_kadPaneText, m_ed3kPaneText;   ///< full states, see updateNetworkPaneTexts
    bool m_networkPanesFull = true;   ///< full states shown now
    QLabel* m_statusSpeed = nullptr;  ///< speed limits; double-click opens m_speedPopup
    SpeedLimitPopup* m_speedPopup = nullptr;
    QLabel* m_statusChat = nullptr;   ///< unread-message icon, MFC SBarChatMsg
    int m_statusChatState = 0;        ///< 0 none, 1 new, 2 pending (blink)
    QTimer* m_chatBlink = nullptr;    ///< status icon blink while any chat is unread
    QTimer* m_creditsWatch = nullptr; ///< WatchEd3kCredits every 30 s while a credits counter is on screen
    QElapsedTimer m_creditsWatchSent; ///< the last WatchEd3kCredits; invalid: none while shown
    bool m_chatBlinkOn = true;
    QSet<int> m_unreadTabs;           ///< Tab values with unread chat messages
    QElapsedTimer m_chatSoundClock;   ///< one chat sound per 2 s at most
    QLabel* m_statusAttach = nullptr;   ///< core attached/detached (#106)
    QLabel* m_statusReconnect = nullptr;   ///< only while the core is not connected; double-click: connect dialog
    ConnectionStatusWidget* m_connStatus = nullptr;

    // Version checker
    VersionChecker* m_versionChecker = nullptr;
    QTimer* m_peerNoticeTimer = nullptr;       ///< checkPeerVersions() every 10 min
    QPointer<QMessageBox> m_peerNoticeBox;
    QPointer<QMessageBox> m_coreNewerBox;
    // Manifest skins: install/auto-update, Browse Skins window
    SkinInstaller* m_skinInstaller = nullptr;
    QPointer<SkinBrowserDialog> m_skinBrowser;

    // Clipboard monitoring (MFC SearchClipboard equivalent)
    QString m_lastClipboardContents;
    /// the hoster watcher's last text: copied again, nothing happens (seeded at start: JD's skip)
    QString m_lastHosterClipboard;
    /// while the hoster watcher is on: the clipboard read once a second, as JD does (macOS sends
    /// dataChanged only when the app becomes active, links are copied in the browser)
    QTimer* m_hosterClipboardPoll = nullptr;
    QPointer<FirstStartWizard> m_firstStartWizard;
    bool m_firstStartWizardAllowed = true;

    // System tray icon for popup notifications
    QSystemTrayIcon* m_trayIcon = nullptr;
    // what applyFeatureTabs() last showed
    bool m_torrentsShown = false;
    bool m_hosterShown = false;
    bool m_usenetShown = false;
    bool m_quitRequested = false;   ///< explicit quit: close must not go to the tray
    Qt::WindowStates m_stateBeforeMinimize = Qt::WindowNoState;   // maximized/fullscreen only
    QElapsedTimer m_restoreRequested; ///< restoreWindow() call; stale "minimized" may still arrive
    Qt::WindowStates m_trayHiddenState = Qt::WindowNoState;   ///< Wayland: max/fullscreen at tray hide
    bool m_waylandMinimizeHooked = false;
    QSoundEffect* m_notifySound = nullptr;
    QStringList m_lastNotification;   ///< title, text, sound — what was last asked for
    bool m_trayLostLogged = false;    ///< logged once per outage that the shell lacks our icon
    bool m_popupDropLogged = false;   ///< logged once that a pop-up had no tray icon
    std::function<void()> m_notificationClick;   ///< click on the last pop-up; empty = restore
    QElapsedTimer m_notificationShownAt;   ///< last tray pop-up (mac: own click action only while fresh)
    bool m_notificationOverlap = false;    ///< last pop-up came soon after another one
    QElapsedTimer m_lastLogNotify;    ///< when notifyLogEntry() last showed one
    QPointer<QMessageBox> m_coreProblemBox;

    // Speed graph in toolbar. The samples are the daemon's, fetched by seq — see
    // pollSpeedHistory(). m_speedSeq/m_speedEpoch say which slice of the daemon's
    // history the widget currently holds.
    SpeedGraph* m_speedGraph = nullptr;
    quint32 m_speedSeq = 0;
    quint32 m_speedEpoch = 0;

    // Cached status for world icon
    bool m_ed2kConnected = false;
    bool m_ed2kConnecting = false;
    bool m_ed2kFirewalled = false;   ///< combined ed2k+kad firewall state (tray icon)
    bool m_ed2kLowID = false;        ///< eD2K-only LowID
    bool m_netBlocked = false;       ///< daemon's bound interface is missing
    QString m_netBlockReason;
    bool m_connOffline = false;      ///< connection checker: internet down
    QString m_connOfflineReason;
    bool m_kadRunning = false;
    bool m_kadConnected = false;
    bool m_ed3kRunning = false;     ///< node started (Connect / autoConnect)
    bool m_ed3kConnected = false;   ///< node has contacts
    bool m_kadFirewalled = false;
    bool m_kadFirewalledVerified = false; ///< TCP check finished, not the startup default
    int m_ed3kClosedPort = 0;             ///< ed3k's port while its reach test failed, else 0
    bool m_lowIdHintShown = false;   ///< once per session
    QTimer* m_lowIdHintTimer = nullptr;

    // Skin profile (*.eMuleSkin.ini) and toolbar strip (*.eMuleToolbar.kad02.*)
    SkinEngine m_skinEngine;
    ToolbarSkin m_toolbarSkin;

    // Cached stats for MiniMule popup
    double m_cachedUpKBs = 0.0;
    double m_cachedDownKBs = 0.0;
    int m_cachedCompleted = 0;
    qint64 m_cachedFreeBytes = 0;

    // Tray context menu
    TrayMenuManager* m_trayMenu = nullptr;

    // What the tray icon currently shows, so an unchanged picture costs nothing.
    int     m_trayMeterLevel = -1;
    QString m_trayIconPath;
    int m_dockState = -1;   // dock icon: bit 0 LowID, bit 1 Santa hat; -1 = not set yet
    QColor  m_trayMeterColor;
    QString m_trayToolTip;

    std::unique_ptr<TaskbarProgress> m_taskbarProgress;

#ifdef Q_OS_WIN
    MiniMuleWidget* m_miniMule = nullptr;
#endif
};

} // namespace eMule
