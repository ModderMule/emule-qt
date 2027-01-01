#pragma once

/// @file SearchResultsModel.h
/// @brief Tree model for search results in the Search window.
///
/// Top-level rows are files. A file found under more than one name has one child
/// row per name, as MFC's list does (srchybrid/SearchListCtrl.cpp:1151-1210).
/// Usenet PAR2 rows are shown as children of their release's main row, a torrent's files as
/// children of the torrent ("Show more controls"), rows of the same
/// file on another network as children of the row they are merged into: both after the
/// names (the proxy hides their own top-level row).

#include "utils/ClientIcons.h"

#include <QCborArray>
#include <QCborMap>
#include <QHash>
#include <QList>
#include <QSet>
#include <QString>

#include <QAbstractItemModel>
#include <QStringList>

#include <cstdint>
#include <functional>
#include <vector>

namespace eMule {

/// One name a file was found under — a child row of its SearchResultRow.
struct SearchChildRow {
    QString fileName;
    QString directory;
    QString aichHash;
    QString artist;
    QString album;
    QString title;
    QString codec;
    int64_t sourceCount = 0;   ///< sources that reported this name
    int64_t length = 0;
    int64_t bitrate = 0;

    bool operator==(const SearchChildRow&) const = default;
};

/// Row data for one search result (SearchFile) in the results list.
struct SearchResultRow {
    QString hash;
    QString fileName;
    QString fileType;
    QString artist;
    QString album;
    QString title;
    QString codec;
    int64_t fileSize = 0;
    int64_t sourceCount = 0;
    int64_t completeSourceCount = 0;
    int64_t length = 0;
    int64_t bitrate = 0;
    QStringList audioLanguages;      ///< "fr", "pt-BR": stated by an indexer or ed3k publisher, or
    bool audioLanguagesOwn = false;  ///< read from our copy of the file
    QStringList subtitleLanguages;   ///< as audioLanguages
    bool subtitleLanguagesOwn = false;
    QStringList videoQuality;        ///< {"2160p", "DV", "HDR"} (videoQualityOf)
    int knownType = 0;
    QString localFolder;        ///< where this host keeps the file (ext controls column)
    bool seenBefore = false;    ///< on record before this search (daemon seen-files index)
    int seenNames = 0;          ///< names it has been seen under
    int64_t firstSeen = 0;      ///< unix seconds; 0 = not on record
    bool isKad = false;         ///< Kad results carry no complete-source count
    bool kadOrigin = false;     ///< server result the server found on Kad (or a web page): Kad badge
    bool webOrigin = false;     ///< with kadOrigin: found on a web page, web eD2K badge
    int origins = 0;            ///< SearchFile::Origin bits: who answered with an eD2K row
    bool inDirectory = false;   ///< from browsing a client's shared files
    bool isSpam = false;
    bool hasComment = false;
    bool previewPossible = false;   ///< a browsed peer can send preview frames
    int userRating = 0;   // wire value: 6 means a Kad note lookup is running

    // Fake-file verdict (ids from the daemon; empty confidence = not judged)
    QString confidence;
    int fakeScore = 0;
    QStringList fakeReasons;

    // eNode meta row — network from the meta hash (enodemeta::Kind), 0 = eD2K
    int metaKind = 0;
    QString magnet;       ///< torrents only, may be empty
    int64_t metaFlags = 0;   ///< FT_META_FLAGS (META_FLAG_*)
    int64_t metaAgeDays = 0;
    QString metaIndexer;
    QString metaCatalogId;   ///< FT_META_ID, echoed on the metafile fetch
    QString metaIndexerResult;   ///< a configured indexer's row: the daemon fetches it there; empty: a server's
    QCborArray metaServers;  ///< answering servers, [[ip, port], …]
    QString ed3kRoot;        ///< ed3k row (metaKind 7): the file's root, 64 hex digits
    QString ed3kEd2k;        ///< ed3k row: the file's MD4 (its `ed2k` alias), 32 hex digits; empty unknown
    int ed3kSetFiles = 0;    ///< ed3k row of a folder (a set's manifest): files in it, as published; 0 = a file
    int64_t ed3kSetSize = 0; ///< and their total size
    QString ed3kAuthor;      ///< ed3k row: the record's publisher (node ID hex); empty none
    // ed3k filter lists (filter-list.md §3): verdict 0 none, 1 fake, 2 harmful, 3 spam, 4 good
    int ed3kVerdict = 0;
    bool ed3kHidden = false;     ///< a list hides it: kept out unless asked for (§3)
    bool ed3kOwn = false;        ///< the user's own verdict
    bool ed3kShown = false;      ///< "show anyway" chosen
    bool ed3kDisagree = false;
    QString ed3kBy;              ///< the list that said it; empty for the own
    QString ed3kReason;

