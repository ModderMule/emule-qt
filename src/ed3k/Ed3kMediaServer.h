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
/// - `GET|HEAD /ed3k/v1/file/<root>?sz=`: one file by root; without `sz` only when held.
/// Members as Ed3kHttpServe: memory, whole copy on disk, else fetched (at most kSiteMemberMax)
/// into the media cache; one range 206, 416 beyond the end; streamed while blocks verify.
///
/// Guards:
/// - Host: a listened address, localhost or a configured host name, else 421 (DNS rebinding).
/// - CORS: an `Origin` must be one of the operator's sites (ed3kMediaOrigins) else 403; the
///   preflight allows Range and answers `Access-Control-Allow-Private-Network` for them only.
///   No Origin (a player, curl) is allowed.
/// - Token (ed3kMediaToken): asked of clients not on loopback when set (`?token=` or
///   `Authorization: Bearer`), else 401.
/// - Fetching a set or member not held (ed3kMediaFetch): nobody, the operator's sites and local
///   players, or anyone; new pinned follows at most followsPerMinute (429).
/// - Content-Type from the first bytes for the shown-in-place types (chaintube.md §3.4: JPEG,
///   PNG, GIF, WebP, MP4) and HLS playlists; anything else application/octet-stream with
///   `Content-Disposition: attachment`. Always `nosniff` and `Content-Security-Policy: sandbox`.
///
/// ToDo: `ed3k/<root>` hash bodies (http-source.md §3.1): packmule exposes no tree builder; 404.
/// ToDo: members above kSiteMemberMax not held on disk (a whole single-file video): 403.
/// ToDo: `b3`-only lookup without key/id (a DHT record naming the set of a version).

#include "Ed3kHttpServe.h"

#include "prefs/Preferences.h"

#include <QHostAddress>
#include <QList>

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>

class QHttpServer;

namespace eMule::ed3k {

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

    /// Whether @p origin (`scheme://host[:port]`) is one of @p sites: `https://site.example`
    /// (that origin), `site.example` (http and https, any port), `*.site.example` (subdomains).
    [[nodiscard]] static bool originAllowed(const QStringList& sites, const QByteArray& origin);
    /// The Content-Type lines for a member starting with @p head (16 bytes or the whole member).
    [[nodiscard]] static QByteArray typeLines(const QByteArray& head);

protected:
    void resume(std::unique_ptr<Pending> p) override;
    bool fetchMember(const ::ed3k::Root& root, std::uint64_t size) override;
    [[nodiscard]] QByteArray tooLargeText() const override;

private:
    void onSessionStatus();
    void listen();
    void close();
    void onRequest(const QHttpServerRequest& request, QHttpServerResponder& responder);
    /// Routes a request (again after a wait).
    void route(std::unique_ptr<Pending> p);
    void serveSet(std::unique_ptr<Pending> p, const ::ed3k::Root& b3, const QString& path);
    void serveFile(std::unique_ptr<Pending> p, const ::ed3k::Root& root, std::uint64_t size);
    /// A member with its type from its first bytes; those fetched first when not here.
    void serveTyped(std::unique_ptr<Pending> p, const ::ed3k::Root& root, std::uint64_t size);
    void onPinnedReady(const QByteArray& b3);
    void onPinnedRefused(const QByteArray& b3, int why);
    /// A new pinned follow within followsPerMinute (counts it).
    bool takeFollowSlot();
    /// The first @p n bytes of a member: memory, cache, or a whole copy on disk.
    [[nodiscard]] std::optional<QByteArray> headOf(const ::ed3k::Root& root, std::uint64_t size, std::uint64_t n);
    /// Host is one this server answers to (421 else).
    [[nodiscard]] bool hostServed(const QByteArray& hostHeader) const;

    std::unique_ptr<QHttpServer> m_server;
    Ed3kMediaPrefs m_config;
    QList<QHostAddress> m_bound;
    std::uint16_t m_port = 0;
    /// when the pinned follows of the last minute began (ms)
    std::deque<qint64> m_follows;
};

} // namespace eMule::ed3k
