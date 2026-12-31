#pragma once

/// @file TorrentPanel.h
/// @brief The Torrents tab: the BitTorrent download list.
///
/// A standalone tab like UsenetPanel. The GUI links eMule::Core and eMule::Ipc
/// only, never eMule::Bt: every row comes off the wire as CBOR (BtBridge.cpp).
/// Polls GetTorrents while visible and upserts rows on the 950-954 pushes.
/// Category tabs as Transfers and Usenet: one shared list (CategoryTabBar).

#include <QCborMap>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QWidget>

#include "ipc/IpcMessage.h"

class QAction;
class QLabel;
class QMenu;
class QMimeData;
class QPushButton;
class QSplitter;
class QTreeView;

namespace eMule {

class CategoryTabBar;
class IpcClient;
class PanelPoller;
class FilterEdit;
class ActionSidebar;
class StatusFilterBar;
class TorrentDetailsDialog;
class TorrentFilterProxy;
class TorrentListModel;
class TorrentListsPane;
struct DetailWalker;
struct TorrentRow;

class TorrentPanel : public QWidget {
    Q_OBJECT

public:
    explicit TorrentPanel(QWidget* parent = nullptr);
    ~TorrentPanel() override;

    void setIpcClient(IpcClient* ipc);

    /// Add .torrent files from disk (a script's command line), no dialog.
    /// The bytes travel, not the path. @p askKnown: ask first about ones removed before.
    void addTorrentFiles(const QStringList& paths, bool askKnown = true);

    /// Add one .torrent's bytes without asking (a search row). @p name for messages.
    /// @p wantedFiles: the file indices to download; empty = all.
    void addTorrentData(const QString& name, const QByteArray& torrent, const QList<int>& wantedFiles = {});

    /// Add BitTorrent magnets (a clicked or pasted link), no dialog.
    /// @p askKnown: ask first about ones removed before.
    void addMagnets(const QStringList& magnets, bool askKnown = true);

    /// Ask for magnets (one per line), save path and "start paused".
    /// @p prefill lands in the box, for a paste that wants a second look.
    void promptAddMagnets(const QStringList& prefill = {});

    /// Pick .torrent files, then the same save path / paused choice.
    void promptAddTorrentFiles();

    /// The Add Torrent dialog (file tree, save path, paused) for .torrent files on disk.
    void promptAddTorrentPaths(const QStringList& paths);

    /// promptAddTorrentPaths shortly after: files arriving together (a Finder/Explorer
    /// selection is one open event per file, a drop) share one dialog.
    void queueAddTorrentPaths(const QStringList& paths);

    /// One .torrent's bytes (an ed3k room post) in the Add Torrent dialog; nothing added without OK.
    void promptAddTorrentData(const QString& name, const QByteArray& torrentBytes);

    /// Every local .torrent in @p mime into the Add Torrent dialog, after the drop returns.
    /// False when there was none.
    bool acceptTorrentDrop(const QMimeData* mime);

    /// "Add Magnet Link…", shared with the Tools menu.
    [[nodiscard]] QAction* addMagnetAction() const { return m_addMagnetAction; }

    /// Select the first torrent once the list has rows and show @p tab: 0-2 the pane's
    /// Peers/Trackers/Files, 3-5 the inspector's Info/Activity/Options. For --subtab.
    void switchToSubTab(int tab);

    /// For Preview and a category tab's "Open Incoming Folder": the daemon's stream token
    /// (IpcClientHandler "streamToken").
    void setStreamToken(const QString& token);

    /// The inspector of torrent @p id (a row of Transfers), also while this panel is hidden.
    void showDetails(const QString& id);
    /// Plays the largest playable file of torrent @p id, or shows what its archive holds.
    void previewTorrent(const QString& id);

    /// The engine as last reported by GetBtStatus / PushBtStatus.
    [[nodiscard]] bool engineRunning() const;

    /// Re-read the Display options this panel acts on: the status filter row.
    void applyDisplayOptions();

    [[nodiscard]] TorrentListModel* model() const { return m_model; }
    [[nodiscard]] TorrentFilterProxy* filterProxy() const { return m_proxy; }
    [[nodiscard]] TorrentListsPane* listsPane() const { return m_pane; }

signals:
    /// Open Options at the BitTorrent page.
    void optionsRequested();

protected:
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private:
    void setupUi();
    /// .torrent files, or files / a folder for the Torrent Creator
    [[nodiscard]] bool takesDrop(const QMimeData* mime) const;
    void createSidebar();
    /// Sidebar Connect / Disconnect: DHT and trackers only, torrents go on.
    void onConnectToggle();
    void updateConnectAction();
    QWidget* createFilterBar();
    void setFilter(int filter);
    void updateFilterCounts();
    void onSelectionChanged();
    [[nodiscard]] DetailWalker makeWalker(const QString& id);
    void refresh();
    void requestStatus();
    void applyStatus(const QCborMap& status);

