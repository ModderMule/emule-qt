#pragma once

/// @file ServerPanel.h
/// @brief Server tab panel replicating the MFC CServerWnd layout.
///
/// Layout (matching Server.png screenshot):
///   - Top: Server list table (QTreeView)
///   - Right: Connect button, New Server form, Update server.met, My Info section
///   - Bottom: Log tabs (Server Info | Log | Verbose) with Reset button
///   - Vertical splitter between server list and log area

#include <QStringList>
#include <QCborMap>
#include <QCborValue>
#include <QWidget>

#include <functional>
#include <optional>
#include <utility>
#include <vector>

class QLabel;
class QComboBox;
class QLineEdit;
class QMenu;
class QPushButton;
class QSplitter;
class QTextBrowser;
class QTimer;
class QTreeView;

namespace eMule {

class IpcClient;
struct ED2KServerLink;
class MetaResultActions;
class PanelPoller;
class LogWidget;
class ServerListModel;
struct ServerRow;
namespace Ipc { enum class IpcMsgType : int; }

/// Full Server tab page matching the MFC eMule Server window.
///
/// Every action goes through the daemon over IPC — this panel holds no core
/// objects. The GUI process has no ServerList or ServerConnect to hand it.
class ServerPanel : public QWidget {
    Q_OBJECT

public:
    explicit ServerPanel(QWidget* parent = nullptr);
    ~ServerPanel() override;

    /// Connect this panel to the IPC client for data updates.
    void setIpcClient(IpcClient* client);

    /// Reload the server.met URL drop-down after the daemon's preferences or Options changed it.
    void refreshUpdateUrl();

    /// Options the list draws with (the connected server in bold).
    void applyDisplayOptions();

    /// Get the log widget so it can be shared with MainWindow if needed.
    [[nodiscard]] LogWidget* logWidget() const { return m_logWidget; }

    /// Download a server.met from @p url and merge it (MFC UpdateServerMetFromURL).
    void updateServerMetFromUrl(const QString& url);
    /// Add the servers of eD2K server links; the list selects them when they arrive.
    void addServerLinks(const std::vector<ED2KServerLink>& links);

signals:
    /// A link clicked in My Info, as plain text (TextLinks.h). main.cpp routes it.
    void linkActivated(const QString& link);

protected:
    void showEvent(QShowEvent* event) override;

private slots:
    void onConnectClicked();
    void onAddServerClicked();
    void onUpdateServerMetClicked();
    void onRefreshTimer();
    void updateConnectButton(bool connected, bool connecting);
    void onServerDoubleClicked(const QModelIndex& index);
    void onServerContextMenu(const QPoint& pos);

private:
    void setupUi();
    QWidget* createServerListPanel();
    QWidget* createControlsPanel();
    void refreshMyInfo();
    /// Selects the same My Info text again after the page was replaced.
    void restoreInfoSelection(const QString& oldText, int anchor, int position);
    bool m_myInfoStale = true;   ///< My Info misses a change: made again on show
    void requestServerList();

    /// Apply the manual-order display mode (#24): when useUserSortedServerList turns
    /// on, show the daemon's list order (unsorted); headers still sort on click (#239).
    void applyServerSortMode();
    /// Back to the daemon's list order: no sort column, no arrow.
    void showDaemonOrder();
    [[nodiscard]] QStringList saveSelection() const;
    void restoreSelection(const QStringList& keys);

    using ServerAddr = std::pair<QString, uint16_t>;   ///< address as typed/pasted, port
    /// Select the rows of the servers just added (or already listed) and scroll to
    /// the first. Addresses the list doesn't hold are skipped.
    void selectServers(const std::vector<ServerAddr>& servers);

    void showFindDialog();
    void requestKadStatus();
    void requestServerState();
    /// ed3k + shared files for My Info: no push carries them, so polled with the list
    void requestNetworkInfo();
    /// Back to "not connected" when the daemon link drops.
    void resetConnectionState();
    void parseAndAddServersFromMet(const QByteArray& metData);
    /// Download @p url; when that fails, try @p fallbacks in order (MFC empty URL field).
    void updateServerMetFromUrls(const QString& url, QStringList fallbacks);
    /// A typed URL that is not in serverListURLs yet joins it, at the end.
    void rememberServerListUrl(const QString& url);

    /// One server's IPC identity. addr keys an IPv6 server, whose numericIp is 0.
    struct ServerKey {
        uint32_t ip = 0;
        QString  addr;
        uint16_t port = 0;
        QString  link;   ///< ed2k://|server|...|/ for the clipboard
    };
    /// Selected servers in view order — snapshot it; a refresh resets the model.
    [[nodiscard]] std::vector<ServerKey> selectedServers() const;

    // MFC CServerListCtrl::OnCommand, shared by the context menu and the list keys.
    void removeSelectedServers();     ///< MP_REMOVE / MPG_DELETE (Del, ⌫)
    /// Send @p type (ip, port, @p value, addr) for every selected server, one refresh
    /// after the last reply — MFC loops the selection for priority/static (#240).
    void sendToSelectedServers(Ipc::IpcMsgType type, const QCborValue& value);
    void copySelectedServerLinks();   ///< MP_COPYSELECTED (Ctrl+C)
    void cutSelectedServers();        ///< MP_CUT (Ctrl+X)
    void pasteServerLinks();          ///< MP_PASTE (Ctrl+V)