    QString directory;       ///< folder of a browsed peer's file
    QString aichHash;        ///< empty when the answers gave none, or disagreed
    int kadPublishers = 0;   ///< Kad results: publishers behind the count
    int clientCount = 0;     ///< server results: clients named as sources

    // What a download takes from the result; kept for a restored tab (see fileRef())
    QCborArray clients;      ///< sources, [[ip, port, serverIP, serverPort], …]
    QString aichSeed;        ///< AICH root the row and its names agree on
    bool aichVouched = false;   ///< a server or client gave it, not Kad nodes alone
    QCborArray aichVoters;   ///< the Kad nodes behind an unvouched root
    std::vector<SearchChildRow> children;   ///< empty unless found under several names

    /// Model-assigned identity, never 0. Child indexes carry it as internalId.
    quintptr uid = 0;

    bool operator==(const SearchResultRow&) const = default;

    /// Nobody is known to have the file whole: no complete source, a torrent without
    /// seeders, a Kad file without sources. Never for kinds that state no counts.
    [[nodiscard]] bool knownIncomplete() const;
    [[nodiscard]] bool isMeta() const { return metaKind != 0; }
    [[nodiscard]] bool isTorrent() const { return metaKind == 1 || metaKind == 2; }
    [[nodiscard]] bool isUsenet() const { return metaKind == 3; }
    [[nodiscard]] bool isWeb() const { return metaKind == 5; }
    [[nodiscard]] bool isContainer() const { return metaKind == 6; }
    /// An ed3k file (Ed3kSearch): downloaded by its root (Transfers, network ed3k).
    [[nodiscard]] bool isEd3k() const { return metaKind == 7; }
    /// An ed3k folder: downloaded through the Add ed3k Folder dialog.
    [[nodiscard]] bool isEd3kFolder() const { return isEd3k() && ed3kSetFiles > 0; }
    /// What Size shows and sorts by: of a folder the size of its files.
    [[nodiscard]] int64_t shownSize() const { return isEd3kFolder() ? ed3kSetSize : fileSize; }
    /// A torrent with no .torrent to fetch: its magnet is all there is.
    /// No server named it (SearchFile::isIndexerOnly): never merged, the core takes no candidate from it.
    [[nodiscard]] bool isIndexerOnly() const { return !metaIndexerResult.isEmpty() && metaServers.isEmpty(); }
    [[nodiscard]] bool isMagnetOnly() const { return isTorrent() && (metaFlags & 0x08) != 0; }
    /// Usenet row: meta-hash bytes 6..15, the same for every row of one NZB
    /// (enodemeta.md: the digest covers the release, never the file). Empty otherwise.
    [[nodiscard]] QString usenetReleaseKey() const
    {
        return isUsenet() && hash.size() == 32 ? hash.mid(12).toUpper() : QString();
    }
    /// Torrent or Usenet row: meta-hash bytes 6..15, the same for every row of one
    /// release, its whole-set row and its file rows. Empty otherwise.
    [[nodiscard]] QString metaReleaseKey() const
    {
        return (isUsenet() || isTorrent()) && hash.size() == 32 ? hash.mid(12).toUpper() : QString();
    }
    /// Usenet row standing for the whole NZB (file index 0xFFFF), not one file in it.
    [[nodiscard]] bool isUsenetWholeSet() const
    {
        return isUsenet() && hash.size() == 32 && hash.mid(8, 4).compare(u"FFFF", Qt::CaseInsensitive) == 0;
    }

