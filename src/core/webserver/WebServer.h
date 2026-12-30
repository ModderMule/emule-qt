#pragma once

/// @file WebServer.h
/// @brief JSON REST API web server — replaces MFC WebServer.cpp/h.
///
/// Uses Qt 6's QHttpServer to serve a JSON REST API for controlling eMule.
/// Provides CRUD access to downloads, uploads, servers, search, shared files,
/// friends, statistics, and preferences.

#include "media/ContainerSniffer.h"
#include "utils/Types.h"
#include "webserver/ApiRegistry.h"
#include "archive/ArchiveListing.h"
#include "webserver/Ed3kWebBackend.h"
#include "webserver/IndexerWebBackend.h"
#include "webserver/HosterWebBackend.h"
#include "webserver/MetaGrabWebBackend.h"
#include "webserver/StreamTokenStore.h"
#include "webserver/TorrentWebBackend.h"
#include "webserver/UsenetWebBackend.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QFuture>
#include <QHash>
#include <QHttpHeaders>
#include <QHttpServerResponder>
#include <QHttpServerResponse>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QSet>

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

class QHttpServer;
class QIODevice;
class QTimer;
class QHttpServerRequest;
class QHttpServerResponder;
class QSslServer;
class QTcpServer;
class QTcpSocket;
class QUrlQuery;

namespace eMule {

class ApiBackend;
class ArrSearchBridge;
class PartFile;
class ApiEventHub;
class DownloadQueue;
class FriendList;
class Preferences;
class SearchList;
class ServerConnect;
class ServerList;
class SharedFileList;
class Statistics;
class StatsHistory;
class TranslationRouter;
class UploadQueue;
struct StatsGraphSample;

// ---------------------------------------------------------------------------
// WebServerConfig — startup configuration
// ---------------------------------------------------------------------------

struct WebServerConfig {
    uint16 port = 4711;
    QString listenAddress;
    QString apiKey;
    bool enabled = false;         ///< Run the HTTP server at all (also serves the GUI preview stream).
    bool webUiEnabled = false;    ///< Serve the template web UI (/, login, static assets). Independent of restApiEnabled.
    bool restApiEnabled = false;  ///< Serve the JSON REST API (/api/v1/*). Independent of webUiEnabled.
    bool mcpEnabled = false;      ///< Serve the MCP endpoint (/mcp). Independent of restApiEnabled.
    bool mcpReadOnly = false;     ///< MCP: only tools that change nothing.
    bool arrApiEnabled = false;   ///< Sonarr/Radarr: qBittorrent API (/api/v2) + Torznab (/torznab/api).
    int arrSearchWaitSeconds = 30;
    bool gzipEnabled = true;
    QStringList corsAllowedOrigins;  ///< Origins that may call /api/v1/* from a browser. Empty = no CORS headers; "*" = any.
    QString templatePath;
    int sessionTimeout = 5;
    bool httpsEnabled = false;
    QString certPath;
    QString keyPath;
    QString adminPasswordHash;
    bool adminAllowHiLevFunc = false;
    bool guestEnabled = false;
    QString guestPasswordHash;
    /// Requests per second per client address; 0 = no limit (tests).
    quint32 rateLimitPerSecond = 50;

    bool operator==(const WebServerConfig&) const = default;

    /// What the preferences ask for. The server always runs (the GUI preview stream
    /// needs it); with both surfaces off it is bound to loopback.
    [[nodiscard]] static WebServerConfig fromPreferences(const Preferences& prefs);
};

// ---------------------------------------------------------------------------
// UsenetStreamSource — what a Usenet preview request resolves to
// ---------------------------------------------------------------------------

/// Declared here, not included from the Usenet module: `core -> usenet` must
/// never happen, or the dependency direction that keeps eMule::Usenet optional
/// is gone. `DaemonApp` — which links both — installs a resolver that fills this
/// in from `UsenetQueue::requestStream()`. Same shape as the `setLogProvider`
/// seam, and for the same reason.
/// One contiguous run of the logical file, and the file on disk holding it.
///
/// A raw-posted release is one piece. A stored RAR set is one piece per volume,
/// because the thing being played is the `.mkv` inside them — that is phase 6b,
/// and it is why a preview source stopped being a single path.
struct UsenetStreamPiece {
    QString path;
    qint64 virtualOffset = 0;  ///< where it starts in the logical file
    qint64 fileOffset = 0;     ///< where it starts inside `path`
    qint64 length = 0;         ///< 0 on a lone piece means "to the end of the file"
};

/// What a preview request asks for. A struct rather than four positional
/// primitives because the resolver is called twice per request, in two
/// visually different groupings — a transposed pair there would be a silent
/// wrong-bytes bug rather than a compile error.
struct UsenetStreamRequest {
    QString itemId;
    int fileIndex = -1;
    qint64 wantOffset = 0;
    qint64 wantLength = 0;

    /// Which file *inside* the archive set. -1 means the first playable one,
    /// which is what a URL carrying no `entry=` gets.
    int entryOrdinal = -1;

    /// the requested range is fetched first and the item boosted (a preview read always,
    /// seeking on or off). False: a lookup, only an archive's headers are asked for.
    bool fetch = true;
};

/// Offset past any file: a probe there learns the size and moves no download to it
inline constexpr qint64 kStreamSizeProbe = qint64(1) << 60;

struct UsenetStreamSource {
    bool found = false;
    QString fileName;

    /// Final length of the logical file. Zero while it is still unknown, which
    /// is a normal state for Usenet: only the article's own `=ybegin size=` says
    /// it, so nothing is known until the first article of that file lands.
    qint64 totalSize = 0;

    /// End of the readable run containing the requested offset. The rest of the
    /// file exists — it is preallocated — but reading it would return zeros, so
    /// it must not be served as content.
    qint64 availableEnd = 0;

    bool complete = false;

    /// Bytes of the download so far; growing renews a player's wait (no 416 while
    /// the download moves on). 0: not tracked, the wait runs out as before.
    qint64 progress = 0;

    QList<UsenetStreamPiece> pieces;

    /// First/last byte pairs not on disk; set only while nobody sends (all sources
    /// queued, or none): the holes will not fill soon (IdleHoles)
    QList<qint64> idleGaps;

    /// Set when the release can never be streamed: a compressed, solid or
    /// encrypted archive. Answered immediately rather than waited out, so the
    /// user learns why instead of watching a player time out.
    QString notSeekableReason;
};

/// VLC, QuickTime and FFmpeg hang in a read at a hole and take no seek until it fills.
/// Nobody sending for 3 s (Preferences::previewSkipsGaps): the source becomes readable
/// throughout, its holes passable (PreviewGapFiller).
class IdleHoles {
public:
    /// @p key: hash or root of the download. Not idle long enough or not @p on:
    /// @p src loses its idleGaps, a read waits in the hole
    void apply(const QString& key, UsenetStreamSource& src, bool on);

private:
    struct Idle {
        QElapsedTimer since;
        qint64 progress = 0;
    };
    QHash<QString, Idle> m_idle;
};

/// An eD2K download as a player reads it, the bytes at @p offset fetched first
/// (PartFile::playFrom, @p steer). Not found: its part file is gone
[[nodiscard]] UsenetStreamSource ed2kStreamSource(PartFile& f, qint64 offset, bool steer);

// ---------------------------------------------------------------------------
// WebServer — JSON REST API server
// ---------------------------------------------------------------------------

/// The player connection of a preview request (WebServer::streamConnection)
struct StreamConnection {
    std::function<void()> drop;    ///< close once queued work is sent
    std::function<bool()> alive;   ///< false: the player hung up; unset: unknown
    bool browser = false;          ///< a web browser's own player, by User-Agent
};

class WebServer : public QObject {
    Q_OBJECT

public:
    explicit WebServer(QObject* parent = nullptr);
    ~WebServer() override;

