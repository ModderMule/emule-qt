#pragma once

/// @file TransferPanel.h
/// @brief Transfer tab panel replicating the MFC Transfer window layout.
///
/// Layout (matching MFC screenshots):
///   - Left: vertical action toolbar (CToolbarWnd) with download action buttons
///   - Top pane: toolbar1 header with 5 view buttons + category tabs, mounted list
///   - Bottom pane: toolbar2 header with 4 client-view buttons, mounted list, queue label
///   - Vertical splitter between top and bottom sections
///
/// Both panes switch between lists through the same icon strip, as MFC's m_btnWnd1 /
/// m_btnWnd2 do. There is exactly one view per list and it is moved between the panes,
/// so a list can never be in both at once and its columns, sort order and selection
/// follow it across — the same single-control-per-list model the MFC window uses.

#include <QSet>
#include <QWidget>

#include <array>
#include <initializer_list>
#include <vector>

#include "controls/AbstractListView.h"
#include "controls/DownloadListModel.h"
#include "controls/RowStore.h"
#include "dialogs/FileDetailDialog.h"
#include "prefs/DownloadCategory.h"
#include "utils/Ed3kKeyText.h"

class QAction;
class QCheckBox;
class QLabel;
class QMenu;
class QSortFilterProxyModel;
class QSplitter;
class QTabBar;
class QTimer;
class QTreeView;
class QVBoxLayout;

namespace eMule {

class CategoryTabBar;
class ClientFilterProxy;
class ClientListModel;
struct ClientRow;
class DownloadListModel;
class DownloadSortProxy;
class ForwardingListModel;
struct SourceRow;
class IpcClient;
class PanelPoller;
class FilterEdit;
class HighSpeedCreditsLabel;
class SortValueProxy;
class StatusFilterBar;
class ActionSidebar;
class TransferToolbar;

/// Full Transfer tab page matching the MFC eMule Transfer window.
class TransferPanel : public QWidget {
    Q_OBJECT

public:
    explicit TransferPanel(QWidget* parent = nullptr);
    ~TransferPanel() override;

    /// "Clients on queue: N", with "(M reachable)" unless @p reachable is -1 or nobody waits.
    [[nodiscard]] static QString queueLabelText(int waiting, int reachable);

    /// Connect this panel to the IPC client for data updates.
    void setIpcClient(IpcClient* client);

    /// ed3k node / anonymous key running; "Move to ... ed3k Key" is greyed without them.
    /// GetEd3kStatus "credit": the HighSpeed Credits counter.
    void setCreditStatus(const QCborMap& credit);
    /// PushEd3kCredits: the counters alone.
    void setCreditCounters(const QCborMap& counters);
    /// Whether the HighSpeed Credits counter is on screen (the core reads the balance more often).
    [[nodiscard]] bool creditsShown() const;
    void setEd3kKeyState(const Ed3kKeyState& st) { m_ed3kKeyState = st; }

    /// Switch the bottom pane by index (0=Uploading, 1=Downloading, 2=On Queue, 3=Known, 4=Forwarding).
    void switchToSubTab(int index);

    /// Switch the top pane by index (0=Downloads, then the client lists in the
    /// same order as switchToSubTab()).
    void switchToTopView(int index);

    /// Access the download list model (e.g. for checking known hashes).
    [[nodiscard]] DownloadListModel* downloadModel() const { return m_downloadModel; }

    /// Re-read the Display options this panel acts on: the additional toolbar, the
    /// disabled lists, the category tab info, advanced-mode rows.
    void applyDisplayOptions();

    /// Client-list columns that exist only with "Show more controls".
    void applyExtColumns();

    /// Whether "Search Related Files" can be offered (the server answers it).
    void setRelatedSearchSupported(bool supported) { m_relatedSearchSupported = supported; }

    /// Kad state, for the client menus' Bootstrap entry.
    void setKadStatus(bool running, bool connected);

    /// eD2K server, Kad and ed3k together, for the sidebar's Connect button.
    void setNetworksState(bool connected, bool connecting, const QStringList& networks);

    /// Set the stream token for preview streaming (received from daemon GetStats).
    void setStreamToken(const QString& token);

