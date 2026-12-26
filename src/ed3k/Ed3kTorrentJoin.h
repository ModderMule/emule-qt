#pragma once

/// @file Ed3kTorrentJoin.h
/// @brief A torrent joined with ed3k (torrent.md §4): the host side of packmule's Torrent,
/// one per torrent with metadata.
///
/// Contract: libs/packmule/docs/torrent-join.md (Part C, the host loop). BitTorrent
/// (bt::BtSession) downloads and checks pieces; packmule judges them (BLAKE3 for a torrent
/// started from an ed3k:file link, the torrent's hashes otherwise), tests the sets ALIAS
/// records claim, and builds what a complete torrent publishes. Everything runs on the
/// daemon thread except the piece check's entry (libtorrent's thread, hopped over) and
/// hashing a complete member (QThreadPool).
///
/// - Members are the torrent's files without padding, in order.
/// - Piece checks: libtorrent's hash job waits for the verdict (BtJoinSink); reads are
///   served from the member files; a held piece fails after kHoldTimeoutMs. Only §4.1
///   holds or spoils a piece: under §4.2 the torrent's hash alone fails one, and a claimed
///   set that disagrees ends as CLAIM_FALSE (report 31).
/// - §4.1 (link root): the link's manifest is fetched over ed3k first. §4.2: the ALIAS
///   records of the infohashes (btih/btmh, relation SET) name sets; at most 3 are tried.
/// - Member downloads: ed3k blocks are written into the member files; each piece they
///   complete goes to libtorrent (add_piece), which hashes it as from a peer.
/// - Local copies (#224): a member's root served here already by another join (Shared
///   Files, a finished download, another torrent) is read from that file first.
/// - The join is saved in Config/ed3k/torrent/<id>.join (debounced, and at stop). The
///   manifests and info dictionary fetched or made, and the verified members, are kept
///   under Config/ed3k/torrent/<id>/ and shared again after a restart.

#ifdef EMULE_HAVE_BITTORRENT

#include "Ed3kArchiveContents.h"
#include "Ed3kJoinBase.h"

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace eMule::bt {
class BtSession;
struct BtTorrentRow;
}

namespace eMule::ed3k {

class Ed3kTorrentJoin : public Ed3kJoinBase {
    Q_OBJECT

public:
    /// A held piece fails after this long (torrent-join.md: the host's timeout).
    static constexpr int kHoldTimeoutMs = 60 * 1000;
    /// A complete member is hashed after libtorrent's cache flush, or after this long.
    static constexpr int kFlushWaitMs = 30 * 1000;
    /// members found gone from disk are summed up this long, then one log line
    static constexpr int kMissingLogMs = 5 * 1000;
    // was: kCopyBatch (#224, 16 blocks per read); now the base's

    /// @p configDir: the joins go to <configDir>/ed3k/torrent. Both sessions must outlive this.
    Ed3kTorrentJoin(Ed3kSession& session, bt::BtSession& bt, const QString& configDir, QObject* parent = nullptr);
    ~Ed3kTorrentJoin() override;

    /// Joins for the torrents of the session (saved ones loaded). Called when ed3k
    /// starts; idempotent.
    void start() override;
    /// Saves every join and drops them; lets every waiting piece go. Before either
    /// session stops.
    void stop() override;

    /// A torrent made here (#191), added in seed mode: joins although complete, every
    /// piece passed, so its members are hashed (BLAKE3) and the set and ALIAS records
    /// published as for a downloaded one (torrent.md §5). Call right after adding it.
    void adoptCreated(const QString& id);

    /// Whether I2P torrents join too (pref btI2pEd3kJoin): their info hash goes out over
    /// ed3k. Off drops the joins of I2P torrents (their blobs stay); on adds them.
    void setI2pJoins(bool allowed);
    /// Whether private torrents join too (torrent.md §6.3 "Shared"; btShareMode "all"): set,
    /// ALIAS records, ed3k sources. Off (the default) withdraws them; on adds them.
    void setPrivateJoins(bool allowed);

    /// Archive sets among the members (hoster.md §6.1): once every volume is complete, one read
    /// hashes the volumes (the verify) and lists the entries for @p publish. Null @p publish:
    /// each member hashed alone. @p passwords / @p externalTool: for encrypted RAR/7z.
    void setArchiveContents(std::function<void(ArchiveListing)> publish, const QStringList& passwords,
                            const QString& externalTool);

    // -- state, for the daemon and tests -----------------------------------