    // Dependency injection
    void setDownloadQueue(DownloadQueue* dq);
    void setUploadQueue(UploadQueue* uq);
    void setServerList(ServerList* sl);
    void setServerConnect(ServerConnect* sc);
    void setSearchList(SearchList* search);
    void setSharedFileList(SharedFileList* shared);
    void setFriendList(FriendList* fl);
    void setStatistics(Statistics* stats);
    /// Sample history behind the Graphs page. MFC fills its own 500-point ring from the
    /// statistics dialog (CWebServer::AddStatsLine, srchybrid/WebServer.cpp:321) — a
    /// GUI-process hook a headless daemon does not have, so we read core's history
    /// instead. Optional: without it the page renders empty axes.
    void setStatsHistory(StatsHistory* history);
    void setPreferences(Preferences* prefs);
    /// The bundled config dir assets and the default template come from (tests);
    /// unset: AppConfig::bundledDataDir(). Read by start().
    void setBundleDir(const QString& dir) { m_bundleDirOverride = dir; }
    /// @c debug: with the debug lines, for the Debug page.
    void setLogProvider(std::function<QString(bool debug)> provider) { m_logProvider = std::move(provider); }

    /// Resolve one file of one Usenet queue item for streaming. Optional:
    /// without it the Usenet preview route answers 503 and everything else is
    /// unaffected, which is what a build with EMULE_USENET off gets.
    ///
    /// The call is not a pure lookup — it also registers that somebody is
    /// watching, so the queue can put that item's articles first. See
    /// UsenetQueue::requestStream().
    using UsenetStreamResolver = std::function<UsenetStreamSource(const UsenetStreamRequest&)>;
    void setUsenetStreamResolver(UsenetStreamResolver resolver)
    {
        m_usenetStreamResolver = std::move(resolver);
    }

    /// ed3k preview: the file of a download named by its 64-hex root (part file while
    /// unfinished). Returns false when there is none. Injected like the Usenet resolver.
    using Ed3kFileResolver = std::function<bool(const QString& hexRoot, QString& path, QString& name)>;
    void setEd3kFileResolver(Ed3kFileResolver resolver) { m_ed3kFileResolver = std::move(resolver); }
    /// ed3k preview with seeking on (Preferences::downloadSeeking): the download of a 64-hex
    /// root read from an offset, availableEnd = end of the bytes held from there; the call
    /// has them fetched first (Ed3kDownloads::playFrom) when @p steer (the newest player of
    /// that file). Unset: the file resolver alone.
    using Ed3kStreamResolver = std::function<UsenetStreamSource(const QString& hexRoot, qint64 offset, bool steer)>;
    void setEd3kStreamResolver(Ed3kStreamResolver resolver) { m_ed3kStreamResolver = std::move(resolver); }

    /// Torrent preview (/api/v1/torrents/<id>/<file>/preview): file @p fileIndex (-1: the
    /// largest playable) of torrent @p id read from @p offset; @p fetch = its next pieces
    /// first (a preview read always, seeking on or off). Unset: the route answers 503.
    using BtStreamResolver = std::function<UsenetStreamSource(const QString& id, int fileIndex,
                                                              qint64 offset, bool fetch)>;
    void setBtStreamResolver(BtStreamResolver resolver) { m_btStreamResolver = std::move(resolver); }

    /// Hoster preview (/api/v1/hoster/<id>/preview): hoster item @p id read from @p offset;
    /// @p fetch: a preview read (always, seeking on or off) has the range fetched first;
    /// false: a lookup (preview-link).
    /// Unset: the route answers 503.
    using HosterStreamResolver = std::function<UsenetStreamSource(const QString& id, qint64 offset, bool fetch)>;
    void setHosterStreamResolver(HosterStreamResolver resolver) { m_hosterStreamResolver = std::move(resolver); }

    /// Codecs, languages and subtitles of item @p id of network @p kind, as GET /api/v1/media
    /// answers; also for the GUI (IPC GetMediaInfo). Works with the web interface off.
    [[nodiscard]] QFuture<api::Result> mediaInfo(const QString& kind, const QString& id, int fileIndex, bool fetch);

    /// Archive Preview: list an archive ("ed2k", "ed3k", "torrent", "usenet" + id + file index);
    /// @p fetch: its table of contents first. @p done on the core thread, nullopt: none such.
    /// Unset: the routes answer 503.
    using ArchiveListed = std::optional<std::pair<ArchiveSource, ArchiveListing>>;
    using ArchiveLister = std::function<void(const QString& kind, const QString& id, int fileIndex, bool fetch,
                                             const std::function<void(const ArchiveListed&)>& done)>;
    void setArchiveLister(ArchiveLister lister) { m_archiveLister = std::move(lister); }
    /// Unpack entries of an archive (same subject as the lister) into a folder on the core's
    /// disk. @p done on the core thread: code 200 with the files written (paths relative to
    /// @p folder), else an HTTP-style code and message. Unset: the route answers 503.
    using ArchiveExtracted = std::function<void(int code, const QString& error, const QStringList& files)>;
    using ArchiveExtractor = std::function<void(const QString& kind, const QString& id, int fileIndex,
                                                const QStringList& names, const QString& folder,
                                                const ArchiveExtracted& done)>;
    void setArchiveExtractor(ArchiveExtractor extractor) { m_archiveExtractor = std::move(extractor); }

    /// The Usenet page and the /api/v1/usenet routes. Optional and not owned:
    /// without it both answer "Usenet engine unavailable".
    void setUsenetBackend(UsenetWebBackend* backend) { m_usenetBackend = backend; }

    /// The daemon-side half of the REST API (logs, categories, preferences,
    /// shutdown). Optional and not owned: without it those routes answer 503.
    void setApiBackend(ApiBackend* backend) { m_apiBackend = backend; }

    /// The /api/v1/torrents routes; they exist only in a BitTorrent build. Optional
    /// and not owned: without it they answer 503.
    void setTorrentBackend(TorrentWebBackend* backend) { m_torrentBackend = backend; }

    /// The Hoster page and the /api/v1/hoster routes. Optional and not owned; without it
    /// the page says unavailable and the routes answer 503.
    void setHosterBackend(HosterWebBackend* backend) { m_hosterBackend = backend; }

    /// Grabs of the search page's meta rows, and of POST /search/{id}/download. Optional and not owned.
    void setMetaGrabBackend(MetaGrabWebBackend* backend) { m_metaGrabBackend = backend; }

