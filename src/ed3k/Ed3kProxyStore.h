#pragma once

/// @file Ed3kProxyStore.h
/// @brief Blob store of the hoster proxy (proxy.md §10.1): what this node fetched for buyers.
///
/// - one file per (link id, size) in the store folder, named `<link id hex>-<size hex>`, no
///   extension; sparse, only held pieces written
/// - encrypted at rest: XOR with a keystream (packmule's proxyCipher, BLAKE3 XOF keyed by a
///   random per-blob key). Indexers, previews and virus scanners see noise
/// - metadata (keys, names, pieces with their commitments, pins) in one JSON file, owner-only
///   like other secrets; never in the store folder
/// - a cache: LRU eviction of whole unpinned blobs at the cap, pinned ones too for a new request;
///   cap 0 = a blob goes once unpinned; partial unpinned ones idle setPartialDays() go anyway
///
/// Engine free: the cipher is handed in, so it is testable without ed3k.hpp. Daemon thread;
/// the static file helpers (writePiece, readPlain, exportFile) also run on workers.

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>

class QThread;
class tst_Ed3kProxyStore;

namespace eMule::ed3k {

class Ed3kProxyStore : public QObject {
    Q_OBJECT

public:
    using Key = std::array<std::uint8_t, 32>;
    /// XOR keystream from @p offset; same call encrypts and decrypts. Thread-safe.
    using Cipher = std::function<void(const Key& key, std::uint64_t offset, std::span<std::byte> buf)>;
    static constexpr std::uint64_t kPiece = 4ULL << 20;   ///< proxy.md: piece = 4 MiB
    static constexpr int kSaveMs = 2000;
    static constexpr std::uint64_t kDiskFloor = 10ULL << 30;   ///< §10.1: kept free on the store's disk
    static constexpr int kKeepDays = 7;                   ///< §8 keep: pin after the last paid piece
    static constexpr qint64 kServingS = 600;              ///< pinned blob used this recently: never dropped early

    /// A piece held with its commitment (event ProxyCommitted).
    struct Piece {
        std::uint32_t index = 0;
        std::uint32_t day = 0;   ///< fetch day, unix time / 86400
        QByteArray cv;           ///< 32 B
        QByteArray blocks;       ///< n × 32 B
    };
    struct Blob {
        Key linkId{};
        std::uint64_t size = 0;
        Key key{};                          ///< the blob's cipher key: a secret, never logged or sent
        QString name;                       ///< as the hoster claims it
        QString host;                       ///< canonical host
        QString link;                       ///< the hoster link (re-fetch after a restart); never sent over IPC
        QString checksum;                   ///< hoster's checksum of the last Check ("md5:"…); a re-Check differing → CHANGED (§8)
        std::map<std::uint32_t, Piece> pieces;
        /// pieces begun: index → bytes in the file from the piece's start (encrypted too, counted
        /// in the cap); not committed, never served
        std::map<std::uint32_t, std::uint32_t> tails;
        std::optional<Key> root;            ///< known once whole (ProxyRoot)
        qint64 lastUse = 0;                 ///< unix s: fetched, served
        qint64 pinnedUntil = 0;             ///< unix s; 0 = never pinned
        bool seed = true;                   ///< seeded once whole (user's switch per blob)
        std::uint64_t sold = 0;             ///< hoster bytes fetched into it for buyers
        std::uint64_t uploaded = 0;         ///< file bytes sent to ed3k users, from the cache too
        QSet<QByteArray> users;             ///< who got some: 8 B hash of blob key + node ID, never the ID
        QString dir;                        ///< still in this older store folder; empty: in the store's own

        [[nodiscard]] std::uint32_t pieceCount() const { return std::uint32_t((size + kPiece - 1) / kPiece); }
        [[nodiscard]] std::uint64_t pieceLen(std::uint32_t index) const;
        [[nodiscard]] bool whole() const { return size > 0 && pieces.size() == pieceCount(); }
        [[nodiscard]] bool pinned(qint64 now) const { return pinnedUntil > now; }
        /// bytes of the held pieces
        [[nodiscard]] std::uint64_t held() const;
        /// bytes on disk: held pieces and tails
        [[nodiscard]] std::uint64_t onDisk() const;
        /// the held piece of @p offset, plain range [offset, offset + len) inside it
        [[nodiscard]] bool holds(std::uint64_t offset, std::uint64_t len) const;
    };

    /// @p dir: the blob folder; @p metaFile: the JSON metadata (owner-only).
    Ed3kProxyStore(QString dir, QString metaFile, Cipher cipher, QObject* parent = nullptr);
    ~Ed3kProxyStore() override;