    [[nodiscard]] bool hasJoin(const QString& id) const;
    /// A member of a torrent here is shared or downloaded under @p root (hops.md §1 exposure).
    [[nodiscard]] bool holdsRoot(const ::ed3k::Root& root) const { return sharesRoot(root) || downloading(root); }
    [[nodiscard]] std::optional<::ed3k::TorrentInfo> info(const QString& id) const;
    [[nodiscard]] std::optional<::ed3k::TorrentMember> member(const QString& id, int index) const;
    [[nodiscard]] QString joinPath(const QString& id) const;
    /// A set's manifest for the torrent (§4.1 the link's, §4.2 a claim). false: refused.
    bool setManifest(const QString& id, std::span<const std::byte> manifest,
                     std::span<const ::ed3k::PublisherKey> publishers = {});
    /// A source of a member's root (from Kad or known): asked for the file.
    void addSource(const QString& id, int member, const ::ed3k::Source& source);
    /// A source of the manifest being fetched (§4.1 the link's, §4.2 the set tried).
    void addManifestSource(const QString& id, const ::ed3k::Source& source);
    /// The manifest TORRENT_COMPLETE gave (shared); empty before.
    [[nodiscard]] QByteArray completedManifest(const QString& id) const;
    /// ed3k blocks written into @p member (tests: libtorrent's pieces are skipped).
    [[nodiscard]] int receivedBlocks(const QString& id, int member) const;
    /// Whether @p member's block values are there (own hash or a download's).
    [[nodiscard]] bool hasBlockValues(const QString& id, int member) const;
    /// Delays of the §4.2 set search retries, the last repeated (tests shorten them).
    void setSetRetryDelays(std::vector<int> ms) { m_setRetryMs = std::move(ms); }
    /// Retries of the set search so far (tests).
    [[nodiscard]] int setRetries(const QString& id) const;
    /// The candidates wait (#300): joined or about to be, and the §4.2 set search not yet
    /// done (searching, trying a set, or not started).
    [[nodiscard]] bool setSearchFirst(const QString& id) const;

public slots:
    void onTorrentAdded(const QString& id);
    void onMetadataReceived(const QString& id);
    void onTorrentRemoved(const QString& id);
    void onPieceResult(const QString& id, int piece, bool passed);
    /// libtorrent's resume check is done: its pieces are skipped on ed3k.
    void onTorrentChecked(const QString& id);
    /// The torrent's blocks are on disk: complete members waiting for it are hashed.
    void onCacheFlushed(const QString& id);

signals:
    /// A member verified under its root and is shared.
    void memberVerified(const QString& id, int member);
    /// MEMBER_REJECTED, LINK_MISMATCH or CLAIM_FALSE; @p message is localized.
    void memberProblem(const QString& id, int member, const QString& message);
    /// TORRENT_COMPLETE handled: the manifest is shared, the records published.
    void torrentCompleted(const QString& id);

protected:
    [[nodiscard]] std::vector<std::uint64_t> wantedBlocks(const Download& d) const override;
    [[nodiscard]] QString downloadName(const ffi::Root& root, const Download& d) const override;
    void onFileBlock(const Download& d, const ::ed3k::event::Block& b) override;
    bool takeLocalBlock(const Download& d, std::uint64_t offset, std::span<const std::byte> data) override;
    [[nodiscard]] bool writesBehind(const Download& d) const override;
    void onBlobFetched(const QString& owner, int member, const ::ed3k::Root& root, const QByteArray& data) override;
    void onDownloadHashes(const Download& d, const ::ed3k::Bytes& blob) override;
    [[nodiscard]] std::optional<FileRead> sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const override;
    // was: onOtherEvent for the AliasFound of the set searches; now the base's
    [[nodiscard]] bool wantsSet(const QString& owner) const override;
    void onSetManifest(const QString& owner, const ::ed3k::Root& root, const QByteArray& data) override;
    /// §4.2: no set found (or none passed): searched again later (scheduleSetRetry)
    void onSetSearchDone(const QString& owner) override;
    /// in libtorrent, or maybe soon (BT off, or still resuming at start)
    [[nodiscard]] bool keepsOwner(const QString& owner) const override;
    /// not an I2P torrent while btI2pEd3kJoin is off; not before libtorrent has it (shared
    /// at onTorrentAdded then)
    [[nodiscard]] bool sharesKeptOwner(const QString& owner) const override;
    /// An I2P torrent that may not join (setI2pJoins).
    [[nodiscard]] bool i2pHeld(const QString& id) const;
    /// A private torrent that may not join (setPrivateJoins).
    [[nodiscard]] bool privateHeld(const QString& id) const;
    [[nodiscard]] QString keptMemberPath(const QString& owner, int member) const override;
    [[nodiscard]] bool hasOwner(const QString& owner) const override;
    void saveOwner(const QString& owner) override;

private:
    /// setI2pJoins / setPrivateJoins: joins for the torrents @p held picks, or none.
    void rejoin(bool allowed, const std::function<bool(const bt::BtTorrentRow&)>& held);
    /// the engine's switch of §6.3 (ed3k_torrent_share_private)
    void applyPrivateJoins();

    struct Join;
    class Sink;
    struct Gate;