    /// Meta row for one file of a release (hash file index not 0xFFFF): a torrent's,
    /// NZB's or web page's file, listed because its release matched.
    [[nodiscard]] bool isMetaFileRow() const
    {
        return isMeta() && !isEd3k() && hash.size() == 32
            && hash.startsWith(u"ED2B", Qt::CaseInsensitive)
            && hash.mid(8, 4).compare(u"FFFF", Qt::CaseInsensitive) != 0;
    }

    /// The file's MD4: an eD2K row's hash, an ed3k row's `ed2k` alias; empty for other rows.
    [[nodiscard]] QString ed2kHash() const { return isEd3k() ? ed3kEd2k : isMeta() ? QString() : hash; }
    /// ed2k:// link; empty for meta rows (their hash is not an MD4) but an ed3k row with its MD4.
    /// @p name stands in for the file's own name (a name row).
    [[nodiscard]] QString ed2kLink(const QString& name = {}) const;
    /// urn:ed2k magnet, or the server's magnet for a meta row (empty for Usenet).
    [[nodiscard]] QString magnetLink(const QString& name = {}) const;
    /// What the daemon needs to fetch a meta row whose search is gone (a restored tab).
    [[nodiscard]] QCborMap metaRef() const;
    /// The eD2K row itself, for a daemon that no longer has its search (a restored
    /// tab): details, Kad comments, spam marking, the peer preview and a download's
    /// sources and AICH root work on a file built from this.
    [[nodiscard]] QCborMap fileRef() const;
};

/// A row of the list as the panel acts on it: the file, and the name it was picked
/// under when the row is a child.
struct SearchResultRef {
    const SearchResultRow* row = nullptr;
    const SearchChildRow* child = nullptr;

    explicit operator bool() const { return row != nullptr; }
    /// The child's name on a child row, the file's own otherwise.
    [[nodiscard]] const QString& fileName() const { return child ? child->fileName : row->fileName; }
};

/// Sources behind a row, those of merged rows included.
struct SearchSourceCounts {
    int64_t sources = 0;
    int64_t complete = 0;
    int state = -1;   ///< -1 unknown, 1 somebody has it whole, 0 nobody
};

/// Tree model backing the search results view in the Search panel.
class SearchResultsModel : public QAbstractItemModel {
    Q_OBJECT

public:
    /// True on a child (alternative name) row.
    static constexpr int ChildRole = Qt::UserRole + 1;
    /// True on a file MFC sorts to the bottom: spam, with the spam filter on.
    static constexpr int SpamRole  = Qt::UserRole + 2;
    /// What the filter box matches: the cell's text, of the Networks column its names.
    static constexpr int FilterRole = Qt::UserRole + 3;

    enum Column {
        ColFileName = 0,
        ColSize,
        ColAvailability,
        ColConfidence,   ///< fake-file verdict, beside the count it qualifies
        ColComplete,
        ColType,
        ColArtist,
        ColAlbum,
        ColTitle,
        ColLength,
        ColBitrate,
        ColCodec,
        ColKnown,
        ColSeen,
        // MFC's hidden-by-default columns; appended so saved layouts keep their indexes
        ColFileID,
        ColFolder,
        ColAichHash,
        ColLocalFolder,  ///< not MFC: our copy's folder, ext controls only (#114)
        ColNetworks,     ///< not MFC: what found the file, icons or names
        ColAudioLanguages,   ///< not MFC: flags (#360)
        ColVideoQuality,     ///< not MFC: "2160p DV HDR", from the name or the indexer
        ColSubtitles,        ///< not MFC: flags; only indexers state them, hidden by default
        ColCount
    };

    explicit SearchResultsModel(QObject* parent = nullptr);