    /// Reads the metadata; blobs whose file is gone are dropped, files without metadata deleted.
    /// Metadata that can't be read now (locked): nothing deleted or overwritten, read later (loaded()).
    /// Blobs of an earlier folder stay readable there until moveBlobs() took them over.
    void load();
    /// Moves blobs of an earlier folder into dir(), one at a time on a worker, never one @p inUse
    /// names (call again later). To another volume only when all of them fit with kDiskFloor left
    /// free; else they stay, still served, and the next call looks again. A failed one stays
    /// where it is for this run.
    void moveBlobs(const std::function<bool(const Blob&)>& inUse = {});
    /// The blob's file is being moved: write nothing into it (moved() follows).
    [[nodiscard]] bool moving(const Key& linkId, std::uint64_t size) const { return m_moving == idOf(linkId, size); }
    /// Writes the metadata now (owner-only, atomic); no file while there never was a blob.
    bool save();

    [[nodiscard]] QString dir() const { return m_dir; }
    [[nodiscard]] const Cipher& cipher() const { return m_cipher; }
    void setCap(std::uint64_t bytes) { m_cap = bytes; }
    /// sweep(): partial unpinned blobs nobody fetched or asked for in @p days go; 0 = never
    void setPartialDays(int days) { m_partialDays = days; }
    /// Called for each blob makeRoom()/sweep()/remove() dropped: the engine forgets it (proxyBlobDrop).
    void setOnDropped(std::function<void(const Key& linkId, std::uint64_t size)> fn) { m_onDropped = std::move(fn); }
    [[nodiscard]] std::uint64_t cap() const { return m_cap; }
    /// bytes on disk of all blobs
    [[nodiscard]] std::uint64_t used() const;

    [[nodiscard]] QList<const Blob*> blobs() const;
    [[nodiscard]] const Blob* find(const Key& linkId, std::uint64_t size) const;
    /// the blob of @p linkId holding @p offset (any size); for reads by link id
    [[nodiscard]] const Blob* findHolding(const Key& linkId, std::uint64_t offset, std::uint64_t len) const;
    [[nodiscard]] const Blob* findByRoot(const Key& root) const;
    /// blobs of @p linkId with another size (the file changed at the hoster, §8)
    [[nodiscard]] QList<const Blob*> otherSizes(const Key& linkId, std::uint64_t size) const;
    /// The blob's file path.
    [[nodiscard]] QString pathOf(const Key& linkId, std::uint64_t size) const;
    [[nodiscard]] static QString fileName(const Key& linkId, std::uint64_t size);

    /// The blob of (@p linkId, @p size), made with a random key when new. Name/host refreshed.
    const Blob& ensure(const Key& linkId, std::uint64_t size, const QString& name, const QString& host, qint64 now,
                       const QString& link = {});
    /// ProxyCommitted: the piece is held (its bytes written before).
    bool commit(const Key& linkId, std::uint64_t size, const Piece& piece);
    /// The first @p len bytes of piece @p index are written in the blob's file (0: none are). False:
    /// no such blob (with that @p key), or the piece is held.
    bool setTail(const Key& linkId, std::uint64_t size, const Key& key, std::uint32_t index, std::uint32_t len);
    /// A file written for a blob that went meanwhile.
    void removeStray(const QString& path);
    /// ProxyPaid: pinned kKeepDays (or @p days) from @p now; last use = now.
    void pin(const Key& linkId, std::uint64_t size, qint64 now, int days = kKeepDays);
    void touch(const Key& linkId, std::uint64_t size, qint64 now);
    void setRoot(const Key& linkId, std::uint64_t size, const Key& root);
    /// The hoster's checksum of a Check (empty: none told, the held one stays).
    void setChecksum(const Key& linkId, std::uint64_t size, const QString& checksum);
    bool setSeed(const Key& linkId, std::uint64_t size, bool on);
    void addSold(const Key& linkId, std::uint64_t size, std::uint64_t bytes);
    /// @p bytes more of the blob went out to @p node (its ID).
    void addUploaded(const Key& linkId, std::uint64_t size, const QByteArray& node, std::uint64_t bytes);
    /// Removes blob and file.
    bool remove(const Key& linkId, std::uint64_t size);

    /// Room for @p incoming more bytes under the cap: evicts least recently used unpinned blobs,
    /// then with @p dropPinned pinned ones not used within kServingS (§10.1 MAY), never one
    /// @p inUse names. False: what stays fills it (caller: BUSY). Cap 0 always fits (no cache:
    /// blobs go once unpinned, see sweep()). Each dropped: setOnDropped().
    bool makeRoom(std::uint64_t incoming, qint64 now, const std::function<bool(const Blob&)>& inUse = {},
                  bool dropPinned = false);
    /// Whether makeRoom() would find it; drops nothing.
    [[nodiscard]] bool hasRoom(std::uint64_t incoming, qint64 now, const std::function<bool(const Blob&)>& inUse = {},
                               bool dropPinned = false) const;
    /// Cap 0 / over the cap: drops unpinned blobs not in use; also partial ones idle setPartialDays(). Each dropped: setOnDropped(). Files
    /// open when their blob went are tried again.
    void sweep(qint64 now, const std::function<bool(const Blob&)>& inUse = {});