    /// The /api/v1/ed3k routes and ed3k search rows. Optional and not owned: without it they answer 503.
    void setEd3kBackend(Ed3kWebBackend* backend) { m_ed3kBackend = backend; }
    /// The newznab/torznab searches behind /api/v1/indexer. Not owned; may be null.
    void setIndexerBackend(IndexerWebBackend* backend) { m_indexerBackend = backend; }
    /// eD2K searches behind /torznab/api. Not owned; null: Torznab searches answer empty.
    void setArrBridge(ArrSearchBridge* bridge) { m_arrBridge = bridge; }

    /// Source of GET /api/v1/events. Optional and not owned; outlives this server.
    void setEventHub(ApiEventHub* hub) { m_eventHub = hub; }

    /// One chat line for the web UI's Messages page. The daemon calls it for every
    /// message received, and for every one the GUI or the page sent. Ring of kChatLogMax.
    void noteChatMessage(const QString& userHash, const QString& name, const QString& text, bool incoming);
    /// A peer's captcha picture, answered with an ordinary chat line; and whether the answer was right.
    void noteChatCaptcha(const QString& userHash, const QString& name, const QByteArray& png);
    void noteChatCaptchaResult(const QString& userHash, const QString& name, bool solved);
    /// Lines kept for the Messages page.
    static constexpr qsizetype kChatLogMax = 500;

    /// Every REST operation: the table behind routing, OpenAPI and the MCP tools.
    [[nodiscard]] const api::Registry& api() const { return m_api; }

    /// The OpenAPI 3.1 document, generated from api().
    [[nodiscard]] QJsonObject openApiDocument() const;

    /// One MCP JSON-RPC message in, its reply out. An undefined value means
    /// "no reply" (a notification).
    [[nodiscard]] QFuture<QJsonValue> handleMcpMessage(const QJsonValue& message);

    /// Open GET /api/v1/events streams.
    [[nodiscard]] int eventStreamCount() const;

    /// The web UI's languages. Optional and not owned, and it must be the one
    /// installed with QCoreApplication::installTranslator(): without it every
    /// page is English. The REST API stays English either way.
    void setTranslationRouter(TranslationRouter* router) { m_translations = router; }

    bool start(const WebServerConfig& config);
    void stop();
    [[nodiscard]] bool isRunning() const;
    /// For the log: a URL with its stream token masked, and which headers carry secrets.
    [[nodiscard]] static QString redactedUrl(const QUrl& url);
    [[nodiscard]] static bool isSecretHeader(QStringView name);
    /// Content-Disposition of @p kind (inline, attachment) for @p name (RFC 6266): a quoted ASCII
    /// fallback without quotes, backslashes or control characters, and filename*=UTF-8''.
    [[nodiscard]] static QString contentDisposition(QStringView kind, const QString& name);
    [[nodiscard]] const WebServerConfig& config() const { return m_requestedConfig; }
    [[nodiscard]] uint16 port() const;
    /// Bound to TLS (HTTPS requested and the cert/key loaded).
    [[nodiscard]] bool isHttps() const;
    /// One-time sign-in to the web interface for an IPC client (qDonkey's Web UI button):
    /// GET /ui/hello?id=&n= proves this core, /?ticket=<id>.<secret> signs in. Empty: no web UI.
    [[nodiscard]] std::pair<QByteArray, QByteArray> issueLoginTicket();
    /// Host a player on the core's machine reaches the server at: the bound
    /// address, a loopback literal for a wildcard bind. Empty when stopped.
    [[nodiscard]] QString localHost() const;
    /// Logged-in web UI sessions not yet expired; 0 when stopped.
    [[nodiscard]] int sessionCount() const;

    /// The GUI's stream token (scope "gui", no idle expiry). Minted anew on
    /// every start(); empty before the first one.
    [[nodiscard]] QString streamToken() const { return m_guiStreamToken; }

    /// The stream tokens: the GUI's and one per web page render (tests).
    [[nodiscard]] StreamTokenStore& streamTokens() { return m_streamTokens; }

    /// Reload the template file (called from "Reload" button in options).
    void reloadTemplate();

    /// Template variables for the Graphs page, from @p samples (oldest first).
    ///
    /// Emits MFC's own variables so a stock eMule template keeps working —
    /// [GraphDownload], [GraphUpload] and [GraphConnections] as comma-separated
    /// values, the two rates in bytes/s exactly as _GetGraphs writes them
    /// (srchybrid/WebServer.cpp:3038-3043) — plus [GraphDownloadPts] and friends,
    /// which are the same series already scaled to a @p viewW x @p viewH SVG viewBox
    /// so a template can draw them without scripting.
    ///
    /// Public and static because it is the whole of the page worth testing; the page
    /// itself only adds labels around it.
    [[nodiscard]] static QHash<QString, QString> graphVars(
        const std::vector<StatsGraphSample>& samples,
        uint32 maxDown, uint32 maxUp, uint32 maxConn, int viewW, int viewH);

signals:
    void started(uint16 port);
    void stopped();

private:
    void registerRoutes();

    // REST API, from the operation table (WebServerApi.cpp)
    void buildApiTable();
    void addUsenetOperations();
    void addTorrentOperations();   // WebServerTorrents.cpp; empty without BitTorrent
    void addEd3kOperations();      // WebServerEd3k.cpp: ed3k downloads
    void addHosterOperations();    // WebServerEd3k.cpp: hoster downloads
    void addHosterProxyOperations();   // same file: hoster proxy, both sides
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    void addHosterUploadOperations();  // same file: uploads to hosters (local builds)
#endif
    void addIndexerOperations();   // WebServerIndexer.cpp: newznab/torznab searches
    void addIndexerAccountOperations();   // WebServerIndexer.cpp: add/edit/remove/test accounts
    void addDetailOperations();       // WebServerBridge.cpp: file details, A4AF, Kad comments
    void addClientOperations();       // same file: known clients, friend slot, end chat
    void addMaintenanceOperations();  // same file: servers, statistics, IP filter, GeoIP
    void addMediaOperations();        // WebServerMedia.cpp: codecs, languages, subtitles
    void registerApiRoutes();
    void registerEventRoute();
    /// Hub to streams, plus the heartbeat. Once per start; the REST and the web route share it.
    void startEventFeed();
    /// Opens the stream of an authorised request; a web page's ends with its @p sessionId.
    void openEventStream(const QHttpServerRequest& req, QHttpServerResponder& responder,
                         const QString& sessionId = {});
    void registerBridgeRoutes();
    /// POST /ui/api {op, args}: an allowlisted table operation for a web session.
    [[nodiscard]] QFuture<QHttpServerResponse> handleBridgeCall(const QHttpServerRequest& req);
    /// GET /ui/strings.js: webui.js' texts in the session's language.
    [[nodiscard]] QHttpServerResponse handleUiStrings(const QHttpServerRequest& req);
    void registerDocsRoutes();
    void registerMcpRoute();

