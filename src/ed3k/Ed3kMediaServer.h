#pragma once

/// @file Ed3kMediaServer.h
/// @brief The media server (chaintube.md §5.6, docs/ed3k-module.md "Media server"): ed3k sets
/// served by path over HTTP, so a web player of a chaintube site plays a link without IPFS.
/// Opt-in (pref ed3kMedia, off by default); its own QHttpServer on the addresses the operator
/// sets (loopback by default; others make it a public host). Listens only while the node runs.
///
/// Routes (immutable answers, ETag = the root):
/// - `GET /ed3k/v1/status`: `{"v":1,"node":bool}` for probing.
/// - `GET|HEAD /ed3k/v1/set/<b3>/<path>`: a member of set version `b3` (manifest root, base32
///   lower case) at its manifest path; `<path>` = `ed3k/set`: the manifest. A version not held
///   is followed pinned (Ed3kNames::followPinned: key, id, root, size checked by the core) with
///   `?key=&id=&sz=` of the link; the request waits for it (504 after 60 s, 404 when refused).
///   Another version of the set is never served for `b3`.
/// - `GET|HEAD /ed3k/v1/set/<b3>/ed3k/<root>`: the hash body (http-source.md §3.1) of a member
///   of that version: from the block values a join stores (Ed3kShared), else the member hashed
///   on a worker (a whole copy on disk, or held in memory/cache), else fetched first as a member
///   is. Bodies kept in RAM (kBodyCacheMax, LRU). A member of one block has none: 404.
///   was: key and id required. Without them (`?sz=` alone, a `b3`-only lookup) the manifest is
///   fetched first as a file by its root (b3, sz), its key and id taken from it, then followed.
/// - `GET|HEAD /ed3k/v1/file/<root>?sz=`: one file by root; without `sz` only when held
///   (a lookup by root alone would need a new Kad record naming the size: decided against it,
///   protocol kept lean).
/// - `PUT /ed3k/v1/seed/<b3>?key=&id=&sz=` (202) / `DELETE /ed3k/v1/seed/<b3>` (204): a site
///   daemon names the versions it stores; the node seeds them (Ed3kMediaSeeds, ed3k.media.seed
///   + seedUrl). Only with the token (or from loopback when none is set); seed off: 403.
/// Members as Ed3kHttpServe: memory, whole copy on disk, else fetched (at most
/// ed3k.media.fetchMaxMB, held in RAM while it comes) into the media cache; one range
/// 206, 416 beyond the end; streamed while blocks verify.
/// - Larger ones (ed3k-first.md phase 5), and those of kDiskFetchFloor and up the RAM fetch
///   refuses (all RAM fetches ≤ kMemberFetchRamMax 256 MiB, so a fetchMaxMB above it): fetched to disk (Ed3kMediaFiles, minutes), answered
///   meanwhile with 403 + `X-Ed3k-Preparing: <percent>` + `Retry-After` + no-store, which a
///   player shows as "preparing"; served from disk once complete. Their hash bodies the same.
///
/// Guards:
/// - Host: a listened address, localhost or a configured host name, else 421 (DNS rebinding).
/// - CORS: an `Origin` must be one of the operator's sites (ed3kMediaOrigins) else 403; the
///   preflight allows Range and answers `Access-Control-Allow-Private-Network` for them only.
///   No Origin (a player, curl) is allowed.
/// - Token (ed3kMediaToken): asked of clients not on loopback when set (`?token=` or
///   `Authorization: Bearer`), else 401. A client with it may make the node fetch (a site
///   daemon proxying sets it does not store to this node, ed3k-first.md phase 5).
/// - Fetching a set or member not held (ed3kMediaFetch): nobody, the operator's sites, local
///   players and token holders, or anyone; new pinned follows at most followsPerMinute (429).
/// - Content-Type from the first bytes for the shown-in-place types (chaintube.md §3.4: JPEG,
///   PNG, GIF, WebP, MP4) and HLS playlists; anything else application/octet-stream with
///   `Content-Disposition: attachment`. Always `nosniff` and `Content-Security-Policy: sandbox`.
///
/// was: ToDo: `ed3k/<root>` hash bodies (http-source.md §3.1): packmule exposes no tree builder; 404.
/// (done: ed3k_hash_body)
/// was: ToDo: members above fetchMaxMB not held on disk (a whole single-file video): 403; a fetch
/// to disk (a download) instead of RAM would lift it. (done: Ed3kMediaFiles, 403 "preparing")
/// was: ToDo: `b3`-only lookup without key/id (a DHT record naming the set of a version).
/// (done: the manifest fetched as a file by b3 + sz; source records carry no size, so `sz` stays)
/// - A large member given up (no source after every retry, Ed3kMediaFiles): 404 + Retry-After
///   until its rest is over.