    /// Shows or hides "Show all downloads" (hasOtherNetworks): networks or modes were switched.
    void updateAllNetworksCheck();

signals:
    /// Emitted when user requests to search for files related to a download.
    void searchRequested(const QString& expression);
    /// "Search Related Files": ask the server what else the sharers of these files have.
    void relatedSearchRequested(const QStringList& hashes, const QStringList& names);
    /// "Send Message" on a client: open a chat session with it.
    void chatRequested(const QString& userHash, const QString& userName);
    /// Details / Preview of a torrent, Usenet or hoster row: @p network ("torrent", "usenet",
    /// "hoster") does it, @p id is the row's id there.
    void networkDetailsRequested(const QString& network, const QString& id);
    void networkPreviewRequested(const QString& network, const QString& id);
    /// The closed ports hint of "Why Is This Slow?": open Options › Connection.
    void connectionOptionsRequested();
    /// Sidebar Connect / Disconnect: eD2K server, Kad and ed3k at once.
    void connectToggleRequested();

private slots:
    void onRefreshTimer();
    void onDownloadContextMenu(const QPoint& pos);
    void updateActionStates();
    void updateOpenFileAction();

private:
    /// The client lists, in toolbar button order — the order of both toolbars
    /// and of m_clients. Uploading and OnQueue are filled by the same GetUploads reply.
    /// Forwarding (ed3k hop traffic, "Show more controls" only) is no ClientListModel.
    enum ClientView { Uploading = 0, Downloading = 1, OnQueue = 2, Known = 3, Forwarding = 4,
                      ClientViewCount = 5 };

    /// Top-pane button order: the download list first, then the same four client
    /// lists. Downloads is offered by the top pane only.
    enum TopView { Downloads = 0, TopClientFirst = 1 };

    /// Which pane wins when both ask for the same list. The one that asked last does.
    enum class Pane { Top, Bottom };

    /// One client list: its model, its single view, and the icon both toolbars show
    /// for it. Indexed by ClientView.
    struct ClientSlot {
        ClientListModel* model = nullptr;   ///< nullptr: Forwarding
        QTreeView* view = nullptr;
        const char* icon = nullptr;
    };