    // Sonarr/Radarr (WebServerArr.cpp): qBittorrent Web API v2 and Torznab
    void registerArrRoutes();
    [[nodiscard]] QHttpServerResponse handleQBit(const QString& group, const QString& name,
                                                 const QHttpServerRequest& req);
    [[nodiscard]] QFuture<QHttpServerResponse> handleTorznab(const QHttpServerRequest& req);
    [[nodiscard]] bool qbitAuthorized(const QHttpServerRequest& req);
    /// A live qBittorrent login (SID cookie); its idle time is left alone.
    [[nodiscard]] bool hasQBitSession(const QHttpServerRequest& req) const;
    [[nodiscard]] QHttpServerResponse qbitLogin(const QHttpServerRequest& req, const QUrlQuery& form);
    [[nodiscard]] QHttpServerResponse qbitTorrents(const QString& name, const QUrlQuery& args,
                                                   const QHttpServerRequest& req);
    [[nodiscard]] QHttpServerResponse qbitAdd(const QUrlQuery& args, const QHttpServerRequest& req);
    /// The category index named @p title; created when missing and @p create. -1: none.
    /// Exact case for the qBittorrent API, any case for the web page's own forms.
    [[nodiscard]] int qbitCategoryIndex(const QString& title, bool create,
                                        Qt::CaseSensitivity cs = Qt::CaseSensitive);
    [[nodiscard]] QJsonObject qbitTorrentJson(const PartFile& file) const;
    [[nodiscard]] QList<PartFile*> qbitFiles(const QString& hashes) const;
    /// GetTorrents rows whose qBit hash is in @p hashes ("all": every one); empty while BT is off.
    [[nodiscard]] QList<QCborMap> qbitTorrentRows(const QString& hashes) const;
    /// @p options: the torrent's SetTorrentOptions map (seed limits); empty = global ones.
    [[nodiscard]] QJsonObject qbitTorrentRowJson(const QCborMap& row, const QCborMap& options) const;
    [[nodiscard]] QJsonObject qbitTorrentProperties(const QCborMap& row) const;
    [[nodiscard]] QJsonArray qbitTorrentFiles(const QCborMap& row) const;
    /// torrents/setShareLimits for real torrents.
    void qbitTorrentShareLimits(const QList<QCborMap>& rows, const QUrlQuery& args);
    /// Real torrents of a torrents/add: magnets and .torrent uploads. Counts into @p added / @p failed.
    void qbitAddTorrents(const QStringList& magnets, const QList<QByteArray>& files, const QString& savePath,
                         int category, bool paused, int& added, int& failed);

    [[nodiscard]] QFuture<QHttpServerResponse> runOperation(const api::Operation& op,
                                                            const QStringList& pathValues,
                                                            const QHttpServerRequest& req);
    [[nodiscard]] static QHttpServerResponse toResponse(const api::Result& result);
    [[nodiscard]] static api::Result toResult(const QHttpServerResponse& response);
    [[nodiscard]] QFuture<api::Result> toResult(QFuture<QHttpServerResponse> response);

    [[nodiscard]] api::Result apiSnapshot();
    [[nodiscard]] api::Result apiDiagnostics();
    [[nodiscard]] api::Result apiNetwork() const;
    /// Persist the friend list after an API change, as the IPC handlers do.
    void saveFriends() const;
    [[nodiscard]] api::Result apiLogs(const api::Call& call) const;
    [[nodiscard]] api::Result apiSearchStart(const api::Call& call);
    [[nodiscard]] api::Result apiSearchResults(const api::Call& call) const;
    /// An eD2K, ed3k or meta (Usenet/torrent/web) row; a meta row answers once grabbed.
    [[nodiscard]] QFuture<api::Result> apiSearchDownload(const api::Call& call);
    [[nodiscard]] api::Result apiSearchList(const api::Call& call) const;
    [[nodiscard]] api::Result apiCategoryEdit(const api::Call& call, int mode);
    /// A stream link for a REST client: mints an "api" stream token for @p streamPath.
    [[nodiscard]] api::Result apiPreviewLink(const api::Call& call, const QString& streamPath);

    void handleEventStream(const QHttpServerRequest& req, QHttpServerResponder& responder);
    void sendEvent(const QString& type, qint64 id, const QByteArray& data, const QString& topic);
    void dropEventClient(quintptr key);
    [[nodiscard]] bool originAllowed(const QHttpServerRequest& req) const;
    [[nodiscard]] QJsonObject mcpToolList() const;
    [[nodiscard]] QFuture<QJsonValue> mcpToolCall(const QJsonValue& id, const QJsonObject& params);

    // Auth & helpers
    struct AuthResult {
        bool ok = false;
        QHttpServerResponse response{QHttpServerResponse::StatusCode::Ok};
    };
    /// API key check. Wrong keys back off per client ("api:" + address); 429 then.
    [[nodiscard]] AuthResult checkAuth(const QHttpServerRequest& req);
    /// The key the request carries (X-Api-Key or Bearer); empty when none.
    [[nodiscard]] static QByteArray requestApiKey(const QHttpHeaders& headers);
    /// The request's key equals the configured one. No back-off.
    [[nodiscard]] bool apiKeyMatches(const QHttpHeaders& headers) const;

    /// True when the body is over the cap: 64 KiB, 64 MiB with a session (web, qBittorrent) or key.
    [[nodiscard]] bool requestBodyTooLarge(const QHttpServerRequest& req);

    /// Stream-token gate of the preview and Incoming routes. Unset = allowed;
    /// otherwise the 401 or 429 to answer with.
    [[nodiscard]] std::optional<QHttpServerResponse> streamTokenRefusal(
        const QHttpServerRequest& req, QStringView what);

    /// `player=<name>` on a preview link opened as a page: answers with the player page around
    /// the stream. False (a media player, a <video>, no web UI): serve the stream itself.
    [[nodiscard]] bool sendPlayerPage(const QHttpServerRequest& req, QHttpServerResponder& responder);

    // Endpoint handlers — preview. Answered through the responder: the body is
    // streamed as it comes (#279), and a source still downloading may first be waited for.
    void handlePreviewStream(const QString& hash, const QHttpServerRequest& req,
                             QHttpServerResponder& responder);
    void handleTorrentPreviewStream(const QString& id, const QString& fileIndex,
                                    const QHttpServerRequest& req, QHttpServerResponder& responder);
    void handleHosterPreviewStream(const QString& id, const QHttpServerRequest& req,
                                   QHttpServerResponder& responder);
    void handleUsenetPreviewStream(const QString& itemId, const QString& fileIndex,
                                   const QHttpServerRequest& req, QHttpServerResponder& responder);

    /// A responder answered later, from the pool or a timer. Null once stop() dropped it:
    /// check before use.
    using PendingResponder = std::shared_ptr<std::unique_ptr<QHttpServerResponder>>;
    [[nodiscard]] PendingResponder holdResponder(QHttpServerResponder& responder);

    /// Answers a preview Range request once @p probe reports the bytes at its
    /// start (availableEnd past it), polling until @p waitMs runs out (416).
    /// @p probe(offset) runs on every poll and as the stream reads on: it may renew
    /// what makes the bytes come (a Usenet stream boost, a download's stream focus).
    /// Not found: 404; a notSeekableReason: 406. @p what prefixes the log lines.
    /// @p conn closes the connection of a stream that ends short; a wait ends when the
    /// player hung up (a seek), so its probe stops steering the download.
    void serveWhenAvailable(PendingResponder responder,
                            std::function<UsenetStreamSource(qint64 offset)> probe,
                            const QByteArray& rangeHeader, int waitMs, const QString& what,
                            StreamConnection conn);

