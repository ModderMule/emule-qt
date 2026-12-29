#pragma once

/// @file SharedFilesModel.h
/// @brief Table model for the Shared Files list.

#include "transfer/PowerShareMode.h"
#include "utils/HexId.h"
#include "utils/PowerShareSources.h"

#include <QHash>
#include <QSet>
#include <QSortFilterProxyModel>
#include <QString>
#include <QStringList>

#include "AbstractTableModel.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace eMule {

/// What few shared files have; a row without any of it holds none (SharedFileRow::rare).
struct SharedFileRare {
    QString artist;
    QString album;
    QString title;
    QString containerActual;    ///< what a suspect file really is; empty when unrecognised
    /// #212: torrents with this file (a folder torrent's member too), id and name each
    QList<QPair<QString, QString>> torrents;
    QByteArray sharePartMap;    ///< Per-part availability encoding for status bar
    QString ownPath;            ///< a full path that is not path / fileName (SharedFileRow::filePath)

    bool operator==(const SharedFileRare&) const = default;
};

/// A SharedFileRare that is there only once written to; copies and compares by value.
class SharedFileRarePtr {
public:
    SharedFileRarePtr() = default;
    SharedFileRarePtr(const SharedFileRarePtr& o) : m_p(o.m_p ? std::make_unique<SharedFileRare>(*o.m_p) : nullptr) {}
    SharedFileRarePtr(SharedFileRarePtr&&) noexcept = default;
    SharedFileRarePtr& operator=(SharedFileRarePtr o) noexcept { m_p = std::move(o.m_p); return *this; }

    [[nodiscard]] const SharedFileRare* operator->() const { return &get(); }
    [[nodiscard]] SharedFileRare& edit()
    {
        if (!m_p)
            m_p = std::make_unique<SharedFileRare>();
        return *m_p;
    }
    bool operator==(const SharedFileRarePtr& o) const { return m_p == o.m_p || get() == o.get(); }

private:
    [[nodiscard]] const SharedFileRare& get() const
    {
        static const SharedFileRare none;
        return m_p ? *m_p : none;
    }

    std::unique_ptr<SharedFileRare> m_p;
};

/// Row data for one shared file. Lists hold tens of thousands: equal strings are shared
/// (StringPool), hashes raw, the full path and the link made when asked for.
struct SharedFileRow {
    // by size: flags between numbers left gaps
    QString fileName;
    QString fileType;
    QString path;               // directory
    QString codec;              // display name
    QString ed3kKey;            ///< "Node" / "Anonymous" (hops.md §1); empty: not over ed3k
    int64_t fileSize = 0;
    int64_t completedSize = 0;
    int64_t requests = 0;
    int64_t acceptedUploads = 0;
    int64_t transferred = 0;
    int64_t allTimeRequests = 0;
    int64_t allTimeAccepted = 0;
    int64_t allTimeTransferred = 0;
    int64_t lastRequested = 0;  ///< UTC seconds of the last upload request, 0 = never
    // Media tags; 0 when the file has none (artist, album, title: rare)
    int64_t length = 0;         // seconds
    int64_t bitrate = 0;        // kbit/s
    int64_t uploadDataRate = 0;         ///< bytes/sec upload rate for this file
    PowerShareSources sources;      ///< PowerShare's source counts
    int     userRating = 0;     // wire value: 6 means a Kad note lookup is running
    int     upPriority = 1;     // kPrNormal
    int     powerShareOverride = kPowerShareDefault;   ///< PowerShareMode, or as in the options
    int     completeSources = 0;
    int     completeSourcesLo = 0;
    int     completeSourcesHi = 0;
    int     category = 0;       ///< 0 = none
    int     uploadingClients = 0;
    int     queuedClients = 0;
    int     partCount = 0;

