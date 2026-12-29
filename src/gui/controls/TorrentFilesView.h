#pragma once

/// @file TorrentFilesView.h
/// @brief The files of one torrent as a folder tree: size, progress, priority and
///        availability, with check boxes and a priority menu.
///
/// Shared by TorrentListsPane and TorrentDetailsDialog; fed from their
/// GetTorrentDetails replies. Rows update in place, so selection and open folders stay.

#include "controls/AbstractListView.h"

#include <QHash>
#include <QList>
#include <QString>

#include <optional>

class QCborArray;

namespace eMule {

class IpcClient;

class TorrentFilesView : public ListTreeWidget {
    Q_OBJECT

public:
    enum Column { FileName = 0, FileSize, FileProgress, FileDownload, FilePriority, FileAvailability, FileColCount };

    /// @p headerKey: the UiState key its column layout is kept under
    explicit TorrentFilesView(const QString& headerKey, QWidget* parent = nullptr);

    void setIpcClient(IpcClient* ipc) { m_ipc = ipc; }
    /// Empties the list; the next applyFiles() is @p id's.
    void setTorrentId(const QString& id);

    /// The `files` array of a GetTorrentDetails reply.
    /// @p hasPeers: missing pieces can come, @p paused: muted bars
    void applyFiles(const QCborArray& files, bool hasPeers, bool paused);
    [[nodiscard]] int fileCount() const { return m_fileCount; }

    /// The priorities an edit would send, one per file. Public for tests.
    [[nodiscard]] QList<int> prioritiesFromChecks() const;
    /// Folder of a row below the save path, '/' separated: a file's own, a folder row itself.
    /// Public for tests.
    [[nodiscard]] QString folderOf(const QTreeWidgetItem* item) const;

signals:
    /// Priorities went to the daemon.
    void changed();
    /// Preview of one file of the torrent shown.
    void previewRequested(const QString& torrentId, int fileIndex, const QString& fileName);
    /// Open @p folder, relative to the torrent's save path.
    void openFolderRequested(const QString& torrentId, const QString& folder);

private:
    QTreeWidgetItem* folderItem(const QString& path, QHash<QString, QTreeWidgetItem*>& folders);
    void sumFolders();
    void onFilesContextMenu(const QPoint& pos);
    void onFileItemChanged(QTreeWidgetItem* item, int column);
    void setSelectedPriority(int priority);
    void sendPriorities(const QList<int>& priorities);

    IpcClient* m_ipc = nullptr;
    QString m_id;
    QString m_root;   ///< the torrent's own folder ("Album/"), left out of the rows
    int m_fileCount = 0;

    /// libtorrent priority per file index, as last reported
    QList<int> m_priorities;
    /// file rows are being filled from a reply, not edited
    bool m_updating = false;
    /// Hash of the file list shown; unset: fill in whatever comes
    std::optional<size_t> m_shownFiles;
    bool m_checkSendQueued = false;
};

} // namespace eMule