    /// Preview of an unfinished download: @p alwaysFetch (Usenet, hoster, BitTorrent: a click is a
    /// request for those bytes) or "Enable seeking in downloads": @p
    /// resolve(true, offset) has the range fetched first and the answer waits for its bytes
    /// (serveWhenAvailable); else @p resolve(false, offset) and the file as it is on disk, gaps
    /// read as zeros, a source with no pieces yet still waited for.
    void serveDownloadPreview(PendingResponder responder,
                              std::function<UsenetStreamSource(bool fetch, qint64 offset)> resolve,
                              const QByteArray& rangeHeader, int waitMs, const QString& what,
                              bool alwaysFetch, StreamConnection conn);

    /// Answer with the whole window the Range asks for (none: 200, the whole file),
    /// streamed off disk as @p now and later probes say it is there. Content-Length is
    /// the window: a player that opened without a Range takes it for the file's size.
    /// A source with no total yet gets one in-memory window instead (sendWindow).
    void streamWindow(QHttpServerResponder& responder, const UsenetStreamSource& now,
                      const std::function<UsenetStreamSource(qint64 offset)>& probe,
                      const QByteArray& rangeHeader, int waitMs, const QString& what,
                      StreamConnection conn);

    /// A Range request against what a source holds (planRange)
    struct PreviewWindow {
        QList<UsenetStreamPiece> pieces;     ///< a lone length-less piece sized from disk
        qint64 fileSize = 0;                 ///< the total Content-Range reports
        qint64 contentEnd = 0;               ///< where the content stops; the rest is zeros
        qint64 start = 0;
        qint64 end = 0;                      ///< last byte asked for, clamped to the file
        bool hasRange = false;
        bool totalUnknown = false;           ///< pieces with lengths but no total
        QByteArray mimeType;
        std::optional<QHttpServerResponse> error;   ///< set: answer this instead
    };

    /// The one parser of HTTP Range in the daemon's preview routes: 404 for nothing
    /// to serve, 416 for a malformed, out-of-bounds or end probe, or a start
    /// past @p availableEnd, or a suffix range while the total is unknown. @p pieces in
    /// ascending virtualOffset order; a lone piece with no length is the ED2K part file,
    /// preallocated to its final size.
    [[nodiscard]] PreviewWindow planRange(const QList<UsenetStreamPiece>& pieces,
                                          const QString& fileName, qint64 totalSize,
                                          qint64 availableEnd, const QByteArray& rangeHeader) const;

    /// One in-memory answer, capped at kPreviewChunkBytes and at @p availableEnd:
    /// for a source with no total yet, which cannot promise a Content-Length.
    /// Reads on the pool, so @p responder is moved from.
    void sendWindow(QHttpServerResponder& responder, PreviewWindow w, const QString& fileName);
    /// Sends @p device and drops it if the client is gone already
    void writeDevice(QHttpServerResponder& responder, QIODevice* device,
                     const QHttpHeaders& headers, QHttpServerResponse::StatusCode status);
    [[nodiscard]] QHttpServerResponse windowResponse(const PreviewWindow& w, const QString& fileName,
                                                     const QByteArray& data) const;

    /// The connection of @p req: drop() closes it once queued work is done (a streamed
    /// body that ends short of its Content-Length would leave the player waiting on the
    /// rest); alive() is false once the player hung up.
    [[nodiscard]] StreamConnection streamConnection(const QHttpServerRequest& req);

    /// IdleHoles for a player. Not for a @p browser: Chrome ends at the first broken frame for
    /// good (PIPELINE_ERROR_DECODE), but plays on when the bytes it waits for come
    void passHoles(const QString& key, bool browser, UsenetStreamSource& src);
    /// Players reading one download (@p key): a seek opens a new request while the old one
    /// may still be open. Only the newest request still running steers what is fetched
    /// first, else the focus jumps between both. The claim lives as long as its probe.
    [[nodiscard]] std::shared_ptr<const int> claimPlayer(const QString& key);
    [[nodiscard]] bool steersPlayer(const QString& key, const int* claim) const;

    // Endpoint handlers — Incoming folder browsing
    //
    // A remote GUI cannot hand its own file manager a path that belongs to the
    // core's filesystem, so these three render the folder instead: a listing, a
    // Range-capable stream for players, and a plain attachment download. They
    // sit on the stream token, not on the web-UI session or the API key, because
    // like preview they must work with both of those surfaces switched off.
    /// The three read the folder on the pool and answer back on this thread (#84).
    QFuture<QHttpServerResponse> handleIncomingListing(const QHttpServerRequest& req);
    /// GET /archive/contents of the web interface
    QFuture<QHttpServerResponse> handleWebArchive(const QHttpServerRequest& req);
    /// What is in an archive, as GET /api/v1/archives answers
    [[nodiscard]] QFuture<api::Result> listArchiveContents(const QString& kind, const QString& id, int fileIndex,
                                                           bool fetch);
    void handleIncomingStream(const QHttpServerRequest& req,
                              QHttpServerResponder& responder);
    void handleIncomingDownload(const QHttpServerRequest& req, QHttpServerResponder& responder);
    /// What the pool found and opened for a stream or download (WebServer.cpp).
    struct IncomingSend;
    /// The two routes' core-thread halves.
    void sendIncomingStream(QHttpServerResponder& responder, IncomingSend& send);
    void sendIncomingDownload(QHttpServerResponder& responder, IncomingSend& send);

    /// True when the request carries a live stream token. No back-off here.
    [[nodiscard]] bool streamTokenValid(const QHttpServerRequest& req);

    /// The incoming folders as configured, read from the prefs without touching disk,
    /// so the paths can be resolved off this thread.
    struct IncomingDirs {
        QString global;
        QHash<int, QString> categories;   ///< only categories with a folder of their own
        QString usenet;                   ///< usenetDownloadDir, "!u"; empty when unset or = global
        QString config;                   ///< never served, unless the root sits inside it
    };
    [[nodiscard]] IncomingDirs incomingDirs() const;

    /// The root a client-supplied path is relative to, and what is left of the
    /// path once that root is taken off.
    ///
    /// Finished downloads no longer live in one folder: a category can have an
    /// incoming directory of its own. Those are not *under* the global one, so
    /// they cannot be reached by a relative path — a category root is addressed
    /// by the leading component `!N`, N being its index. `categoryIndex` is -1
    /// for the global root, and `root` is empty when the path names a category
    /// that does not exist or has no folder.
    struct IncomingRoot {
        QString root;
        QString remainder;
        int categoryIndex = -1;
        bool usenet = false;   ///< "!u": the Usenet download folder
    };
    /// Canonicalises: any thread.
    [[nodiscard]] static IncomingRoot splitIncomingPath(const IncomingDirs& dirs, const QString& relPath);

