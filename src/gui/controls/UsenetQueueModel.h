#pragma once

/// @file UsenetQueueModel.h
/// @brief Two-level model for the Usenet queue: NZB -> files.
///
/// Same parent/child encoding as DownloadListModel, and for the same reason: an
/// `internalId` of 0 marks a top-level row, and `parentRow + 1` marks a child.
/// Because that encoding stores the parent's *row index*, a removal has to run
/// bottom-up or every surviving child's id points at the wrong parent.
///
/// Updates are incremental rather than a reset. beginResetModel() destroys the
/// view's selection, expansion and scroll position, and this list refreshes
/// roughly once a second — resetting would make a queue impossible to interact
/// with while it runs.

#include "controls/CategoryFilterProxy.h"
#include "utils/ClientIcons.h"
#include "utils/UsenetDisplay.h"

#include <QAbstractItemModel>
#include <QByteArray>

#include <array>
#include <QCborMap>
#include <QList>
#include <QString>
#include <QStringList>

#include <vector>

namespace eMule {

/// Mirrors usenet::UsenetItemStatus. Duplicated rather than included because the
/// GUI links eMule::Core and eMule::Ipc only — never eMule::Usenet — so it reads
/// these off the wire as plain ints.
enum class UsenetRowStatus : int {
    Queued = 0,
    Downloading = 1,
    Paused = 2,
    Complete = 3,
    Failed = 4,

    // Post-processing (phase 4). The daemon also sends `statusText`, so the
    // Status column reads correctly without this enum; what needs the values is
    // the colouring and whether Pause/Resume apply.
    Verifying = 5,
    Repairing = 6,
    Unpacking = 7,

    /// Asking the servers whether they still hold the release, before anything
    /// is spent on it. Not a download: an item here is deliberately not counted
    /// as active by the daemon's bandwidth split either.
    Checking = 8,
};

/// Whether the item is in the post-processing pipeline rather than downloading.
[[nodiscard]] inline bool isPostProcessing(UsenetRowStatus s)
{
    return s == UsenetRowStatus::Verifying || s == UsenetRowStatus::Repairing
        || s == UsenetRowStatus::Unpacking;
}

/// Mirrors usenet::UsenetFileWireState — what one file is doing.
enum class UsenetFileRowState : int {
    Queued = 0,     ///< nothing resolved, nothing in flight
    Partial = 1,    ///< some articles resolved or in flight
    Complete = 2,
    Missing = 3,    ///< every article resolved, some on no server
    Skipped = 4,    ///< the user left it out
    Held = 5,       ///< a recovery volume nobody asked for yet
};

/// Bucket codes of a progress bar. 0-3 are the daemon's segment-map codes.
inline constexpr quint8 kUsenetBarQueued = 0;
inline constexpr quint8 kUsenetBarDone = 1;
inline constexpr quint8 kUsenetBarMissing = 2;
inline constexpr quint8 kUsenetBarInFlight = 3;
/// Not the daemon's: a skipped or held-back file, drawn light grey.
inline constexpr quint8 kUsenetBarSkipped = 4;

/// What UsenetProgressDelegate reads off the Progress column. Clear of
/// Qt::UserRole, which the column spends on its sort value.
enum UsenetBarRoles : int {
    kUsenetBarRole = Qt::UserRole + 0x100,   ///< QByteArray of bar codes
    kUsenetBarPercentRole,                  ///< 0-100, the thin strip on top
    kUsenetBarPausedRole,                   ///< muted palette
    kUsenetBarCompleteRole,                 ///< solid green, MFC's finished bar
    kUsenetBarMoveRole,                     ///< 0-100 while moving to a folder, else invalid
};

struct UsenetFileRow {
    QString name;
    qint64 size = 0;
    int percent = 0;

    UsenetFileRowState state = UsenetFileRowState::Queued;

    /// The user left it out. The checkbox reads this, not `state`: a skipped
    /// file a repair fetched back is still one the user did not want.
    bool skipped = false;

    /// Bar codes from the daemon; empty when the file is uniform, which its
    /// state then says for free. See usenetFileBar().
    QByteArray segmentMap{};
    QString finalPath{};
    bool isPar2 = false;
    int missingSegments = 0;

    /// Position in the NZB. What the preview URL addresses — deliberately not
    /// the row's index in this list, which a filter or a sort could move.
    int index = -1;

    /// Whether the daemon says a preview is worth offering: media, not PAR2,
    /// and enough downloaded from byte 0 to stream. The rule lives daemon-side
    /// because it needs the real post-yEnc filename and the contiguous-prefix
    /// length, neither of which reaches the GUI.
    bool previewable = false;

    /// Why not, when `previewable` is false and there is something to say — a
    /// compressed or encrypted archive can never be streamed, and a greyed-out
    /// menu entry with no explanation is the failure mode phase 6b set out to
    /// avoid. Empty when the answer is simply "not yet".
    QString previewNote{};