    Md4Id   hash;           ///< an ed3kOnly row: its root's head (the core's key)
    RootId  ed3kRoot;       ///< its ed3k root once hashed for ed3k; ed3kOnly: always
    bool    ed3kOnly = false;   ///< hashed while eD2K was disabled: no MD4, no eD2K link
    bool    hasComment = false;
    bool    ownComment = false; // *we* commented or rated it — drawn as an overlay
    // The file's own bytes contradict its name. Independent of the rating above:
    // that one is an opinion, this one is a fact about the first twelve bytes.
    bool    containerSuspect = false;
    bool    containerMislabelled = false;   // suspect, but same kind of media: yellow mark
    bool    isAutoUpPriority = true;
    bool    powerShared = false;    ///< its requesters go first now
    bool    publishedED2K = false;
    bool    kadPublished = false;
    bool    ed3kPublished = false;  ///< its records are out on ed3k (not: hashed, waiting or declined)
    bool    isPartFile = false;
    bool isCollection = false;
    bool hasCollectionAuthorKey = false;
    bool hasPartHashes = false;         ///< a link with the part hashes can be asked for
    bool fromTorrent = false;   ///< a torrent covers it, or did before a rename or move
    bool fromUsenet = false;    ///< a Usenet download put it into incoming
    bool fromHoster = false;    ///< a hoster download did

    // -- Share membership, only meaningful in browse mode (see setBrowseMode) -----
    /// Is this file currently shared? Always true for rows that came from the shared
    /// list; a browsed directory also yields unshared rows, where it is false.
    bool shareChecked = true;
    /// May the user change that? False where the state is forced — the incoming
    /// directory is always shared, eMule's own directories never are. Renders as
    /// MFC's CBS_CHECKEDDISABLED / CBS_UNCHECKEDDISABLED.
    bool shareToggleable = false;

    /// the File ID column: the root of an ed3k-only file
    [[nodiscard]] QString fileId() const { return ed3kOnly ? ed3kRoot.toString() : hash.toString(); }
    /// The full path. setFilePath() after path and fileName: only what they do not say is kept.
    [[nodiscard]] QString filePath() const;
    void setFilePath(const QString& full);
    /// The basic eD2K link, as the core made it; setEd2kLink() keeps only what the row lacks.
    [[nodiscard]] QString ed2kLink() const;
    void setEd2kLink(const QString& link);

    SharedFileRarePtr rare;

    bool operator==(const SharedFileRow&) const = default;

private:
    enum class PathKind : std::uint8_t { None, Joined, Own };
    enum class LinkKind : std::uint8_t { None, Plain, WithAich };

    [[nodiscard]] QString joinedPath() const;

    PathKind m_pathKind = PathKind::None;
    LinkKind m_linkKind = LinkKind::None;
    std::array<std::uint8_t, 20> m_aich{};   ///< LinkKind::WithAich: the link's h=
};

/// Table model backing the shared files tree view.
class SharedFilesModel : public AbstractTableModel<SharedFileRow> {
    Q_OBJECT

public:
    /// Custom data role for the per-part availability map.
    static constexpr int SharePartMapRole = Qt::UserRole + 1;
    /// A sort key that means "no value": such rows go last in either direction.
    static constexpr int UndefinedRole = Qt::UserRole + 2;
    /// A column's other sort value (MFC "4-way sorting"): this session's figure for
    /// Requests / Accepted / Transferred, Kad before eD2K for Shared eD2K|Kad|ed3k.
    static constexpr int AltSortRole = Qt::UserRole + 3;

    enum Column {
        ColFileName = 0,
        ColSize,
        ColType,
        ColPriority,
        ColRequests,
        ColTransferred,
        ColSharedParts,
        ColCompleteSources,
        ColSharedNetworks,
        ColFolder,
        // MFC's default-hidden columns, appended so saved layouts keep their indices
        ColFileId,
        ColAccepted,
        ColArtist,
        ColAlbum,
        ColTitle,
        ColLength,
        ColBitrate,
        ColCodec,
        // eMuleAI's upload ratios, "Show more controls" only. Transferred / size, so
        // two half-uploads count as one copy; MorphXT's spread bar (fewest times any
        // byte range was sent, StatisticFile.cpp GetFullSpreadCount) would be exacter.
        ColRatio,
        ColSessionRatio,
        // Time of the last upload request, "Show more controls" only
        ColLastRequest,
        // batch 15: the ed3k key a file is shared under (hops.md §1 MUST: shown to the user)
        ColEd3kKey,
        // PowerShare's source counts, in PowerShareSources' order; "Show more controls" only
        ColCompleteEstimate,
        ColLocalComplete,
        ColServerComplete,
        ColKadSources,
        ColEd3kSources,
        // The file's download category, "Show more controls" only
        ColCategory,
        ColCount
    };