    void setupUi();
    QWidget* createDownloadsSection();
    QWidget* createBottomPane();
    ActionSidebar* createActionToolbar();
    /// The view every client list is: sorted proxy, not mounted. @p model's columns are bound by the caller.
    ListTreeView* createListView(QAbstractItemModel* model, SortValueProxy* proxy);
    void createForwardingView();
    void onForwardingContextMenu(const QPoint& pos);
    QTreeView* createClientView(ClientListModel* model, const QString& headerKey,
                                std::initializer_list<int> columnWidths,
                                std::initializer_list<int> descendingFirst);
    void requestDownloads();
    /// The ed3k downloads (GetEd3kDownloads), merged into the list after the eD2K ones.
    void requestEd3kDownloads();
    void takeEd3kDownloads(const QCborMap& changes);
    /// "Show all downloads in Transfers" can show something: a network that is on and keeps a
    /// window of its own. Those in single transfer mode are always listed.
    [[nodiscard]] static bool hasOtherNetworks();
    /// "Why Is This Slow?" of row @p hash.
    void showInsight(const QString& hash);
    /// The magnets and URLs of the torrent and hoster rows in @p hashes.
    [[nodiscard]] QStringList networkLinks(const QStringList& hashes) const;
    /// m_ed2kRows + m_ed3kRows into the model.
    void applyDownloadRows();
    /// Splits the ed3k rows' hashes (roots) out of @p hashes.
    [[nodiscard]] QStringList takeEd3kHashes(QStringList& hashes) const;
    /// @p hashes with each ed3k folder row replaced by its files' hashes
    [[nodiscard]] QStringList filesOf(const QStringList& hashes) const;
    [[nodiscard]] static QString folderLinkText();
    void copyFolderLink(const QString& hash);
    void sendEd3kControl(const QStringList& roots, int action, qint64 value = 0);
    /// MoveEd3kFileKey of each ed3k download (hops.md §1: asks first).
    void moveEd3kKey(const QStringList& roots, bool toAnon);
    /// "Move To Folder..." (#187): the unfinished data of eD2K and ed3k rows to one folder.
    void moveDownloadsToFolder(QStringList hashes);
    void requestDownloadSources(const QString& hash);
    void requestUploads();
    void requestDownloadClients();
    void requestKnownClients();
    void requestForwarding();
    /// Push a fresh snapshot into one client list, preserving its scroll position and
    /// selection across the model reset.
    void applyClients(int clientView, std::vector<ClientRow> rows);
    void sendDownloadAction(const QString& hash, int action);
    void sendDownloadActionBatch(const QStringList& hashes, int action);
    void sendStopDownload(const QString& hash);
    void sendStopDownloadBatch(const QStringList& hashes);
    /// Open a completed download, transparently handling a remote core.
    /// Local core → daemon opens the file locally. Remote core → fetch over
    /// HTTP via the web server (media in the configured player, otherwise the
    /// system default handler / browser).
    void openDownload(const QString& hash);
    /// Open File of the menu and the toolbar: a folder, or a complete file within reach
    [[nodiscard]] bool canOpenDownload(const DownloadRow* dl) const;
    void sendOpenFile(const QString& hash);
    void sendOpenFolder(const QString& hash);
    /// the download's file name; empty when not listed
    [[nodiscard]] QString fileNameOf(const QString& hash) const;
    /// Upload lists (ext controls): Preview, and Open File once the upload file is complete.
    void addUploadFileActions(QMenu& menu, const ClientListModel* model, const ClientRow* client);
    void sendPreview(const QString& hash);
    /// Uploading / On Queue file: a download's Preview, else the shared file streamed
    void previewUploadFile(const QString& hash, const QString& name, const QString& path);
    /// Uploading / On Queue file, complete: opened from @p path (local core) or streamed
    void openUploadFile(const QString& hash, const QString& name, const QString& path);
    /// Build the web-server HTTP streaming URL for a download (preview / remote open).
    /// Empty if the web server / stream token is unavailable.
    [[nodiscard]] QString streamUrl(const QString& hash) const;
    void sendSetCategory(const QString& hash, int category);
    void sendSetCategoryBatch(const QStringList& hashes, int category);
    void sendSetPriority(const QString& hash, int priority, bool isAuto);
    void sendSetPriorityBatch(const QStringList& hashes, int priority, bool isAuto);
    /// Remove completed downloads from the list — all, or only @p hashes.
    void sendClearCompleted(const QStringList& hashes = {});
    void copyEd2kLink(const QString& hash);
    void copyEd2kLinks(const QStringList& hashes);
    void showDownloadDetails(const QString& hash);
    void showComments(const QString& hash);
    void fetchAndShowFileDetails(const QString& hash, FileDetailDialog::Tab tab);
    /// Several downloads in one sheet.
    void fetchAndShowFileDetails(const QStringList& hashes, FileDetailDialog::Tab tab);
    void fetchAndShowClientDetails(const QString& clientHash, DetailWalker walker = {});
    /// A child row of a download (index of m_downloadModel): the client, or the diagnosis for a network or the lookup.
    void showSourceDetails(const QModelIndex& srcIdx);
    void searchRelated(const QStringList& hashes, const QStringList& names);
    [[nodiscard]] QString saveDownloadSelection() const;
    [[nodiscard]] QStringList saveDownloadSelectionMulti() const;
    /// the one selected download; empty with none or several
    [[nodiscard]] QString singleSelectedDownload() const;
    /// Selected rows of a client list; the row under @p clicked when it isn't selected.
    [[nodiscard]] std::vector<const ClientRow*> selectedClients(QTreeView* view, ClientListModel* model,
                                                                const QModelIndex& clicked) const;
    void setTopView(int topId);
    void setBottomView(int clientView);
    /// The one implementation behind both switchers: resolves the two panes asking
    /// for the same list, moves the views, and refreshes what is now on screen.
    void applyViews(int topId, int clientView, Pane priority);
    /// Take the pane's current view out of @p layout unless it is the one to keep.
    static void detachView(QVBoxLayout* layout, QTreeView*& slot, QTreeView* keep);
    /// Put @p view into @p layout unless the pane already shows it.
    static void attachView(QVBoxLayout* layout, QTreeView*& slot, QTreeView* view);
    void updateToolbarLabels();
    /// Slot lookup by ClientView — the enumerators are ints, std::array wants size_t.
    [[nodiscard]] ClientSlot& clientSlot(int clientView)
    {
        return m_clients[static_cast<size_t>(clientView)];
    }
    [[nodiscard]] const ClientSlot& clientSlot(int clientView) const
    {
        return m_clients[static_cast<size_t>(clientView)];
    }
    /// Rows of one client list.
    [[nodiscard]] int clientViewCount(int clientView) const;
    /// Plain list name, for the toolbar button tooltips.
    [[nodiscard]] static QString clientViewName(int clientView);
    /// List name with its current row count, for the toolbar's bold label.
    [[nodiscard]] QString clientLabelText(int clientView) const;
    /// clientLabelText() with @p count in place of the live row count.
    [[nodiscard]] static QString clientLabelText(int clientView, int count);
    /// Size both bold labels for their widest text, so the switcher buttons stay put.
    void reserveToolbarLabelWidths();
    // -- Categories -----------------------------------------------------------

