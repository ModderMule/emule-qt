#pragma once

/// @file HosterPanel.h
/// @brief The Hoster tab: downloads from links at file hosters (hoster.md).
///
/// A standalone tab like TorrentPanel (tabs: Downloads, Link Grabber, Uploads with hoster uploads); rows come from the core as CBOR (Ed3kHosterBridge,
/// 1100-1109 and the pushes 1150-1154). Image puzzles of the resolver are shown here in a
/// dialog of their own, whichever tab is open. No MFC original: laid out like the Torrents tab.
/// Items of a package (a search row, a named batch of links, a folder link) are children of
/// one package row; packages never nest. A state filter row as the Torrents tab's. Link containers (DLC, RSDF, CCF) open here too:
/// by the Open DLC button, the context menu, a drop, the desktop or a container search row
/// (their bytes go to the core).

#include "app/ClickNLoadServer.h"
#include "controls/AbstractListView.h"

#include <QCborArray>
#include <QCborMap>
#include <QHash>
#include <QMap>
#include <QPointer>
#include <QSet>
#include <QWidget>

#include "utils/SortHold.h"
#include "utils/StringPool.h"

class QAction;
class QCheckBox;
class QDragEnterEvent;
class QDragMoveEvent;
class QDropEvent;
class QInputDialog;
class QLabel;
class QMenu;
class QMimeData;
class QTabWidget;
class QTimer;
class QTreeWidget;
class QTreeWidgetItem;

namespace eMule {

class ActionSidebar;
class HosterHostsDelegate;
class HosterPuzzleDialog;
class IpcClient;
class LinkGrabberPanel;
class HosterUploadsPanel;
class PanelPoller;
class CategoryTabBar;
class FilterEdit;
class ElidedLabel;
class HighSpeedCreditsLabel;
class StatusFilterBar;

namespace Ipc {
class IpcMessage;
}

/// One download as the panel keeps it, read once from its IPC map: a QCborMap per row cost
/// 3.4 KB, its key names in each, and searched them linearly per value.
struct HosterItem {
    qint64 id = 0;           ///< 0: none
    qint64 packageId = 0;
    qint64 size = 0;
    qint64 done = 0;
    qint64 speed = 0;
    qint64 waitUntil = 0;
    int state = 0;           ///< Ed3kHosterJoin::State
    int reason = 0;          ///< Ed3kHosterJoin::Reason
    int mirrorNo = 0;
    int mirrors = 0;
    int priority = 0;
    int category = 0;
    int packagePriority = 0;
    int find = 0;
    int packageFind = 0;
    int movePermille = -1;   ///< -1: not moving
    int servedState = 0;
    bool archivePart = false;
    bool verified = false;
    bool muxed = false;
    bool viaProxy = false;
    bool unverified = false;
    bool hadProxy = false;
    bool served = false;
    bool proxyCache = false;
    QString url;
    QString name;
    QString host;
    QString package;
    QString archiveSet;
    QString reasonArg;
    QString missing;
    QString servedError;
    QString node;
    QString nodeName;
    QString fileDir;         ///< with its '/'
    QString fileBase;

    [[nodiscard]] QString file() const { return fileDir + fileBase; }

    /// @p pool: one buffer for what many rows repeat (host, package, folder).
    [[nodiscard]] static HosterItem fromCbor(const QCborMap& m, StringPool& pool);
    bool operator==(const HosterItem&) const = default;
};

class HosterPanel : public QWidget {
    Q_OBJECT

public:
    explicit HosterPanel(QWidget* parent = nullptr);
    ~HosterPanel() override;

