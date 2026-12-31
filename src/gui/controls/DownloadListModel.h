#pragma once

/// @file DownloadListModel.h
/// @brief Tree model for the downloads list in the Transfer window.
///
/// Top-level rows are downloads (PartFiles). Each download can have child rows
/// representing source clients, shown when the user expands the item.

#include "controls/CategoryFilterProxy.h"
#include "controls/SortableItems.h"
#include "utils/ClientIcons.h"
#include "utils/ClientIdentity.h"

#include <QAbstractItemModel>
#include <QByteArray>
#include <QHash>
#include <QList>
#include <QMetaType>
#include <QSortFilterProxyModel>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

namespace eMule {

/// A child row of a download that is no source (DownloadInfoRows.h), in the order they show.
enum class SourceInfo : quint8 { Network, Lookup, Dropped, None };

/// Row data for one source client shown under an expanded download.
struct SourceRow : ClientIdentity {
    QString userName;
    QString software;
    QString downloadState;   // state token, see downloadStateText()
    int64_t remoteQueueRank = 0;
    bool remoteQueueFull = false;
    int64_t transferredDown = 0;   ///< all files this session (Client Details)
    int64_t fileDown = -1;         ///< this row's file only (Completed, Transferred); -1 = not told: transferredDown
    int64_t sessionDown = 0;
    [[nodiscard]] int64_t completedDown() const { return fileDown >= 0 ? fileDown : transferredDown; }
    int64_t datarate = 0;      // download speed from this source
    int availPartCount = 0;
    int partCount = 0;
    int sourceFrom = 0;        // SourceFrom enum
    int64_t ip = 0;      ///< eD2K byte order; 0 for an IPv6 peer — prefer addr.
    QString addr;        ///< Literal address, both families. Empty when unknown.
    QString cc;          ///< ISO country code (GeoLite2), empty when unknown.
    int64_t port = 0;
    int softwareId = -1;
    bool hasCredit = false;
    bool isFriend = false;
    QByteArray partMap;  // per-part: 0=no, 1=both, 2=client-only, 3=pending, 4=receiving
    int kadPort = 0;
    int kadVersion = 0;
    bool hasOtherRequests = false;  ///< also wanted for other files
    // A4AF row: a source of this file that is currently asking another one
    bool a4af = false;
    bool noNeededHere = false;      ///< nothing we need of this file
    bool swapSuspended = false;
    qint64 swapBlockSecs = -1;      ///< time left on the block, -1 none
    bool swapBlockStamp = false;    ///< blocked by "file not found", not the re-ask window
    QString otherFileName;          ///< the file it is asking for
    // Tooltip and sort (MFC DownloadListCtrl.cpp:2318-2372)
    qint64 clientVersion = 0;
    int askedCountDown = 0;
    QString serverAddr;
    int serverPort = 0;
    qint64 nextReaskSecs = -1;      ///< -1 unknown
    QString clientFileName;         ///< what the source calls the file
    QString fileComment;
    int fileRating = 0;
    QStringList a4afFiles;
    bool isUrl = false;
    BuddyRole buddy = BuddyRole::None;   ///< Kad buddy / ed3k relay link: third icon
    bool noViewShared = false;      ///< peer refuses "View Shared Files"
    bool ed3k = false;              ///< an ed3k node (userHash: "ed3k:[anon:]<node>"), no eD2K client
    bool ed3kAnon = false;          ///< ed3k: runs on our anonymous key (hops.md §1)
    QString ed3kJoin;               ///< ed3k: "torrent"/"usenet"/"hoster" join it serves, else empty
    std::optional<CandidateNet> candidate;   ///< a candidate file of that network (#320), no client
    bool candidateProven = false;
    int candidateSources = -1;      ///< its own network's sources; -1: not known
    SourceInfo info = SourceInfo::None;   ///< no source: userName, software, datarate, fileDown and these
    TransferNet infoNet = TransferNet::Ed2k;
    QString infoStatus;
    QString infoTip;
    /// A client with details behind it.
    [[nodiscard]] bool isClient() const { return !candidate && info == SourceInfo::None && hasDetails(); }
    /// A network's sum or the lookup: "Why Is This Slow?" has the details.
    [[nodiscard]] bool hasInsight() const { return info == SourceInfo::Network || info == SourceInfo::Lookup; }