    explicit SharedFilesModel(QObject* parent = nullptr);

    [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    bool setData(const QModelIndex& index, const QVariant& value, int role) override;
    [[nodiscard]] Qt::ItemFlags flags(const QModelIndex& index) const override;
    [[nodiscard]] QVariant headerData(int section, Qt::Orientation orientation,
                                      int role = Qt::DisplayRole) const override;

    /// Show a share checkbox on the file-name column. On while a directory is being
    /// browsed, where the list holds unshared files too and ticking one is how the
    /// user shares it — MFC's CSharedFilesCtrl checkbox mode.
    void setBrowseMode(bool on);
    [[nodiscard]] bool browseMode() const { return m_browseMode; }

    /// Bring the list in line with a new snapshot: rows that left are removed, rows
    /// that changed are updated in place, new ones are appended. The view keeps its
    /// selection and scroll position, which a model reset would drop.
    /// @return true when it had to fall back to a reset (rows without a hash, or
    ///         nearly everything changed).
    bool setFiles(std::vector<SharedFileRow> files);

    /// Replace everything with a reset — a browsed directory, whose unshared rows
    /// have no hash to match by.
    void resetFiles(std::vector<SharedFileRow> files);

    /// Add or update single rows (a push from the daemon).
    void upsertFiles(std::vector<SharedFileRow> files);
    enum class Removal { None, Rows, Reset };
    /// Drop the rows of @p hexHashes, at once. Reset: most of the list went, the view
    /// lost its selection.
    Removal removeFiles(const QStringList& hexHashes);

    /// Titles of the Category column, by index (CategoryTabBar::categoryNames()).
    void setCategoryNames(QStringList names);

    void clear();

    [[nodiscard]] int fileCount() const { return count(); }

    /// Get the file hash for a row index.
    [[nodiscard]] QString hashAt(int row) const;

    /// Get the full row for a row index (nullptr if out of range).
    [[nodiscard]] const SharedFileRow* fileAt(int row) const { return rowAt(row); }

    /// Check if a file with the given hex hash is in the shared files list.
    [[nodiscard]] bool containsHash(const QString& hexHash) const;

    /// Row for @p hexHash, or nullptr. Lets callers hold a hash instead of a row pointer —
    /// rows move when others are removed, so any kept pointer dangles after a change.
    [[nodiscard]] const SharedFileRow* findByHash(const QString& hexHash) const;

signals:
    /// The user ticked or unticked a file's share checkbox. The panel turns this into
    /// a SetFileShared request; the model does not change the row itself, so the list
    /// only moves once the daemon has agreed.
    void shareToggleRequested(const QString& filePath, bool shared);

protected:
    [[nodiscard]] int columnCountValue() const override { return ColCount; }

private:
    /// PowerShareSources::Column of @p column, negative: another column
    [[nodiscard]] static int sourceColumn(int column)
    {
        return column <= ColEd3kSources ? column - ColCompleteEstimate : -1;
    }
    /// The daemon sends hashes in upper case, the GUI's own are lower case: the bytes match.
    [[nodiscard]] static Md4Id keyOf(const QString& hexHash) { return Md4Id::fromHex(hexHash); }
    /// m_rowOf, rebuilt first when rows moved. Every change marks it stale before its
    /// end signal: selection slots look rows up from inside that.
    [[nodiscard]] const QHash<Md4Id, int>& rowIndex() const;
    /// Removing one by one from a large list is quadratic; when most of it goes, a reset
    /// is the cheaper answer.
    [[nodiscard]] bool mostLeave(qsizetype leaving) const
    {
        return leaving > 2000 && leaving > static_cast<qsizetype>(m_rows.size()) / 2;
    }
    [[nodiscard]] qsizetype countRows(const std::function<bool(const Md4Id&)>& leaves) const;
    void dropRows(const std::function<bool(const Md4Id&)>& leaves, qsizetype leaving);

    /// Category column: empty for none, "Cat 7" for one the list does not have
    [[nodiscard]] QString categoryText(int category) const;

    QStringList m_categoryNames;
    bool m_browseMode = false;
    /// hash -> row. Rows without a hash (browse mode) are not in it.
    mutable QHash<Md4Id, int> m_rowOf;
    mutable bool m_rowOfStale = false;
};

// ---------------------------------------------------------------------------
// SharedFilesSortProxy — folder/filter proxy for shared files
// ---------------------------------------------------------------------------

/// Filter modes for the folder tree.
enum class SharedFilterType {
    AllShared,      ///< Show everything
    Incoming,       ///< Only incoming directory
    Incomplete,     ///< Only PartFiles
    SharedDirs,     ///< Non-incoming completed files
    SpecificDir,    ///< Exact directory match
    /// Part files of one category; the filter "path" is the category index
    /// (MFC SDI_TEMP with m_nCatFilter, SharedDirsTreeCtrl.cpp:356-367).
    IncompleteCategory
};

/// The sub-nodes MFC hangs under "Incoming Files" and "Incomplete Files" once there
/// is more than one category (SharedDirsTreeCtrl.cpp:324-368).
struct SharedCategoryNodes {
    QStringList incomingDirs;                    ///< distinct, other than the main one
    QList<std::pair<int, QString>> incomplete;   ///< category index and title
};

/// @param categories  (title, incoming dir) per category, index 0 first
[[nodiscard]] SharedCategoryNodes sharedCategoryNodes(const QList<std::pair<QString, QString>>& categories,
                                                      const QString& mainIncomingDir);

class SharedFilesSortProxy : public QSortFilterProxyModel {
    Q_OBJECT

public:
    /// By the network a file came from. A torrent's file a hoster fetched counts as both;
    /// eD2K + ed3k is every other shared file, the user's own included.
    enum NetworkFilter { AllNetworks = 0, TorrentFiles, Ed2kFiles, UsenetFiles, HosterFiles, NetworkFilterCount };

