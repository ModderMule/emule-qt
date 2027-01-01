#pragma once

/// @file SharedFilesPanel.h
/// @brief Shared Files tab panel replicating the MFC Shared Files window layout.
///
/// Layout:
///   - Left: folder tree (QTreeWidget) for filtering
///   - Right: file list (QTreeView) with sortable columns
///   - Bottom: tab widget with Statistics / Content / eD2K Links

#include <QHash>
#include <QSet>
#include <QStringList>
#include <QWidget>

#include <functional>
#include <vector>

#include "dialogs/DetailDialog.h"
#include "utils/Ed3kKeyText.h"
#include "utils/SharedDirState.h"
#include "utils/ViewSelection.h"

class QCheckBox;
class QDropEvent;
class QGroupBox;
class QLabel;
class QMenu;
class QProgressBar;
class QPushButton;
class QSplitter;
class QStackedWidget;
class QTabWidget;
class QTextEdit;
class QUrl;
class QTimer;
class QTreeView;
class QTreeWidget;
class QTreeWidgetItem;

namespace eMule {

struct SharedDirsEdit;
class ArchivePreviewLoader;
class ArchivePreviewPanel;
struct FolderEntry;
class DiskWaitWatch;
class TreeLoadSpinner;
class Ed3kOwnSetsView;
class Ed3kProxyCacheView;
class SharedHashingView;
class FilterEdit;
class TreeTextFilter;
class HashProgressBar;
class IpcClient;
class PanelPoller;
struct SharedFileRow;
class MediaInfoPanel;
class SharedFilesModel;
class CategoryTabBar;
class SharedFilesSortProxy;
class StatusFilterBar;

/// Full Shared Files tab page matching the MFC eMule Shared Files window.
class SharedFilesPanel : public QWidget {
    Q_OBJECT

public:
    explicit SharedFilesPanel(QWidget* parent = nullptr);
    ~SharedFilesPanel() override;

    /// Connect this panel to the IPC client for data updates.
    void setIpcClient(IpcClient* client);

    /// Access the shared files model (e.g. for checking known hashes).
    [[nodiscard]] SharedFilesModel* sharedFilesModel() const { return m_model; }

    /// The daemon's web-server token, needed to open a file that lives on a remote
    /// core. Handed out with the daemon's stats, like the other panels' copies.
    void setStreamToken(const QString& token);

    /// Re-mark the folder tree from the shared-directory list: overlay and bold in
    /// "All Directories", and the entries under "Shared Directories".
    void refreshSharedDirs();

    /// Ratio columns follow "Show more controls".
    void applyDisplayOptions();

    /// The "Proxy cache" node (hoster proxy, proxy.md §10.1): shown while ed3k and hosters are on.
    void setProxyCacheVisible(bool visible);

    /// File Details for one shared file at a tab (FileDetailDialog::Tab); --file-details.
    void showFileDetails(const QString& hash, int tab) { fetchAndShowSharedFileDetails(hash, tab); }

signals:
    /// Ask MainWindow to run this search in the Search panel and switch to it.
    /// Emitted by "Search Author's Collections…", which needs an explicit method and
    /// file type rather than whatever the search UI happens to hold.
    void searchRequested(const QString& expression, const QString& fileType,
                         int method, const QString& title);