    /// Turn a client-supplied path relative to the incoming folder into an
    /// absolute one, or return empty if it may not be served.
    ///
    /// The whole security surface of these routes. Rejects an absolute path and
    /// any ".." component before touching the filesystem, then *canonicalises*
    /// and requires containment — which is also what stops a symlink inside the
    /// folder from pointing out of it. Empty for anything that does not exist.
    /// Containment is against the one root the path selected, never against all
    /// of them: a `!1/` path may not escape into the global folder either.
    [[nodiscard]] static QString resolveIncomingPath(const IncomingDirs& dirs, const QString& relPath);

    /// One row of an incoming folder, read on the pool.
    struct IncomingEntry {
        QString name;
        QString canonical;
        QString absolute;
        bool dir = false;
        qint64 size = 0;
        QDateTime modified;
        ContainerCheck check;   ///< read for files only
    };
    /// What the pool found for one incoming request.
    struct IncomingLookup {
        IncomingRoot selected;
        QString abs;       ///< canonical; empty: missing or not servable
        QString spelled;   ///< the same folder as configured, how the share spells it
        bool isDir = false;
        bool isFile = false;
        QList<IncomingEntry> entries;
        ContainerCheck check;   ///< the file's own (player page)
    };
    /// Resolves @p relPath and, for a folder, lists it. Disk only: any thread.
    [[nodiscard]] static IncomingLookup lookUpIncoming(const IncomingDirs& dirs, const QString& relPath,
                                                       bool wantFile);
    /// Resolves, stats and opens a file for the stream (@p rangeHeader set) or the
    /// download route, and reads its first chunk. Disk only: any thread.
    [[nodiscard]] static std::shared_ptr<IncomingSend> prepareIncomingSend(const IncomingDirs& dirs,
                                                                           const QString& relPath,
                                                                           const QByteArray* rangeHeader);
    /// handleIncomingListing()'s core-thread half.
    [[nodiscard]] QHttpServerResponse incomingListingResponse(const IncomingLookup& found,
                                                              const QString& play, const QString& rel,
                                                              const QString& token, const QString& lang);

    /// Absolute path to the static asset named @p fileName, or empty if there is
    /// none that may be served.
    ///
    /// Three roots, tried in order: the directory of a custom templatePath, then the
    /// user's overrides in config/webserver/, then the bundle's webserver/. Per file,
    /// not per theme — a theme that overrides only sprites.css still gets the shipped
    /// PNGs.
    ///
    /// Guarded like resolveIncomingPath(): canonicalise, then require containment,
    /// which is also what stops a symlink in a theme directory from reading outside
    /// it. Flatter than that one because an asset is always a single path segment —
    /// the /<arg> route captures [^/]+ — so a separator is malformed, not merely
    /// suspicious.
    [[nodiscard]] QString resolveWebAsset(const QString& fileName) const;

    /// The listing page, and the one-element player page, as standalone HTML.
    /// Self-contained by necessity: with the web UI off there is no stylesheet,
    /// no sprite sheet and no template to lean on.
    /// The rating/fake sprite sheet as one inline `data:` URI plus its nine cell
    /// rules, so the incoming pages can draw exactly the marks the rest of the UI
    /// draws. The sheet is 410 bytes and ships in the bundle's webserver/ whether or
    /// not the web UI is enabled, unlike the static route that normally serves it.
    /// Resolved through resolveWebAsset(), so a custom template may override it.
    /// Empty when it cannot be read; callers fall back to the CSS-drawn mark.
    [[nodiscard]] QString ratingSpriteCss() const;

    /// @p lang, when set, rides along in every link the page draws: these routes
    /// have no session to remember the web UI's language.
    [[nodiscard]] QByteArray renderIncomingListing(const IncomingLookup& found, const QString& relPath,
                                                   const QString& token, const QString& lang) const;
    [[nodiscard]] QByteArray renderIncomingPlayer(const QString& relPath, const QString& fileName,
                                                  const ContainerCheck& real,
                                                  const QString& token, const QString& lang) const;

    // Endpoint handlers — Usenet queue (REST API)
    QHttpServerResponse handleRestUsenetList(int category);
    QHttpServerResponse handleRestUsenetStats();
    QHttpServerResponse handleRestUsenetItem(const QString& id);
    QHttpServerResponse handleRestUsenetEntries(const QString& id, const QString& fileIndex);
    QHttpServerResponse handleRestUsenetItemOp(const QString& id, const QString& op);
    QHttpServerResponse handleRestUsenetPatch(const QString& id, const QJsonObject& body);
    QHttpServerResponse handleRestUsenetDelete(const QString& id, bool deleteFiles);
    QHttpServerResponse handleRestUsenetCategoryOp(const QString& category, const QString& op);
    /// Pause or resume the whole engine — REST and the web UI's action route.
    QHttpServerResponse handleUsenetEngineOp(bool paused);

    // Endpoint handlers — Usenet queue (web UI, session-authenticated JSON)
    QHttpServerResponse handleWebUsenetAction(const QHttpServerRequest& req);
    QHttpServerResponse handleWebUsenetEntries(const QHttpServerRequest& req);

    /// Add an NZB: raw bytes in the body, or a URL. One implementation behind two
    /// gates — REST's API key and the web UI's admin session — that differ only
    /// in how the options arrive (@p restApi: JSON body for a URL).
    QFuture<QHttpServerResponse> handleUsenetAdd(const QHttpServerRequest& req, bool restApi);
    /// The part after the request is taken apart; also what the MCP tool calls.
    QFuture<QHttpServerResponse> usenetAddResolved(const QString& url, const QString& name,
                                                   UsenetWebAddOptions options,
                                                   const QString& categoryText,
                                                   const QString& priorityText,
                                                   const QByteArray& body);

    /// One per-item action, shared by REST and the web UI's action route.
    /// `code` is the HTTP status the REST route answers with.
    struct UsenetOpResult {
        int code = 200;
        QString message;
    };
    [[nodiscard]] UsenetOpResult applyUsenetItemOp(const QString& op, const QString& id,
                                                   const QString& value);

    /// The backend's rows with a derived per-item `speed`. Prunes the samplers of
    /// items that are gone. Optionally only one category (0 = all).
    [[nodiscard]] QList<QCborMap> usenetRows(int category = 0);
    [[nodiscard]] QJsonObject usenetStatsJson(const QList<QCborMap>& rows) const;
    [[nodiscard]] bool usenetAvailable() const;

    struct WebSessionCheck {
        bool valid = false;
        bool admin = false;
        QString id;
    };
    /// The `ses` of @p query, validated. Refreshes the session like a page view.
    /// The session named by the request's cookie; never by its URL.
    [[nodiscard]] WebSessionCheck webSession(const QHttpServerRequest& request);
    [[nodiscard]] QByteArray sessionCookieName() const;
    /// Set-Cookie value; an empty @p sessionId expires the cookie.
    [[nodiscard]] QByteArray sessionCookie(const QString& sessionId, bool secure) const;
    /// False for a POST a page of another site made the browser send.
    [[nodiscard]] static bool sameOrigin(const QHttpServerRequest& request);
    /// Access-Control-* for a REST request whose Origin is in @p allowed; else nothing.
    static void addCorsHeaders(const QStringList& allowed, const QHttpServerRequest& request,
                               QHttpServerResponse& response);
    [[nodiscard]] static QHttpServerResponse redirectTo(const QString& location);