    [[nodiscard]] bool operator==(const SourceRow&) const = default;
};

/// The icon of an info row.
[[nodiscard]] QIcon sourceInfoIcon(const SourceRow& s);

/// The tooltip of a source row, as MFC builds it. @p extended: advanced controls.
[[nodiscard]] QString sourceTooltipText(const SourceRow& s, bool extended);

/// Byte-exact inputs of MFC's CPartFile::DrawStatusBar, as the bar delegate reads them.
/// Ranges are flat [start, end, start, end, ...] pairs with inclusive ends.
struct DownloadBarData {
    int64_t fileSize = 0;
    QList<qint64> gaps;
    QList<qint64> pending;
    QList<quint16> partFreq;
    QByteArray partMap;
    /// bytes per partFreq entry; 0: an eD2K part (PARTSIZE). ed3k: its 4 MiB piece
    qint64 freqUnit = 0;
    /// ed3k: bytes of an HTTP source on disk, root not checked yet; [start, end] pairs
    QList<qint64> unverified;
};

/// Row data for one download (PartFile) shown in the downloads list.
struct DownloadRow {
    QString hash;
    QString fileName;
    QString status;
    QString priority;
    int64_t fileSize = 0;
    int64_t completedSize = 0;
    int64_t datarate = 0;
    double percentCompleted = 0.0;
    int sourceCount = 0;
    int transferringSrcCount = 0;
    int availableSrcCount = 0;   ///< sources on queue or downloading
    int a4afSrcCount = 0;
    int jointSrcCount = 0;       ///< ed3k peers of a joint eD2K download
    bool jointEd3k = false;      ///< eD2K: ed3k feeds it too (ed2k join has its root), #261
    int jointTransferringCount = 0; ///< of them sending now
    int jointA4afCount = 0;      ///< of a joint download, serving another file first
    bool isPaused = false;
    bool isStopped = false;
    /// The folder of its files that is not available (disk unplugged); empty: there.
    QString missing;
    /// PartFileOp ordinal: 0 none, 1 hashing, 2 copying, 3 uncompressing, 4 importing, 5 moving.
    int fileOp = 0;
    /// CompletionFailure ordinal: 0 none, 1 other, 2 disk space, 3 name too long,
    /// 4 cannot write, 5 cannot read.
    int completionError = 0;
    int completionPermille = -1;   ///< final hash/copy, 0-1000; -1 none
    int movePermille = -1;         ///< Move to folder copy, 0-1000; -1 not moving
    bool isAutoDownPriority = false;
    int64_t category = 0;
    int64_t lastSeenComplete = 0;
    int completeSourcesLo = 0;
    int completeSourcesHi = 0;
    int64_t timeRemaining = -1;   ///< seconds, -1 unknown
    int64_t downTransferred = 0;  ///< bytes received for this file
    int privateMaxSources = 0;    ///< the file's own source limit, 0 = global
    bool previewPrio = false;     ///< first and last part early, for this file
    bool pauseOnPreview = false;  ///< pause once a preview is possible
    bool hashsetNeeded = false;   ///< no part hashes yet
    int64_t lastReception = 0;
    int64_t addedOn = 0;
    QString partMetName;          ///< "001.part.met" in Temp; empty for ed3k rows
    QString fileType;
    int64_t requests = 0;
    int64_t acceptedRequests = 0;
    int64_t upTransferred = 0;      // uploaded of this file, all time
    QByteArray partMap;  // per-part status: 0=done, 1=no-src, 2-254=src-freq, 255=downloading
    QList<qint64> gaps;       ///< flat [start, end] pairs, inclusive
    QList<qint64> pending;    ///< requested blocks not yet received, same shape
    QList<quint16> partFreq;  ///< source count per part
    qint64 partFreqUnit = 0;  ///< bytes per partFreq entry; 0: PARTSIZE (ed3k: a 4 MiB piece)
    QList<qint64> unverified; ///< ed3k HTTP bytes not checked yet (drawn as held), same shape
    bool hasBarRanges = false; ///< daemon sent gaps; else the bar falls back to partMap
    bool isPreviewPossible = false;

    // Comment/rating, as MFC's indicator reads them. userRating is the wire
    // value, so 6 means "a Kad note lookup is running".
    bool hasComment = false;
    int userRating = 0;

    // The file's own bytes contradict its name. Independent of the rating above:
    // that one is other people's opinion, this one is provable.
    bool containerSuspect = false;
    bool containerMislabelled = false;   // suspect, but same kind of media: yellow mark
    QString containerExpected;   // container the extension promises, e.g. "ASF"
    QString containerActual;     // what it really is; empty when unrecognised

    // Fake-file verdict (ids from the daemon)
    QString confidence;
    int fakeScore = 0;
    QStringList fakeReasons;

