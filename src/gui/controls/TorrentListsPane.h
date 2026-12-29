#pragma once

/// @file TorrentListsPane.h
/// @brief The lists of the selected torrent under the Torrents list: Peers, Trackers
///        and Files, as in Transmission's inspector.
///
/// Off GetTorrentDetails, polled only while visible. Rows update in place so the
/// selection survives a poll. The non-list pages (Info, Activity, Options) are in
/// TorrentDetailsDialog.

#include <QCborMap>
#include <QString>
#include <QWidget>

class QCborArray;
class QCheckBox;
class QLabel;
class QStackedWidget;
class QTabWidget;
class QToolButton;
class QTreeWidget;

namespace eMule {

class IpcClient;
class PanelPoller;
class TorrentFilesView;

/// One line per letter of Transmission's peer status @p flags, for a tooltip.
[[nodiscard]] QString torrentPeerFlagsTooltip(const QString& flags);

class TorrentListsPane : public QWidget {
    Q_OBJECT

public:
    enum Tab { TabPeers = 0, TabTrackers, TabFiles };
    enum PeerColumn {
        PeerLock = 0, PeerUp, PeerDown, PeerProgress, PeerStatus, PeerAddress, PeerClient,
        PeerDownloaded, PeerUploaded, PeerSource, PeerColCount
    };
    enum TrackerColumn {
        TrackerUrl = 0, TrackerTier, TrackerStatus, TrackerNext, TrackerSeeds, TrackerPeers,
        TrackerDownloaded, TrackerColCount
    };

    explicit TorrentListsPane(QWidget* parent = nullptr);

    void setIpcClient(IpcClient* ipc);

    /// The torrent to show; empty shows the "select a torrent" note.
    void setTorrentId(const QString& id);
    [[nodiscard]] QString torrentId() const { return m_id; }
    /// Asks the daemon now instead of on the next poll.
    void refresh();

    /// Apply one GetTorrentDetails reply. Public for tests.
    void applyDetails(const QCborMap& details);

    [[nodiscard]] QTabWidget* tabs() const { return m_tabs; }
    [[nodiscard]] QTreeWidget* peersTree() const { return m_peers; }
    [[nodiscard]] QTreeWidget* trackersTree() const { return m_trackers; }
    [[nodiscard]] TorrentFilesView* filesTree() const { return m_files; }

signals:
    /// A Files or Trackers edit went to the daemon.
    void changed();
    /// Preview of one file of the torrent shown.
    void previewRequested(const QString& torrentId, int fileIndex, const QString& fileName);
    /// TorrentFilesView::openFolderRequested
    void openFolderRequested(const QString& torrentId, const QString& folder);

private:
    void buildUi();
    QWidget* buildTrackersPage();
    void poll();
    void showNote(const QString& text);

    /// @p ed3kPeers: the ed3k sources of a torrent joined with ed3k (Ed3kJobSource rows)
    /// @p candidates: candidate files feeding its files (#320), as peers
    void applyPeers(const QCborArray& peers, const QCborArray& ed3kPeers = {}, const QCborArray& candidates = {});
    void applyTrackers(const QCborArray& trackers);
    void updateTrackerVisibility();

    void onAddTrackers();
    void onRemoveTrackers();
    void onReannounce();
    void sendTrackerRequest(int type, const QStringList& urls);

    IpcClient* m_ipc = nullptr;
    PanelPoller* m_poller = nullptr;
    QString m_id;

    QStackedWidget* m_stack = nullptr;
    QLabel* m_note = nullptr;
    QTabWidget* m_tabs = nullptr;
    QTreeWidget* m_peers = nullptr;
    QTreeWidget* m_trackers = nullptr;
    TorrentFilesView* m_files = nullptr;
    QCheckBox* m_showBackup = nullptr;
    QToolButton* m_removeTracker = nullptr;
};

} // namespace eMule