    using QSortFilterProxyModel::QSortFilterProxyModel;

    /// @p withSubdirs: Incoming / Shared Directories split at the incoming tree, not
    /// the folder alone (#124)
    void setFolderFilter(SharedFilterType type, const QString& path = {}, bool withSubdirs = false);

    /// MFC CSharedFilesCtrl::IsFilteredOut: every token must be in the text of
    /// @p column, a "-token" must not. Applied on top of the folder filter.
    void setTextFilter(const QStringList& tokens, int column);

    /// Files of one category; 0 = all. By membership: a category's view filter is about
    /// downloads. On top of the folder and text filters, the network counts follow it.
    void setCategoryFilter(int category);
    /// Files listed in @p category (0 = all), whatever the filters.
    [[nodiscard]] int rowsInCategory(int category) const;

    /// Applied on top of the folder and text filters.
    void setNetworkFilter(NetworkFilter filter);
    [[nodiscard]] static QString networkFilterName(NetworkFilter filter);
    [[nodiscard]] static bool matchesNetwork(const SharedFileRow& row, NetworkFilter filter);
    /// Rows per network among those the folder and text filters let through.
    [[nodiscard]] std::array<int, NetworkFilterCount> networkCounts() const;

    /// Sort @p column by its other value (SharedFilesModel::AltSortRole).
    void setAltSort(int column, bool alt);

protected:
    [[nodiscard]] bool filterAcceptsRow(int sourceRow, const QModelIndex& sourceParent) const override;
    [[nodiscard]] bool lessThan(const QModelIndex& left, const QModelIndex& right) const override;

private:
    /// Folder, text and category filters, without the network.
    [[nodiscard]] bool acceptsFolderAndText(const SharedFilesModel& model, int sourceRow) const;

    NetworkFilter m_network = AllNetworks;
    int m_category = 0;
    SharedFilterType m_filterType = SharedFilterType::AllShared;
    /// @p dir is the filter's folder (or below it, withSubdirs).
    [[nodiscard]] bool dirMatches(const QString& dir) const;

    QString m_filterPath;
    mutable QHash<QString, bool> m_dirMatches;   ///< per folder, for the current filter
    bool m_withSubdirs = false;
    QStringList m_tokens;
    int m_tokenColumn = 0;
    QSet<int> m_altSortColumns;
};

} // namespace eMule