    [[nodiscard]] Join* ensureJoin(const QString& id);
    [[nodiscard]] Join* findJoin(const QString& id) const;
    /// The ed3k roots known of its members.
    [[nodiscard]] static std::vector<ffi::Root> memberRoots(const Join& j);
    void dropJoin(const QString& id, bool keepBlob);
    /// libtorrent hashed a piece (hopped onto this thread by the Sink).
    void onPieceHashed(const QString& id, int piece, const QByteArray& data, std::function<void(bool)> done);
    /// Serves reads a check asked for, then drains the join's events.
    void serveReads(const QString& id, const std::vector<::ed3k::TorrentRead>& reads);
    /// @p id by value: a handler may stop the download whose owner it came from (d.owner gone)
    void drainEvents(QString id);
    /// Tells the sink whether pieces need ed3k's look (BtJoinSink::judges).
    void updateJudging(Join& j);
    void handleEvent(const QString& id, const ::ed3k::TorrentEvent& ev);
    /// Hands the verdict of a waiting piece back to libtorrent.
    void finishPiece(const QString& id, int piece, bool spoil);
    void onHoldTimeout(const QString& id, int piece);
    void onMemberComplete(const QString& id, int member);
    void hashMember(const QString& id, int member);
    /// Members of the archive set @p member is a volume of, in volume order; empty: none.
    [[nodiscard]] std::vector<int> archiveSetOf(const Join& j, int member) const;
    /// One read of the set's volumes: their hashes and the contents listing.
    void hashArchiveSet(const QString& id, const std::vector<int>& set);
    void onMemberHashed(const QString& id, int member, quint64 generation, const std::optional<FileHash>& hashed);
    void onMemberVerified(const QString& id, int member, const ::ed3k::Root& root);
    void onHaveChanged(const QString& id, int member);
    void onClaimFalse(const QString& id, const ::ed3k::tev::ClaimFalse& ev);
    void onTorrentComplete(const QString& id);
    /// Member downloads of every member with a root that is still open; a local copy of a
    /// member's root (#224) is read first.
    void startDownloads(const QString& id);
    // was: copyLocal(id, index, from) and endCopy(id, index) (#224); now the base's copyLocal,
    // the blocks through takeLocalBlock
    /// A block of member @p index written into its file and handed on (ed3kBlock → pieces for
    /// BitTorrent). false: not written.
    bool takeBlock(const QString& id, int index, std::uint64_t offset, std::span<const std::byte> data);
    /// Queued ed3k blocks of @p j's files dropped, a write in progress waited for.
    void discardMemberWrites(const Join& j, bool atStop = false);
    /// takeBlock()'s write landed (@p error empty): the block goes to the join, its pieces to BitTorrent.
    void blockWritten(const QString& id, int index, std::uint64_t offset, std::uint32_t size, const QString& path,
                      const QString& error);
    /// §4.2: ALIAS searches of the infohashes.
    void startSetSearch(const QString& id);
    /// The next set search of a torrent with no set, after kSetRetryMs.
    void scheduleSetRetry(const QString& id);
    /// adoptCreated: every piece passed under the torrent
    void passCreatedPieces(const QString& id);
    // was: tryNextSet, the next set a search names; now the base's
    /// Pieces an ed3k block completed: read and handed to libtorrent.
    void feedPieces(const QString& id, const std::vector<std::uint64_t>& pieces);
    void reportProblem(const QString& id, int member, const QString& message);
    [[nodiscard]] QString memberPath(const Join& j, int member) const;
    /// the members gone from disk since the last line, as one warning
    void logMissing(const QString& id);
    [[nodiscard]] QString name(const QString& id) const;
    void saveJoin(const QString& id);
    /// Every piece over [begin, end) of the piece space is in libtorrent (Join::have).
    [[nodiscard]] bool piecesHad(const Join& j, std::uint64_t begin, std::uint64_t end) const;
    /// §4.1: BLAKE3 may spoil a piece. §4.2: only the torrent's hash fails one.
    [[nodiscard]] bool blakeJudges(const Join& j) const;
    [[nodiscard]] QString torrentDir() const;

    bt::BtSession& m_bt;
    std::map<QString, std::unique_ptr<Join>> m_joins;
    /// torrents with no join (private, extension off, complete before ed3k saw them)
    QSet<QString> m_noJoin;
    /// made here, join not yet created (adoptCreated)
    QSet<QString> m_created;
    /// kept of a torrent libtorrent had not added yet: shared once it does
    mutable QSet<QString> m_keptWaiting;
    // was: alias searches → torrent id; now the base's set searches
    /// the sinks' way back here; closed in the destructor
    std::shared_ptr<Gate> m_gate;
    quint64 m_hashGeneration = 0;
    bool m_i2pJoins = true;
    bool m_privateJoins = false;
    std::function<void(ArchiveListing)> m_publishContents;
    QStringList m_archivePasswords;
    QString m_externalTool;
    std::vector<int> m_setRetryMs;
    std::uint64_t m_joinGeneration = 0;   ///< Join::generation of the last join made
};

} // namespace eMule::ed3k

#endif // EMULE_HAVE_BITTORRENT
