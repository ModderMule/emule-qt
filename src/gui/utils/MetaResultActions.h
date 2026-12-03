#pragma once

/// @file MetaResultActions.h
/// @brief Actions on eNode torrent/Usenet/web/container search rows, including the login detour.
///
/// Usenet "Download" queues the NZB daemon-side (DownloadMetaResult); "Save NZB
/// File", "Save Torrent File" and "Save Container File" fetch the metafile and
/// save it here for another client; a web row's links open in WebLinksDialog, and
/// its Download hands them to the Hoster tab, a container's Download opens it there. A torrent's Download fetches the .torrent for the
/// Torrents tab, a magnet-only one hands its magnet there; with BitTorrent off or
/// not built the .torrent is saved and the magnet copied, for another client.
/// Any fetch may answer
/// AuthRequired / AccountInactive: one MetaAccountDialog per server opens, and
/// every request that hit it is retried once it accepts.

#include "dialogs/MetaResultDetailDialog.h"

#include <QCborMap>
#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>

#include <functional>
#include <optional>

class QWidget;

namespace eMule {

class IpcClient;
class MetaAccountDialog;
class SearchResultsModel;

class MetaResultActions : public QObject {
    Q_OBJECT

public:
    /// One row, as the panel knows it.
    struct Row {
        QString hash;
        QString name;
        int kind = 0;   ///< enodemeta::Kind
        QCborMap ref;   ///< SearchResultRow::metaRef(), for a row whose search is gone
        QString magnet;
        /// Hashes of the other picked rows of the same NZB (DownloadMetaResult field 7)
        /// or torrent (FetchMetaFile field 4)
        QStringList siblingHashes;
        /// NZB: files unchecked in the Details window; nullopt = not chosen there
        std::optional<QList<int>> unchecked;
        /// Torrent: files checked in the Details window (empty = all); nullopt = not
        /// chosen there, then a file row downloads only its own file
        std::optional<QList<int>> keptFiles;
        /// NZB: archive entries to extract (Details › Archive), first volume → paths
        QHash<QString, QStringList> keptEntries;
        /// NZB: an archive password a contents record carried
        QString entryPassword;

        [[nodiscard]] bool isNzb() const { return kind == 3; }
        [[nodiscard]] bool isContainer() const { return kind == 6; }
    };

    MetaResultActions(IpcClient* ipc, QWidget* parentWidget);

    /// Queue Usenet rows in eMuleQt's Usenet downloader: one request per NZB,
    /// its other picked rows as siblings (usenetMetaSelectedFileOnly keeps those files).
    void downloadUsenet(quint32 searchID, const QList<Row>& rows, int category,
                        QPointer<SearchResultsModel> model);

    /// Download pressed in a Details window; @p unchecked and @p kept as downloadRequested() gives them.
    /// @p entries, @p password: Details › Archive's "Download Archive, Extract Checked", else empty.
    using DetailsDownload = std::function<void(const QList<int>& unchecked, const QList<int>& kept,
                                               const QHash<QString, QStringList>& entries, const QString& password)>;

    /// Save the .torrent/.nzb/.dlc behind @p rows: a file dialog for one, a folder for several.
    void saveMetaFiles(quint32 searchID, const QList<Row>& rows);

    /// Fetch each web row's links and show them, a dialog a row.
    void showWebLinks(quint32 searchID, const QList<Row>& rows);

    /// Fetch each web row's links and start them in the Hoster tab, one download a
    /// file with its mirrors; links shown instead while hoster downloads are off.
    void downloadWebLinks(quint32 searchID, const QList<Row>& rows);

    /// Magnet-only torrents: their magnets to the clipboard, one a line.
    static void copyMagnets(const QList<Row>& rows);

    /// Magnet-only torrents' Download: to the Torrents tab, else copyMagnets.
    void handOverMagnets(const QList<Row>& rows);

    /// Torrents with a .torrent: fetch each for the Torrents tab (its magnet when
    /// the fetch fails), else saveMetaFiles. One fetch per torrent: picked file rows
    /// of it download just those files, a whole-torrent row all of them.
    void addTorrents(quint32 searchID, const QList<Row>& rows);