    std::vector<SourceRow> sources;  // child rows (populated when expanded)

    /// Model-assigned identity, never 0. Child indexes carry their parent's as internalId.
    quintptr uid = 0;
    quintptr parentUid = 0;   ///< model-assigned: the folder row it is under, 0 top level

    /// 0 eD2K (a PartFile, hash = MD4), 1 ed3k (Ed3kDownloads, hash = the root's 64 hex
    /// digits): its actions go to the ed3k IPC, the eD2K-only ones are off.
    int network = 0;
    [[nodiscard]] bool isEd3k() const { return network == 1; }
    QString ed3kPath;   ///< ed3k: the part file, or the file once complete (a local GUI opens it)
    QString ed3kKey;    ///< ed3k: "Node" / "Anonymous" (hops.md §1); eD2K rows: empty
    QStringList ed3kAliases;   ///< ed3k: other names of the root known here (ed3kAliasText lines)
    QStringList ed3kAliasNets; ///< other networks with the same file ("ed2k", "torrent", ...): Networks column
    QList<TransferCandidate> candidates;   ///< candidate files feeding it (#320): Networks column
    int ed3kWebDropped = 0;    ///< ed3k: HTTP sources not used under the anonymous key (hops.md §1)
    bool ed3kWaitingHashes = false;   ///< ed3k: sources answered, none gave the block hashes yet
    /// single transfer mode: a torrent/usenet/hoster job joined with ed3k ("torrent", "usenet",
    /// "hoster"; hash = "<tag>|<owner>"), its own network acts; empty: an ed3k root
    QString ed3kNetwork;
    bool ed3kJoined = true;   ///< network job: joined with ed3k
    bool networkMode = false; ///< network job: single transfer mode, its own window is hidden
    QString networkLink;      ///< network job: torrent v1 info hash, hoster URL; empty: none
    /// network job: its id in its own window ("<tag>|<id>" is the hash)
    [[nodiscard]] QString networkId() const { return hash.section(u'|', 1); }
    /// The row of an ed3k folder (a set): hash "set|<id>", its members are child rows
    [[nodiscard]] bool isFolder() const { return isEd3k() && ed3kNetwork == QLatin1String("set"); }
    /// "Pause when preview is possible" applies: an unfinished eD2K video or archive.
    /// One that has it set stays in, so it can be taken off after a rename.
    [[nodiscard]] bool canPauseOnPreview() const;
    [[nodiscard]] bool isNetworkJob() const { return isEd3k() && !ed3kNetwork.isEmpty() && !isFolder(); }
    int folderFiles = 0;      ///< folder: files taken of it
    int folderList = 0;       ///< folder: its list of files: 0 here, 1 searched for, 2 not found yet
    QString folderHash;       ///< a member: its folder's hash; empty: none
    QString folderPath;       ///< a member: its path in the folder

    /// A completed download (green 100% bar). Completed files have no live
    /// sources, so they are never expandable in the tree.
    [[nodiscard]] bool isComplete() const { return status == QLatin1String("complete"); }

    /// Something sends: a source, an ed3k peer of a joint download, a candidate file (#320).
    [[nodiscard]] bool isTransferring() const
    {
        return transferringSrcCount > 0 || jointTransferringCount > 0
            || std::ranges::any_of(candidates, &TransferCandidate::active);
    }

    [[nodiscard]] bool operator==(const DownloadRow&) const = default;
};

/// The file-name cleanup of MFC's Ctrl+F2 (DownloadListCtrl.cpp:1394-1404):
/// (hash, new name) for every unfinished file whose name the cleanup changes.
[[nodiscard]] QList<std::pair<QString, QString>> cleanupRenames(const std::vector<DownloadRow>& files,
                                                                const QString& cleanups);

/// Tree model backing the downloads view in the Transfer panel.
/// Top-level items are downloads and ed3k folders; a download's children are its source
/// clients, a folder's its member downloads (with their sources one level down).
class DownloadListModel : public QAbstractItemModel {
    Q_OBJECT

public:
    /// Custom data roles for the progress column delegate.
    // eMule::kCategoryRole (CategoryFilterProxy.h) is also answered here. It
    // lives there rather than in either model so the two cannot drift apart on
    // its value, and so the proxy needs to know neither of them.
    static constexpr int PartMapRole = Qt::UserRole + 1;
    static constexpr int PausedRole  = Qt::UserRole + 2;
    /// DownloadBarData for a file row's progress cell; invalid on source rows.
    static constexpr int BarDataRole = Qt::UserRole + 3;
    /// True on a source row that asked for another file.
    static constexpr int A4afRole    = Qt::UserRole + 4;
    /// Percent of the final hash/copy on a file row's progress cell; invalid when none runs.
    static constexpr int CompletionPercentRole = Qt::UserRole + 5;
    /// Percent of a Move to folder copy on a file row's progress cell; invalid when not moving.
    static constexpr int MovePercentRole = Qt::UserRole + 6;
    /// True on a source row (a child row may be a folder's member, too).
    static constexpr int SourceRole = Qt::UserRole + 7;
    /// SourceInfo of a child row: info rows sort above the sources.
    static constexpr int InfoRole = Qt::UserRole + 8;
    /// True on a source row with a client behind it (SourceRow::isClient).
    static constexpr int ClientRole = Qt::UserRole + 9;