    void setIpcClient(IpcClient* ipc);
    /// Adds hoster links without asking (a pasted or clicked link). @p package: see below.
    void addLinks(const QStringList& links, const QString& package = {});
    /// One download per entry of @p files: its first link, the others mirrors the core
    /// goes on with when that one fails (web search rows). @p package not empty: a new
    /// package of that name; @p packageId not 0: join that package instead.
    /// @p passwords: archive passwords for the unpack. @p paused: they wait as Paused.
    /// @p destDir: they land and are shared there (empty: the core's remembered Add Links folder,
    /// else incoming). @p remember: @p destDir is the Add Links dialog's, the core keeps it as that.
    void addLinks(const QList<QStringList>& files, const QString& package = {}, qint64 packageId = 0,
                  const QStringList& passwords = {}, bool paused = false, const QString& destDir = {},
                  bool remember = false);
    /// Asks for links, package, passwords, folder, paused; @p prefill lands in the box.
    void promptAddLinks(const QStringList& prefill = {});
    /// GetEd3kStatus "credit": the HighSpeed Credits counter.
    void setCreditStatus(const QCborMap& credit);
    /// PushEd3kCredits: the counters alone.
    void setCreditCounters(const QCborMap& counters);
    /// Whether the HighSpeed Credits counter is on screen (the core reads the balance more often).
    [[nodiscard]] bool creditsShown() const;
    [[nodiscard]] QAction* addLinksAction() const { return m_addAction; }
    /// Sends each link container in @p paths to the core; a dialog asks which links to add.
    /// @p toGrabber: the core puts them into the Link Grabber, no dialog
    void openContainerFiles(const QStringList& paths, bool toGrabber = false);
    /// Sends one container's bytes (@p name: its file name, for the format) to the core.
    void openContainerData(const QString& name, const QByteArray& containerData, bool toGrabber = false);
    /// A file dialog for link containers, then openContainerFiles().
    void promptOpenContainer();
    /// Opens the container files of a drop (the main window's too). False: none in it.
    /// @p toGrabber: dropped onto the Link Grabber, added there at once
    bool acceptContainerDrop(const QMimeData* mime, bool toGrabber = false);
    /// Asks for the password of the encrypted archives of @p ids (one dialog per package, else
    /// per folder; one for a whole selection, #143); the core keeps it with the package,
    /// tries it first and extracts again. Opens by itself when an extraction ends wanting one.
    void promptArchivePassword(const QList<qint64>& ids);
    /// An archive set the Extract entry can take.
    struct ExtractSet {
        qint64 id = 0;       ///< one of its items
        QString extracted;   ///< the folder it was extracted to; empty: not yet
    };
    /// Sets of @p ids whose parts are all complete: of a complete package, or of one with several
    /// archives; without a package only an archive in one part.
    [[nodiscard]] QList<ExtractSet> extractable(const QList<qint64>& ids) const;
    /// Asks before files extracted earlier are overwritten.
    void extractArchives(const QList<ExtractSet>& sets);
    /// Where a premium account at @p host is renewed; empty: no domain name.
    [[nodiscard]] static QUrl renewUrl(const QString& host);
    /// Re-read the Display options this panel acts on: the status filter row.
    void applyDisplayOptions();
    /// Hoster downloads on (ed3kHosterEnabled), as the core last reported.
    [[nodiscard]] bool hostersEnabled() const { return m_enabled; }
    /// A Click'n'Load post of a page (ClickNLoadServer) to the core; @p done answers the page.
    /// The links come back to this GUI only, which asks which to add.
    void addClickNLoad(const ClickNLoadServer::Post& post, const ClickNLoadServer::Done& done);
    /// Hoster links in @p text (the clipboard): into the Link Grabber when it is on, else
    /// crawled and a dialog asks which to add. @p clipboard: links no plugin takes are ignored.
    void grabLinks(const QString& text, const QString& source, bool clipboard);
    /// The core's switch: the clipboard is watched for hoster links (ed3kHosterClipboard).
    [[nodiscard]] bool watchesClipboard() const { return m_enabled && m_watchClipboard; }
    /// The Link Grabber tab is there (ed3kHosterLinkGrabber).
    [[nodiscard]] bool linkGrabberOn() const { return m_grabberOn; }
    [[nodiscard]] LinkGrabberPanel* linkGrabber() const { return m_grabber; }
    void showLinkGrabber();
    /// Shows tab @p index of Downloads, Link Grabber, Uploads (--subtab); out of range: none.
    void switchToSubTab(int index);
    /// The daemon's stream token, for Preview (MainWindow::setStreamToken).
    void setStreamToken(const QString& token);
    /// Selects item @p id in the Downloads tab (Details of its row in Transfers).
    void showItem(qint64 id);
    /// Plays the video or audio item through the daemon's stream (seeking: Options).
    void previewItem(qint64 id);

signals:
    /// hostersEnabled() changed
    void hostersEnabledChanged(bool on);
    /// The links of a Click'n'Load post are here: the window comes forward for the dialog.
    void clickNLoadArrived();
    /// watchesClipboard()'s switch changed
    void clipboardWatchChanged(bool on);

protected:
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private:
    void refresh();
    /// GetHosterItems [true]: the ed3k sources of the items joined with ed3k, polled
    void pollSources();
    /// The ed3k sources of @p sources ({id: [row]}) as child rows of their items.
    void applySources(const QCborMap& sources);
    void upsert(const HosterItem& item);
    /// Item @p id; one of id 0 when there is none. Only till m_items changes.
    [[nodiscard]] const HosterItem& itemOf(qint64 id) const;
    void removeRow(qint64 id);
    /// Item @p id and its row go; its packages are summed with the next updateBulkPackages().
    void dropRow(qint64 id);
    void fillRow(QTreeWidgetItem* row, const HosterItem& item);
    /// The row of package @p id, made with @p name when missing: under @p parent (null: top level),
    /// @p proxy: read-only, with the hoster icon.
    QTreeWidgetItem* packageRow(qint64 id, const QString& name, bool proxy = false, QTreeWidgetItem* parent = nullptr);
    /// Sums the children of package @p id into its row; drops the row once empty.
    void updatePackage(qint64 id);
    /// Package rows the bulk fill touched: summed once
    void updateBulkPackages();
    /// Number column (order added) again, when rows came, went or moved
    void renumber();
    /// What the selected items @p ids allow, for the context menu and the sidebar.
    struct RowActions {
        bool served = false;   ///< a row fetched for an ed3k node: read only
        bool pause = false;
        bool resume = false;
        bool retry = false;
        qint64 previewId = 0;    ///< the item Preview plays, 0: none
        QString folderDir;       ///< the folder Open folder shows, empty: none
        QString folderNeeds;     ///< ... and the path that must be there
    };
    [[nodiscard]] RowActions rowActions(const QList<qint64>& ids) const;
    void createSidebar();
    /// The sidebar's buttons follow the selection and its states.
    void updateActions();
    /// Asks, then takes the selection off the list.
    void removeSelected();
    void showContextMenu(const QPoint& pos);
    void act(const QString& op);
    void sendOp(const QList<qint64>& ids, const QString& op);   ///< act() on these items
    /// HosterAction ops with a value (Priority, "Find links on ed3k") for @p packages and @p items
    /// (one request each).
    void sendValue(const QList<qint64>& packages, const QString& packageOp, const QList<qint64>& items,
                   const QString& itemOp, int value);
    void onPuzzle(const Ipc::IpcMessage& msg);
    /// PushHosterAccount: error "code" opens the login's confirmation code window, a result closes it
    void onAccountChecked(const Ipc::IpcMessage& msg);
    void askAccountCode(const QString& host, const QString& user, const QString& title, const QString& text);
    /// The premium of @p user at @p host ran out at @p expiredAt (s, the core's clock; 0: it did
    /// not): asks once to renew it, unless switched off or asked about that hoster in the 30 days before
    void noteExpired(const QString& host, const QString& user, qint64 expiredAt);
    void askRenew(const QString& host, const QString& user);
    void onLinks(const Ipc::IpcMessage& msg);
    /// An OpenHosterContainer result (PushHosterLinks with item 0): which links to add, or why none.
    void onContainer(const QCborMap& container, const QCborArray& links);
    void applyStatus(const QCborMap& ed3kStatus);
    /// Asks (price, who learns the link) and sends "proxy" for @p ids.
    void proxyDownload(const QList<qint64>& ids);
    /// Asks (unproven bytes are lost) and sends "proxyStop" for @p ids.
    void stopProxy(const QList<qint64>& ids);
    void sendAction(qint64 id, const QString& op, const QString& title = {});
    /// Bottom bar: where the selected (else the last moved) proxy download stands.
    void updateProxyFeedback();
    [[nodiscard]] QList<qint64> selectedIds() const;
    /// http(s) links on the clipboard, one per line
    [[nodiscard]] static QStringList clipboardLinks();
    /// The AddHosterLinks request of addLinks().
    [[nodiscard]] static Ipc::IpcMessage addLinksRequest(const QList<QStringList>& files, const QString& package,
                                                         qint64 packageId, const QStringList& passwords, bool paused,
                                                         const QString& destDir, bool remember);
    /// Opens a complete item's folder.
    void openRow(QTreeWidgetItem* row);
    /// @p folder in the file manager; a local core: only when @p needs is there, else told (@p name)
    void openFolderOf(const QString& needs, const QString& folder, const QString& name);
    /// The core runs here: its paths can be checked on this disk
    [[nodiscard]] bool localCore() const;
    void copyLinks();
    /// The item a package's Preview plays: its main video (the largest, samples and trailers
    /// last) among @p ids; 0: none.
    [[nodiscard]] qint64 mainVideoOf(const QList<qint64>& ids) const;
    /// "Move To Folder..." (#187): unfinished items to one folder.
    void moveToFolder();
    /// Pasted links: added, or into the Link Grabber with "open all links" there.
    void pasteLinks(const QStringList& links);
    /// "Find links on ed3k" as the core has it, in both tabs.
    void showFindOnEd3k(bool on);
    /// The user switched it: to the core.
    void sendFindOnEd3k(bool on);
    /// Shows or hides the Link Grabber tab.
    void setGrabberOn(bool on);
    /// Shows only the rows of filter @p filter (persisted in UiState).
    void setFilter(int filter);
    void setTextFilter(const QStringList& tokens, int column);
    /// Status filter row and filter box; packages follow via syncPackageVisibility().
    void applyAllFilters();
    /// Hides item @p row unless it matches the filter; a hidden row is deselected.
    void applyFilter(QTreeWidgetItem* row);
    /// A package row shows while one of its items does.
    static void syncPackageVisibility(QTreeWidgetItem* row);
    void updateFilterCounts();
    /// Whether the tab of @p category shows @p item, its view filter included.
    [[nodiscard]] bool inCategory(const HosterItem& item, int category) const;
    [[nodiscard]] int rowsInCategory(int category) const;
    void populateCategoryMenu(QMenu* menu, int category);
    /// The Category column of @p row; a package's when its items share one.
    void setCategoryCell(QTreeWidgetItem* row, int category);
    /// What the pushes left to sum: the packages of m_bulkPackages, the counts, the proxy line.
    void updateSummaries();
    /// Sorted by Progress, Speed or Status: a push may move its row. One sort per burst then
    /// (m_sortHold); per row the tree lays out again each time.
    [[nodiscard]] bool sortedByLiveColumn() const;
    /// The favicon and server flag of @p host in @p row's Hoster column (none: empty host).
    void setHosterIcon(QTreeWidgetItem* row, const QString& host, bool force = false);
    /// Composes them again for rows of @p host (all: empty), when one came or flags toggled.
    void refreshHosterIcons(const QString& host);
    /// "Show proxy downloads" checked and ext controls on.
    [[nodiscard]] bool proxyRowsShown() const;
    /// GetProxyCache (IPC 1242) while proxyRowsShown().
    void pollProxyCache();
    /// The read-only rows under "Proxy downloads": links fetched for nodes (several of one node: a
    /// package) and cache blobs; a blob a node's row names shows there only. Not shown: all go.
    void applyProxyCache(const QCborArray& rows);