    [[nodiscard]] QStringList selectedIds() const;
    [[nodiscard]] const TorrentRow* currentRow() const;

    void onContextMenu(const QPoint& pos);
    /// Pause/Resume/Recheck/Reannounce: one [id] request per selected torrent.
    void sendForSelection(Ipc::IpcMsgType type);
    void onRemove();
    void onOpenFolder();
    /// @p folder of torrent @p id below its save path; empty: the torrent's own
    void openFolderOf(const QString& id, const QString& folder);
    /// Preview: the selected file, or the torrent's largest playable one (else its largest).
    void onPreview();
    /// Stream one file to PreviewApps.dat's player or the default one; an archive: its contents.
    void previewTorrentFile(const QString& id, int fileIndex, const QString& name);
    void onCopyMagnet();
    /// Edit Trackers… for the whole selection (#143).
    void onEditTrackers();
    void editTrackers(const QStringList& ids, const QList<QStringList>& urls);
    /// Options… for the whole selection (#143).
    void onEditOptions();
    /// "Move To Folder..." (#187): the selected torrents' data to one folder.
    void onMoveToFolder();
    void onRename();
    void editOptions(const QStringList& ids, const QList<QCborMap>& options);
    /// "Save Torrent File…" (#196): the .torrent of each selected torrent with metadata.
    void onSaveTorrentFiles();
    void onPasteMagnets();

    /// The torrent half of a category tab's menu (CategoryTabBar::menuRequested).
    void populateCategoryMenu(QMenu* menu, int index);
    /// "transferring/total" per tab, with "Show download info on category tabs".
    void updateCategoryTabInfo();
    /// "Assign To Category" for @p ids; 0 takes them out of their category.
    void sendSetCategory(const QStringList& ids, int category);
    /// Torrents the tab of @p category shows (its view filter applied).
    [[nodiscard]] QStringList idsInCategory(int category) const;
    /// Pause / Resume / Remove every torrent of a tab, one request each.
    void sendForIds(const QStringList& ids, Ipc::IpcMsgType type);
    /// The tab bar's category titles, index 0 first, for the add dialogs; empty before the list came.
    [[nodiscard]] QStringList categoryChoices() const;
    /// The selected tab, the category an add dialog starts with.
    [[nodiscard]] int currentCategory() const;

    /// GetTorrentDetails for the file rows of @p id.
    void fetchFiles(const QString& id);
    /// The selected file rows to @p priority, per torrent.
    void setFilePriority(int priority);

    void updateActions();
    void updateSummary();

    IpcClient* m_ipc = nullptr;
    PanelPoller* m_poller = nullptr;
    QString m_streamToken;

    QTreeView* m_view = nullptr;
    TorrentListModel* m_model = nullptr;
    CategoryTabBar* m_categoryTabBar = nullptr;
    qint64 m_serial = 0;   ///< of the last GetTorrents reply, 0 = none
    TorrentFilterProxy* m_proxy = nullptr;
    ActionSidebar* m_sidebar = nullptr;
    StatusFilterBar* m_filterBar = nullptr;
    FilterEdit* m_textFilter = nullptr;   ///< #282: ext controls only
    QSplitter* m_splitter = nullptr;
    TorrentListsPane* m_pane = nullptr;

    QLabel* m_summary = nullptr;
    QPushButton* m_optionsButton = nullptr;

    QAction* m_addFileAction = nullptr;
    QAction* m_addMagnetAction = nullptr;
    QAction* m_pauseAction = nullptr;
    QAction* m_resumeAction = nullptr;
    QAction* m_removeAction = nullptr;
    QAction* m_recheckAction = nullptr;
    QAction* m_reannounceAction = nullptr;
    QAction* m_connectAction = nullptr;    ///< sidebar only, "Show more controls"
    QAction* m_editTrackersAction = nullptr;
    QAction* m_optionsAction = nullptr;
    QAction* m_moveAction = nullptr;
    QAction* m_renameAction = nullptr;   // #367
    QAction* m_locateAction = nullptr;   // #224
    QAction* m_openFolderAction = nullptr;
    QAction* m_previewAction = nullptr;
    QAction* m_copyMagnetAction = nullptr;
    QAction* m_saveTorrentAction = nullptr;
    QAction* m_pasteMagnetAction = nullptr;
    QAction* m_detailsAction = nullptr;
    QAction* m_categoryAction = nullptr;   ///< sidebar only, the menu has a submenu

    QCborMap m_status;
    bool m_statusKnown = false;
    QStringList m_queuedPaths;   ///< queueAddTorrentPaths, not shown yet

    QPointer<TorrentDetailsDialog> m_detailsDialog;
    /// switchToSubTab() waiting for the first rows; -1 = none
    int m_pendingSubTab = -1;
    /// Expanded torrents: their files refresh with the poll
    QSet<QString> m_expanded;
};

} // namespace eMule