    /// Send AddServer. @p done gets added, or the daemon's text when the address was
    /// LAN-filtered (empty for a duplicate or a dropped connection). @p address6 is a
    /// dual-stack server's IPv6 next to an IPv4 @p address, else empty.
    void sendAddServer(const QString& address, uint16_t port, const QString& name,
                       const QString& address6,
                       std::function<void(bool added, const QString& rejected)> done);
    /// Connect to one server: double click, Enter and "Connect To" all land here.
    /// The daemon aborts a running attempt; the same server is a no-op there.
    void connectToServer(uint32_t ip, const QString& addr, uint16_t port);
    /// Connect To and double click: eD2K and, when the row names one, its ed3k index node
    /// both move to it; only Connect to ed3k leaves eD2K where it is
    void connectToRow(ServerRow row);
    /// only its ed3k index node, beside the eD2K session (replaces another index node)
    void connectToIndexNode(uint32_t ip, const QString& addr, uint16_t port);
    /// the row's index node can be the second connection now (ed3k runs)
    [[nodiscard]] bool offersIndexNode(const ServerRow& row) const;
    /// the server list's Disconnect: eD2K when connected to it, and its ed3k index node
    void disconnectFromServer(uint32_t ip, const QString& addr, uint16_t port);

    // Models
    ServerListModel* m_serverListModel = nullptr;

    /// Typed/pasted servers awaiting the refresh that brings their rows.
    std::vector<ServerAddr> m_selectAfterRefresh;
    /// Manual-order mode last applied; a refresh re-applies only on change
    std::optional<bool> m_manualOrderApplied;

    // Context menu
    QMenu* m_serverMenu = nullptr;

    // Views
    QTreeView* m_serverListView = nullptr;
    QLabel* m_serversLabel = nullptr;

    // Right panel controls
    QPushButton* m_connectBtn = nullptr;
    QLineEdit* m_newServerIp = nullptr;
    QLineEdit* m_newServerPort = nullptr;
    QLineEdit* m_newServerName = nullptr;
    QPushButton* m_addServerBtn = nullptr;
    QComboBox* m_updateUrlCombo = nullptr;   ///< serverListURLs, editable: new URLs are added
    QPushButton* m_updateBtn = nullptr;

    // My Info section
    QTextBrowser* m_infoView = nullptr;   ///< wraps at its own width; a label in a scroll area clipped
    QString m_infoHtml;                   ///< last text set, skips identical refreshes
    QString m_infoCopyHtml;               ///< m_infoHtml without the VPN pitch, for Copy Info

    // Log widget (bottom area with Server Info / Log / Verbose tabs)
    LogWidget* m_logWidget = nullptr;

    // Splitters
    QSplitter* m_vertSplitter = nullptr;

    // Refresh timer
    /// Server list refresh, suspended while this panel is not the visible tab.
    PanelPoller* m_poller = nullptr;

    // IPC client
    IpcClient* m_ipc = nullptr;
    MetaResultActions* m_metaActions = nullptr;   ///< "eNode Account...", lazily

    // Kad status (updated via IPC push events)
    bool m_kadRunning    = false;
    bool m_kadConnected  = false;
    bool m_kadFirewalled = false;
    bool m_kadBuddyMissing = false;   ///< firewalled and no buddy reaches us

    // eD2K status (updated via IPC push events)
    bool m_ed2kConnected  = false;
    bool m_ed2kConnecting = false;
    bool m_ed2kFirewalled = false;   ///< combined ed2k+kad firewall state
    bool m_ed2kLowID      = false;   ///< eD2K-only LowID
    uint32_t m_ed2kClientID = 0;
    QString m_ed2kServerName;
    uint32_t m_ed2kPublicIP = 0;
    QString  m_ed2kPublicCC;   ///< its country, for the flag
    QString m_ed2kServerDesc;
    QString m_ed2kServerAddr;
    uint16_t m_ed2kServerPort = 0;
    QString m_ed2kServerVersion;
    uint32_t m_ed2kServerUsers = 0;
    uint32_t m_ed2kServerFiles = 0;
    bool m_ed2kObfuscated = false;

    // Kad extended status
    bool m_kadUdpFirewalled = false;
    bool m_kadUdpVerified = false;
    uint32_t m_kadIP = 0;
    QString  m_kadCC;
    uint16_t m_kadInternPort = 0;
    uint16_t m_kadExternPort = 0;
    uint32_t m_kadId = 0;
    uint32_t m_kadUsers = 0;
    uint32_t m_kadUsersExp = 0;
    uint32_t m_kadFiles = 0;

    // GetNetworkInfo "ed3k" / "shared" blocks (polled)
    QCborMap m_ed3kInfo;
    QCborMap m_sharedInfo;
};

} // namespace eMule