    enum Column {
        ColFileName = 0,
        ColSize,
        ColCompleted,
        ColSpeed,
        ColProgress,
        ColSources,
        ColPriority,
        ColStatus,
        ColRemaining,
        ColSeenComplete,
        ColLastReception,
        ColCategory,
        ColAddedOn,
        ColCountry,          ///< source rows only (MorphXT IP2Country)
        ColConfidence,       ///< file rows only: fake-file verdict
        ColTransferred,      ///< MFC column 2; appended so saved layouts keep their indexes
        ColEd3kKey,          ///< batch 15: ed3k rows' key (hops.md §1); appended
        ColPartNumber,       ///< #162: the Temp part file's number; ext controls only
        ColNetworks,         ///< #261: icons of the networks a file runs on; appended
        ColCount
    };

    explicit DownloadListModel(QObject* parent = nullptr);

    /// Sort Remaining by the bytes left instead of the time (MFC m_bRemainSort).
    void setRemainingSortBySize(bool bySize) { m_remainingSortBySize = bySize; }

    // QAbstractItemModel interface
    [[nodiscard]] QModelIndex index(int row, int column,
                                     const QModelIndex& parent = {}) const override;
    [[nodiscard]] QModelIndex parent(const QModelIndex& index) const override;
    [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
    [[nodiscard]] int columnCount(const QModelIndex& parent = {}) const override;
    [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    /// File rows drag onto a category tab (MFC CTransferWnd::OnLvnBegindrag)
    [[nodiscard]] Qt::ItemFlags flags(const QModelIndex& index) const override;
    [[nodiscard]] QVariant headerData(int section, Qt::Orientation orientation,
                                      int role = Qt::DisplayRole) const override;
    [[nodiscard]] bool hasChildren(const QModelIndex& parent = {}) const override;
    [[nodiscard]] bool canFetchMore(const QModelIndex& parent) const override;
    void fetchMore(const QModelIndex& parent) override;

    /// Replace all downloads with a new snapshot (preserves existing sources).
    void setDownloads(std::vector<DownloadRow> downloads);

    /// Set source rows for a specific download hash.
    void setSources(const QString& hash, std::vector<SourceRow> sources);

    /// Clear all downloads.
    void clear();

    /// Every download, the members of folders and the folder rows too. Their numbers are
    /// not view rows: see indexAt().
    [[nodiscard]] int downloadCount() const { return static_cast<int>(m_downloads.size()); }

    /// The files: downloadCount() without the folder rows.
    [[nodiscard]] int fileCount() const;

    /// Get the file hash of download number @p row.
    [[nodiscard]] QString hashAt(int row) const;

    /// Get the full download row of download number @p row (nullptr if out of range).
    [[nodiscard]] const DownloadRow* downloadAt(int row) const;

    /// The index of download number @p row, column 0.
    [[nodiscard]] QModelIndex indexAt(int row) const;

    /// The download an index shows; of a source row: the one it is a source of.
    [[nodiscard]] const DownloadRow* downloadOf(const QModelIndex& index) const;

    /// Its hash, empty if none.
    [[nodiscard]] QString hashOf(const QModelIndex& index) const;

    /// The downloads of a folder row (DownloadRow::hash).
    [[nodiscard]] std::vector<const DownloadRow*> membersOf(const QString& folderHash) const;

    /// Category titles by index, so the Category column can show a name instead
    /// of a number. Index 0 ("All") is present but never displayed — a download
    /// in it is uncategorised. Pushed in by TransferPanel, which owns the list.
    void setCategoryNames(QStringList names);

    /// Check if an index represents a source row (child of a download, not of a folder).
    [[nodiscard]] bool isSourceRow(const QModelIndex& index) const;

    /// Get the source row for a child index (nullptr if not a source row or out of range).
    [[nodiscard]] const SourceRow* sourceAt(const QModelIndex& index) const;

    /// Check if a file with the given hex hash is in the download list.
    [[nodiscard]] bool containsHash(const QString& hexHash) const;

    /// Find a download row by its hex hash (nullptr if not found).
    [[nodiscard]] const DownloadRow* findByHash(const QString& hexHash) const;

    /// Name of a running download that a file of network @p net may be a candidate file of
    /// (Ed3kCandidates: same size, like name, another network); empty: none. @p md4: the
    /// file's eD2K hash, if known.
    [[nodiscard]] QString candidateTarget(CandidateNet net, int64_t size, const QString& name, const QString& md4) const;

private:
    bool m_remainingSortBySize = false;
    /// The Status column's text, reproducing MFC CPartFile::getPartfileStatus
    /// (srchybrid/PartFile.cpp:3412-3453). The daemon sends the raw enum token —
    /// "ready", "empty" — which is the right wire format and the wrong thing to show
    /// a user; MFC shows "Downloading" or "Waiting" depending on whether any source is
    /// actually sending.
    [[nodiscard]] QString statusText(const DownloadRow& d) const;

    /// The Status cell of a source row.
    [[nodiscard]] QString sourceStatusText(const SourceRow& s) const;

    /// Sort order for the same column, so it groups the way MFC's does rather than
    /// alphabetically by token. srchybrid/PartFile.cpp:3456-3476.
    [[nodiscard]] static int statusRank(const DownloadRow& d);

    /// Number in m_downloads of the download with this uid, -1 if it has gone. Rows are only
    /// appended and removed, so uids ascend.
    [[nodiscard]] int rowOfUid(quintptr uid) const;

    /// The same for a non-source index.
    [[nodiscard]] int numberOf(const QModelIndex& index) const;

    /// uids of the downloads right below @p parentUid (0: the top level), ascending.
    [[nodiscard]] const std::vector<quintptr>& level(quintptr parentUid) const;

    /// Removes the rows of @p parentUid that @p gone names, a run at a time.
    void removeFromLevel(quintptr parentUid, const std::function<bool(const DownloadRow&)>& gone);

    /// Appends rows below @p parentUid.
    void appendToLevel(quintptr parentUid, std::vector<DownloadRow> rows);

    std::vector<DownloadRow> m_downloads;
    mutable QMultiHash<int64_t, quintptr> m_uidsBySize;   ///< for candidateTarget(), made on demand
    mutable bool m_sizesKnown = false;
    std::unordered_map<quintptr, std::vector<quintptr>> m_levels;   ///< parent uid -> its downloads
    quintptr m_nextUid = 1;
    QStringList m_categoryNames;
};

/// Sort proxy of the downloads list: plain column sort, except that A4AF sources
/// stay below a file's available ones.
// Deliberated, not done: rows jump when the sort column changes on every refresh
// (Last Seen Complete, speed); could hold re-sort while hovered or selected (eMule#11)
class DownloadSortProxy : public SortValueProxy {
public:
    using SortValueProxy::SortValueProxy;

    /// Sort history (Display option, discussions #84/#174): the columns sorted
    /// before the current one break its ties, newest first (MFC CMuleListCtrl
    /// keeps 4 incl. the current one; we keep 3 levels).
    using SortKey = std::pair<int, Qt::SortOrder>;
    static constexpr qsizetype kMaxTieBreakers = 2;

    void setSortHistoryEnabled(bool on);
    [[nodiscard]] bool sortHistoryEnabled() const { return m_historyEnabled; }
    /// Tie-breakers, newest first; extra or invalid entries are dropped
    void setSortHistory(const QList<SortKey>& tieBreakers);
    [[nodiscard]] const QList<SortKey>& sortHistory() const { return m_tieBreakers; }

    void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override;

protected:
    [[nodiscard]] bool lessThan(const QModelIndex& left, const QModelIndex& right) const override;

private:
    [[nodiscard]] bool primaryLess(const QModelIndex& left, const QModelIndex& right) const;
    [[nodiscard]] bool keyLess(const QModelIndex& left, const QModelIndex& right,
                               const SortKey& key) const;

    bool m_historyEnabled = false;
    QList<SortKey> m_tieBreakers;   ///< newest first, never the current sort column
};

} // namespace eMule

Q_DECLARE_METATYPE(eMule::DownloadBarData)