    // Template web interface handlers
    /// POST /: the login form, or an action of a logged-in session.
    QHttpServerResponse handlePost(const QHttpServerRequest& request);
    QHttpServerResponse handleLogin(const QHttpServerRequest& request, const QUrlQuery& form);
    QHttpServerResponse handlePage(const QHttpServerRequest& request);
    QHttpServerResponse handleStaticFile(const QString& path);
    QHttpServerResponse renderPage(const QString& page, const QString& sessionId,
                                   const QUrlQuery& query);
    /// A file of a multipart/form-data POST.
    struct WebUpload {
        QString field;
        QString fileName;
        QByteArray data;
    };
    void dispatchActions(const QUrlQuery& query, const QString& page, const QList<WebUpload>& uploads = {});
    /// The search form, or the download boxes ticked in its result list.
    void webSearchAction(const QUrlQuery& form);
    void webOptionsAction(const QUrlQuery& form);
    /// The Torrents page's add form (magnets, .torrent files) and row buttons.
    void webTorrentAction(const QUrlQuery& form, const QList<WebUpload>& uploads);
    /// The Hoster page's add form (links, containers) and row buttons.
    void webHosterAction(const QUrlQuery& form, const QList<WebUpload>& uploads);
    /// Uploaded link containers: opened, all their links added (the notice says how it went).
    void openWebContainers(const QList<WebUpload>& containers);
    /// The ticked meta rows of the web search: fetched and handed to their engines.
    void grabWebMetaRows(const QList<std::array<uint8, 16>>& hashes, int category);

    // Template page builders
    [[nodiscard]] QString buildTransferPage(bool isAdmin, const QString& sessionId);
    [[nodiscard]] QString buildServerListPage(bool isAdmin, const QString& sessionId);
    [[nodiscard]] QString buildSearchPage(bool isAdmin);
    [[nodiscard]] QString buildSharedFilesPage(bool isAdmin, const QString& sessionId);
    [[nodiscard]] QString buildStatisticsPage();
    [[nodiscard]] QString buildPreferencesPage(bool isAdmin);
    [[nodiscard]] QString buildServerInfoPage();
    [[nodiscard]] QString buildLogPage();
    [[nodiscard]] QString buildDebugLogPage();
    [[nodiscard]] QString buildKadPage(const QString& sessionId);
    [[nodiscard]] QString buildMyInfoPage();
    [[nodiscard]] QString buildGraphsPage();
    /// The torrent list; `id=` adds that torrent's file table below it, each `open=` its file
    /// rows under it (the tree's expanded ones).
    [[nodiscard]] QString buildTorrentsPage(bool isAdmin, const QString& sessionId, const QUrlQuery& query);
    /// One torrent's files with availability; empty for no or an unknown @p id.
    [[nodiscard]] QString buildTorrentFiles(const QString& id, const QString& streamToken);
    /// One torrent's files as a folder tree, a row each; @p sections = "TORRENT_" (file table)
    /// or "TORRENT_TREE_" (rows under the torrent): the prefix of the template sections.
    [[nodiscard]] QString torrentFileLines(const QString& id, const QString& streamToken, const QString& sections);
    /// The hoster list: packages with their items under them, then what has no package.
    [[nodiscard]] QString buildHosterPage(bool isAdmin, const QUrlQuery& query);
    [[nodiscard]] QString hosterLine(const QCborMap& item, qint64 packageId) const;
    [[nodiscard]] QString hosterPackageLine(qint64 packageId, const QList<QCborMap>& items) const;
    /// The proxies of the hoster item in ?id= (Proxy Details); empty without.
    [[nodiscard]] QString buildHosterProxies(const QString& id, const QCborArray& items);
    /// The hoster proxy's blob store; empty while not running and nothing in it.
    [[nodiscard]] QString buildProxyCache(bool isAdmin);
    void webProxyCacheAction(const QString& op, const QUrlQuery& form);
    /// Hoster page "Set priority": ticked packages and the ticked items outside them
    void webHosterPriority(const QUrlQuery& form);

    // WebServerUi.cpp: ed3k, Messages, Scheduler, Add Link pages, speed menu, status poll
    /// The ed3k page: node status; its nodes are read by webui.js.
    [[nodiscard]] QString buildEd3kPage();
    /// The plain ed3k downloads as rows of the Transfer page's list; @p count grows by them.
    [[nodiscard]] QString ed3kTransferLines(bool isAdmin, qsizetype& count) const;
    /// Friends and the chat log; `peer=` opens that conversation.
    [[nodiscard]] QString buildMessagesPage(bool isAdmin, const QUrlQuery& query);
    [[nodiscard]] QString buildSchedulerPage(bool isAdmin);
    /// What a magnet (protocol handler) or a pasted link would add; a GET only shows.
    [[nodiscard]] QString buildAddLinkPage(bool isAdmin, const QUrlQuery& query);
    /// The category menu of the add forms, with "New category..." and its name box.
    [[nodiscard]] QString categoryPicker(bool isAdmin) const;
    /// What it sent: cat=N, or cat=-1&newcat=Name (reused or created). 0: none, or
    /// @p notCreated names the one that failed.
    [[nodiscard]] int pickedCategory(const QUrlQuery& form, QString& notCreated);
    /// A Transfer page op on the ed3k downloads among its ticked rows (64-hex `file`).
    void webEd3kTransferAction(const QUrlQuery& form, const QString& op);
    void webMessagesAction(const QUrlQuery& form);
    void webSchedulerAction(const QUrlQuery& form);
    /// The header's speed menu: new download/upload limits (KB/s, 0 = unlimited).
    void webSpeedAction(const QUrlQuery& form);
    /// Links and files from drag and drop, paste or the Add Link page, each to its network.
    void webAddAction(const QUrlQuery& form, const QList<WebUpload>& uploads);
    /// GET /ui/status: speeds, limits and the finished/failed downloads of every network.
    QHttpServerResponse handleUiStatus(const QHttpServerRequest& request);
    /// GET /remotegui/script?os=&host=&port=: the script that starts eMule Qt against this core, as
    /// {name, script}. Admin session. Never holds the token: the page fills it in, in the browser.
    QHttpServerResponse handleRemoteGuiScript(const QHttpServerRequest& request);
    /// GET /manifest.webmanifest: install the web UI as an app; magnet links open Add Link.
    [[nodiscard]] static QHttpServerResponse webManifest();
    /// Header vars of the speed menu and the notices of the pages in WebServerUi.cpp.
    void addUiHeaderVars(QHash<QString, QString>& vars, bool isAdmin);
    /// The status name a transfer row's filter offers (translated).
    [[nodiscard]] static QString downloadStatusText(const QString& statusKey);
    /// A priority column's text (kPr* values).
    [[nodiscard]] static QString priorityText(uint8 priority, bool isAuto);

    /// The Usenet page: toolbar, category tabs, the queue and the page script.
    [[nodiscard]] QString buildUsenetPage(bool isAdmin, const QString& sessionId,
                                          const QUrlQuery& query);
    /// A fresh stream token for one page render of @p sessionId.
    [[nodiscard]] QString mintPageStreamToken(const QString& sessionId);
    /// The part the page polls: rows plus summary (`part=list`).
    [[nodiscard]] QString buildUsenetList(const QString& sessionId, const QUrlQuery& query);
    /// One release in full (`part=details&id=`).
    [[nodiscard]] QString buildUsenetDetails(const QString& sessionId, const QString& id);