    /// Link containers' Download: fetch each and open it in the Hoster tab, its links
    /// asked about there; saved instead (saveMetaFiles) while hoster downloads are off.
    void openContainers(quint32 searchID, const QList<Row>& rows);

    /// One indexer row, for saveIndexerFiles.
    struct IndexerFile {
        QString resultId;
        QString title;
        bool usenet = true;
    };
    /// Save the .torrent/.nzb behind indexer rows for another client (InspectIndexerResult
    /// raw): a file dialog for one, a folder for several. A magnet-only answer is copied.
    void saveIndexerFiles(quint32 searchID, const QList<IndexerFile>& rows);
    /// Torrent indexer rows: their magnets to the clipboard, all in one copy (one fetch a
    /// row, no dialog). A row with a .torrent: the magnet of its info hash.
    void copyIndexerMagnets(quint32 searchID, const QList<IndexerFile>& rows);

    /// Details of a torrent (not magnet-only) or Usenet row: the daemon fetches
    /// and parses the file, a MetaResultDetailDialog shows it. Its Download runs
    /// @p onDownload; the daemon still has the file then.
    void showDetails(quint32 searchID, const Row& row, const MetaResultDetailDialog::RowInfo& info,
                     DetailsDownload onDownload);

    /// The same for an indexer row (InspectIndexerResult).
    void showIndexerDetails(quint32 searchID, const QString& resultId,
                            const MetaResultDetailDialog::RowInfo& info, DetailsDownload onDownload);

    /// Account status / log out for a server (server list).
    void manageAccount(const QString& serverAddr, const QString& serverName);

private:
    void sendDownload(quint32 searchID, const Row& row, int category, bool force,
                      QPointer<SearchResultsModel> model);
    /// FetchMetaFile for @p row, login detour included. @p onData gets the reply's
    /// map; a failure warns with @p failText (%1 name, %2 reason) unless @p onFail
    /// handles it. @p inspect: the daemon parses the file too (Details).
    /// @p onCancel: the login asked for was cancelled (nothing else is called).
    void fetchMeta(quint32 searchID, const Row& row, const QString& failText,
                   std::function<void(const QCborMap& data)> onData,
                   std::function<bool(const QString& reason)> onFail = {}, bool inspect = false,
                   std::function<void()> onCancel = {});
    void fetchAndSave(quint32 searchID, const Row& row, const QString& path, bool pathIsDir);
    void fetchAndShowLinks(quint32 searchID, const Row& row);
    void fetchAndDownloadLinks(quint32 searchID, const Row& row);
    void fetchAndAddTorrent(quint32 searchID, const Row& row);
    void fetchAndOpenContainer(quint32 searchID, const Row& row);
    void fetchAndSaveIndexer(quint32 searchID, const IndexerFile& row, const QString& path, bool pathIsDir);
    /// InspectIndexerResult raw for @p row: @p done gets its magnet, empty when none.
    void fetchIndexerMagnet(quint32 searchID, const IndexerFile& row, std::function<void(const QString&)> done);

    /// Handle an auth failure: open (or reuse) the server's dialog, retry on accept,
    /// @p onCancel on reject. Returns false when @p meta is no auth problem.
    bool handleAuth(const QCborMap& meta, std::function<void()> retry,
                    std::function<void()> onCancel = {});
    void warn(const QString& text);
    /// A Details dialog, shown, its Download wired to @p onDownload.
    MetaResultDetailDialog* openDetails(const MetaResultDetailDialog::RowInfo& info,
                                        DetailsDownload onDownload);

    IpcClient* m_ipc;
    QPointer<QWidget> m_parent;
    QHash<QString, QPointer<MetaAccountDialog>> m_dialogs;
    struct PendingRetry {
        std::function<void()> retry;
        std::function<void()> onCancel;
    };
    QHash<QString, QList<PendingRetry>> m_retries;
};

} // namespace eMule