    /// An archive or disc image the Archive Preview can list.
    bool archive = false;

    [[nodiscard]] bool operator==(const UsenetFileRow&) const = default;
};

/// One file the release actually put on disk, as the daemon resolved it.
///
/// Deliberately not derived from UsenetFileRow: an unpacked release publishes the
/// *extracted* members, which are not NZB files at all, so the two lists have
/// different lengths and no positional correspondence.
struct UsenetPublishedFile {
    QString name;
    QString path;      ///< absolute, on the *core's* filesystem
    /// Relative to the core's incoming directory, for the browse route against a
    /// remote core. Empty when the file landed outside it, which no URL can reach.
    QString relPath;
    qint64  size = 0;

    [[nodiscard]] bool operator==(const UsenetPublishedFile&) const = default;
};

struct UsenetItemRow {
    QString id;
    QString name;
    UsenetRowStatus status = UsenetRowStatus::Queued;
    QString statusText;
    int priority = 0;

    /// Index into the daemon's category list, 0 being "All". The GUI never
    /// resolves it to a folder -- that happens at completion, daemon-side.
    int category = 0;

    /// Share of totalBytes done, in-flight articles included; fractional.
    double percent = 0;
    qint64 totalBytes = 0;
    qint64 progressBytes = 0;   ///< same unit as totalBytes (encoded)
    int segmentCount = 0;
    int doneSegments = 0;
    int missingSegments = 0;
    QString error;

    /// Progress of the current post-processing stage, 0-100, and what it is
    /// working on. `percent` cannot stand in: it counts segments, and a repair
    /// moves none, so it sits at 100% for the whole pass.
    int postPercent = 0;
    QString postDetail;

    /// Why a queued item is standing still — an allowance spent, a probe still
    /// running. Shown in the Status column the way postDetail is, and
    /// deliberately not `error`: waiting for a billing day has failed nothing.
    QString stalledReason;

    /// Move to folder: 0-1000 while the copy runs, -1 otherwise.
    int movePermille = -1;

    /// Complete, but this folder of its files is not available (disk unplugged).
    QString missing;

    /// How much of the release looks obtainable. **-1 means not assessed**,
    /// which is not the same as 100 and must never render as it.
    int healthPercent = -1;
    qint64 healthMissingBytes = 0;
    qint64 healthRecoveryBytes = 0;

    /// Whether a server was actually asked. False means the figure is the NZB's
    /// own arithmetic — a weaker claim, and the tooltip says so.
    bool healthProbed = false;

    /// A passphrase is stored for this release. The value itself never crosses
    /// the wire, which is why this is a bool — the same one-way contract the
    /// news-server passwords keep.
    bool hasPassword = false;

    /// The release is password-protected and no password we have opens it. A
    /// flag rather than a match on `error`, which is translated.
    bool passwordRequired = false;

    QList<UsenetFileRow> files;

    /// What completion published. Empty until then — and empty is also what an
    /// item restored from a sidecar written before publishedPaths existed
    /// reports, since it went in as an optional key rather than a version bump.
    QList<UsenetPublishedFile> publishedFiles;

    /// Wire bytes per second: the daemon's engine rate, split by articles in flight.
    qint64 speed = 0;

    /// Joined with ed3k: its ed3k sources, child rows after the files.
    QList<Ed3kJobSource> ed3kSources;

    /// Child rows: the files, then the ed3k sources.
    [[nodiscard]] int childCount() const { return int(files.size() + ed3kSources.size()); }

    /// The release's bar: its files laid end to end by size. Built once per
    /// decode by usenetRowFromCbor(), not per paint.
    QByteArray bar;

    [[nodiscard]] bool operator==(const UsenetItemRow&) const = default;
};

/// Mirrors usenet::UsenetItemStatus. Read as an int off the wire, because the GUI
/// does not link eMule::Usenet.
[[nodiscard]] UsenetRowStatus usenetStatusFromInt(int v);

/// Decode one queue row. Lives here rather than in UsenetPanel because the
/// details dialog decodes the same shape off GetUsenetItemDetails, and a wire
/// decoder that exists twice drifts the moment one field is added.
[[nodiscard]] UsenetItemRow usenetRowFromCbor(const QCborMap& m);

/// One file's bar codes: the daemon's map, or the uniform fill its state implies.
[[nodiscard]] QByteArray usenetFileBar(const UsenetFileRow& file);

/// A release's bar codes: its files end to end, each as wide as its size, held
/// recovery volumes left out. A bucket shows the worst file code it covers.
[[nodiscard]] QByteArray usenetItemBar(const UsenetItemRow& item);

/// The per-file Status cell and its icon, shared by the queue tree and the
/// details dialog. @p itemActive: the release is queued or downloading.
[[nodiscard]] QString usenetFileStateText(const UsenetFileRow& file, bool itemActive);
[[nodiscard]] QIcon usenetFileStateIcon(const UsenetFileRow& file, bool itemActive);

/// Whether a release still lets the user change which of its files download.
[[nodiscard]] inline bool usenetItemAcceptsSkip(UsenetRowStatus s)
{
    return s != UsenetRowStatus::Complete && !isPostProcessing(s);
}

// kUsenetPriorityLevels lives in utils/UsenetDisplay.h, shared with the web UI.

/// A level's name, for the menu and the Priority column. Anything outside the
/// five reads as the nearest one.
[[nodiscard]] QString usenetPriorityName(int priority);

class UsenetQueueModel : public QAbstractItemModel {
    Q_OBJECT

public:
    enum Column {
        ColName = 0,
        ColSize,
        ColProgress,
        ColStatus,
        ColSpeed,
        ColRemaining,
        ColPriority,