    /// The login page, with @p failedHtml (already markup) above the form.
    /// GET /?ticket=: the session cookie, then the transfer page
    [[nodiscard]] QHttpServerResponse handleTicket(const QByteArray& ticket);
    /// @p next: the page after the login (`w=` and its arguments), carried in the form.
    [[nodiscard]] QHttpServerResponse loginPage(const QString& failedHtml, const QString& next = {});

    /// The language a web-UI request renders in: the session's own choice, else
    /// @p requested (an incoming page's `lang=`), else the app language. Empty
    /// without a router, which renders English.
    [[nodiscard]] QString webLanguage(const QString& sessionId, const QString& requested = {}) const;
    /// Date + time per Display › Date format; "Language" = the page's language (#250)
    [[nodiscard]] QString webDateTime(const QDateTime& dt, const QString& sessionId,
                                      const QString& requested = {}) const;

    /// The header's language menu: "App language", English and every installed
    /// translation, with the session's choice selected.
    [[nodiscard]] QString languageOptions(const QString& sessionId) const;

    // Gzip compression helper
    static QByteArray gzipCompress(const QByteArray& data);

    // Members
    std::unique_ptr<QHttpServer> m_server;
    QTcpServer* m_tcpServer = nullptr;  // Owned by m_server after listen()
    WebServerConfig m_config;            ///< What is in effect
    WebServerConfig m_requestedConfig;   ///< What start() was asked for

    // Template engine & session manager
    std::unique_ptr<class WebTemplateEngine> m_templateEngine;
    std::unique_ptr<class WebSessionManager> m_sessionManager;
    QString m_webDataDir;            // config/webserver/ — the user's overrides
    QString m_webBundleDir;          // <bundle>/webserver/ — the shipped assets
    QString m_webAssetOverrideDir;   // dir holding a custom template, empty when none
    std::optional<QString> m_bundleDirOverride;   ///< setBundleDir()

    /// ratingSpriteCss(), built once. Empty string means "read and failed"; unset
    /// means "not looked yet", so a missing sheet is not re-read on every request.
    mutable std::optional<QString> m_ratingSpriteCss;

    // Manager pointers (not owned)
    DownloadQueue*  m_downloadQueue = nullptr;
    UploadQueue*    m_uploadQueue   = nullptr;
    ServerList*     m_serverList    = nullptr;
    ServerConnect*  m_serverConnect = nullptr;
    SearchList*     m_searchList    = nullptr;
    SharedFileList* m_sharedFiles   = nullptr;
    FriendList*     m_friendList    = nullptr;
    Statistics*     m_statistics    = nullptr;
    StatsHistory*   m_statsHistory  = nullptr;
    Preferences*    m_preferences   = nullptr;

    // The web interface has one search at a time, like its single result page.
    uint32  m_webSearchID = 0;
    QString m_webSearchTitle;
    uint8   m_webBlendMeta = 0;         ///< kBlendMeta* the form ticked last
    /// Notices shown once, per web session (a guest never sees the admin's)
    struct WebNotices {
        QString search;               ///< search page
        bool    searchFailed = false;
        QString torrent;              ///< Torrents page
        bool    torrentFailed = false;
        QString hoster;               ///< Hoster page
        bool    hosterFailed = false;
        QString prefs;                ///< options page
        bool    prefsFailed = false;
        QString ui;                   ///< the next page: add, chat, scheduler, speed
        bool    uiFailed = false;
    };
    std::map<QString, WebNotices> m_notices;   ///< by session id; dropped when the session ends
    QString m_noticeSession;                   ///< session of the request handled now (webSession())
    [[nodiscard]] WebNotices& notices() { return m_notices[m_noticeSession]; }
    /// A live poll's stream token (`st=`): reused while valid, so a playing preview keeps its link.
    QString m_reuseStreamToken;

    struct WebChatLine {
        QString userHash;   ///< 32 hex, empty when the sender is unknown
        QString name;
        QString text;
        QDateTime when;
        bool incoming = true;
        QByteArray imagePng = {};   ///< a captcha to answer in the chat
    };
    std::vector<WebChatLine> m_chatLog;   ///< oldest first, at most kChatLogMax
    quint64 m_chatIncoming = 0;           ///< messages received so far: the unread badge

    // Log provider callback (injected by DaemonApp)
    std::function<QString(bool)> m_logProvider;

    // Usenet stream resolver (injected by DaemonApp; null in a core-only build)
    UsenetStreamResolver m_usenetStreamResolver;
    // ed3k download file resolver (injected by DaemonApp; null without ed3k)
    Ed3kFileResolver m_ed3kFileResolver;
    Ed3kStreamResolver m_ed3kStreamResolver;
    std::map<QString, std::vector<std::weak_ptr<const int>>> m_playerClaims;   // claimPlayer
    IdleHoles m_idleHoles;
    BtStreamResolver m_btStreamResolver;
    ArchiveLister m_archiveLister;
    ArchiveExtractor m_archiveExtractor;
    HosterStreamResolver m_hosterStreamResolver;

    // Usenet queue (injected by DaemonApp; not owned)
    UsenetWebBackend* m_usenetBackend = nullptr;

    // BitTorrent engine (injected by DaemonApp; not owned)
    TorrentWebBackend* m_torrentBackend = nullptr;

    // Hoster downloads and meta-row grabs (injected by DaemonApp; not owned)
    HosterWebBackend* m_hosterBackend = nullptr;
    MetaGrabWebBackend* m_metaGrabBackend = nullptr;
    Ed3kWebBackend* m_ed3kBackend = nullptr;
    IndexerWebBackend* m_indexerBackend = nullptr;
    ArrSearchBridge* m_arrBridge = nullptr;
    /// qBittorrent API logins: SID -> last use (ms); gone with the server
    QHash<QByteArray, qint64> m_qbitSessions;

    // REST operation table, and its daemon-side half (not owned)
    api::Registry m_api;
    ApiBackend* m_apiBackend = nullptr;
    ApiEventHub* m_eventHub = nullptr;

    // Open event streams; gone with the server
    struct EventClient {
        quintptr key = 0;                               ///< the connection's socket
        QPointer<QTcpSocket> socket;                    ///< its backlog is watched (sendEvent)
        std::unique_ptr<QHttpServerResponder> responder;
        QSet<QString> topics;                           ///< empty = all
        QString sessionId;                              ///< web page's stream; empty: API key
    };
    std::vector<EventClient> m_eventClients;
    QTimer* m_eventHeartbeat = nullptr;

    // Held by holdResponder(); emptied by stop() before the server goes
    std::vector<std::weak_ptr<std::unique_ptr<QHttpServerResponder>>> m_pendingResponders;

    // Web UI languages (injected by DaemonApp; not owned)
    TranslationRouter* m_translations = nullptr;

    // Stream tokens: the GUI's and the web pages' (see StreamTokenStore)
    StreamTokenStore m_streamTokens;
    QString m_guiStreamToken;
};

} // namespace eMule