    /// "Add To IRC Clipboard": the link the IRC nick menu then offers to send.
    void ircSendLinkChosen(const QString& ed2kLink);

public slots:
    /// IRC logged in or gone; the menu entry above is greyed without it.
    void setIrcConnected(bool connected) { m_ircConnected = connected; }
    /// ed3k node / anonymous key running; "Move to ... ed3k Key" is greyed without them.
    void setEd3kKeyState(const Ed3kKeyState& st) { m_ed3kKeyState = st; }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private slots:
    void onRefreshTimer();
    void onFolderSelectionChanged();
    void onFileSelectionChanged();
    void onNetworkFilterChanged(int filter);
    void onFileContextMenu(const QPoint& pos);
    void dumpEd3kMenus();   ///< dev aid, utils/MenuDump.h
    void onFolderContextMenu(const QPoint& pos);
    void onFolderItemExpanded(QTreeWidgetItem* item);

private:
    void setupUi();
    QWidget* createTopSection();
    QWidget* createBottomTabs();
    void requestSharedFiles();
    /// Populate the list from one directory on disk rather than from the share, so
    /// unshared files show up too and can be ticked. MFC's "All Directories" mode.
    void requestBrowseDirectory(const QString& dirPath);
    /// Rows of shared files that were added or changed / a file that left the share.
    void onSharedFilesPushed(const Ipc::IpcMessage& msg);
    void onSharedFileRemovedPush(const Ipc::IpcMessage& msg);
    /// Totals, header and the detail tabs, after the listed rows changed.
    /// The removals pushed since the last call, in one go.
    void applySharedRemovals();
    void afterSharedRowsChanged();
    /// Page @p page of m_listStack on screen, the filter box bound to its list.
    void showListPage(QWidget* page);
    /// The filter box's text on the list on screen.
    void applyTextFilter(const QStringList& tokens, int column);
    /// Counts on the network filter buttons, for the selected folder and text filter.
    void updateNetworkCounts();
    /// "Shared Files (N)" or "Shared Files (N, Hashing M)" — MFC ShowFilesCount().
    /// "Hashing M, paused" while a network volume is away.
    void showFilesCount(int files);
    /// Ask the daemon to share or unshare one file, then refetch.
    void sendSetFileShared(const QString& filePath, bool shared);
    void sendSetPriorityBatch(const QStringList& hashes, int priority, bool isAuto);
    /// @p mode a PowerShareMode or kPowerShareDefault
    void sendPowerShareBatch(const QStringList& hashes, int mode);
    void sendSetCategoryBatch(const QStringList& hashes, int category);   ///< 0 = none
    void sendDeleteFilesBatch(const QStringList& hashes);   ///< confirms once, deletes; cancels part files
    void sendUnshareBatch(const QStringList& hashes);       ///< confirms once, then unshares
    void updateStatsTab();
    void updateContentTab();
    void updateEd2kTab();
    [[nodiscard]] static bool isArchiveFile(const QString& fileType, const QString& fileName);
    void onReloadClicked(bool rebuildMetaData = false);
    /// Hash the files the core gave up on again
    void onRetryFailedClicked();
    /// "Retry Failed (N)", hidden at 0
    void updateRetryFailedButton();
    void showPriorityMenu();
    void showFindDialog();
    void copyEd2kLink();
    void copyEd2kLinks(const QStringList& hashes);
    void rebuildEd2kLink();
    void requestEd2kLinks(const QStringList& hashes, bool hashset, bool sourceHint, bool html,
                          bool mediaInfo,
                          std::function<void(const QStringList& links, bool hintAvailable)> apply);
    /// "Include Media Info" applies: advanced mode, HTML on and the box ticked.
    [[nodiscard]] bool mediaInfoWanted() const;
    [[nodiscard]] const SharedFileRow* currentFile() const;
    [[nodiscard]] QStringList selectedHashes() const;

    // MFC CSharedFilesCtrl::OnCommand, shared by the context menu and the list keys.
    void renameSelectedFile();        ///< MP_RENAME / MPG_F2
    void deleteSelectedFiles();       ///< MPG_DELETE (Del, ⌫) — confirmed; part files are cancelled
    [[nodiscard]] std::vector<const SharedFileRow*> rowsForHashes(const QStringList& hashes) const;
    [[nodiscard]] int computePopularityRank(int64_t value,
                                            int64_t (SharedFileRow::*field)) const;
    /// Keyed by file hash; the current row drives the bottom tabs.
    [[nodiscard]] ViewSelection saveSelection() const;
    void restoreSelection(const ViewSelection& state);
    [[nodiscard]] QString hashAtViewRow(int viewRow) const;
    void fetchAndShowSharedFileDetails(const QString& hash, int tab);
    /// Several files in one sheet.
    void fetchAndShowSharedFileDetails(const QStringList& hashes, int tab);

    /// The list's primary action, MFC's CSharedFilesCtrl::OpenFile()
    /// (srchybrid/SharedFilesCtrl.cpp:1259): show a collection in the collection
    /// viewer, hand anything else to the machine the file actually lives on. Does
    /// nothing for a part file, as the original does not open those either.
    void openSharedFile(const QString& hash);

    /// Locate @p hash in the view (proxy coordinates); invalid when the folder
    /// filter hides it or the file has left the share.
    [[nodiscard]] QModelIndex fileIndexFor(const QString& hash) const;