    [[nodiscard]] QModelIndex index(int row, int column,
                                    const QModelIndex& parent = {}) const override;
    [[nodiscard]] QModelIndex parent(const QModelIndex& index) const override;
    [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
    [[nodiscard]] int columnCount(const QModelIndex& parent = {}) const override;
    [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    /// Video Quality cell; the indexer list's too.
    [[nodiscard]] static QVariant videoQualityCell(const QStringList& quality, int role);
    [[nodiscard]] QVariant headerData(int section, Qt::Orientation orientation,
                                      int role = Qt::DisplayRole) const override;

    /// Take a new snapshot. Rows are matched by hash and children by name, so the
    /// view keeps its selection and its expanded files across a refresh.
    void setResults(std::vector<SearchResultRow> results);

    /// Take only the files that changed: each replaces its row or is appended, the
    /// rest is left alone. False, with nothing done, when a hash names more than one
    /// row here — the caller then needs a whole snapshot.
    [[nodiscard]] bool mergeResults(std::vector<SearchResultRow> changed);

    /// Remove a single file by top-level row.
    void removeRow(int row);
    /// One name row of a file; the file and its other names stay.
    void removeChild(int row, int childRow);

    /// Number of files (child rows not counted).
    [[nodiscard]] int resultCount() const { return static_cast<int>(m_rows.size()); }

    /// Get the file hash for a top-level row.
    [[nodiscard]] QString hashAt(int row) const;

    /// The file at a top-level row (nullptr if out of range).
    [[nodiscard]] const SearchResultRow* resultAt(int row) const;

    /// The file behind an index of this model — its own row or one of its names.
    [[nodiscard]] SearchResultRef resultAt(const QModelIndex& index) const;

    /// "12.03.25 · 3 names" for a file met before this search; empty otherwise.
    [[nodiscard]] static QString seenText(const SearchResultRow& r);

    /// Update the knownType for a specific row (triggers dataChanged).
    void setKnownType(int row, int knownType);

    /// Set the spam flag of the file with @p hash (a restored tab: no daemon snapshot).
    void setSpam(const QString& hash, bool spam);

    /// Batch-update knownType by hash. Map: hash → knownType.
    void updateKnownTypes(const QHash<QString, int>& typesByHash);

    /// Batch-update the local folder by hash. Map: hash → folder (empty = none).
    void updateLocalFolders(const QHash<QString, QString>& foldersByHash);

    /// Set @p knownType on every row of the NZB @p hash belongs to: a file row
    /// queues the whole NZB, so all its rows share one state.
    void setUsenetReleaseKnownType(const QString& hash, int knownType);

    /// Release key → whole-set row name, for the Usenet queue's title lookup.
    [[nodiscard]] QHash<QString, QString> usenetReleaseTitles() const;

    /// Batch-update Usenet rows by release key (see usenetReleaseKey()).
    void updateUsenetKnownTypes(const QHash<QString, int>& typesByRelease);

    /// #300, candidate files on: torrent rows of the same file as an eD2K or ed3k row (equal size,
    /// like name) are shown in that row, eD2K rows too in an ed3k row of unknown MD4; its download
    /// takes their bytes as candidates. Empty: none.
    [[nodiscard]] std::vector<const SearchResultRow*> twinsOf(const SearchResultRow& r) const;
    /// A torrent or eD2K row shown in another row (twinsOf): left out of the list.
    [[nodiscard]] bool isMergedTwin(int row) const;
    /// Rows shown in other rows.
    [[nodiscard]] int mergedTwinCount() const { return static_cast<int>(m_merged.size()); }
    /// "Merge networks" of the Search window. Off: every row on its own.
    void setMergeNetworks(bool on);
    /// The options merging needs may have changed.
    void refreshMerged();
    /// Nobody has the file whole, on none of the networks merged into the row either.
    [[nodiscard]] bool knownIncomplete(const SearchResultRow& r) const;

    /// A Usenet PAR2 row or a torrent's file row (isGroupedTorrentFile) shown as a child of its
    /// release's main row: left out of the top level.
    [[nodiscard]] bool isGroupedRow(int row) const;
    /// "Show more controls": a torrent's file row shown under the torrent.
    [[nodiscard]] bool isGroupedTorrentFile(int row) const;
    /// PAR2 and torrent file rows shown under other rows.
    [[nodiscard]] int groupedRowCount() const { return static_cast<int>(m_linkOwner.size()) - mergedTwinCount(); }
    /// Top-level row of the PAR2 or merged file a child index shows; -1 for any other index.
    [[nodiscard]] int linkedChildSourceRow(const QModelIndex& index) const;
    /// Top-level rows of the PAR2 or merged files shown under @p row.
    [[nodiscard]] QList<int> linkedRows(int row) const;

    /// hash → is that download paused or stopped (MFC Fg_DownloadStopped). Empty = never.
    using PausedLookup = std::function<bool(const QString& hash)>;
    void setPausedLookup(PausedLookup lookup);

    /// row → name of the running download it is a candidate file for; empty: none.
    using FeedLookup = std::function<QString(const SearchResultRow& row)>;
    void setFeedLookup(FeedLookup lookup);

signals:
    /// isMergedTwin / isGroupedRow changed: the proxy filters again.
    void linksChanged();

private:
    [[nodiscard]] QVariant childData(const SearchResultRow& r, const SearchChildRow& c,
                                     int column, int role) const;
    [[nodiscard]] QVariant foreground(const SearchResultRow& r, int64_t sources, int column,
                                      bool child) const;
    void setChildren(int row, std::vector<SearchChildRow> children);
    void updateHasMeta();
    [[nodiscard]] int rowOfUid(quintptr uid) const { return m_rowByUid.value(uid, -1); }
    void reindexRows();
    [[nodiscard]] bool isDownloadPaused(const SearchResultRow& r) const;
    /// Pairs eD2K / ed3k rows with torrent / eD2K rows of one file (twinsOf), while candidate files
    /// and "Merge networks" are on.
    void updateTwins();
    /// "Ed2k Server, Ed2k Global": the search methods that find such a row, merged twins included.
    [[nodiscard]] QString networksText(const SearchResultRow& r) const;
    [[nodiscard]] QList<TransferNet> networksOf(const SearchResultRow& r) const;
    /// Audio languages cell: the row's own, else those of a row merged into it.
    [[nodiscard]] QVariant languagesOf(const SearchResultRow& r, int role) const;
    /// @p r, or a row merged into it, whose @p list is filled; @p r when none is.
    [[nodiscard]] const SearchResultRow& rowStating(const SearchResultRow& r, QStringList SearchResultRow::* list) const;
    [[nodiscard]] QString twinsTooltip(const SearchResultRow& r) const;
    /// "eD2K: 5 sources", one line per network of a merged row; empty for others.
    [[nodiscard]] QString countsTooltip(const SearchResultRow& r) const;
    /// The row's sources with those of the rows merged into it.
    [[nodiscard]] SearchSourceCounts countsOf(const SearchResultRow& r) const;
    /// feedLookup's answer; empty for files we have or load already.
    [[nodiscard]] QString feeds(const SearchResultRow& r) const;
    using LinkGroups = QHash<quintptr, QList<quintptr>>;
    /// PAR2 rows by the uid of their release's main row.
    [[nodiscard]] LinkGroups parGroups() const;
    /// Torrent file rows by the uid of their torrent's row, with "Show more controls" on.
    [[nodiscard]] LinkGroups torrentGroups() const;
    /// Twins, PAR2 and torrent file rows under their owners; child rows inserted/removed.
    void updateLinks();
    /// Child row of linked row @p uid under its owner (names come first); invalid if not linked.
    [[nodiscard]] QModelIndex linkChildIndex(quintptr uid, int column) const;

    std::vector<SearchResultRow> m_rows;
    QHash<quintptr, int> m_rowByUid;
    quintptr m_nextUid = 1;

    /// Any torrent/Usenet row: eD2K rows then reserve the network badge slot.
    bool m_hasMeta = false;

    PausedLookup m_isPaused;
    FeedLookup m_feeds;
    bool m_mergeNetworks = true;
    /// eD2K / ed3k row uid → uids of the rows merged into it; the merged rows themselves
    LinkGroups m_twins;
    QSet<quintptr> m_merged;
    /// owner uid → its PAR2, torrent file or merged rows' uids (child rows after the names); their uid → owner uid
    LinkGroups m_links;
    QHash<quintptr, quintptr> m_linkOwner;
};

} // namespace eMule