        /// Its own column rather than another clause on the Status cascade,
        /// which is first-match-wins: a health clause appended there would be
        /// invisible on exactly the failed, post-processing and stalled items
        /// where it is most worth reading.
        ColHealth,

        /// Appended after Health rather than slotted beside Priority: the column
        /// order is what uistate.yml stores widths against, and inserting one in
        /// the middle would shift every saved width by one.
        ColCategory,

        ColCount
    };

    explicit UsenetQueueModel(QObject* parent = nullptr);

    // QAbstractItemModel
    QModelIndex index(int row, int column, const QModelIndex& parent = {}) const override;
    QModelIndex parent(const QModelIndex& index) const override;
    int rowCount(const QModelIndex& parent = {}) const override;
    int columnCount(const QModelIndex& parent = {}) const override;
    bool hasChildren(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation,
                        int role = Qt::DisplayRole) const override;

    /// File rows are checkable on the Name column while the release still
    /// accepts a skip; PAR2 files never are.
    Qt::ItemFlags flags(const QModelIndex& index) const override;

    /// A checkbox click. Emits fileSkipRequested() and changes nothing: the row
    /// follows the daemon's push, so a refusal cannot leave it lying.
    bool setData(const QModelIndex& index, const QVariant& value, int role = Qt::EditRole) override;

    /// Replace the whole queue, incrementally. Rows that survive are updated in
    /// place; only genuine arrivals and departures move.
    void setItems(const QList<UsenetItemRow>& items) { applyRows(items, {}, true); }
    /// A reply: @p full = @p items is all there is, else those changed and the ids @p removed.
    void applyRows(const QList<UsenetItemRow>& items, const QStringList& removed, bool full);

    /// Apply one pushed row, inserting it if it is new.
    void upsertItem(const UsenetItemRow& item);

    void removeItem(const QString& id);

    /// Category titles by index, so the Category column can show a name instead
    /// of a number. Same contract as DownloadListModel's.
    void setCategoryNames(QStringList names);
    void clear();

    [[nodiscard]] bool isFileRow(const QModelIndex& index) const;

    /// The file a child row names, or null for a top-level row. @p itemId, when
    /// given, receives the id of the NZB it belongs to — a file is only ever
    /// addressable as (item, index), never on its own.
    /// The ed3k source of a child row after the files; null otherwise.
    [[nodiscard]] const Ed3kJobSource* ed3kSourceAt(const QModelIndex& index) const;
    [[nodiscard]] const UsenetFileRow* fileAt(const QModelIndex& index,
                                              QString* itemId = nullptr) const;
    [[nodiscard]] QString idAt(int row) const;
    [[nodiscard]] const UsenetItemRow* findById(const QString& id) const;
    [[nodiscard]] int itemCount() const { return int(m_items.size()); }
    /// Any item in Complete state — what Clear Completed would remove.
    [[nodiscard]] bool hasCompleted() const;

signals:
    /// The user ticked (@p skipped false) or cleared a file row's checkbox.
    void fileSkipRequested(const QString& itemId, int fileIndex, bool skipped);

private:
    void applyInto(UsenetItemRow& target, const UsenetItemRow& incoming);
    /// A child row of an ed3k source (@p sortKey: its place after the files).
    [[nodiscard]] static QVariant ed3kSourceData(const Ed3kJobSource& e, int sortKey, int column, int role);
    [[nodiscard]] int rowOf(const QString& id) const;
    /// Apply @p incoming to top-level @p row; file rows inserted/removed, never a reset
    /// (a reset swallows a double click and collapses the tree).
    /// @return the parent row changed; its own dataChanged() is the caller's.
    bool updateRow(int row, const UsenetItemRow& incoming);

    /// Where a release stands, as an order rather than a word. The enum above is
    /// wire order and reads as nonsense in a column; this is the same
    /// most-finished-first convention DownloadListModel::statusRank uses.
    [[nodiscard]] static int statusRank(const UsenetItemRow& item);

    std::vector<UsenetItemRow> m_items;
    QStringList m_categoryNames;
};

} // namespace eMule