    /// The detail dialog's Prev/Next walk over the shared-files list. Moving the
    /// view's current row is deliberate: it also drives the bottom Statistics /
    /// Content / eD2K tabs, exactly as MFC's EnsureVisible side effect does.
    [[nodiscard]] DetailWalker makeSharedFileWalker(const QString& hash);
    /// @p recursive: folders of @p dirs whose new subfolders are shared from now on
    /// Asks first when new folders hold files named like keys or passwords (ShareCheck);
    /// @p then runs later in any case.
    void sendShareDirsUpdate(const QStringList& dirs, const QStringList& recursive = {},
                             std::function<void()> then = {});
    void applyShareDirsEdit(const SharedDirsEdit& edit);

    // Models
    SharedFilesModel* m_model = nullptr;
    SharedFilesSortProxy* m_proxy = nullptr;

    /// Web-server token for remote-core file opening; empty until the daemon sends it.
    QString m_streamToken;

    // Views
    QTreeView* m_fileView = nullptr;
    QTreeWidget* m_folderTree = nullptr;
    FilterEdit* m_filterEdit = nullptr;        ///< header row; filters the list of the selected node
    QHash<QWidget*, int> m_filterColumns;      ///< picked column per page of m_listStack
    TreeTextFilter* m_ownSetsFilter = nullptr;
    TreeTextFilter* m_proxyCacheFilter = nullptr;
    TreeTextFilter* m_hashingFilter = nullptr;
    bool m_ircConnected = false;
    Ed3kKeyState m_ed3kKeyState;

    // Header
    QLabel* m_headerLabel = nullptr;
    HashProgressBar* m_hashProgress = nullptr;
    QLabel* m_diskWaitLabel = nullptr;         ///< "Waiting for disk..." while a read is slow
    DiskWaitWatch* m_diskWait = nullptr;       ///< reads of this panel (local worker or core)
    TreeLoadSpinner* m_folderSpinner = nullptr;   ///< after a folder whose subfolders are slow to list
    QPushButton* m_reloadButton = nullptr;
    QPushButton* m_retryFailedButton = nullptr;   ///< only while the core gave up on files
    CategoryTabBar* m_categoryTabBar = nullptr;   ///< files by category; shown with ext controls
    StatusFilterBar* m_networkBar = nullptr;   ///< All / Torrent / eD2K + ed3k / Usenet / Hoster
    QTimer* m_networkCountTimer = nullptr;     ///< coalesces updateNetworkCounts()

    // Bottom tabs
    QTabWidget* m_bottomTabs = nullptr;

    // Statistics tab widgets — value labels
    QLabel* m_statSessionRequests = nullptr;
    QLabel* m_statSessionAccepted = nullptr;
    QLabel* m_statSessionTransferred = nullptr;
    QLabel* m_statTotalRequests = nullptr;
    QLabel* m_statTotalAccepted = nullptr;
    QLabel* m_statTotalTransferred = nullptr;
    QLabel* m_statPopularity = nullptr;
    QLabel* m_statPopularity2 = nullptr;
    QLabel* m_statOnQueue = nullptr;
    QLabel* m_statUploading = nullptr;

    // Statistics tab widgets — percentage progress bars
    QProgressBar* m_barSessionRequests = nullptr;
    QProgressBar* m_barSessionAccepted = nullptr;
    QProgressBar* m_barSessionTransferred = nullptr;
    QProgressBar* m_barTotalRequests = nullptr;
    QProgressBar* m_barTotalAccepted = nullptr;
    QProgressBar* m_barTotalTransferred = nullptr;

    // Cached aggregate totals from IPC for percentage computation
    /// Period of the full re-fetch that backs the pushes up.
    static constexpr int kResyncMs = 30'000;
    static constexpr int kResyncRows = 2000;          ///< per kResyncMs, above it the resync waits longer
    static constexpr int kMaxResyncMs = 5 * 60'000;
    /// The model holds the shared list (not a browsed directory, not nothing).
    bool m_haveSnapshot = false;
    QStringList m_removedShared;   // pushed, not applied yet
    int m_listFetchId = 0;   // the newest list fetch; older ones are dropped

    int64_t m_totalRequests = 0;
    int64_t m_totalAccepted = 0;
    int64_t m_totalTransferred = 0;
    int64_t m_totalAllTimeRequests = 0;
    int64_t m_totalAllTimeAccepted = 0;
    int64_t m_totalAllTimeTransferred = 0;