    /// Exports a decrypted copy of the blob into @p folder (as its name, made unique) on a worker
    /// thread; exported() follows. False: no such blob, not whole, or no folder.
    bool exportCopy(const Key& linkId, std::uint64_t size, const QString& folder);

    // -- file helpers, thread-safe ------------------------------------------

    /// Encrypts @p plain (copy) and writes it at @p offset of @p path (made sparse when new).
    static bool writePiece(const QString& path, const Key& key, std::uint64_t offset, QByteArray plain, const Cipher& cipher);
    /// Reads @p len bytes at @p offset of @p path and decrypts them; nullopt: short or unreadable.
    static std::optional<QByteArray> readPlain(const QString& path, const Key& key, std::uint64_t offset, std::uint32_t len,
                                               const Cipher& cipher);
    /// Decrypts @p size bytes of @p src into @p dst (written whole, then renamed into place).
    static bool exportFile(const QString& src, const Key& key, std::uint64_t size, const QString& dst, const Cipher& cipher);
    /// @p folder/@p name, or "name (2).ext"... when taken; a bad name becomes "file".
    static QString uniqueTarget(const QString& folder, const QString& name);

    [[nodiscard]] static QString hex(const Key& k);
    [[nodiscard]] static std::optional<Key> keyFromHex(QStringView hex);

signals:
    /// A blob was added, changed or removed (the view, the push).
    void changed();
    /// load() found the metadata locked, it is read now.
    void loaded();
    /// moveBlobs() took a blob over or failed to.
    void moved();
    /// An exportCopy() ended; @p path: the copy (empty on failure).
    void exported(const QString& name, const QString& path, bool ok);

private:
    friend class ::tst_Ed3kProxyStore;

    /// One blob on its way to dir(); the worker writes the result, read once it ended.
    struct Move {
        enum class Result { Failed, Renamed, Copied, NoRoom };
        QString id;
        QString from;
        QString to;
        std::uint64_t need = 0;   ///< bytes of all blobs still to come from that folder
        std::uint64_t free = 0;   ///< NoRoom: what there was
        Result result = Result::Failed;
        QString error;
    };
    using FreeSpace = std::function<std::optional<std::uint64_t>(const QString& dir)>;
    /// Worker thread.
    static void runMove(Move& m, const FreeSpace& freeSpace, bool rename);
    void moveDone();
    /// Takes over what the move did; false: no room, nothing more to try now.
    bool settleMove();
    /// Ends a copy under way; one that got through counts.
    void stopMove();
    [[nodiscard]] Blob* findMut(const Key& linkId, std::uint64_t size);
    /// changed(); saved within kSaveMs on the background writer (megabytes for a full cache)
    void dirty();
    void saveLater();
    /// The metadata file into m_blobs (a blob made meanwhile stays). False: locked.
    bool readMeta(int tries);
    /// Files in the folder nobody knows the key of.
    void removeStrays();
    void removeFile(const QString& path);
    void removeLeftovers();
    /// removes blob + file, no signal
    void drop(std::map<QString, Blob>::iterator it);
    /// Kept by makeRoom()/hasRoom(): in use, or pinned (unless @p dropPinned and idle kServingS).
    [[nodiscard]] static bool stays(const Blob& b, qint64 now, const std::function<bool(const Blob&)>& inUse,
                                    bool dropPinned);
    [[nodiscard]] static QString idOf(const Key& linkId, std::uint64_t size) { return fileName(linkId, size); }

    QString m_dir;
    QString m_metaFile;
    QString m_moving;                  ///< id of the blob being moved; empty: none
    std::shared_ptr<Move> m_move;      ///< null: none
    QThread* m_moveThread = nullptr;   ///< deletes itself
    FreeSpace m_freeSpace;
    bool m_renameMoves = true;         ///< off (tests): as if on another volume
    bool m_noRoomLogged = false;
    QSet<QString> m_moveFailed;        ///< not tried again in this run
    std::function<bool(const Blob&)> m_moveInUse;
    Cipher m_cipher;
    std::uint64_t m_cap = 50ULL << 30;
    int m_partialDays = 3;
    std::map<QString, Blob> m_blobs;   ///< fileName → blob
    QStringList m_leftovers;           ///< files to delete, open when their blob went (Windows)
    bool m_metaLocked = false;         ///< load() could not read the metadata
    bool m_unsaved = false;
    QTimer m_saveTimer;
    std::function<void(const Key&, std::uint64_t)> m_onDropped;
};

} // namespace eMule::ed3k