    /// The ED2K-only half of a category tab's context menu. CategoryTabBar owns
    /// the rest — the entries that edit the category itself are the same for
    /// both networks, these five and the a4af priority are not.
    void populateCategoryMenu(QMenu* menu, int index);

    /// Bulk pause/resume/stop/cancel/resume-next over one category.
    void sendCategoryStatus(int index, Ipc::CategoryAction action);
    void showPriorityMenu();
    void showFindDialog();
    void onClientContextMenu(QTreeView* view, ClientListModel* model, const QPoint& pos);
    void showSourceContextMenu(const SourceRow& src, const QString& parentHash,
                               const QPoint& globalPos);
    void showClientFindDialog(QTreeView* view);
    /// "Bootstrap" for a client menu; adds nothing unless Kad runs unconnected.
    void addBootstrapAction(QMenu& menu, const QString& addr, int kadPort, int kadVersion);
    /// "transferring/total" on the category tabs, when that option is on.
    void updateCategoryTabInfo();
    /// The downloads' status filter row: its counts, and a click.
    void updateStatusFilterCounts();
    void setStatusFilter(int filter);
    /// The client list in the top pane, -1: Downloads.
    [[nodiscard]] int topClientView() const
    {
        return m_topView == TopView::Downloads ? -1 : m_topView - TopView::TopClientFirst;
    }
    /// The client lists' network filter row (ext controls, top pane only): buttons, checked one, rows.
    void applyNetworkFilters();
    void updateNetworkCounts();
    void setNetworkFilter(int filter);
    [[nodiscard]] static ClientFilterProxy* networkProxy(const ClientSlot& slot);
    /// The network is on and its clients can be in the lists (torrent, usenet: joined with ed3k).
    [[nodiscard]] static bool networkFilterAvailable(int filter);
    /// "Disable Known Clients list" / "Disable Queue list" for one client list; Forwarding
    /// without "Show more controls".
    [[nodiscard]] static bool isListDisabled(int clientView);
    void toggleDownloadExpanded(const QModelIndex& proxyIdx, const QString& hash);
    /// Run application @p appIndex of PreviewApps.dat on a download (MFC "Preview with").
    void previewWith(const QString& hash, int appIndex);
    /// Per-file preview settings; -1 leaves a flag as it is.
    void sendPreviewFlags(const QStringList& hashes, int previewPrio, int pauseOnPreview);
    void askSourceLimit(const QStringList& hashes);
    void showAddSources(const QString& hash);
    void importParts(const QString& hash, bool stop);
    void updateClearCompletedState();

    // -- Detail-dialog Prev/Next walkers (MFC CListCtrlItemWalk) --------------
    // Each walker anchors on an item *key*, never a QModelIndex: the poll timer
    // resets the flat models and UiState::guardSelectionOnReset() clears the
    // view's current index with them, so the row has to be re-resolved on every
    // step. The download tree needs a row filter because MFC's flat list walks
    // over download rows and source rows separately.
    [[nodiscard]] QModelIndex downloadIndexFor(const QString& fileHash) const;
    [[nodiscard]] QModelIndex sourceIndexFor(const QString& fileHash,
                                             const QString& rowKey) const;
    [[nodiscard]] QModelIndex clientIndexFor(const QTreeView* view,
                                             const ClientListModel* model,
                                             const QString& rowKey) const;
    [[nodiscard]] DetailWalker makeDownloadWalker(const QString& fileHash);

    // -- Download list commands (MFC CDownloadListCtrl::OnCommand) -------------
    // Shared by the context menu, the toolbar and the list keys.
    void cancelSelectedDownloads();   ///< MP_CANCEL, with confirmation
    void removeSelectedDownloads();   ///< MPG_DELETE (Del, ⌫)
    void renameSelectedDownload();    ///< MPG_F2
    void dumpEd3kMenus();             ///< dev aid, utils/MenuDump.h
public:
    /// The download categories, index 0 ("All") first — for dialogs that offer one.
    [[nodiscard]] QStringList categoryNames() const;
    /// An add dialog's "New..." category entry (CategoryTabBar::newCategoryFn).
    [[nodiscard]] std::function<void(std::function<void(int, const QStringList&)>)> newCategoryFn() const;
    /// "Paste eD2K Links", "Paste eD2K/ed3k Links" while ed3k is on (also Tools menu + Paste dialog), "Paste ed3k Links"
    /// while eD2K is also off.
    [[nodiscard]] static QString pasteLinksText();
private:
    void cleanupSelectedDownloadNames();   ///< Ctrl+F2, or F2 with several files selected
    void pasteDownloadLinks();        ///< MP_PASTE (Ctrl+V): eD2K and ed3k links
    [[nodiscard]] DetailWalker makeSourceWalker(const QString& parentHash,
                                                const ClientIdentity& source);
    [[nodiscard]] DetailWalker makeClientWalker(QTreeView* view, ClientListModel* model,
                                                const ClientIdentity& client);