    // Content tab (archive preview / media info)
    QStackedWidget* m_contentStack = nullptr;
    ArchivePreviewPanel* m_archivePreview = nullptr;
    ArchivePreviewLoader* m_archiveLoader = nullptr;
    MediaInfoPanel* m_mediaInfoPanel = nullptr;

    // eD2K Links tab
    QTextEdit* m_ed2kText = nullptr;
    QPushButton* m_copyButton = nullptr;
    QGroupBox* m_ed2kBasicGroup = nullptr;
    QGroupBox* m_ed2kAdvancedGroup = nullptr;
    QCheckBox* m_ed2kSourceCheck = nullptr;
    QCheckBox* m_ed2kHtmlCheck = nullptr;
    QCheckBox* m_ed2kHashsetCheck = nullptr;
    QCheckBox* m_ed2kMediaInfoCheck = nullptr;   ///< advanced mode, with HTML only
    QCheckBox* m_ed2kHostnameCheck = nullptr;
    int m_ed2kLinkGeneration = 0;   ///< discards GetEd2kLink replies overtaken by a newer request
    int m_ed2kTabIndex = -1;        ///< bottom-tab index of the eD2K Links page
    QStringList m_ed2kLastHashes;   ///< last hashes served, so an unchanged poll costs nothing
    int m_ed2kLastFlags = -1;       ///< hashset/hostname/html bitmask that went with them

    // Splitters
    QSplitter* m_horzSplitter = nullptr;
    QSplitter* m_vertSplitter = nullptr;

    // Folder tree items
    QTreeWidgetItem* m_allSharedItem = nullptr;
    QTreeWidgetItem* m_incomingItem = nullptr;
    QTreeWidgetItem* m_incompleteItem = nullptr;
    QTreeWidgetItem* m_sharedDirsItem = nullptr;
    QTreeWidgetItem* m_allDirsItem = nullptr;
    /// My ed3k Sets (batch 15): the node, its rows, the stack that shows them for the files
    QTreeWidgetItem* m_ownSetsItem = nullptr;
    Ed3kOwnSetsView* m_ownSetsView = nullptr;
    /// Proxy cache: the hoster proxy's blobs (shown in the stack like the own sets)
    QTreeWidgetItem* m_proxyCacheItem = nullptr;
    Ed3kProxyCacheView* m_proxyCacheView = nullptr;
    /// Hashing: the files the core is hashing or has queued for it
    QTreeWidgetItem* m_hashingItem = nullptr;
    SharedHashingView* m_hashingView = nullptr;
    QStackedWidget* m_listStack = nullptr;

    // IPC
    IpcClient* m_ipc = nullptr;

    /// Periodic refetch, suspended while this panel is not the visible tab.
    PanelPoller* m_poller = nullptr;

    // Context menu
    QMenu* m_contextMenu = nullptr;

    /// Non-empty while a filesystem directory is selected in the tree: the list then
    /// shows that directory's contents instead of the share, and the poller refetches
    /// through requestBrowseDirectory() instead of GetSharedFiles.
    QString m_browseDir;

    /// True while restoreSelection() drives the selection model, so the resulting
    /// currentChanged/selectionChanged storm does not re-run the bottom tabs.
    bool m_restoringSelection = false;

    /// File path the Content tab is currently showing — re-setting the same one would
    /// restart the media/archive scan on every poll.
    QString m_shownContentPath;
    QSet<QString> m_noAccessKeys;              ///< dirKey()s of folders last found gone
    QSet<QString> m_offlineKeys;               ///< of those: the whole drive is gone
    quint64 m_accessCheck = 0;                 ///< newest folder check; older answers drop
    QTimer* m_accessRecheckTimer = nullptr;    ///< re-asks while a folder is gone (mount comes back)

    /// Folders holding an individually shared file — bold in the tree like a shared one.
    QStringList m_singleSharedDirs;
    /// thePrefs.sharedDirs() and m_singleSharedDirs as lookups, rebuilt when a list changed
    struct ListedDirs {
        QStringList dirs;
        SharedDirState::DirIndex index;
        const SharedDirState::DirIndex& of(const QStringList& now)
        {
            if (now != dirs) {
                dirs = now;
                index = SharedDirState::DirIndex(now);
            }
            return index;
        }
    };
    ListedDirs m_sharedIndex;
    ListedDirs m_singleIndex;
    int m_dirStateFetchId = 0;   // the newest GetSharedDirState; older replies are dropped