#include "Ed3kHttpServe.h"
#include "Ed3kNames.h"

#include "prefs/Preferences.h"

#include <QHostAddress>
#include <QList>
#include <QUrlQuery>

#include <cstdint>
#include <atomic>
#include <deque>
#include <list>
#include <memory>
#include <optional>
#include <map>
#include <set>

class QHttpServer;

namespace eMule::ed3k {

class Ed3kMediaSeeds;

class Ed3kMediaServer : public Ed3kHttpServe {
    Q_OBJECT

public:
    Ed3kMediaServer(Ed3kSession& session, Ed3kNames& names, QObject* parent = nullptr);
    ~Ed3kMediaServer() override;

    /// The operator's settings; a change of switch, port or addresses rebinds. Port 0: any free
    /// one (tests).
    void setConfig(const Ed3kMediaPrefs& config);
    [[nodiscard]] const Ed3kMediaPrefs& config() const { return m_config; }
    /// The port listened on; 0 while not listening.
    [[nodiscard]] std::uint16_t port() const;
    [[nodiscard]] bool isListening() const { return port() != 0; }
    /// The set versions seeded here (a site node).
    [[nodiscard]] Ed3kMediaSeeds& seeds() { return *m_seeds; }

    /// Whether @p origin (`scheme://host[:port]`) is one of @p sites: `https://site.example`
    /// (that origin), `site.example` (http and https, any port), `*.site.example` (subdomains).
    [[nodiscard]] static bool originAllowed(const QStringList& sites, const QByteArray& origin);
    /// Canonical `scheme://host[:port]` when @p origin is valid and allowed by @p sites.
    [[nodiscard]] static std::optional<QByteArray> canonicalAllowedOrigin(const QStringList& sites, const QByteArray& origin);
    /// The Content-Type lines for a member starting with @p head (16 bytes or the whole member).
    [[nodiscard]] static QByteArray typeLines(const QByteArray& head);
    /// A member at least this large the RAM fetch refuses (budget full, kMemberFetchRamMax,
    /// cacheMB) is fetched to disk instead (403 "preparing"); smaller ones 504 (retried soon).
    static constexpr std::uint64_t kDiskFetchFloor = 16ULL * 1024 * 1024;
    /// Retry-After of a 403 "preparing" (a large member being fetched to disk).
    static constexpr int kPreparingRetrySec = 120;
    /// Hash bodies kept in RAM at most (LRU).
    static constexpr std::uint64_t kBodyCacheMax = 64ULL * 1024 * 1024;
    /// The hash body of @p blob (a hash blob) when its length fits a file of @p size.
    [[nodiscard]] static std::optional<QByteArray> bodyOfBlob(std::uint64_t size, std::span<const std::byte> blob);

protected:
    void resume(std::unique_ptr<Pending> p) override;
    bool fetchMember(const ::ed3k::Root& root, std::uint64_t size) override;
    [[nodiscard]] QByteArray tooLargeText() const override;
    void tooLarge(Pending& p, const ::ed3k::Root& root, std::uint64_t size) override;
    void fetchRefused(Pending& p, const ::ed3k::Root& root, std::uint64_t size) override;
    [[nodiscard]] QString copyPath(const ::ed3k::Root& root, std::uint64_t size) const override;

private:
    void onSessionStatus();
    void listen();
    void close();
    void onRequest(const QHttpServerRequest& request, QHttpServerResponder& responder);
    /// Routes a request (again after a wait).
    void route(std::unique_ptr<Pending> p);
    void serveSet(std::unique_ptr<Pending> p, const ::ed3k::Root& b3, const QString& path);
    void serveFile(std::unique_ptr<Pending> p, const ::ed3k::Root& root, std::uint64_t size);
    /// The hash body of member @p root (@p size): kept, made now or after a fetch.
    void serveHashBody(std::unique_ptr<Pending> p, const ::ed3k::Root& root, std::uint64_t size);
    /// Starts making the body of @p root from what is held; false: nothing held to make it from.
    bool makeBody(const ::ed3k::Root& root, std::uint64_t size);
    /// makeBody from a whole copy on disk or a member held; false: neither here.
    bool hashHeld(const ::ed3k::Root& root, std::uint64_t size);
    /// Hashes @p data or the file @p path (one of them) on a worker for makeBody.
    void hashOnWorker(const ::ed3k::Root& root, std::uint64_t size, const QString& path, const QByteArray& data);
    /// A body made (nullopt: failed): kept, the waiting requests served again.
    void onBodyMade(const ::ed3k::Root& root, std::optional<QByteArray> body);
    [[nodiscard]] const QByteArray* keptBody(const ::ed3k::Root& root);
    /// Largest member fetched (ed3k.media.fetchMaxMB).
    [[nodiscard]] std::uint64_t fetchMax() const;
    /// A member with its type from its first bytes; those fetched first when not here.
    void serveTyped(std::unique_ptr<Pending> p, const ::ed3k::Root& root, std::uint64_t size);
    void onPinnedReady(const QByteArray& b3);
    void onPinnedRefused(const QByteArray& b3, int why);
    /// A new pinned follow within followsPerMinute (counts it).
    bool takeFollowSlot();
    /// The first @p n bytes of a member in memory or the cache.
    [[nodiscard]] std::optional<QByteArray> headOf(const ::ed3k::Root& root, std::uint64_t n);
    /// PUT / DELETE of `/ed3k/v1/seed/<b3>` (@p path from after the prefix).
    void onSeedRequest(QHttpServerResponder& resp, QHttpServerRequest::Method method, const QByteArray& rest, const QUrlQuery& query,
                       const QByteArray& cors);
    /// Roots the media cache keeps now: those of open requests, seeds.
    [[nodiscard]] Ed3kNames::MediaInUse inUse() const;
    /// Host is one this server answers to (421 else).
    [[nodiscard]] bool hostServed(const QByteArray& hostHeader) const;

    std::unique_ptr<Ed3kMediaSeeds> m_seeds;
    std::unique_ptr<QHttpServer> m_server;
    Ed3kMediaPrefs m_config;
    QList<QHostAddress> m_bound;
    std::uint16_t m_port = 0;
    /// when the pinned follows of the last minute began (ms)
    std::deque<qint64> m_follows;
    /// hash bodies made, the newest last
    std::list<std::pair<::ed3k::Root, QByteArray>> m_bodies;
    std::uint64_t m_bodyBytes = 0;
    /// type lines of whole copies on disk (serveTyped)
    std::map<::ed3k::Root, QByteArray> m_types;
    std::set<::ed3k::Root> m_bodyMaking;
    /// set when the server closes: worker hashes stop
    std::shared_ptr<std::atomic<bool>> m_cancel = std::make_shared<std::atomic<bool>>(false);
};

} // namespace eMule::ed3k