    // Data models
    DownloadListModel* m_downloadModel = nullptr;

    // The client lists — model, view and icon per list
    std::array<ClientSlot, ClientViewCount> m_clients{};

    ForwardingListModel* m_forwardingModel = nullptr;
    QSet<QString> m_expandedForwarding;   ///< ForwardRow::key, kept over a model reset

    // Proxy models
    DownloadSortProxy* m_downloadProxy = nullptr;
    QSortFilterProxyModel* m_categoryProxy = nullptr;

    // Download list view — the top pane's first mode, never shown at the bottom
    QTreeView* m_downloadView = nullptr;

    // Left-side action toolbar (MFC CToolbarWnd)
    ActionSidebar* m_actionToolbar = nullptr;

    // Section header toolbars (MFC m_btnWnd1 / m_btnWnd2)
    TransferToolbar* m_toolbar1 = nullptr;
    TransferToolbar* m_toolbar2 = nullptr;

    // Category tab bar — only meaningful while the top pane shows Downloads
    CategoryTabBar* m_categoryTabBar = nullptr;
    StatusFilterBar* m_statusFilterBar = nullptr;   ///< under the header, Downloads only
    StatusFilterBar* m_networkFilterBar = nullptr;  ///< under the header, client lists but Forwarding
    FilterEdit* m_textFilter = nullptr;             ///< #282: header row, Downloads + ext controls only

    // Pane content areas and the view each currently holds
    QVBoxLayout* m_topContent = nullptr;
    QVBoxLayout* m_bottomContent = nullptr;
    QTreeView* m_topMounted = nullptr;
    QTreeView* m_bottomMounted = nullptr;

    // Selected view per pane: m_topView is a TopView, m_bottomView a ClientView
    int m_topView = TopView::Downloads;
    int m_bottomView = ClientView::Uploading;

    // Bottom status label
    QLabel* m_queueLabel = nullptr;
    HighSpeedCreditsLabel* m_creditsLabel = nullptr;

    /// Waiting-client count from the stats push; -1 until the first one arrives, when
    /// the On Queue model's own count stands in.
    int m_queueCount = -1;
    int m_queueReachable = -1;   ///< upReachable of the stats push; -1: upload not far below its limit

    // Splitter
    QSplitter* m_vertSplitter = nullptr;

    /// Periodic refetch, suspended while this panel is not the visible tab.
    PanelPoller* m_poller = nullptr;

    // IPC link
    IpcClient* m_ipc = nullptr;

    // Context menu
    QMenu* m_downloadMenu = nullptr;

    // Actions that require a selected download (greyed out when nothing selected)
    QList<QAction*> m_selectionActions;

    // Toolbar actions with state-dependent enable/disable
    QAction* m_actPause = nullptr;
    QAction* m_actStop = nullptr;
    QAction* m_actResume = nullptr;
    QAction* m_actCancel = nullptr;
    QAction* m_actOpenFile = nullptr;

    // Toolbar "Clear Completed" action (greyed when no completed downloads)
    QAction* m_clearCompletedAction = nullptr;

    // Hashes of currently expanded downloads (for source fetching)
    QSet<QString> m_expandedDownloads;
    /// the last lists of both networks (DownloadRow::network)
    DownloadRowStore m_ed2kRows;
    DownloadRowStore m_ed3kRows;
    QCheckBox* m_allNetworksCheck = nullptr;   ///< rows of the networks with their own window too
    ClientRowStore m_knownRows;   ///< Known Clients

    // Stream token for preview HTTP streaming (from daemon web server)
    QString m_streamToken;
    bool m_relatedSearchSupported = false;
    bool m_kadRunning = false;
    bool m_kadConnected = false;
    Ed3kKeyState m_ed3kKeyState;
};

} // namespace eMule