    /// Fetch the shared directories and single-file folders, then re-mark the tree.
    void syncSharedDirState();
    /// Shared overlay and bold state of one "All Directories" item.
    void applyShareState(QTreeWidgetItem* item);
    /// The shared directories as children of "Shared Directories", nested like MFC.
    void rebuildSharedDirsNode();
    void updateSharedDirTips();
    /// Path of a folder node and why it is greyed, if it is
    [[nodiscard]] QString folderTip(const QString& path) const;
    /// Asks which shared/incoming folders are gone (worker or core), then sets icons
    void checkFolderAccess();
    /// The warning overlay on every folder node in m_noAccessKeys
    void applyFolderAccess();
    void showSharedDirMenu(QTreeWidgetItem* item, const QPoint& globalPos);
    /// The folder a tree drag would share when dropped on @p target; empty when the
    /// drag is not a shareable unshared folder or the target does not take one.
    [[nodiscard]] QString dropSharePath(const QTreeWidgetItem* dragged, const QTreeWidgetItem* target) const;
    /// Files/folders dropped from the desktop onto the file list (MFC CShareDropTarget).
    /// True when the event was taken.
    bool handleExternalShareDrop(QEvent* event);
    /// A drag from outside the app carrying local paths, and a core on this host
    [[nodiscard]] bool acceptsExternalShareDrop(const QDropEvent* event) const;
    /// Shares the dropped files one by one and the dropped folders as shared dirs
    void shareDroppedPaths(const QList<QUrl>& urls);
    /// The nodes under Incoming / Incomplete Files, from the category list.
    void rebuildCategoryNodes(const QList<std::pair<QString, QString>>& categories);
    /// "Hashing (n)" on the tree node; plain "Hashing" when the queue is empty.
    void updateHashingNode(int count);
    /// Hashes of every file the list shows right now, in view order.
    [[nodiscard]] QStringList listedHashes() const;
    /// Del in the folder tree: Unshare Directory on the current folder, when shared
    void unshareCurrentFolder();

    // Filesystem tree helpers
    /// The core's folders below @p parentItem (IPC ListFolders for a remote core)
    void populateFilesystemChildren(QTreeWidgetItem* parentItem);
    /// UNC share roots of the shared list under "All Directories", once the drives are in
    void syncUncRoots();
    void addFilesystemChild(QTreeWidgetItem* parent, const QString& path,
                            const QString& displayName, bool hasSubfolders, int index = -1);
    /// Folders below @p parent become @p rows: gone ones drop, new ones slot in,
    /// kept ones keep their loaded subtree and expansion
    void mergeFilesystemChildren(QTreeWidgetItem* parent, const QList<FolderEntry>& rows);
    /// "All Directories": a node per NAS (name, its shares), gone ones dropped
    void mergeServerNodes(const QList<std::pair<QString, QList<FolderEntry>>>& servers);
    /// The loaded "All Directories" item of @p path ("" = that node itself)
    [[nodiscard]] QTreeWidgetItem* findFilesystemItem(const QString& path) const;
    /// Another core: its disk replaces the loaded folders
    void resetFilesystemTree();
    /// MoveEd3kFileKey of each file (hops.md §1: asks first).
    void moveEd3kKey(const QStringList& hashes, bool toAnon);
    /// #212: drop these torrents from the Torrents list, files stay (shared as before)
    void removeTorrentsKeepFiles(const QList<QPair<QString, QString>>& torrents);
    /// "Share as ed3k Folder..." for a folder of the core's disk
    void addShareEd3kFolderAction(QMenu* menu, const QString& path);
    void addRemoveTorrentAction(QMenu* menu, const QList<QPair<QString, QString>>& torrents);
    [[nodiscard]] static QList<QPair<QString, QString>> torrentsOf(const std::vector<const SharedFileRow*>& rows);
    [[nodiscard]] std::vector<const SharedFileRow*> rowsUnder(const QString& dir) const;

    QString m_fsTreeCore;   ///< host:port whose folders "All Directories" holds
    bool m_coreWindows = false;   ///< drive letters among its roots: UNC shares apply
};

} // namespace eMule