    QPointer<IpcClient> m_ipc;
    ListTreeWidget* m_tree = nullptr;
    HosterHostsDelegate* m_hostsDelegate = nullptr;   ///< the Hoster column: every host of a package
    QLabel* m_statusLabel = nullptr;
    StatusFilterBar* m_filterBar = nullptr;
    int m_filter = 0;
    CategoryTabBar* m_categoryTabBar = nullptr;   ///< the categories of Transfers, Torrents and Usenet
    FilterEdit* m_textFilter = nullptr;   ///< #282: ext controls only
    QStringList m_textTokens;             ///< filter box tokens, matched on m_textColumn
    int m_textColumn = 0;
    PanelPoller* m_sourcePoller = nullptr;
    bool m_bulkFill = false;   ///< refresh() fills: counts once at the end
    bool m_renumber = false;   ///< rows came, went or moved: renumber() has work
    QSet<qint64> m_bulkPackages;   ///< packages to sum after the bulk fill, or by m_summaryTimer
    QTimer* m_summaryTimer = nullptr;   ///< after live pushes: packages, counts, proxy line, once per loop turn
    SortHold m_sortHold;   ///< rows added: one sort per loop turn, not per row
    QAction* m_addAction = nullptr;
    ActionSidebar* m_sidebar = nullptr;   ///< of the Downloads tab
    QAction* m_sidePause = nullptr;
    QAction* m_sideResume = nullptr;
    QAction* m_sideRetry = nullptr;
    QAction* m_sideRemove = nullptr;
    QAction* m_sideFolder = nullptr;
    QAction* m_sidePreview = nullptr;
    QAction* m_sideCopy = nullptr;
    QAction* m_sideCategory = nullptr;
    QList<QPointer<HosterPuzzleDialog>> m_puzzleDialogs;   ///< open ones, for "Skip hoster"
    bool m_enabled = false;
    bool m_loadingItems = false;   ///< the core still reads unfinished items from its temp dirs
    bool m_loadingAll = false;     ///< ... and any package may get some (not known whose they are)
    QSet<qint64> m_loadingPackages;   ///< ... else these packages only
    QMap<qint64, QTreeWidgetItem*> m_rows;
    QMap<qint64, QTreeWidgetItem*> m_packages;   ///< package id -> its row
    QMap<qint64, HosterItem> m_items;
    StringPool m_texts;   ///< of m_items
    QMap<QString, QPointer<QInputDialog>> m_passwordAsks;   ///< open password dialogs by group
    QMap<QString, QPointer<QDialog>> m_codeAsks;   ///< open confirmation code windows by host|user
    QSet<qint64> m_cnlTokens;   ///< Click'n'Load posts of this GUI the core reads
    QSet<qint64> m_grabTokens;  ///< copied links of this GUI the core crawls (GrabLinks ask)
    QTabWidget* m_tabs = nullptr;
    QCheckBox* m_findCheck = nullptr;   ///< "Find links on ed3k", one switch with the Link Grabber's
    bool m_findOnEd3k = true;           ///< the core's ed3kHosterFindOnEd3k
    LinkGrabberPanel* m_grabber = nullptr;
    HosterUploadsPanel* m_uploads = nullptr;   ///< builds with hoster uploads only
    bool m_grabberOn = false;
    bool m_grabAll = false;
    bool m_watchClipboard = false;
    QString m_streamToken;
    HighSpeedCreditsLabel* m_creditsLabel = nullptr;
    ElidedLabel* m_proxyLabel = nullptr;
    qint64 m_proxyItem = 0;   ///< the proxy download that moved last
    QString m_proxyNote;      ///< why a proxy action was refused
    int m_proxyBuy = 1;                  ///< the core's ed3kHosterProxyBuy
    QCheckBox* m_showCache = nullptr;    ///< "Show proxy downloads", ext controls only
    QMap<qint64, HosterItem> m_servedItems;   ///< links fetched for nodes, also while not shown
    QCborArray m_cacheRows;              ///< last GetProxyCache / PushProxyCache rows
    QHash<QString, qint64> m_cacheIds;   ///< "link-size" → its item id
    QHash<qint64, std::pair<qint64, qint64>> m_cacheAt;   ///< item id → (held, ms): speed
    qint64 m_nextCacheId = 0;
};

} // namespace eMule
