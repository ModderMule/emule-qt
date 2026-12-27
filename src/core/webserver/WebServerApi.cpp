#include "pch.h"
/// @file WebServerApi.cpp
/// @brief The REST operation table: every /api/v1 route, declared once.
///
/// Routing, validation, the OpenAPI document and the MCP tools all read this
/// table. A route that is not here does not exist.

#include "webserver/WebServer.h"
#include "webserver/ApiOpBuilder.h"
#include "webserver/ApiRowFilter.h"

#include "app/AppConfig.h"
#include "app/AppContext.h"
#include "app/CoreInfo.h"
#include "app/CoreOps.h"
#include "files/KnownFile.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "friends/Friend.h"
#include "friends/FriendList.h"
#include "kademlia/Kademlia.h"
#include "net/BindAddress.h"
#include "prefs/PreferenceSchema.h"
#include "prefs/Preferences.h"
#include "prefs/SpeedRules.h"
#include "search/SearchFile.h"
#include "search/SearchList.h"
#include "search/SearchParams.h"
#include "search/SearchStarter.h"
#include "server/Server.h"
#include "server/ServerConnect.h"
#include "server/ServerList.h"
#include "stats/SaveFolderSpace.h"
#include "stats/Statistics.h"
#include "transfer/PowerShareMode.h"
#include "transfer/DownloadQueue.h"
#include "transfer/UploadQueue.h"
#include "utils/Log.h"
#include "utils/OtherFunctions.h"
#include "webserver/ApiBackend.h"
#include "webserver/JsonSerializers.h"
#include "webserver/OpenApiWriter.h"
#include "utils/ArgStr.h"

#include <QHttpServer>
#include <QHttpServerRequest>
#include <QJsonDocument>
#include <QPromise>
#include <QRegularExpression>
#include <QSysInfo>
#include <QUrlQuery>

#include <algorithm>

namespace eMule {

using namespace api;
using namespace api::build;

namespace {

using L = QLatin1StringView;

[[nodiscard]] Result fromStatus(const ops::Status& st,
                                const QJsonObject& body = {{QStringLiteral("ok"), true}})
{
    return st.ok() ? ok(body) : error(st.code, st.message);
}

[[nodiscard]] Result unavailable(const char* what)
{
    return error(503, QStringLiteral("%1 not available").arg(s(what)));
}

[[nodiscard]] Param hashParam()
{
    return pathStr(s("hash"), s("eD2K file hash: 32 hexadecimal digits.")).range(32, 32);
}

[[nodiscard]] QString severityName(int qtMsgType)
{
    switch (qtMsgType) {
    case QtDebugMsg:    return QStringLiteral("debug");
    case QtInfoMsg:     return QStringLiteral("info");
    case QtWarningMsg:  return QStringLiteral("warning");
    case QtCriticalMsg: return QStringLiteral("error");
    case QtFatalMsg:    return QStringLiteral("fatal");
    default:            return QStringLiteral("info");
    }
}

[[nodiscard]] QString portApplyResultName(PortApplyResult result)
{
    switch (result) {
    case PortApplyResult::Applied:         return s("applied");
    case PortApplyResult::RestartRequired: return s("restartRequired");
    case PortApplyResult::BindFailed:      return s("bindFailed");
    case PortApplyResult::Unchanged:       break;
    }
    return s("unchanged");
}

[[nodiscard]] QString bindApplyResultName(BindApplyResult result)
{
    switch (result) {
    case BindApplyResult::Reopened:  return s("reopened");
    case BindApplyResult::Waiting:   return s("waiting");
    case BindApplyResult::Unchanged: break;
    }
    return s("unchanged");
}

/// eD2K + ed3k download limit after the upload ratio (DownloadQueue::ratioLimitedDownload),
/// the other networks keep configuredKb. With a hint when the ratio is what holds it down. KB/s, 0 = unlimited.
[[nodiscard]] QJsonObject downloadLimitJson(const Preferences& prefs)
{
    const uint64 upBytes = DownloadQueue::ratioUploadBytes(prefs);
    const uint64 upKb = upBytes / 1024;
    const uint64 downKb = prefs.maxDownload();
    const uint64 capBytes = DownloadQueue::ratioLimitedDownload(0, upBytes);
    const bool capped = capBytes > 0 && (downKb == 0 || capBytes < downKb * 1024);
    const uint64 effectiveKb = capped ? capBytes / 1024 : downKb;
    QJsonObject o{{s("configuredKb"), static_cast<qint64>(downKb)},
                  {s("effectiveKb"), static_cast<qint64>(effectiveKb)},
                  {s("ratioCapped"), capped}};
    if (capped) {
        o.insert(s("hint"),
                 s("eD2K and ed3k downloads limited to %1 KB/s by an upload of %2 KB/s: the download may be at "
                   "most %3x the upload (3x under 4 KB/s, 4x up to 12 KB/s, 5x under 20 KB/s, "
                   "10x from there). The upload is its limit, without one the line capacity, or "
                   "the average upload of the last minutes when that is off by more than half "
                   "while clients wait. Upload more to lift it. Usenet, BitTorrent and hoster "
                   "downloads are held by the configured limit only.")
                     .arg(effectiveKb).arg(upKb).arg(SpeedRules::ratioCoefBytes(upBytes)));
    }
    return o;
}

/// debug < info < warning < error < fatal — QtMsgType is not in that order.
[[nodiscard]] int severityRank(const QString& name)
{
    static const QStringList order{QStringLiteral("debug"), QStringLiteral("info"),
                                   QStringLiteral("warning"), QStringLiteral("error"),
                                   QStringLiteral("fatal")};
    return static_cast<int>(order.indexOf(name));
}

[[nodiscard]] QString searchTypeName(SearchType type)
{
    return type == SearchType::Kademlia ? QStringLiteral("kad")
         : type == SearchType::Ed3k ? QStringLiteral("ed3k")
         : type == SearchType::Ed3kLive ? QStringLiteral("ed3kLive")
         : type == SearchType::MetaUsenet ? QStringLiteral("usenetServer")
         : type == SearchType::MetaTorrent ? QStringLiteral("torrentServer")
         : type == SearchType::MetaWeb ? QStringLiteral("webServer")
         : type == SearchType::Ed2kGlobal ? QStringLiteral("ed2kGlobal")
         : type == SearchType::Automatic ? QStringLiteral("automatic")
         : type == SearchType::AllNetworks ? QStringLiteral("allNetworks")
                                         : QStringLiteral("ed2kServer");
}

/// A search whose Meta API / ed3k rows are listed without `withMeta`.
[[nodiscard]] bool listsMetaRows(SearchType type)
{
    return isMetaSearchType(type) || type == SearchType::AllNetworks;
}

/// Download priority names the API takes; -1 for an unknown one.
[[nodiscard]] int downPriorityFromName(const QString& name)
{
    if (name == L("low"))    return 0;   // PR_LOW
    if (name == L("normal")) return 1;   // PR_NORMAL
    if (name == L("high"))   return 2;   // PR_HIGH
    return -1;
}

/// Upload priority names the API takes (kPr* values).
[[nodiscard]] uint8 upPriorityFromName(const QString& name)
{
    if (name == L("veryLow"))  return kPrVeryLow;
    if (name == L("low"))      return kPrLow;
    if (name == L("high"))     return kPrHigh;
    if (name == L("veryHigh")) return kPrVeryHigh;
    return kPrNormal;
}

[[nodiscard]] QString upPriorityName(uint8 priority)
{
    switch (priority) {
    case kPrVeryLow:  return s("veryLow");
    case kPrLow:      return s("low");
    case kPrHigh:     return s("high");
    case kPrVeryHigh: return s("veryHigh");
    default:          return s("normal");
    }
}

[[nodiscard]] QString powerShareName(int mode)
{
    switch (mode) {
    case static_cast<int>(PowerShareMode::Off):  return s("off");
    case static_cast<int>(PowerShareMode::On):   return s("on");
    case static_cast<int>(PowerShareMode::Auto): return s("auto");
    default:                                     return s("default");
    }
}

[[nodiscard]] int powerShareFromName(const QString& name)
{
    if (name == u"off")  return static_cast<int>(PowerShareMode::Off);
    if (name == u"on")   return static_cast<int>(PowerShareMode::On);
    if (name == u"auto") return static_cast<int>(PowerShareMode::Auto);
    return kPowerShareDefault;
}

[[nodiscard]] QString knownTypeName(int type)
{
    switch (static_cast<SearchFile::KnownType>(type)) {
    case SearchFile::KnownType::Downloading: return s("downloading");
    case SearchFile::KnownType::Shared:      return s("shared");
    case SearchFile::KnownType::Downloaded:  return s("downloaded");
    case SearchFile::KnownType::Cancelled:   return s("cancelled");
    default:                                 return s("unknown");
    }
}

/// What POST /known asks the backend for one hash as sent; empty: no hash.
struct KnownKey {
    const char* network;
    QString key;
};
[[nodiscard]] QList<KnownKey> knownKeysOf(const QString& sent)
{
    static const QRegularExpression pattern(
        QStringLiteral("^(ed2k:|ed3k:|bt:|bt:v1:|bt:v2:)?([0-9a-f]{32}|[0-9a-f]{40}|[0-9a-f]{64})$"),
        QRegularExpression::CaseInsensitiveOption);
    const auto m = pattern.match(sent.trimmed());
    if (!m.hasMatch())
        return {};
    const QString prefix = m.captured(1).toLower();
    const QString hex = m.captured(2).toUpper();   // the torrent history hashes the text
    const auto allows = [&prefix](QLatin1StringView p) { return prefix.isEmpty() || prefix == p; };
    const bool anyBt = allows(L("bt:"));
    QList<KnownKey> keys;
    if (hex.size() == 32 && allows(L("ed2k:")))
        keys.append({"ed2k", hex});
    if (hex.size() == 40 && (anyBt || prefix == L("bt:v1:")))
        keys.append({"torrent", s("bt:v1:") + hex});
    // 64 hex alone may be either
    if (hex.size() == 64 && allows(L("ed3k:")))
        keys.append({"ed3k", hex});
    if (hex.size() == 64 && (anyBt || prefix == L("bt:v2:")))
        keys.append({"torrent", s("bt:v2:") + hex});
    return keys;
}

[[nodiscard]] QString hashStateName(SharedFileList::HashQueueRow::State state)
{
    using St = SharedFileList::HashQueueRow::State;
    switch (state) {
    case St::Reading:    return s("reading");
    case St::OnWorker:   return s("hashing");
    case St::FullRehash: return s("fullRehash");
    default:             return s("waiting");
    }
}

/// A shared file's row: what the Shared Files list shows, without the part bars.
[[nodiscard]] QJsonObject sharedFileJson(const KnownFile& file)
{
    return QJsonObject{
        {s("hash"), md4str(file.fileHash())},
        {s("fileName"), file.fileName()},
        {s("fileSize"), static_cast<qint64>(file.fileSize())},
        {s("path"), file.filePath()},
        {s("upPriority"), upPriorityName(file.upPriority())},
        {s("isAutoUpPriority"), file.isAutoUpPriority()},
        {s("requests"), static_cast<qint64>(file.statistic.requests())},
        {s("accepts"), static_cast<qint64>(file.statistic.accepts())},
        {s("transferred"), static_cast<qint64>(file.statistic.transferred())},
        {s("allTimeRequests"), static_cast<qint64>(file.statistic.allTimeRequests())},
        {s("allTimeAccepts"), static_cast<qint64>(file.statistic.allTimeAccepts())},
        {s("allTimeTransferred"), static_cast<qint64>(file.statistic.allTimeTransferred())},
        {s("isPartFile"), file.isPartFile()},
        {s("powerShare"), powerShareName(file.powerShareOverride())},
        {s("powerShared"), file.isPowerShared()},
        {s("category"), static_cast<qint64>(file.category())},
        {s("fileType"), file.fileType()},
    };
}

[[nodiscard]] Param fileTypeParam()
{
    return queryStr(s("fileType"), s("eD2K type: Video, Audio, Image, Pro, Doc, Arc, Iso.")).range(0, 32);
}

[[nodiscard]] bool isFileType(const Call& c, const AbstractFile& file)
{
    const QString type = c.str(L("fileType"));
    return type.isEmpty() || type.compare(file.fileType(), Qt::CaseInsensitive) == 0;
}

} // namespace

// ---------------------------------------------------------------------------
// The table
// ---------------------------------------------------------------------------

void WebServer::buildApiTable()
{
    const auto add = [this](Operation op) { m_api.add(std::move(op)); };

    // --- App ---------------------------------------------------------------
    {
        Operation op = make("app.health", Method::Get, "/api/v1/health", "App",
                            "Liveness probe",
                            "Answers without an API key and says nothing else. For a container "
                            "health check.");
        op.flags = ReadOnly | NoAuth;
        op.resultSchema = schemaObject({{s("status"), schemaString(s("Always \"ok\"."))}});
        op.handler = [](const Call&) { return ok(QJsonObject{{s("status"), s("ok")}}); };
        add(op);
    }
    {
        Operation op = make("app.info", Method::Get, "/api/v1/app", "App", "Application state",
                            "Name, version and how long the core has been running.");
        op.flags = ReadOnly;
        op.handler = [this](const Call&) {
            return ok(QJsonObject{
                {s("name"), s("eMuleQt")},
                {s("version"), QString(kAppVersion)},
                {s("contractVersion"), kContractVersion},
                {s("state"), s("running")},
                {s("uptimeSeconds"), m_statistics ? static_cast<qint64>(m_statistics->uptimeSecs())
                                                  : qint64(0)},
            });
        };
        add(op);
    }
    {
        Operation op = make("app.capabilities", Method::Get, "/api/v1/capabilities", "App",
                            "What this server offers",
                            "Feature switches and the id of every operation, so a client can "
                            "adapt instead of probing.");
        op.flags = ReadOnly;
        op.handler = [this](const Call&) {
            QJsonArray ids;
            for (const Operation& o : m_api.operations())
                ids.append(o.id);
            return ok(QJsonObject{
                {s("contractVersion"), kContractVersion},
                {s("version"), QString(kAppVersion)},
                {s("features"), QJsonObject{
                    {s("restApi"), m_config.restApiEnabled},
                    {s("mcp"), m_config.mcpEnabled},
                    {s("mcpReadOnly"), m_config.mcpReadOnly},
                    {s("webUi"), m_config.webUiEnabled},
                    {s("events"), m_eventHub != nullptr},
                    {s("usenet"), usenetAvailable()},
#ifdef EMULE_HAVE_BITTORRENT
                    {s("torrents"), m_torrentBackend && m_torrentBackend->running()},
#endif
                }},
                {s("operations"), ids},
            });
        };
        add(op);
    }
    {
        Operation op = make("app.snapshot", Method::Get, "/api/v1/snapshot", "App",
                            "Everything at a glance",
                            "One bounded call for a dashboard: connection state of both "
                            "networks, transfer rates and the size of every list. Start here.");
        op.flags = ReadOnly;
        op.mcpTool = s("get_status");
        op.handler = [this](const Call&) { return apiSnapshot(); };
        add(op);
    }
    {
        Operation op = make("app.openapi", Method::Get, "/api/v1/openapi.json", "App",
                            "This API as an OpenAPI 3.1 document",
                            "Generated from the same table that routes the requests. Readable "
                            "without an API key.");
        op.flags = ReadOnly | NoAuth;
        op.handler = [this](const Call&) { return ok(openApiDocument()); };
        add(op);
    }
    {
        Operation op = make("app.shutdown", Method::Post, "/api/v1/app/shutdown", "App",
                            "Stop the daemon",
                            "Saves state and exits. Transfers stop; nothing restarts it. Use "
                            "/api/v1/app/restart to come back.");
        op.flags = Destructive | NoMcpWrite;
        op.handler = [this](const Call&) {
            if (!m_apiBackend)
                return unavailable("Shutdown");
            logInfo(QStringLiteral("Shutdown requested over the REST API"));
            m_apiBackend->requestShutdown();
            return ok(QJsonObject{{s("shuttingDown"), true}});
        };
        add(op);
    }
    {
        Operation op = make("app.restart", Method::Post, "/api/v1/app/restart", "App",
                            "Restart the daemon",
                            "Saves state, exits and starts again with the same arguments, as the "
                            "GUI's Restart Now does. Applies settings that answered "
                            "restartRequired, such as listen ports. The API is gone for the few "
                            "seconds the restart takes: poll /api/v1/app until it "
                            "answers.");
        op.flags = Destructive | NoMcpWrite;
        op.handler = [this](const Call&) {
            if (!m_apiBackend)
                return unavailable("Restart");
            logInfo(QStringLiteral("Restart requested over the REST API"));
            m_apiBackend->requestRestart();
            return ok(QJsonObject{{s("restarting"), true}});
        };
        add(op);
    }
    {
        Operation op = make("app.backupConfig", Method::Post, "/api/v1/app/backup-config", "App",
                            "Back up the config folder",
                            "Tools › Backup Config: saves the settings, then copies the config folder "
                            "(preferences, identity keys, credits, known files, download, torrent, Usenet "
                            "and hoster state) into a new folder eMuleQt-config-<date> below folder. Logs, "
                            "temp files and what is downloaded again are left out. The copy holds "
                            "secrets: 422 where it cannot be closed to others (a FAT or exFAT drive), "
                            "unless allowReadable is true. failed: files that could not be copied "
                            "(busy).");
        op.flags = NoMcpWrite;   // the copy holds every secret
        op.params = {bodyStr(s("folder"), s("Existing, writable folder on the core's disk, outside the "
                                            "config folder and any shared, incoming, category or temp "
                                            "folder.")).req().range(1, 4096),
                     bodyBool(s("allowReadable"), s("Back up even where anybody with access to the drive "
                                                    "can read the keys and passwords.")).def(false)};
        op.resultSchema = schemaObject({
            {s("folder"), schemaString(s("The backup folder made."))},
            {s("files"), schemaInteger(s("Files copied."))},
            {s("bytes"), schemaInteger(s("Bytes copied."))},
            {s("failed"), schemaInteger(s("Files that could not be copied."))},
        });
        op.asyncHandler = [this](const Call& c) {
            auto promise = std::make_shared<QPromise<Result>>();
            promise->start();
            QFuture<Result> future = promise->future();
            logInfo(QStringLiteral("Config backup requested over the REST API"));
            ops::backupConfig(c.str(L("folder")), c.flag(L("allowReadable")), this,
                              [promise](const ops::BackupOutcome& out) {
                promise->addResult(out.error.isEmpty()
                    ? ok(QJsonObject{{s("folder"), out.folder}, {s("files"), out.files},
                                     {s("bytes"), out.bytes}, {s("failed"), out.failed}})
                    : error(422, out.error));
                promise->finish();
            });
            return future;
        };
        add(op);
    }
    {
        Operation op = make("events.stream", Method::Get, "/api/v1/events", "Events",
                            "Server-sent event stream",
                            "text/event-stream. Each event has an id, a type such as "
                            "\"downloads.changed\" and a JSON object. Most events only say that a "
                            "list changed: fetch it again. Send Last-Event-ID to resume; a "
                            "\"sync.reset\" event means the gap could not be replayed and "
                            "everything has to be fetched again. A comment line arrives every "
                            "15 seconds as a heartbeat.");
        op.flags = ReadOnly | RawStream;
        op.params = {queryStr(s("topics"),
                              s("Comma-separated topics to receive, e.g. \"downloads,search\". "
                                "Default: all."))};
        add(op);
    }

    // --- Connection ----------------------------------------------------------
    {
        Operation op = make("connection.get", Method::Get, "/api/v1/connection", "Connection",
                            "eD2K server connection",
                            "A LowID means the TCP port is not reachable from outside: fewer "
                            "sources, slower downloads. netBlocked is true while the bound "
                            "network interface is missing; nothing connects then. offline is true while "
                            "the connection checker finds the internet down: eD2K, BitTorrent "
                            "and Usenet wait, Kad keeps listening.");
        op.flags = ReadOnly;
        op.mcpTool = s("connection_get");
        op.handler = [this](const Call&) {
            if (!m_serverConnect)
                return unavailable("Server connection");
            const auto* current = m_serverConnect->currentServer();
            QJsonObject obj{
                {s("isConnected"), m_serverConnect->isConnected()},
                {s("isConnecting"), m_serverConnect->isConnecting()},
                {s("isLowID"), m_serverConnect->isLowID()},
                {s("clientID"), static_cast<qint64>(m_serverConnect->clientID())},
                {s("netBlocked"), !BindAddress::outboundAllowed()},
                {s("netBlockReason"), BindAddress::current().reason},
                {s("offline"), theApp.connectionOffline},
                {s("offlineReason"), theApp.connectionOfflineReason},
            };
            if (current) {
                obj[s("currentServer")] = QJsonObject{
                    {s("name"), current->name()},
                    {s("address"), current->address()},
                    {s("port"), current->port()},
                };
            }
            return ok(obj);
        };
        add(op);
    }
    {
        Operation op = make("connection.connect", Method::Post, "/api/v1/connection/connect",
                            "Connection", "Connect to any eD2K server",
                            "Starts connecting and returns at once; poll the connection or "
                            "listen for \"connection.changed\".");
        op.mcpTool = s("connection_connect");
        op.handler = [](const Call&) {
            return fromStatus(ops::connectToServer(nullptr), {{s("connecting"), true}});
        };
        add(op);
    }
    {
        Operation op = make("connection.disconnect", Method::Post,
                            "/api/v1/connection/disconnect", "Connection",
                            "Disconnect from the eD2K server",
                            "Also stops a connection attempt in progress. Kad is not affected.");
        op.mcpTool = s("connection_disconnect");
        op.handler = [](const Call&) {
            return fromStatus(ops::disconnectFromServer(), {{s("disconnected"), true}});
        };
        add(op);
    }

    // --- Downloads -------------------------------------------------------------
    {
        Operation op = make("downloads.list", Method::Get, "/api/v1/downloads", "Downloads",
                            "List downloads",
                            "The eD2K download queue. Sizes are bytes, datarate is bytes per "
                            "second. A completed download stays listed until cleared.");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("downloads_list");
        op.params = {queryParam(), stateParam(), categoryParam(), fileTypeParam()};
        op.resultSchema = schemaPage(s("Download"));
        op.handler = [this](const Call& c) {
            if (!m_downloadQueue)
                return unavailable("Download queue");
            const RowFilter filter(c);
            std::vector<const PartFile*> files;
            for (const PartFile* f : m_downloadQueue->files()) {
                const PartFileStatus st = f->status();
                if (isFileType(c, *f)
                    && filter.matches({f->fileName(), f->category(), f->shownDatarate(), f->isPaused() || f->isStopped(),
                                       st == PartFileStatus::Complete,
                                       st == PartFileStatus::Error || st == PartFileStatus::Insufficient}))
                    files.push_back(f);
            }
            return page(c, static_cast<qsizetype>(files.size()), [&files](qsizetype i) {
                return QJsonValue(toJson(*files[static_cast<size_t>(i)]));
            });
        };
        add(op);
    }
    {
        Operation op = make("downloads.add", Method::Post, "/api/v1/downloads", "Downloads",
                            "Add downloads by ed2k link",
                            "Takes one link or several. Each must be an ed2k://|file|… link. "
                            "Answers per link whether it was added or was already queued.");
        op.mcpTool = s("download_add");
        op.params = {
            bodyStr(s("link"), s("One ed2k://|file|name|size|hash|/ link.")),
            bodyArray(s("links"), s("Several ed2k file links.")).range(1, 100),
            bodyInt(s("category"), s("Category index from GET /categories; 0 = none.")).atLeast(0).def(0),
            bodyBool(s("paused"), s("Add in the paused state.")).def(false),
        };
        op.handler = [](const Call& c) {
            QStringList links;
            if (c.has(L("link")))
                links.append(c.str(L("link")));
            for (const QJsonValue& v : c.args.value(L("links")).toArray())
                links.append(v.toString());
            if (links.isEmpty())
                return error(400, s("Send 'link' or 'links'"));

            QJsonArray items;
            int added = 0;
            ops::Status last;
            for (const QString& link : std::as_const(links)) {
                const ops::AddOutcome out =
                    ops::addDownloadFromLink(link, c.integer(L("category")), c.flag(L("paused")));
                last = out.status;
                QJsonObject row{{s("link"), link}, {s("hash"), out.hash}, {s("added"), out.added}};
                if (!out.status.ok())
                    row.insert(s("error"), out.status.message);
                else if (!out.added)
                    row.insert(s("alreadyQueued"), true);
                added += out.added ? 1 : 0;
                items.append(row);
            }
            // One link: its failure is the call's failure.
            if (links.size() == 1 && !last.ok())
                return error(last.code, last.message);
            return ok(QJsonObject{{s("added"), added}, {s("items"), items}});
        };
        add(op);
    }
    {
        Operation op = make("downloads.clearCompleted", Method::Post,
                            "/api/v1/downloads/clear-completed", "Downloads",
                            "Remove completed downloads from the list",
                            "Only the list entries go; the finished files stay where they are.");
        op.mcpTool = s("downloads_clear_completed");
        op.params = {bodyArray(s("hashes"), s("Only these; default: every completed download."))};
        op.handler = [](const Call& c) {
            QSet<QString> only;
            for (const QJsonValue& v : c.args.value(L("hashes")).toArray())
                only.insert(v.toString());
            const int removed = ops::clearCompletedDownloads(only);
            if (removed < 0)
                return unavailable("Download queue");
            return ok(QJsonObject{{s("removed"), removed}});
        };
        add(op);
    }
    {
        Operation op = make("downloads.get", Method::Get, "/api/v1/downloads/{hash}", "Downloads",
                            "One download");
        op.flags = ReadOnly;
        op.mcpTool = s("download_get");
        op.params = {hashParam()};
        op.resultSchema = schemaRef(s("Download"));
        op.handler = [](const Call& c) {
            ops::Status st;
            const PartFile* file = ops::findDownload(c.str(L("hash")), st);
            return file ? ok(toJson(*file)) : error(st.code, st.message);
        };
        add(op);
    }
    {
        Operation op = make("downloads.edit", Method::Patch, "/api/v1/downloads/{hash}",
                            "Downloads", "Change a download's name, priority, category or preview options",
                            "Send only the fields to change. All are checked before any is "
                            "applied.");
        op.mcpTool = s("download_edit");
        op.params = {
            hashParam(),
            bodyStr(s("name"), s("New file name. Not once the download is completing.")).range(1, 255),
            bodyStr(s("priority"), s("Download priority; \"auto\" lets the core choose."))
                .oneOf({s("low"), s("normal"), s("high"), s("auto")}),
            bodyInt(s("category"), s("Category index from GET /categories; 0 = none.")).atLeast(0),
            bodyBool(s("previewFirst"), s("First and last parts first.")),
            bodyBool(s("pauseOnPreview"), s("Pause once it can be previewed (video, archive).")),
        };
        op.resultSchema = schemaRef(s("Download"));
        op.handler = [](const Call& c) {
            const QString hash = c.str(L("hash"));
            ops::Status st;
            PartFile* file = ops::findDownload(hash, st);
            if (!file)
                return error(st.code, st.message);
            if (!c.has(L("name")) && !c.has(L("priority")) && !c.has(L("category"))
                && !c.has(L("previewFirst")) && !c.has(L("pauseOnPreview")))
                return error(400, s("Nothing to change: send name, priority, category, previewFirst or pauseOnPreview"));

            // Check what can be checked up front, so a bad field changes nothing.
            if (!categoryFits(c))
                return error(400, s("Unknown category"));
            if (c.has(L("name")) || c.has(L("previewFirst")) || c.has(L("pauseOnPreview"))) {
                const PartFileStatus state = file->status();
                if (state == PartFileStatus::Complete || state == PartFileStatus::Completing)
                    return error(409, s("Download already completed"));
                if (c.str(L("name")).contains(u'|'))
                    return error(400, s("Invalid file name"));
                if (c.flag(L("pauseOnPreview"))
                    && !file->isPreviewableFileType(c.has(L("name")) ? c.str(L("name")) : file->fileName()))
                    return error(409, s("pauseOnPreview needs a video or an archive"));
            }

            if (c.has(L("name")))
                st = ops::renameDownload(hash, c.str(L("name")));
            if (st.ok() && c.has(L("priority"))) {
                const QString name = c.str(L("priority"));
                const bool isAuto = name == L("auto");
                st = ops::setDownloadPriority(
                    hash, static_cast<uint8>(isAuto ? 1 : downPriorityFromName(name)), isAuto);
            }
            if (st.ok() && c.has(L("category")))
                st = ops::setDownloadCategory(hash, static_cast<uint32>(c.integer(L("category"))));
            if (st.ok() && (c.has(L("previewFirst")) || c.has(L("pauseOnPreview")))) {
                if (c.has(L("previewFirst")))
                    file->setPreviewPrio(c.flag(L("previewFirst")));
                if (c.has(L("pauseOnPreview")))
                    file->setPauseOnPreview(c.flag(L("pauseOnPreview")));
                file->savePartFile();
            }
            return st.ok() ? ok(toJson(*file)) : error(st.code, st.message);
        };
        add(op);
    }
    {
        Operation op = make("downloads.sources", Method::Get, "/api/v1/downloads/{hash}/sources",
                            "Downloads", "Sources of a download",
                            "The peers known to have the file, with their state and rates. "
                            "A4AF peers (busy with another of our downloads) come last, "
                            "flagged \"a4af\".");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("download_sources");
        op.params = {hashParam()};
        op.resultSchema = schemaPage(s("Client"));
        op.handler = [](const Call& c) {
            ops::Status st;
            const PartFile* file = ops::findDownload(c.str(L("hash")), st);
            if (!file)
                return error(st.code, st.message);
            std::vector<const UpDownClient*> sources;
            for (const auto* client : file->srcList())
                sources.push_back(client);
            const size_t ownCount = sources.size();
            for (const auto* client : file->a4afSrcList())
                sources.push_back(client);
            return page(c, static_cast<qsizetype>(sources.size()), [&sources, ownCount](qsizetype i) {
                const auto idx = static_cast<size_t>(i);
                QJsonObject o = toJson(*sources[idx]);
                o.insert(QStringLiteral("a4af"), idx >= ownCount);
                return QJsonValue(o);
            });
        };
        add(op);
    }
    const auto downloadAction = [&add](const char* id, const char* verb, const char* tool,
                                       const char* summary, const char* description,
                                       ops::Status (*action)(const QString&), int flags) {
        Operation op = make(id, Method::Post, "", "Downloads", summary, description);
        op.path = QStringLiteral("/api/v1/downloads/{hash}/%1").arg(s(verb));
        op.flags = flags;
        op.mcpTool = s(tool);
        op.params = {hashParam()};
        if (!(flags & Destructive))
            op.resultSchema = schemaRef(s("Download"));
        const bool gone = (flags & Destructive) != 0;
        op.handler = [action, gone](const Call& c) {
            const QString hash = c.str(L("hash"));
            const ops::Status st = action(hash);
            if (!st.ok())
                return error(st.code, st.message);
            if (gone)
                return ok(QJsonObject{{s("cancelled"), true}});
            ops::Status lookup;
            const PartFile* file = ops::findDownload(hash, lookup);
            return file ? ok(toJson(*file)) : ok(QJsonObject{{s("ok"), true}});
        };
        add(op);
    };
    downloadAction("downloads.pause", "pause", "download_pause", "Pause a download",
                   "Sources are kept; nothing is requested until it is resumed.",
                   &ops::pauseDownload, 0);
    downloadAction("downloads.resume", "resume", "download_resume",
                   "Resume a paused or stopped download", "", &ops::resumeDownload, 0);
    downloadAction("downloads.stop", "stop", "download_stop", "Stop a download",
                   "Like pause, but the sources are dropped too. The data is kept.",
                   &ops::stopDownload, 0);
    downloadAction("downloads.cancel", "cancel", "download_cancel", "Cancel a download",
                   "Removes the download and deletes what was downloaded of it.",
                   &ops::cancelDownload, Destructive);
    {
        Operation op = make("downloads.move", Method::Post, "/api/v1/downloads/{hash}/move",
                            "Downloads", "Move an unfinished download to another temp folder",
                            "The part file is copied over in the background; the download goes "
                            "on. The folder joins the temp folder list.");
        op.mcpTool = s("download_move");
        op.params = {hashParam(), bodyStr(s("folder"), s("Existing, writable folder.")).req().range(1, 4096)};
        op.handler = [](const Call& c) {
            return fromStatus(ops::moveDownload(c.str(L("hash")), c.str(L("folder"))),
                              {{s("ok"), true}, {s("hash"), c.str(L("hash"))}});
        };
        add(op);
    }

    // --- Search ------------------------------------------------------------------
    {
        Operation op = make("search.list", Method::Get, "/api/v1/search", "Search",
                            "Searches that still hold results");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("search_list");
        op.handler = [this](const Call& c) { return apiSearchList(c); };
        add(op);
    }
    {
        Operation op = make("search.start", Method::Post, "/api/v1/search", "Search",
                            "Start a file search",
                            "Returns a searchID at once; results arrive over the next seconds — "
                            "fetch them with GET /search/{id}/results until state is "
                            "\"finished\". 202 means the search is queued and goes out by itself "
                            "once a network is connected. \"automatic\" picks the best network "
                            "available and is the right choice unless one is wanted. "
                            "\"usenetServer\", \"torrentServer\" and \"webServer\" ask an eD2K "
                            "server's own catalogue for Usenet, torrent or web releases (keywords "
                            "and NOT only); "
                            "their results have metaKind set; POST /search/{id}/download hands "
                            "such a release to its own queue (Usenet, Torrents, Hoster). \"ed3k\" "
                            "asks the ed3k network (metaKind \"ed3k\", ed3kRoot set); \"ed3kLive\" its live "
                            "channels (channel files, ed3kRoot and fileSize to watch). \"allNetworks\" "
                            "asks servers, Kad and ed3k at once, and for the networks in alsoAsk the "
                            "catalogues and the configured indexers (this uses their quota).");
        op.mcpTool = s("search_start");
        op.params = {
            bodyStr(s("expression"), s("Keywords. AND, OR and NOT are understood.")).req().range(1, 512),
            bodyStr(s("type"), s("Network to search."))
                .oneOf({s("automatic"), s("ed2kServer"), s("ed2kGlobal"), s("kad"),
                        s("usenetServer"), s("torrentServer"), s("webServer"), s("ed3k"), s("ed3kLive"),
                        s("allNetworks")})
                .def(s("automatic")),
            bodyStr(s("fileType"), s("Restrict to a type: Audio, Video, Image, Pro (programs), "
                                     "Doc, Arc (archives), Iso (CD images)."))
                .range(0, 32),
            bodyStr(s("extension"), s("File extension without the dot.")).range(0, 16),
            bodyNum(s("minSize"), s("Smallest file size in bytes.")).atLeast(0),
            bodyNum(s("maxSize"), s("Largest file size in bytes.")).atLeast(0),
            bodyInt(s("availability"), s("Minimum number of sources.")).atLeast(0),
            bodyInt(s("completeSources"), s("Minimum number of complete sources.")).atLeast(0),
            bodyStr(s("codec"), s("Media codec.")).range(0, 64),
            bodyStr(s("title"), s("Media title.")).range(0, 255),
            bodyStr(s("album"), s("Media album.")).range(0, 255),
            bodyStr(s("artist"), s("Media artist.")).range(0, 255),
            bodyInt(s("minBitrate"), s("Minimum bitrate in kbit/s.")).atLeast(0),
            bodyInt(s("minLength"), s("Minimum media length in seconds.")).atLeast(0),
            bodyBool(s("indexOnly"), s("With an ed3k or ed3kLive search: ask the connected index node alone, "
                                       "no Kad walk. Refused while no index node is connected.")).def(false),
            bodyArray(s("alsoAsk"), s("With an ed2kServer, ed2kGlobal, kad or allNetworks search: also ask the "
                                      "servers' catalogues of these networks (usenet, torrent, web). Their rows "
                                      "show only with withMeta. allNetworks asks the configured indexers of these "
                                      "networks too, and without alsoAsk all three.")).range(0, 3),
        };
        op.handler = [this](const Call& c) { return apiSearchStart(c); };
        add(op);
    }
    {
        Operation op = make("search.results", Method::Get, "/api/v1/search/{searchID}/results",
                            "Search", "Results of a search",
                            "Sorted by source count, best first. state says whether more may "
                            "come: queued, running, finished or failed. A result with many "
                            "sources and a plausible size is the safer pick; confidence and "
                            "fakeReasons say how far a result can be trusted.");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("search_results");
        op.params = {pathInt(s("searchID"), s("Id returned by POST /search.")).atLeast(1),
                     queryBool(s("withMeta"), s("Also the Usenet, torrent and web rows that came with an "
                                                "eD2K or Kad search (alsoAsk).")).def(false)};
        op.resultSchema = schemaPage(s("SearchResult"));
        op.handler = [this](const Call& c) { return apiSearchResults(c); };
        add(op);
    }
    {
        Operation op = make("search.download", Method::Post,
                            "/api/v1/search/{searchID}/download", "Search",
                            "Download a search result",
                            "An eD2K file is queued with the sources the search found; an ed3k "
                            "file goes to the ed3k downloads. A Usenet, torrent or web release "
                            "(metaKind) is fetched from the server's catalogue and handed to the "
                            "Usenet queue, the Torrents list or Hoster; the answer comes once it "
                            "is there.");
        op.mcpTool = s("download_from_search");
        op.params = {
            pathInt(s("searchID"), s("Id returned by POST /search.")).atLeast(1),
            bodyStr(s("hash"), s("Hash of the result to download.")).req().range(32, 32),
            bodyInt(s("category"), s("Category index from GET /categories; 0 = none.")).atLeast(0).def(0),
            bodyBool(s("paused"), s("Add paused; default: the \"add new files paused\" option.")),
            bodyBool(s("withMeta"), s("The hash is of a row that only withMeta lists.")).def(false),
        };
        op.asyncHandler = [this](const Call& c) { return apiSearchDownload(c); };
        add(op);
    }
    {
        Operation op = make("search.more", Method::Post, "/api/v1/search/{searchID}/more",
                            "Search", "Fetch the next page of a search",
                            "A usenetServer / torrentServer search asks its server for one page "
                            "and finishes with hasMore true while the server has a further one; "
                            "so does an eD2K server search whose server holds back matches (up "
                            "to 5 further pages, and only until the next server search). "
                            "This fetches it: the search runs again and its new results join the "
                            "old ones. 409 when the search has no further page.");
        op.mcpTool = s("search_more");
        op.params = {pathInt(s("searchID"), s("Id returned by POST /search.")).atLeast(1)};
        op.handler = [this](const Call& c) {
            if (!m_searchList)
                return unavailable("Search list");
            const auto searchID = static_cast<uint32>(c.integer(L("searchID")));
            if (!m_searchList->hasSearch(searchID))
                return error(404, s("Search not found"));
            if (!searchMore(*m_searchList, searchID))
                return error(409, s("The search has no further page"));
            return ok(QJsonObject{{s("searchID"), static_cast<qint64>(searchID)},
                                  {s("state"), searchRunStateName(SearchRunState::Running)}});
        };
        add(op);
    }
    {
        Operation op = make("search.remove", Method::Delete, "/api/v1/search/{searchID}",
                            "Search", "Stop a search and drop its results");
        op.mcpTool = s("search_remove");
        op.params = {pathInt(s("searchID"), s("Id returned by POST /search.")).atLeast(1)};
        op.handler = [this](const Call& c) {
            if (!m_searchList)
                return unavailable("Search list");
            if (!removeSearch(*m_searchList, static_cast<uint32>(c.integer(L("searchID")))))
                return error(404, s("Search not found"));
            return ok(QJsonObject{{s("removed"), true}});
        };
        add(op);
    }

    // --- Servers -----------------------------------------------------------------
    {
        Operation op = make("servers.list", Method::Get, "/api/v1/servers", "Servers",
                            "List eD2K servers",
                            "A disabled server failed too often and is skipped when connecting.");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("servers_list");
        op.resultSchema = schemaPage(s("Server"));
        op.handler = [this](const Call& c) {
            if (!m_serverList)
                return unavailable("Server list");
            const auto& servers = m_serverList->servers();
            return page(c, static_cast<qsizetype>(servers.size()), [&servers](qsizetype i) {
                return QJsonValue(toJson(*servers[static_cast<size_t>(i)]));
            });
        };
        add(op);
    }
    {
        Operation op = make("servers.add", Method::Post, "/api/v1/servers", "Servers",
                            "Add a server",
                            "The address is an IPv4 or IPv6 literal or a host name; a host name "
                            "is resolved on every connect.");
        op.mcpTool = s("server_add");
        op.params = {
            bodyStr(s("address"), s("IP address or host name.")).req().range(1, 255),
            bodyInt(s("port"), s("TCP port.")).req().range(1, 65535),
            bodyStr(s("name"), s("Display name.")).range(0, 255),
        };
        op.handler = [](const Call& c) {
            const ops::AddServerOutcome out = ops::addServer(
                c.str(L("address")), static_cast<uint16>(c.integer(L("port"))), c.str(L("name")));
            if (!out.status.ok())
                return error(out.status.code, out.status.message);
            return ok(QJsonObject{{s("added"), out.added}, {s("alreadyListed"), !out.added}});
        };
        add(op);
    }
    {
        Operation op = make("servers.import", Method::Post, "/api/v1/servers/import", "Servers",
                            "Merge a server.met from a URL",
                            "Downloads the file (gzip and zip are unpacked) and adds the servers "
                            "that are not listed yet. Held while the bound interface is missing.");
        op.mcpTool = s("servers_import");
        op.params = {bodyStr(s("url"), s("http(s) URL of a server.met file.")).req().range(8, 2048)};
        op.asyncHandler = [](const Call& c) {
            auto promise = std::make_shared<QPromise<Result>>();
            promise->start();
            QFuture<Result> future = promise->future();
            ops::importServerMetFromUrl(c.str(L("url")),
                [promise](const ops::Status& st, int added) {
                    promise->addResult(fromStatus(st, {{s("added"), added}}));
                    promise->finish();
                });
            return future;
        };
        add(op);
    }
    {
        Operation op = make("servers.remove", Method::Delete, "/api/v1/servers/{address}/{port}",
                            "Servers", "Remove a server from the list");
        op.mcpTool = s("server_remove");
        op.params = {
            pathStr(s("address"), s("IP address or host name, as listed.")),
            pathInt(s("port"), s("TCP port.")).range(1, 65535),
        };
        op.handler = [](const Call& c) {
            return fromStatus(ops::removeServer(c.str(L("address")),
                                                static_cast<uint16>(c.integer(L("port")))),
                              {{s("removed"), true}});
        };
        add(op);
    }
    {
        Operation op = make("servers.connect", Method::Post,
                            "/api/v1/servers/{address}/{port}/connect", "Servers",
                            "Connect to this server",
                            "Leaves the current server first when connected to another one.");
        op.mcpTool = s("server_connect");
        op.params = {
            pathStr(s("address"), s("IP address or host name, as listed.")),
            pathInt(s("port"), s("TCP port.")).range(1, 65535),
        };
        op.handler = [](const Call& c) {
            Server* server = ops::findServer(c.str(L("address")),
                                             static_cast<uint16>(c.integer(L("port"))));
            if (!server)
                return error(404, s("Server not found"));
            return fromStatus(ops::connectToServer(server), {{s("connecting"), true}});
        };
        add(op);
    }

    // --- Kad ---------------------------------------------------------------------
    {
        Operation op = make("kad.status", Method::Get, "/api/v1/kad", "Kad", "Kad network status",
                            "running: started; connected: has contacts and can search; "
                            "firewalled: the UDP port is not reachable from outside.");
        op.flags = ReadOnly;
        op.mcpTool = s("kad_status");
        op.handler = [](const Call&) { return ok(ops::kadStatus().toJsonObject()); };
        add(op);
    }
    {
        Operation op = make("kad.nodes", Method::Get, "/api/v1/kad/nodes", "Kad",
                            "Kad routing table contacts");
        op.flags = ReadOnly | Paged;
        op.handler = [](const Call& c) { return pageOf(c, ops::kadContacts().toJsonArray()); };
        add(op);
    }
    {
        Operation op = make("kad.stats", Method::Get, "/api/v1/kad/stats", "Kad", "Kad statistics",
                            "session and cumulative activity counters, the routing table by "
                            "contact type and version, and how many distinct nodes were seen, "
                            "by country. The seen counts are estimates (about 2 %): contacted "
                            "nodes sent us a HELLO or answered our lookup, listed ones were "
                            "only named by other nodes.");
        op.flags = ReadOnly;
        op.mcpTool = s("kad_stats");
        op.handler = [](const Call&) { return ok(ops::kadStats().toJsonObject()); };
        add(op);
    }
    {
        Operation op = make("clients.stats", Method::Get, "/api/v1/clients/stats", "Diagnostics",
                            "Distinct clients seen",
                            "How many different eD2K clients said hello, by user hash, this "
                            "session and in total, split by country. identified is the part "
                            "that proved its hash with SecureIdent. Estimates (about 2 %).");
        op.flags = ReadOnly;
        op.mcpTool = s("client_stats");
        op.handler = [](const Call&) { return ok(ops::clientStats().toJsonObject()); };
        add(op);
    }
    {
        Operation op = make("kad.start", Method::Post, "/api/v1/kad/start", "Kad", "Start Kad",
                            "Uses the stored contacts; no effect when it is already running.");
        op.mcpTool = s("kad_start");
        op.handler = [](const Call&) { return fromStatus(ops::startKad(), {{s("started"), true}}); };
        add(op);
    }
    {
        Operation op = make("kad.stop", Method::Post, "/api/v1/kad/stop", "Kad", "Stop Kad",
                            "The contacts are saved; searches and source lookups over Kad end.");
        op.mcpTool = s("kad_stop");
        op.handler = [](const Call&) { return fromStatus(ops::stopKad(), {{s("stopped"), true}}); };
        add(op);
    }
    {
        Operation op = make("kad.bootstrap", Method::Post, "/api/v1/kad/bootstrap", "Kad",
                            "Bootstrap Kad from one node",
                            "Starts Kad if needed and asks the given node for contacts.");
        op.params = {
            bodyStr(s("host"), s("IP address or host name of a Kad node.")).req().range(1, 255),
            bodyInt(s("port"), s("Its UDP port.")).req().range(1, 65535),
        };
        op.handler = [](const Call& c) {
            return fromStatus(ops::startKad(c.str(L("host")),
                                            static_cast<uint16>(c.integer(L("port")))),
                              {{s("bootstrapping"), true}});
        };
        add(op);
    }
    {
        Operation op = make("kad.importNodes", Method::Post, "/api/v1/kad/import-nodes", "Kad",
                            "Load a nodes.dat from a URL",
                            "For a Kad that has no contacts left. Downloads the file and starts "
                            "Kad from it.");
        op.mcpTool = s("kad_import_nodes");
        op.params = {bodyStr(s("url"), s("http(s) URL of a nodes.dat file.")).req().range(8, 2048)};
        op.asyncHandler = [](const Call& c) {
            auto promise = std::make_shared<QPromise<Result>>();
            promise->start();
            QFuture<Result> future = promise->future();
            ops::importKadNodesFromUrl(c.str(L("url")), [promise](const ops::Status& st) {
                promise->addResult(fromStatus(st, {{s("imported"), true}}));
                promise->finish();
            });
            return future;
        };
        add(op);
    }

    // --- Archives ------------------------------------------------------------------
    {
        Operation op = make("archives.contents", Method::Get, "/api/v1/archives/{kind}/{id}",
                            "Archives", "What an archive holds",
                            "ZIP, RAR, 7z, ISO and more, of a download as far as it is here. status: "
                            "complete, incomplete, encrypted (its headers), insufficientData or "
                            "noContents. waiting: ask again, more of its table of contents is on its "
                            "way. items: name, directory, size, here (all its data is), crc, "
                            "attributes, modified, comment; 20000 at most, fileCount counts all.");
        op.flags = ReadOnly;
        op.mcpTool = s("archive_contents");
        op.params = {
            pathStr(s("kind"), s("ed2k: a download or shared file; ed3k: a download.")).oneOf({s("ed2k"), s("ed3k"), s("torrent"), s("usenet")}),
            pathStr(s("id"), s("eD2K hash (32 hex), ed3k root (64 hex), torrent or Usenet item id.")),
            queryInt(s("fileIndex"), s("File in the torrent or release; -1 = the largest. eD2K, ed3k: unused.")).atLeast(-1).def(-1),
            queryBool(s("fetch"), s("Fetch its table of contents first (eD2K, ed3k: with \"Enable "
                                    "seeking in downloads\" only).")).def(true),
        };
        op.asyncHandler = [this](const Call& c) {
            return listArchiveContents(c.str(L("kind")), c.str(L("id")), static_cast<int>(c.integer(L("fileIndex"))),
                                       c.flag(L("fetch")));
        };
        add(op);
    }
    {
        Operation op = make("archives.extract", Method::Post, "/api/v1/archives/{kind}/{id}/extract",
                            "Archives", "Unpack files of an archive",
                            "Writes the named entries (directory/name as GET /archives lists them) into "
                            "folder on the core's disk, paths inside the archive kept. A download that is "
                            "not complete works too: what is here is unpacked, a single-volume archive "
                            "through a repaired copy first. 404: no such archive; 409: a volume of the set "
                            "is not here yet, or a copy is being made; 412: no such folder; 422: nothing "
                            "could be extracted.");
        op.mcpTool = s("archive_extract");
        op.params = {
            pathStr(s("kind"), s("ed2k: a download or shared file; ed3k: a download.")).oneOf({s("ed2k"), s("ed3k"), s("torrent"), s("usenet")}),
            pathStr(s("id"), s("eD2K hash (32 hex), ed3k root (64 hex), torrent or Usenet item id.")),
            bodyInt(s("fileIndex"), s("File in the torrent or release; -1 = the largest. eD2K, ed3k: unused.")).atLeast(-1).def(-1),
            bodyArray(s("names"), s("Entries to unpack: directory/name of each, as listed.")).req().range(1, 20000),
            bodyStr(s("folder"), s("Existing folder on the core's disk.")).req().range(1, 4096),
        };
        op.resultSchema = schemaObject({
            {s("folder"), schemaString(s("Where they went."))},
            {s("files"), QJsonObject{{s("type"), s("array")}, {s("items"), schemaString()},
                                     {s("description"), s("Paths written, relative to folder.")}}},
        });
        op.asyncHandler = [this](const Call& c) {
            if (!m_archiveExtractor)
                return Registry::finished(unavailable("Archive extraction"));
            QStringList names;
            for (const QJsonValue& v : c.args.value(L("names")).toArray())
                names << v.toString();
            const QString folder = c.str(L("folder"));
            auto promise = std::make_shared<QPromise<Result>>();
            promise->start();
            QFuture<Result> future = promise->future();
            m_archiveExtractor(c.str(L("kind")), c.str(L("id")), static_cast<int>(c.integer(L("fileIndex"))), names,
                               folder, [promise, folder](int code, const QString& message, const QStringList& files) {
                promise->addResult(code == 200 ? ok(QJsonObject{{s("folder"), folder},
                                                                {s("files"), QJsonArray::fromStringList(files)}})
                                               : error(code, message));
                promise->finish();
            });
            return future;
        };
        add(op);
    }

    // --- Uploads -------------------------------------------------------------------
    const auto clientList = [&add, this](const char* id, const char* path, const char* tool,
                                         const char* summary, const char* description,
                                         bool waiting) {
        Operation op = make(id, Method::Get, path, "Uploads", summary, description);
        op.flags = ReadOnly | Paged;
        op.mcpTool = s(tool);
        op.resultSchema = schemaPage(s("Client"));
        op.handler = [this, waiting](const Call& c) {
            if (!m_uploadQueue)
                return unavailable("Upload queue");
            std::vector<const UpDownClient*> clients;
            const auto collect = [&clients](UpDownClient* client) { clients.push_back(client); };
            if (waiting)
                m_uploadQueue->forEachWaiting(collect);
            else
                m_uploadQueue->forEachUploading(collect);
            Result result = page(c, static_cast<qsizetype>(clients.size()),
                                 [&clients](qsizetype i) {
                                     return QJsonValue(toJson(*clients[static_cast<size_t>(i)]));
                                 });
            QJsonObject body = result.body.toObject();
            body.insert(s("summary"), QJsonObject{
                {s("datarate"), static_cast<qint64>(m_uploadQueue->datarate())},
                {s("uploadQueueLength"), m_uploadQueue->uploadQueueLength()},
                {s("waitingUserCount"), m_uploadQueue->waitingUserCount()},
                {s("successfulUploads"), static_cast<qint64>(m_uploadQueue->successfulUploadCount())},
                {s("failedUploads"), static_cast<qint64>(m_uploadQueue->failedUploadCount())},
            });
            result.body = body;
            return result;
        };
        add(op);
    };
    clientList("uploads.list", "/api/v1/uploads", "uploads_list", "Clients being uploaded to",
               "One row per upload slot. summary carries the queue's counters.", false);
    clientList("uploads.queue", "/api/v1/upload-queue", "upload_queue_list",
               "Clients waiting for an upload slot",
               "queueScore decides who is served next; queueRating is the same without the "
               "waiting-time part.", true);

    // --- Shared files -------------------------------------------------------------
    {
        Operation op = make("shared.list", Method::Get, "/api/v1/shared", "Shared files",
                            "List shared files");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("shared_list");
        op.params = {queryParam(), fileTypeParam(), categoryParam()};
        op.handler = [this](const Call& c) {
            if (!m_sharedFiles)
                return unavailable("Shared file list");
            const RowFilter filter(c);
            const bool all = !filter.active() && c.str(L("fileType")).isEmpty();
            const auto wanted = [&](const KnownFile& f) {
                return all || (isFileType(c, f) && filter.matches({f.fileName(), f.category()}));
            };
            qsizetype total = m_sharedFiles->getCount();
            if (!all) {
                total = 0;
                m_sharedFiles->forEachFile([&](KnownFile* file) { total += wanted(*file) ? 1 : 0; });
            }
            const qsizetype first = std::clamp<qsizetype>(c.offset(), 0, total);
            const qsizetype last = first + std::clamp<qsizetype>(c.limit(), 1, kMaxPageSize);
            QJsonArray items;
            qsizetype index = 0;
            // Only the rows of the window are built: a library can hold 100,000 files.
            m_sharedFiles->forEachFile([&](KnownFile* file) {
                if (!wanted(*file))
                    return;
                if (index >= first && index < last) {
                    items.append(sharedFileJson(*file));
                }
                ++index;
            });
            return ok(QJsonObject{{s("items"), items},
                                  {s("total"), static_cast<qint64>(total)},
                                  {s("offset"), static_cast<qint64>(first)},
                                  {s("limit"), static_cast<qint64>(last - first)}});
        };
        add(op);
    }
    {
        Operation op = make("shared.directories", Method::Get, "/api/v1/shared/directories",
                            "Shared files", "Shared directories",
                            "The directories whose files are shared, plus the incoming and "
                            "temporary directories, which are always shared.");
        op.flags = ReadOnly;
        op.mcpTool = s("shared_directories_get");
        op.handler = [this](const Call&) {
            if (!m_preferences)
                return unavailable("Preferences");
            return ok(QJsonObject{
                {s("directories"), QJsonArray::fromStringList(m_preferences->sharedDirs())},
                {s("recursiveDirectories"), QJsonArray::fromStringList(m_preferences->sharedDirsRecursive())},
                {s("incomingDir"), m_preferences->incomingDir()},
                {s("tempDirs"), QJsonArray::fromStringList(m_preferences->tempDirs())},
            });
        };
        add(op);
    }
    {
        Operation op = make("shared.setDirectories", Method::Put, "/api/v1/shared/directories",
                            "Shared files", "Replace the shared directory list",
                            "Paths are on the machine the core runs on and must exist. The "
                            "config folder, anything inside it and the temp folders are refused "
                            "(400). The share is rescanned; hashing new files takes a while.");
        op.mcpTool = s("shared_directories_set");
        op.params = {bodyArray(s("directories"), s("Absolute directory paths.")).req().range(0, 1000)};
        op.handler = [](const Call& c) {
            QStringList dirs;
            for (const QJsonValue& v : c.args.value(L("directories")).toArray())
                dirs.append(v.toString());
            return fromStatus(ops::setSharedDirectories(dirs),
                              {{s("directories"), QJsonArray::fromStringList(thePrefs.sharedDirs())}});
        };
        add(op);
    }
    {
        Operation op = make("shared.reload", Method::Post, "/api/v1/shared/reload",
                            "Shared files", "Rescan the shared directories");
        op.mcpTool = s("shared_reload");
        op.handler = [](const Call&) {
            return fromStatus(ops::reloadSharedFiles(), {{s("reloading"), true}});
        };
        add(op);
    }
    {
        Operation op = make("shared.hashing", Method::Get, "/api/v1/shared/hashing", "Shared files",
                            "Files being hashed or waiting for it",
                            "The ones being read first. state: reading (done = bytes read), hashing, "
                            "waiting or fullRehash. total counts every queued file; failed the files given "
                            "up on (unreadable), which POST /shared/hashing/retry hashes again; "
                            "pausedVolumes the network volumes whose files wait for them to come back. "
                            "The first 10000 files only.");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("shared_hashing");
        op.handler = [this](const Call& c) {
            if (!m_sharedFiles)
                return unavailable("Shared file list");
            constexpr qsizetype kMaxRows = 10000;
            const qsizetype first = std::clamp<qsizetype>(c.offset(), 0, kMaxRows);
            const qsizetype want = std::clamp<qsizetype>(c.limit(), 1, kMaxPageSize);
            const auto rows = m_sharedFiles->hashQueue(static_cast<size_t>(std::min(first + want, kMaxRows)));
            QJsonArray items;
            for (qsizetype i = first; i < static_cast<qsizetype>(rows.size()); ++i) {
                const auto& r = rows[static_cast<size_t>(i)];
                items.append(QJsonObject{{s("path"), r.path},
                                         {s("size"), static_cast<qint64>(r.size)},
                                         {s("done"), static_cast<qint64>(r.done)},
                                         {s("state"), hashStateName(r.state)}});
            }
            return ok(QJsonObject{{s("items"), items},
                                  {s("total"), m_sharedFiles->getHashingCount()},
                                  {s("offset"), static_cast<qint64>(first)},
                                  {s("limit"), static_cast<qint64>(items.size())},
                                  {s("failed"), m_sharedFiles->failedHashCount()},
                                  {s("pausedVolumes"), m_sharedFiles->pausedHashVolumes()}});
        };
        add(op);
    }
    {
        Operation op = make("shared.retryHashes", Method::Post, "/api/v1/shared/hashing/retry", "Shared files",
                            "Hash the given-up files again",
                            "Files whose hashing failed (unreadable, gone meanwhile) are queued again now.");
        op.mcpTool = s("shared_retry_hashing");
        op.resultSchema = schemaObject({{s("queued"), schemaInteger(s("Files queued again."))}});
        op.handler = [this](const Call&) {
            if (!m_sharedFiles)
                return unavailable("Shared file list");
            return ok(QJsonObject{{s("queued"), m_sharedFiles->retryFailedHashes()}});
        };
        add(op);
    }
    {
        Operation op = make("shared.similar", Method::Get, "/api/v1/shared/similar", "Shared files",
                            "Own files named like a name",
                            "The Similar Files tab: downloads and every file hashed here (shared, "
                            "downloaded before) whose name looks like name, best first, 100 at most. "
                            "score 0-100 (character trigrams; 50 and more are listed). status: "
                            "downloading, shared, downloaded or cancelled. With hash, that file counts "
                            "100 whatever its name, unless excludeSame. A check before downloading "
                            "something again.");
        op.flags = ReadOnly;
        op.mcpTool = s("shared_similar");
        op.params = {
            queryStr(s("name"), s("A file name or words.")).req().range(1, 1024),
            queryStr(s("hash"), s("eD2K hash (32 hex) of the file asked about.")).range(32, 32),
            queryBool(s("excludeSame"), s("Leave that file itself out.")).def(false),
        };
        op.asyncHandler = [this](const Call& c) {
            auto promise = std::make_shared<QPromise<Result>>();
            promise->start();
            QFuture<Result> future = promise->future();
            ops::findSimilarFiles(c.str(L("name")), c.str(L("hash")), c.flag(L("excludeSame")), this,
                                  [promise](const std::vector<ops::SimilarFile>& found) {
                QJsonArray items;
                for (const ops::SimilarFile& f : found)
                    items.append(QJsonObject{{s("name"), f.name}, {s("hash"), f.hash},
                                             {s("size"), static_cast<qint64>(f.size)}, {s("folder"), f.folder},
                                             {s("status"), knownTypeName(f.knownType)}, {s("score"), f.score}});
                promise->addResult(ok(QJsonObject{{s("items"), items}, {s("total"), items.size()}}));
                promise->finish();
            });
            return future;
        };
        add(op);
    }
    {
        Operation op = make("shared.edit", Method::Patch, "/api/v1/shared/{hash}", "Shared files",
                            "Rename a shared file, set its upload priority, PowerShare, category, comment or rating",
                            "Send only the fields to change. Rename renames the file on disk.");
        op.mcpTool = s("shared_edit");
        op.params = {
            hashParam(),
            bodyStr(s("name"), s("New file name.")).range(1, 255),
            bodyStr(s("priority"), s("Upload priority; \"auto\" lets the core choose."))
                .oneOf({s("veryLow"), s("low"), s("normal"), s("high"), s("veryHigh"), s("auto")}),
            bodyStr(s("comment"), s("Your comment, published with the file; empty clears it.")).range(0, 128),
            bodyInt(s("rating"), s("Your rating: 0 none, 1 fake, 2 poor, 3 fair, 4 good, 5 excellent.")).range(0, 5),
            bodyStr(s("powerShare"), s("PowerShare of a complete file: its requesters are served first. "
                                       "\"default\" follows the options; \"auto\" while few sources have it."))
                .oneOf({s("default"), s("off"), s("on"), s("auto")}),
            bodyInt(s("category"), s("Index of a download category; 0 takes the file out of its category.")).range(0, kMaxCategories),
        };
        op.handler = [this](const Call& c) {
            if (!m_sharedFiles)
                return unavailable("Shared file list");
            const QString hash = c.str(L("hash"));
            if (!c.has(L("name")) && !c.has(L("priority")) && !c.has(L("comment")) && !c.has(L("rating"))
                && !c.has(L("powerShare")) && !c.has(L("category")))
                return error(400, s("Nothing to change: send name, priority, powerShare, category, comment or rating"));
            uint8 raw[16]{};
            if (decodeBase16(hash, raw, 16) != 16)
                return error(400, s("Invalid hash"));
            if (!m_sharedFiles->getFileByID(raw))
                return error(404, s("Shared file not found"));

            ops::Status st;
            if (c.has(L("priority"))) {
                const QString name = c.str(L("priority"));
                const bool isAuto = name == L("auto");
                st = ops::setSharedFilePriority(hash, isAuto ? kPrNormal : upPriorityFromName(name), isAuto);
            }
            if (st.ok() && c.has(L("powerShare")))
                st = ops::setPowerShareMode(hash, powerShareFromName(c.str(L("powerShare"))));
            if (st.ok() && c.has(L("category")))
                st = ops::setSharedFileCategory(hash, static_cast<int>(c.integer(L("category"))));
            if (st.ok() && (c.has(L("comment")) || c.has(L("rating")))) {
                // a missing one keeps the file's own value
                st = ops::setFileComments({hash}, c.str(L("comment")),
                                          c.has(L("rating")) ? c.integer(L("rating")) : -1,
                                          /*keepEmpty*/ !c.has(L("comment")));
            }
            if (st.ok() && c.has(L("name")))
                st = ops::renameSharedFile(hash, c.str(L("name")));
            if (!st.ok())
                return error(st.code, st.message);
            KnownFile* file = m_sharedFiles->getFileByID(raw);
            if (!file)
                return ok(QJsonObject{{s("ok"), true}});
            // read lazily from fileinfo.ini: here only, not per row of the list
            QJsonObject row = sharedFileJson(*file);
            row.insert(s("comment"), file->getFileComment());
            row.insert(s("rating"), static_cast<qint64>(file->getFileRating()));
            return ok(row);
        };
        add(op);
    }
    {
        Operation op = make("shared.remove", Method::Delete, "/api/v1/shared/{hash}", "Shared files",
                            "Unshare a file, or delete it from disk",
                            "Unsharing keeps the file; one in an incoming folder is always shared (403).");
        op.flags = Destructive;
        op.mcpTool = s("shared_remove");
        op.params = {hashParam(), queryBool(s("deleteFile"), s("Delete it from disk.")).def(false)};
        op.handler = [this](const Call& c) {
            if (!m_sharedFiles)
                return unavailable("Shared file list");
            uint8 raw[16]{};
            if (decodeBase16(c.str(L("hash")), raw, 16) != 16)
                return error(400, s("Invalid hash"));
            KnownFile* file = m_sharedFiles->getFileByID(raw);
            if (!file)
                return error(404, s("Shared file not found"));
            if (file->isPartFile())
                return error(409, s("Still a download: cancel it instead"));
            QString path = file->filePath();
            if (c.flag(L("deleteFile"))) {
                if (const ops::Status st = ops::deleteSharedFile(c.str(L("hash")), &path); !st.ok())
                    return error(st.code, st.message);
                if (m_apiBackend)
                    m_apiBackend->sharedFileDeleted(path);
            } else if (!m_sharedFiles->excludeFile(path)) {
                return error(403, s("This file cannot be unshared"));
            }
            return ok(QJsonObject{{s("ok"), true}, {s("path"), path}, {s("deleted"), c.flag(L("deleteFile"))}});
        };
        add(op);
    }

    // --- Categories ---------------------------------------------------------------
    {
        Operation op = make("categories.list", Method::Get, "/api/v1/categories", "Categories",
                            "Download categories",
                            "A category is an index. Entry 0 is the default; a category can "
                            "have an incoming directory of its own.");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("categories_list");
        op.handler = [this](const Call& c) {
            if (!m_apiBackend)
                return unavailable("Categories");
            return pageOf(c, m_apiBackend->categories());
        };
        add(op);
    }
    const QList<Param> categoryFields{
        bodyStr(s("title"), s("Name.")).range(1, 100),
        bodyStr(s("incoming"), s("Incoming directory; empty = the global one.")).range(0, 4096),
        bodyStr(s("comment"), s("Free text.")).range(0, 1000),
        bodyStr(s("autocat"), s("File name patterns that sort new downloads into this "
                                "category, separated by |.")).range(0, 1000),
        bodyInt(s("prio"), s("Priority of new downloads in this category.")).range(0, 5),
    };
    {
        Operation op = make("categories.add", Method::Post, "/api/v1/categories", "Categories",
                            "Add a category");
        op.mcpTool = s("category_add");
        op.params = categoryFields;
        op.params[0].required = true;
        op.handler = [this](const Call& c) { return apiCategoryEdit(c, 0); };
        add(op);
    }
    {
        Operation op = make("categories.edit", Method::Patch, "/api/v1/categories/{index}",
                            "Categories", "Change a category");
        op.mcpTool = s("category_edit");
        op.params = categoryFields;
        op.params.prepend(pathInt(s("index"), s("Category index; 1 or higher.")).atLeast(1));
        op.handler = [this](const Call& c) { return apiCategoryEdit(c, 1); };
        add(op);
    }
    {
        Operation op = make("categories.remove", Method::Delete, "/api/v1/categories/{index}",
                            "Categories", "Remove a category",
                            "Its downloads fall back to the default category; the higher "
                            "categories move down by one index.");
        op.flags = Destructive;
        op.mcpTool = s("category_remove");
        op.params = {pathInt(s("index"), s("Category index; 1 or higher.")).atLeast(1)};
        op.handler = [this](const Call& c) { return apiCategoryEdit(c, 2); };
        add(op);
    }

    // --- Friends -------------------------------------------------------------------
    {
        Operation op = make("friends.list", Method::Get, "/api/v1/friends", "Friends",
                            "List friends");
        op.flags = ReadOnly | Paged;
        op.resultSchema = schemaPage(s("Friend"));
        op.handler = [this](const Call& c) {
            if (!m_friendList)
                return unavailable("Friend list");
            const auto& friends = m_friendList->friends();
            return page(c, static_cast<qsizetype>(friends.size()), [&friends](qsizetype i) {
                return QJsonValue(toJson(*friends[static_cast<size_t>(i)]));
            });
        };
        add(op);
    }
    {
        Operation op = make("friends.add", Method::Post, "/api/v1/friends", "Friends",
                            "Add a friend", "By user hash, by address and port, or both.");
        op.params = {
            bodyStr(s("hash"), s("User hash: 32 hexadecimal digits.")).range(0, 32),
            bodyStr(s("name"), s("Display name.")).range(0, 255),
            bodyStr(s("addr"), s("IPv4 or IPv6 address.")).range(0, 64),
            bodyNum(s("ip"), s("IPv4 address as a number; \"addr\" is preferred.")).atLeast(0),
            bodyInt(s("port"), s("TCP port.")).range(0, 65535),
        };
        op.resultSchema = schemaRef(s("Friend"));
        op.handler = [this](const Call& c) {
            if (!m_friendList)
                return unavailable("Friend list");
            const QString hashStr = c.str(L("hash"));
            // "addr" is the IPv6-capable form the list emits; "ip" stays for IPv4 callers.
            Address friendAddr = Address::fromString(c.str(L("addr")));
            if (friendAddr.isNull())
                friendAddr = Address::fromNetworkOrder(
                    static_cast<uint32>(c.args.value(L("ip")).toDouble()));

            std::array<uint8, 16> hashBytes{};
            const bool hasHash = hashStr.size() == 32
                && decodeBase16(hashStr, hashBytes.data(), 16) > 0;
            auto* f = m_friendList->addFriend(hasHash ? hashBytes.data() : nullptr, friendAddr,
                                              static_cast<uint16>(c.integer(L("port"))),
                                              c.str(L("name")), hasHash);
            if (f)
                saveFriends();
            return f ? ok(toJson(*f)) : error(400, s("Failed to add friend"));
        };
        add(op);
    }
    {
        Operation op = make("friends.remove", Method::Delete, "/api/v1/friends/{hash}", "Friends",
                            "Remove a friend");
        op.params = {pathStr(s("hash"), s("User hash: 32 hexadecimal digits.")).range(32, 32)};
        op.handler = [this](const Call& c) {
            if (!m_friendList)
                return unavailable("Friend list");
            std::array<uint8, 16> hashBytes{};
            if (decodeBase16(c.str(L("hash")), hashBytes.data(), 16) != 16)
                return error(400, s("Invalid hash format"));
            auto* f = m_friendList->searchFriend(hashBytes.data());
            if (!f)
                return error(404, s("Friend not found"));
            m_friendList->removeFriend(f);
            saveFriends();
            return ok(QJsonObject{{s("deleted"), true}});
        };
        add(op);
    }
    {
        Operation op = make("friends.removeByAddress", Method::Delete,
                            "/api/v1/friends/{address}/{port}", "Friends",
                            "Remove a friend by address",
                            "For a friend added by address and port, which has no user hash.");
        op.params = {
            pathStr(s("address"), s("IPv4 or IPv6 address, as listed in \"addr\".")),
            pathInt(s("port"), s("TCP port.")).range(1, 65535),
        };
        op.handler = [this](const Call& c) {
            if (!m_friendList)
                return unavailable("Friend list");
            const Address addr = Address::fromString(c.str(L("address")));
            if (addr.isNull())
                return error(400, s("Invalid address"));
            auto* f = m_friendList->searchFriendByAddress(
                addr, static_cast<uint16>(c.integer(L("port"))));
            if (!f)
                return error(404, s("Friend not found"));
            m_friendList->removeFriend(f);
            saveFriends();
            return ok(QJsonObject{{s("deleted"), true}});
        };
        add(op);
    }

    // --- Statistics and diagnostics ----------------------------------------------
    {
        Operation op = make("stats.get", Method::Get, "/api/v1/stats", "Diagnostics",
                            "Transfer statistics",
                            "Rates are KiB per second; byte counters cover this session. *Time is the "
                            "average over the configured statistics window, cum* spans all sessions. "
                            "saveFolderSpace has the default save folder of each network that is on "
                            "(incoming, torrent, usenet, hoster) with its free bytes; free is missing "
                            "while unknown.");
        op.flags = ReadOnly;
        op.mcpTool = s("stats_get");
        op.handler = [this](const Call&) {
            if (!m_statistics)
                return unavailable("Statistics");
            return ok(QJsonObject{
                {s("rateDown"), static_cast<double>(m_statistics->rateDown())},
                {s("rateUp"), static_cast<double>(m_statistics->rateUp())},
                {s("maxDown"), static_cast<double>(m_statistics->maxDown())},
                {s("maxUp"), static_cast<double>(m_statistics->maxUp())},
                {s("avgDownSession"), static_cast<double>(m_statistics->avgDownloadRate(AverageType::Session))},
                {s("avgUpSession"), static_cast<double>(m_statistics->avgUploadRate(AverageType::Session))},
                {s("maxDownAvg"), static_cast<double>(m_statistics->maxDownAvg())},
                {s("maxUpAvg"), static_cast<double>(m_statistics->maxUpAvg())},
                {s("avgDownTime"), static_cast<double>(m_statistics->avgDownloadRate(AverageType::Time))},
                {s("avgUpTime"), static_cast<double>(m_statistics->avgUploadRate(AverageType::Time))},
                {s("cumDownAvg"), static_cast<double>(m_statistics->cumDownAvg())},
                {s("cumUpAvg"), static_cast<double>(m_statistics->cumUpAvg())},
                {s("maxCumDown"), static_cast<double>(m_statistics->maxCumDown())},
                {s("maxCumUp"), static_cast<double>(m_statistics->maxCumUp())},
                {s("maxCumDownAvg"), static_cast<double>(m_statistics->maxCumDownAvg())},
                {s("maxCumUpAvg"), static_cast<double>(m_statistics->maxCumUpAvg())},
                {s("sessionReceivedBytes"), static_cast<qint64>(m_statistics->sessionReceivedBytes())},
                {s("sessionSentBytes"), static_cast<qint64>(m_statistics->sessionSentBytes())},
                {s("reconnects"), m_statistics->reconnects()},
                {s("uptimeSeconds"), static_cast<qint64>(m_statistics->uptimeSecs())},
                {s("saveFolderSpace"), saveFolderSpaceToJson(saveFolderSpace())},
            });
        };
        add(op);
    }
    {
        Operation op = make("logs.list", Method::Get, "/api/v1/logs", "Diagnostics",
                            "Recent log records",
                            "The newest records of the daemon's log ring, oldest first. Pass the "
                            "returned lastId as since to read only what is new.");
        op.flags = ReadOnly;
        op.mcpTool = s("logs_get");
        op.params = {
            queryInt(s("limit"), s("Newest records to return.")).range(1, kMaxPageSize).def(100),
            queryInt(s("since"), s("Only records with an id above this.")).atLeast(0).def(0),
            queryStr(s("level"), s("Lowest severity to include."))
                .oneOf({s("debug"), s("info"), s("warning"), s("error")}).def(s("debug")),
        };
        op.handler = [this](const Call& c) { return apiLogs(c); };
        add(op);
    }
    {
        Operation op = make("network.get", Method::Get, "/api/v1/network", "Diagnostics",
                            "Network information",
                            "Ports, public addresses, the bound interface and whether it is "
                            "present, both networks' state, port mapping and the web server.");
        op.flags = ReadOnly;
        op.mcpTool = s("network_get");
        op.handler = [this](const Call&) { return apiNetwork(); };
        add(op);
    }
    {
        Operation op = make("nat.get", Method::Get, "/api/v1/nat", "Diagnostics",
                            "Port mapping state",
                            "What the router granted: method (UPnP, NAT-PMP, PCP), external "
                            "address and one entry per mapped port.");
        op.flags = ReadOnly;
        op.handler = [](const Call&) {
            return ok(ops::networkInfo().value(QStringLiteral("portmap")).toMap().toJsonObject());
        };
        add(op);
    }
    {
        Operation op = make("nat.refresh", Method::Post, "/api/v1/nat/refresh", "Diagnostics",
                            "Redo port mapping and the firewall check",
                            "Asks the router again and, when Kad runs, re-tests whether the "
                            "ports are reachable. The result shows up in GET /network.");
        op.mcpTool = s("firewall_recheck");
        op.handler = [](const Call&) {
            const ops::Status st = ops::recheckFirewall();
            return ok(QJsonObject{{s("portMapping"), s("reprobing")},
                                  {s("kadFirewallCheck"), st.ok() ? s("started") : st.message}});
        };
        add(op);
    }
    {
        Operation op = make("diagnostics.get", Method::Get, "/api/v1/diagnostics", "Diagnostics",
                            "Diagnostic bundle",
                            "Version, network information and the latest warnings and errors "
                            "in one answer. For a bug report or a first look at a problem.");
        op.flags = ReadOnly;
        op.handler = [this](const Call&) { return apiDiagnostics(); };
        add(op);
    }

    // --- Preferences ---------------------------------------------------------------
    {
        Operation op = make("preferences.schema", Method::Get, "/api/v1/preferences/schema",
                            "Preferences", "Preference metadata",
                            "Every preference reachable here: type, range, unit, default, "
                            "whether a change needs a restart and whether it can be changed "
                            "remotely. Credentials and program paths are not offered.");
        op.flags = ReadOnly;
        op.mcpTool = s("preferences_schema");
        op.handler = [](const Call&) {
            return ok(QJsonObject{{s("items"), preferenceSchemaJson()}});
        };
        add(op);
    }
    {
        Operation op = make("preferences.get", Method::Get, "/api/v1/preferences", "Preferences",
                            "Current preference values", "One value per key of the schema.");
        op.flags = ReadOnly;
        op.mcpTool = s("preferences_get");
        op.handler = [this](const Call&) {
            return m_preferences ? ok(preferenceValues(*m_preferences))
                                 : unavailable("Preferences");
        };
        add(op);
    }
    {
        Operation op = make("preferences.patch", Method::Patch, "/api/v1/preferences",
                            "Preferences", "Change preferences",
                            "A JSON object of key and new value. Every key is checked against "
                            "the schema first; one bad value and nothing is changed. Applied at "
                            "once unless the schema says restartRequired. The reply holds the new "
                            "values plus \"listenPorts\": {result, tcpPort, udpPort}, where "
                            "result is unchanged, applied, restartRequired (connected: the old "
                            "ports stay until a restart) or bindFailed (port in use: the old "
                            "ports stay), and the ports are the ones listening now. "
                            "\"network\": {result} says what a bindAddress change did: "
                            "unchanged, reopened (every connection closed, the networks "
                            "reconnect on the new interface; no restart needed) or waiting "
                            "(interface missing: nothing connects until it appears). "
                            "\"downloadLimit\": {configuredKb, effectiveKb, ratioCapped, hint?} "
                            "is the download limit in force (KB/s, 0 = unlimited): with an upload "
                            "limit the download is capped at 3x (under 4 KB/s), 4x (up to 12), 5x "
                            "(under 20) or 10x the upload; a change to either limit is held to that ratio; \"hint\" explains it when that cap applies.");
        op.flags = FreeBody;
        op.mcpTool = s("preferences_set");
        op.handler = [this](const Call& c) {
            if (!m_preferences || !m_apiBackend)
                return unavailable("Preferences");
            PrefChanges changes;
            if (const QString problem = checkPreferencePatch(c.args, changes); !problem.isEmpty())
                return error(400, problem);
            ApiBackend::PrefApplyReport report;
            if (!changes.isEmpty()) {
                report = m_apiBackend->applyPreferences(changes);
                if (!report.status.ok())
                    return error(report.status.code, report.status.message);
            }
            QJsonObject reply = preferenceValues(*m_preferences);
            reply.insert(s("listenPorts"),
                         QJsonObject{{s("result"), portApplyResultName(report.ports)},
                                     {s("tcpPort"), report.tcpPort},
                                     {s("udpPort"), report.udpPort}});
            reply.insert(s("network"),
                         QJsonObject{{s("result"), bindApplyResultName(report.network)}});
            reply.insert(s("downloadLimit"), downloadLimitJson(*m_preferences));
            return ok(reply);
        };
        add(op);
    }

    addUsenetOperations();
    addTorrentOperations();
    addEd3kOperations();
    addHosterOperations();
    addIndexerOperations();
    addDetailOperations();
    addClientOperations();
    addMaintenanceOperations();
    addMediaOperations();
    {
        Operation op = make("transfers.move", Method::Post, "/api/v1/move/{kind}/{id}", "Downloads",
                            "Move a download of any network to another folder",
                            "Copied in the background. Torrents, hoster downloads and finished Usenet releases end up "
                            "there; of others only the temp data moves (where they finish: their category).");
        op.mcpTool = s("transfer_move");
        op.params = {
            pathStr(s("kind"), s("Network.")).oneOf({s("ed2k"), s("ed3k"), s("torrent"), s("usenet"), s("hoster")}),
            pathStr(s("id"), s("eD2K hash, ed3k root, else the item's id.")),
            bodyStr(s("folder"), s("Existing, writable folder on the core's machine.")).req().range(1, 4096),
        };
        op.handler = [this](const Call& c) {
            if (!m_apiBackend)
                return unavailable("Moving downloads");
            const QString why = m_apiBackend->moveDownload(c.str(L("kind")), c.str(L("id")), c.str(L("folder")));
            return why.isEmpty() ? ok(QJsonObject{{s("ok"), true}, {s("id"), c.str(L("id"))}}) : error(409, why);
        };
        add(op);
    }

    {
        Operation op = make("transfers.known", Method::Post, "/api/v1/known", "Downloads",
                            "Which hashes were downloaded or cancelled before, on any network",
                            "Hashes of eD2K (32 hex), ed3k (64 hex root) and BitTorrent (infohash: 40 hex v1, "
                            "64 hex v2; a hybrid torrent by its v1) in one list, upper or lower case. 64 hex "
                            "are looked up as ed3k and v2; a prefix ed2k:, ed3k:, bt:, bt:v1: or bt:v2: names "
                            "the network. One item per hash, in order. status: downloading (in the list, "
                            "unfinished), shared (complete and still here), downloaded (completed before), "
                            "cancelled (removed unfinished), unknown, or invalid (no such hash). network is "
                            "left out where it is not certain. Removed downloads are remembered only while "
                            "the options \"Remember downloaded files\" and \"Remember cancelled files\" are on; "
                            "removed torrents, completed ones too, need the second. Usenet and hoster "
                            "downloads have no such hash.");
        op.flags = ReadOnly;
        op.mcpTool = s("known_hashes");
        op.params = {bodyArray(s("hashes"), s("The hashes to look up.")).req().range(1, 10000)};
        op.handler = [this](const Call& c) {
            if (!m_apiBackend)
                return unavailable("The download history");
            const QJsonArray sent = c.args.value(L("hashes")).toArray();
            QList<QList<KnownKey>> asked;
            QStringList keys;
            for (const QJsonValue& v : sent) {
                asked.append(knownKeysOf(v.toString()));
                for (const KnownKey& k : asked.last())
                    keys.append(k.key);
            }
            const QList<int> types = m_apiBackend->knownTypes(keys);
            QJsonArray items;
            qsizetype at = 0;
            for (qsizetype i = 0; i < sent.size(); ++i) {
                const QList<KnownKey>& own = asked.at(i);
                QJsonObject row{{s("hash"), sent.at(i)},
                                {s("status"), own.isEmpty() ? s("invalid") : s("unknown")}};
                if (own.size() == 1)
                    row.insert(s("network"), s(own.first().network));
                bool found = false;
                for (const KnownKey& k : own) {
                    const QString status = knownTypeName(types.value(at++));
                    if (found || status == L("unknown"))
                        continue;
                    found = true;
                    row.insert(s("network"), s(k.network));
                    row.insert(s("status"), status);
                }
                items.append(row);
            }
            return ok(QJsonObject{{s("items"), items}, {s("total"), items.size()}});
        };
        add(op);
    }

    // --- Streams (token in the query, not the API key; routed outside the table) ---
    {
        Operation op = make("downloads.preview", Method::Get, "/api/v1/downloads/{hash}/preview",
                            "Streams", "Byte-range stream of a download or shared file",
                            "For media players. Authenticated by ?token=, a stream token "
                            "(from GET .../preview-link, the GUI's or a web page's), not by the "
                            "API key. With \"Enable seeking in downloads\" on, a range of an "
                            "unfinished download waits up to 60 seconds for its bytes and has "
                            "them fetched first; off, the part file is served as it is.");
        op.flags = ReadOnly | RawStream;
        op.params = {pathStr(s("hash"), s("eD2K hash (32 hex digits) or ed3k root (64)."))
                         .range(32, 64),
                     queryStr(s("token"), s("Stream token.")).req()};
        add(op);
    }
    {
        Operation op = make("downloads.previewLink", Method::Get,
                            "/api/v1/downloads/{hash}/preview-link", "Streams",
                            "Player link for a download or shared file",
                            "A URL of GET /downloads/{hash}/preview with a new stream token, "
                            "ready for a media player. The token idles out after 6 hours "
                            "unused; the 16 newest links stay valid.");
        op.flags = ReadOnly;
        op.mcpTool = s("download_preview_link");
        op.params = {pathStr(s("hash"), s("eD2K hash (32 hex digits) or ed3k root (64)."))
                         .range(32, 64)};
        op.handler = [this](const Call& c) {
            const QString hash = c.str(L("hash")).toLower();
            bool found = false;
            if (hash.size() == 64) {
                QString path;
                QString name;
                found = m_ed3kFileResolver && m_ed3kFileResolver(hash, path, name);
            } else if (std::array<uint8, 16> bytes{};
                       hash.size() == 32 && decodeBase16(hash, bytes.data(), 16) == 16) {
                found = (m_downloadQueue && m_downloadQueue->fileByID(bytes.data()))
                        || (m_sharedFiles && m_sharedFiles->getFileByID(bytes.data()));
            } else {
                return error(400, s("Invalid hash format"));
            }
            if (!found)
                return error(404, s("File not found"));
            return apiPreviewLink(c, s("/api/v1/downloads/%1/preview").arg(hash));
        };
        add(op);
    }
    {
        Operation op = make("hoster.preview", Method::Get, "/api/v1/hoster/{id}/preview",
                            "Streams", "Byte-range stream of a hoster download",
                            "For media players. Authenticated by ?token=, the stream token. Video "
                            "and audio files only, not archives (406). A range not yet on disk "
                            "waits up to 60 seconds, \"Enable seeking in downloads\" on or off; "
                            "ed3k peers of a file with a known root fetch it first, the hoster's "
                            "own stream stays in file order.");
        op.flags = ReadOnly | RawStream;
        op.params = {pathStr(s("id"), s("Hoster item id.")),
                     queryStr(s("token"), s("Stream token.")).req()};
        add(op);
    }
    {
        Operation op = make("hoster.previewLink", Method::Get, "/api/v1/hoster/{id}/preview-link",
                            "Streams", "Player link for a hoster download",
                            "A URL of GET /hoster/{id}/preview with a new stream token, as "
                            "downloads.previewLink.");
        op.flags = ReadOnly;
        op.mcpTool = s("hoster_preview_link");
        op.params = {pathStr(s("id"), s("Hoster item id."))};
        op.handler = [this](const Call& c) {
            const QString id = c.str(L("id"));
            const UsenetStreamSource src = m_hosterStreamResolver ? m_hosterStreamResolver(id, 0, false)
                                                                  : UsenetStreamSource{};
            if (!src.found)
                return error(404, s("File not found"));
            if (!src.notSeekableReason.isEmpty())
                return error(406, src.notSeekableReason);
            return apiPreviewLink(c, s("/api/v1/hoster/%1/preview")
                                         .arg(QString::fromLatin1(QUrl::toPercentEncoding(id))));
        };
        add(op);
    }
    {
        Operation op = make("incoming.list", Method::Get, "/api/v1/incoming", "Streams",
                            "Browse the incoming folder (HTML)",
                            "Authenticated by ?token=, the stream token.");
        op.flags = ReadOnly | RawStream;
        op.params = {queryStr(s("token"), s("Stream token.")).req(),
                     queryStr(s("path"), s("Folder relative to the incoming directory."))};
        add(op);
    }
}

// ---------------------------------------------------------------------------
// Usenet
// ---------------------------------------------------------------------------

void WebServer::addUsenetOperations()
{
    const auto add = [this](Operation op) { m_api.add(std::move(op)); };
    const auto idParam = [] { return pathStr(s("id"), s("Queue item id.")); };

    {
        Operation op = make("usenet.stats", Method::Get, "/api/v1/usenet/stats", "Usenet",
                            "Usenet queue totals");
        op.flags = ReadOnly;
        op.handler = [this](const Call&) { return toResult(handleRestUsenetStats()); };
        add(op);
    }
    {
        Operation op = make("usenet.clearCompleted", Method::Post, "/api/v1/usenet/clear-completed",
                            "Usenet", "Remove completed Usenet downloads from the list",
                            "Only the list entries go; the finished files stay where they are.");
        op.mcpTool = s("usenet_clear_completed");
        op.handler = [this](const Call&) {
            if (!usenetAvailable())
                return unavailable("Usenet engine");
            return ok(QJsonObject{{s("removed"), m_usenetBackend->clearCompleted()}});
        };
        add(op);
    }
    {
        Operation op = make("usenet.inspect", Method::Post, "/api/v1/usenet/inspect", "Usenet",
                            "List the files of an .nzb without adding it",
                            "Post the .nzb as the request body. Each file has index, name, size, "
                            "isPar2 and setKey (the volumes of one archive set share it). To "
                            "download only some, add the NZB paused, PATCH skipFiles with the "
                            "indices, then resume.");
        op.flags = ReadOnly | RawBody;
        op.params = {queryStr(s("name"), s("File name of the NZB; default: taken from it.")).range(0, 255)};
        op.handler = [this](const Call& c) {
            if (!usenetAvailable())
                return unavailable("Usenet engine");
            if (!c.request || c.request->body().isEmpty())
                return error(400, s("Post the .nzb as the request body"));
            // RawBody: the query string is ours to read
            const QString name = QUrlQuery(c.request->query()).queryItemValue(s("name"), QUrl::FullyDecoded);
            QString why;
            const QCborMap inspected = m_usenetBackend->inspectNzb(c.request->body(), name, why);
            if (inspected.isEmpty())
                return error(400, why.isEmpty() ? s("Not a readable NZB") : why);
            return ok(inspected.toJsonObject());
        };
        add(op);
    }
    {
        Operation op = make("usenet.pauseAll", Method::Post, "/api/v1/usenet/pause", "Usenet",
                            "Pause the Usenet engine");
        op.handler = [this](const Call&) { return toResult(handleUsenetEngineOp(true)); };
        add(op);
    }
    {
        Operation op = make("usenet.resumeAll", Method::Post, "/api/v1/usenet/resume", "Usenet",
                            "Resume the Usenet engine");
        op.handler = [this](const Call&) { return toResult(handleUsenetEngineOp(false)); };
        add(op);
    }
    {
        Operation op = make("usenet.categoryAction", Method::Post,
                            "/api/v1/usenet/categories/{category}/{action}", "Usenet",
                            "Pause, resume or cancel every release of a category");
        op.params = {
            pathInt(s("category"), s("Category index.")).atLeast(0),
            pathStr(s("action"), s("What to do.")).oneOf({s("pause"), s("resume"), s("cancel")}),
        };
        op.handler = [this](const Call& c) {
            return toResult(handleRestUsenetCategoryOp(QString::number(c.integer(L("category"))),
                                                       c.str(L("action"))));
        };
        add(op);
    }
    {
        Operation op = make("usenet.list", Method::Get, "/api/v1/usenet", "Usenet",
                            "List Usenet downloads",
                            "One row per release, with progress, speed and post-processing "
                            "state; remaining: bytes left, remainingTime: seconds at the "
                            "current speed (-1 = unknown).");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("usenet_list");
        op.params = {queryParam(), stateParam(),
                     queryInt(s("category"), s("Only this category; 0 = all.")).atLeast(0).def(0)};
        op.handler = [this](const Call& c) {
            const Result rows = toResult(handleRestUsenetList(static_cast<int>(c.integer(L("category")))));
            if (!rows.ok())
                return rows;
            const RowFilter filter(c, /*withCategory*/ false);
            QJsonArray kept;
            for (const QJsonValue& v : rows.body.toArray()) {
                // UsenetItemStatus: 2 paused, 3 complete, 4 failed
                const int status = v[L("status")].toInt();
                if (filter.matches({v[L("name")].toString(), 0, v[L("speed")].toInteger(), status == 2, status == 3,
                                    status == 4}))
                    kept.append(v);
            }
            return pageOf(c, kept);
        };
        add(op);
    }
    {
        Operation op = make("usenet.add", Method::Post, "/api/v1/usenet", "Usenet",
                            "Add a Usenet download",
                            "Either post the .nzb file itself as the request body (options in "
                            "the query string), or a JSON object with the URL of one. 409 asks "
                            "a question — already downloaded — that \"force\" answers.");
        op.flags = RawBody;
        op.mcpTool = s("usenet_add_url");
        op.params = {
            bodyStr(s("url"), s("http(s) URL of an .nzb file.")).range(0, 4096),
            bodyStr(s("name"), s("Release name; default: taken from the NZB.")).range(0, 255),
            bodyBool(s("force"), s("Add even though it was downloaded before.")),
            bodyStr(s("password"), s("Archive password.")).range(0, 255),
            bodyBool(s("paused"), s("Add paused.")),
            bodyInt(s("category"), s("Category index.")).atLeast(0),
            bodyInt(s("priority"), s("-2 (lowest) to 2 (highest).")).range(-2, 2),
        };
        op.asyncHandler = [this](const Call& c) -> QFuture<Result> {
            if (c.request)
                return toResult(handleUsenetAdd(*c.request, /*restApi*/ true));
            // An MCP tool call: a URL and nothing else.
            if (c.str(L("url")).isEmpty())
                return Registry::finished(error(400, s("Missing 'url'")));
            UsenetWebAddOptions options;
            options.force = c.flag(L("force"));
            options.password = c.str(L("password"));
            options.paused = c.flag(L("paused"));
            return toResult(usenetAddResolved(
                c.str(L("url")), c.str(L("name")), options,
                c.has(L("category")) ? QString::number(c.integer(L("category"))) : QString(),
                c.has(L("priority")) ? QString::number(c.integer(L("priority"))) : QString(), {}));
        };
        add(op);
    }
    {
        Operation op = make("usenet.get", Method::Get, "/api/v1/usenet/{id}", "Usenet",
                            "One Usenet download in full");
        op.flags = ReadOnly;
        op.mcpTool = s("usenet_get");
        op.params = {idParam()};
        op.handler = [this](const Call& c) { return toResult(handleRestUsenetItem(c.str(L("id")))); };
        add(op);
    }
    {
        Operation op = make("usenet.edit", Method::Patch, "/api/v1/usenet/{id}", "Usenet",
                            "Change a Usenet download",
                            "All fields are checked before any is applied.");
        op.mcpTool = s("usenet_edit");
        op.params = {
            idParam(),
            bodyInt(s("priority"), s("-2 (lowest) to 2 (highest).")).range(-2, 2),
            bodyInt(s("category"), s("Category index.")).atLeast(0),
            bodyStr(s("password"), s("Archive password.")).range(0, 255),
            bodyArray(s("skipFiles"), s("File indices not to download.")).of(ParamType::Integer),
            bodyArray(s("unskipFiles"), s("File indices to download after all.")).of(ParamType::Integer),
        };
        op.handler = [this](const Call& c) {
            QJsonObject body = c.args;
            body.remove(L("id"));
            return toResult(handleRestUsenetPatch(c.str(L("id")), body));
        };
        add(op);
    }
    {
        Operation op = make("usenet.remove", Method::Delete, "/api/v1/usenet/{id}", "Usenet",
                            "Remove a Usenet download",
                            "With deleteFiles the downloaded data goes too.");
        op.flags = Destructive;
        op.mcpTool = s("usenet_remove");
        op.params = {idParam(),
                     queryBool(s("deleteFiles"), s("Also delete what was downloaded.")).def(false)};
        op.handler = [this](const Call& c) {
            return toResult(handleRestUsenetDelete(c.str(L("id")), c.flag(L("deleteFiles"))));
        };
        add(op);
    }
    {
        Operation op = make("usenet.entries", Method::Get, "/api/v1/usenet/{id}/{fileIndex}/entries",
                            "Usenet", "Files inside an archive of a release");
        op.flags = ReadOnly;
        op.params = {idParam(), pathInt(s("fileIndex"), s("Index of the file in the NZB.")).atLeast(0)};
        op.handler = [this](const Call& c) {
            return toResult(handleRestUsenetEntries(c.str(L("id")),
                                                    QString::number(c.integer(L("fileIndex")))));
        };
        add(op);
    }
    {
        Operation op = make("usenet.itemAction", Method::Post, "/api/v1/usenet/{id}/{action}",
                            "Usenet", "Pause, resume or health-check a Usenet download");
        op.mcpTool = s("usenet_item_action");
        op.params = {idParam(),
                     pathStr(s("action"), s("What to do."))
                         .oneOf({s("pause"), s("resume"), s("check")})};
        op.handler = [this](const Call& c) {
            return toResult(handleRestUsenetItemOp(c.str(L("id")), c.str(L("action"))));
        };
        add(op);
    }
    {
        Operation op = make("usenet.preview", Method::Get, "/api/v1/usenet/{id}/{fileIndex}/preview",
                            "Streams", "Byte-range stream of a Usenet file",
                            "Authenticated by ?token=, the stream token. A range not yet on disk "
                            "waits up to 15 seconds and its articles are fetched first, \"Enable "
                            "seeking in downloads\" on or off.");
        op.flags = ReadOnly | RawStream;
        op.params = {idParam(), pathInt(s("fileIndex"), s("Index of the file in the NZB.")).atLeast(0),
                     queryStr(s("token"), s("Stream token.")).req()};
        add(op);
    }
    {
        Operation op = make("usenet.previewLink", Method::Get,
                            "/api/v1/usenet/{id}/{fileIndex}/preview-link", "Streams",
                            "Player link for a Usenet file",
                            "A URL of GET /usenet/{id}/{fileIndex}/preview with a new stream "
                            "token, as downloads.previewLink.");
        op.flags = ReadOnly;
        op.mcpTool = s("usenet_preview_link");
        op.params = {idParam(), pathInt(s("fileIndex"), s("Index of the file in the NZB.")).atLeast(0)};
        op.handler = [this](const Call& c) {
            const QString id = c.str(L("id"));
            if (const Result item = toResult(handleRestUsenetItem(id)); !item.ok())
                return item;
            return apiPreviewLink(c, s("/api/v1/usenet/%1/%2/preview")
                                         .arg(QString::fromLatin1(QUrl::toPercentEncoding(id)),
                                              argStr(c.integer(L("fileIndex")))));
        };
        add(op);
    }
}

// ---------------------------------------------------------------------------
// HTTP plumbing
// ---------------------------------------------------------------------------

void WebServer::registerApiRoutes()
{
    // Literal paths before the ones with parameters, so "stats" is never taken for an id.
    QList<const Operation*> ordered;
    for (const Operation& op : m_api.operations()) {
        if (!op.is(RawStream))
            ordered.append(&op);
    }
    std::ranges::stable_sort(ordered, {}, [](const Operation* op) {
        return Registry::pathParamNames(op->path).size();
    });

    static const QRegularExpression placeholder(QStringLiteral("\\{[^}]+\\}"));
    for (const Operation* op : std::as_const(ordered)) {
        QString route = op->path;
        route.replace(placeholder, QStringLiteral("<arg>"));
        const auto method = op->method == Method::Get ? QHttpServerRequest::Method::Get
                          : op->method == Method::Post ? QHttpServerRequest::Method::Post
                          : op->method == Method::Put ? QHttpServerRequest::Method::Put
                          : op->method == Method::Patch ? QHttpServerRequest::Method::Patch
                                                        : QHttpServerRequest::Method::Delete;

        switch (Registry::pathParamNames(op->path).size()) {
        case 0:
            m_server->route(route, method, [this, op](const QHttpServerRequest& req) {
                return runOperation(*op, {}, req);
            });
            break;
        case 1:
            m_server->route(route, method,
                [this, op](const QString& a, const QHttpServerRequest& req) {
                    return runOperation(*op, {a}, req);
                });
            break;
        case 2:
            m_server->route(route, method,
                [this, op](const QString& a, const QString& b, const QHttpServerRequest& req) {
                    return runOperation(*op, {a, b}, req);
                });
            break;
        default:
            logError(QStringLiteral("WebServer: route %1 has too many path parameters").arg(op->path));
            break;
        }
    }

    // Anything else under /api/v1: the same error envelope, not Qt's bare 404.
    m_server->setMissingHandler(this, [](const QHttpServerRequest& req,
                                         QHttpServerResponder& responder) {
        if (req.url().path().startsWith(QLatin1StringView("/api/v1/"))) {
            responder.sendResponse(toResponse(error(404,
                QStringLiteral("No such route: %1. GET /api/v1/openapi.json lists them.")
                    .arg(req.url().path()))));
            return;
        }
        responder.sendResponse(QHttpServerResponse(QHttpServerResponse::StatusCode::NotFound));
    });
}

QFuture<QHttpServerResponse> WebServer::runOperation(const Operation& op,
                                                     const QStringList& pathValues,
                                                     const QHttpServerRequest& req)
{
    const auto finished = [](QHttpServerResponse&& response) {
        QPromise<QHttpServerResponse> promise;
        QFuture<QHttpServerResponse> future = promise.future();
        promise.start();
        promise.addResult(std::move(response));
        promise.finish();
        return future;
    };

    if (!op.is(NoAuth)) {
        if (auto auth = checkAuth(req); !auth.ok)
            return finished(std::move(auth.response));
    }

    // Path values arrive percent-decoded already.
    const Registry::Parsed parsed = m_api.parseHttp(op, pathValues, QUrlQuery(req.query()),
                                                    op.is(RawBody) ? QByteArray() : req.body());
    if (!parsed.ok)
        return finished(toResponse(parsed.failure));

    Call call;
    call.args = parsed.args;
    call.request = &req;

    if (!op.asyncHandler)
        return finished(toResponse(op.handler ? op.handler(call)
                                              : error(501, QStringLiteral("Not implemented"))));

    return op.asyncHandler(call).then(this, [](const Result& result) {
        return toResponse(result);
    });
}

QHttpServerResponse WebServer::toResponse(const Result& result)
{
    const auto status = static_cast<QHttpServerResponse::StatusCode>(result.status);
    QHttpServerResponse response = result.body.isArray()
        ? QHttpServerResponse(result.body.toArray(), status)
        : QHttpServerResponse(result.body.toObject(), status);
    QHttpHeaders headers = response.headers();
    headers.append(QByteArrayLiteral("X-Contract-Version"), QByteArray::number(kContractVersion));
    response.setHeaders(std::move(headers));
    return response;
}

Result WebServer::toResult(const QHttpServerResponse& response)
{
    const QJsonDocument doc = QJsonDocument::fromJson(response.data());
    Result result;
    result.status = static_cast<int>(response.statusCode());
    result.body = doc.isArray() ? QJsonValue(doc.array()) : QJsonValue(doc.object());
    return result;
}

QFuture<Result> WebServer::toResult(QFuture<QHttpServerResponse> response)
{
    return response.then(this, [](const QHttpServerResponse& r) { return toResult(r); });
}

// ---------------------------------------------------------------------------
// Handlers too long for the table
// ---------------------------------------------------------------------------

Result WebServer::apiSnapshot()
{
    QJsonObject out{
        {s("version"), QString(kAppVersion)},
        {s("uptimeSeconds"), m_statistics ? static_cast<qint64>(m_statistics->uptimeSecs()) : qint64(0)},
        {s("netBlocked"), !BindAddress::outboundAllowed()},
        {s("netBlockReason"), BindAddress::current().reason},
        {s("offline"), theApp.connectionOffline},
    };

    QJsonObject ed2k{{s("connected"), false}, {s("connecting"), false}};
    if (m_serverConnect) {
        ed2k[s("connected")] = m_serverConnect->isConnected();
        ed2k[s("connecting")] = m_serverConnect->isConnecting();
        ed2k[s("lowID")] = m_serverConnect->isConnected() && m_serverConnect->isLowID();
        if (const auto* server = m_serverConnect->currentServer())
            ed2k[s("server")] = QStringLiteral("%1:%2").arg(argStr(server->address()), argStr(server->port()));
    }
    out[s("ed2k")] = ed2k;

    auto* kad = kad::Kademlia::instance();
    out[s("kad")] = QJsonObject{
        {s("running"), kad && kad->isRunning()},
        {s("connected"), kad && kad->isConnected()},
        {s("firewalled"), kad && kad->isFirewalled()},
    };

    if (m_statistics) {
        out[s("rates")] = QJsonObject{
            {s("downKiBps"), static_cast<double>(m_statistics->rateDown())},
            {s("upKiBps"), static_cast<double>(m_statistics->rateUp())},
        };
    }

    if (m_downloadQueue) {
        int transferring = 0, paused = 0, completed = 0;
        for (const PartFile* file : m_downloadQueue->files()) {
            if (file->status() == PartFileStatus::Complete)
                ++completed;
            else if (file->isPaused() || file->isStopped())
                ++paused;
            else if (file->transferringSrcCount() > 0)
                ++transferring;
        }
        out[s("downloads")] = QJsonObject{
            {s("total"), static_cast<qint64>(m_downloadQueue->files().size())},
            {s("transferring"), transferring},
            {s("paused"), paused},
            {s("completed"), completed},
        };
    }
    if (m_uploadQueue) {
        out[s("uploads")] = QJsonObject{
            {s("active"), m_uploadQueue->uploadQueueLength()},
            {s("waiting"), m_uploadQueue->waitingUserCount()},
        };
    }
    if (m_sharedFiles)
        out[s("sharedFiles")] = m_sharedFiles->getCount();
    if (m_serverList)
        out[s("servers")] = static_cast<qint64>(m_serverList->servers().size());
    if (usenetAvailable())
        out[s("usenet")] = usenetStatsJson(usenetRows());
    return ok(out);
}

Result WebServer::apiNetwork() const
{
    QJsonObject info = ops::networkInfo().toJsonObject();
    info.insert(s("configuredBind"), m_preferences ? m_preferences->bindAddress() : QString());
    info.insert(s("web"), QJsonObject{
        {s("port"), port()},
        {s("https"), isHttps()},
        {s("webUi"), m_config.webUiEnabled},
        {s("restApi"), m_config.restApiEnabled},
        {s("mcp"), m_config.mcpEnabled},
        {s("sessions"), sessionCount()},
    });
    return ok(info);
}

Result WebServer::apiLogs(const Call& call) const
{
    if (!m_apiBackend)
        return unavailable("Log");

    const int minRank = severityRank(call.str(L("level")));
    const QList<ApiBackend::LogRecord> records = m_apiBackend->logs(call.integer(L("since")));

    QJsonArray items;
    qint64 lastId = call.integer(L("since"));
    for (const ApiBackend::LogRecord& record : records) {
        lastId = std::max(lastId, record.id);
        const QString severity = severityName(record.severity);
        if (severityRank(severity) < minRank)
            continue;
        items.append(QJsonObject{
            {s("id"), record.id},
            {s("timestamp"), record.timestamp},
            {s("severity"), severity},
            {s("category"), record.category},
            {s("message"), record.message},
        });
    }
    // The newest ones, still oldest first.
    const qsizetype limit = call.limit();
    while (items.size() > limit)
        items.removeFirst();
    return ok(QJsonObject{{s("items"), items}, {s("lastId"), lastId}});
}

Result WebServer::apiDiagnostics()
{
    QJsonObject out{
        {s("version"), QString(kAppVersion)},
        {s("contractVersion"), kContractVersion},
        {s("qtVersion"), QString::fromLatin1(qVersion())},
        {s("os"), QSysInfo::prettyProductName()},
        {s("network"), apiNetwork().body},
        {s("snapshot"), apiSnapshot().body},
    };
    if (m_apiBackend) {
        QJsonArray problems;
        for (const ApiBackend::LogRecord& record : m_apiBackend->logs(0)) {
            if (record.severity != QtWarningMsg && record.severity != QtCriticalMsg
                && record.severity != QtFatalMsg)
                continue;
            problems.append(QJsonObject{
                {s("timestamp"), record.timestamp},
                {s("severity"), severityName(record.severity)},
                {s("message"), record.message},
            });
        }
        while (problems.size() > 50)
            problems.removeFirst();
        out[s("recentProblems")] = problems;
    }
    return ok(out);
}

Result WebServer::apiSearchStart(const Call& call)
{
    if (!m_searchList)
        return unavailable("Search list");

    const QString expression = call.str(L("expression"));
    SearchParams params;
    params.expression = expression;
    params.keyword = expression;
    params.searchTitle = expression;

    const auto number = [&call](L key) {
        const double v = call.args.value(key).toDouble();
        return v > 0 ? static_cast<uint64>(v) : uint64{0};
    };
    params.fileType        = call.str(L("fileType"));
    params.extension       = call.str(L("extension"));
    params.codec           = call.str(L("codec"));
    params.title           = call.str(L("title"));
    params.album           = call.str(L("album"));
    params.artist          = call.str(L("artist"));
    params.minSize         = number(L("minSize"));
    params.maxSize         = number(L("maxSize"));
    params.availability    = static_cast<uint32>(number(L("availability")));
    params.completeSources = static_cast<uint32>(number(L("completeSources")));
    params.minBitrate      = static_cast<uint32>(number(L("minBitrate")));
    params.minLength       = static_cast<uint32>(number(L("minLength")));

    const QString type = call.str(L("type"));
    params.type = type == L("kad") ? SearchType::Kademlia
                : type == L("ed3k") ? SearchType::Ed3k
                : type == L("ed3kLive") ? SearchType::Ed3kLive   // channel files (live.md §1.2)
                : type == L("usenetServer") ? SearchType::MetaUsenet
                : type == L("torrentServer") ? SearchType::MetaTorrent
                : type == L("webServer") ? SearchType::MetaWeb
                : type == L("ed2kGlobal") ? SearchType::Ed2kGlobal
                : type == L("ed2kServer") ? SearchType::Ed2kServer
                : type == L("allNetworks") ? SearchType::AllNetworks
                                          : SearchType::Automatic;

    params.ed3kIndexOnly = isEd3kSearchType(params.type) && call.flag(L("indexOnly"));

    if (params.type == SearchType::AllNetworks && !call.args.contains(L("alsoAsk"))) {
        params.blendMeta = kBlendMetaUsenet | kBlendMetaTorrent | kBlendMetaWeb;
    } else if (canBlendMetaSearch(params.type)) {
        for (const QJsonValue& v : call.args.value(L("alsoAsk")).toArray()) {
            const QString network = v.toString();
            const uint8 bit = network == L("usenet") ? kBlendMetaUsenet
                            : network == L("torrent") ? kBlendMetaTorrent
                            : network == L("web") ? kBlendMetaWeb : uint8{0};
            if (bit == 0)
                return error(400, s("alsoAsk takes usenet, torrent and web"));
            params.blendMeta |= bit;
        }
    }

    // The same entry point the GUI uses, so a search here really goes out.
    const SearchStartResult outcome = startSearch(*m_searchList, params);
    if (!outcome.ok)
        return error(409, outcome.error);

    // "automatic" is resolved once the search is sent; until then it is what was asked.
    QJsonObject result{
        {s("searchID"), static_cast<qint64>(outcome.searchID)},
        {s("type"), searchTypeName(outcome.type)},
        {s("state"), searchRunStateName(outcome.state)},
    };
    if (!outcome.started) {
        // Not sent yet: it goes out by itself once the network is there and the
        // search before it is done. 202 — taken, not done.
        result.insert(s("reason"), outcome.reason);
        return accepted(result);
    }
    return ok(result);
}

Result WebServer::apiSearchResults(const Call& call) const
{
    if (!m_searchList)
        return unavailable("Search list");

    const auto searchID = static_cast<uint32>(call.integer(L("searchID")));
    // rows blended into an eD2K / Kad search show only when asked for
    const auto status = m_searchList->queue().status(searchID);
    const bool keepMeta = call.flag(L("withMeta")) || (status && listsMetaRows(status->type));
    std::vector<const SearchFile*> files;
    qint64 hidden = 0;
    if (!m_searchList->forEachResult(searchID, [&files, &hidden, keepMeta](const SearchFile* file) {
            if (keepMeta || !file->isMetaResult())
                files.push_back(file);
            else
                ++hidden;
        }))
        return error(404, s("Search not found"));

    std::ranges::stable_sort(files, std::greater{}, [](const SearchFile* file) {
        return file->sourceCount();
    });

    Result result = page(call, static_cast<qsizetype>(files.size()), [&files](qsizetype i) {
        return QJsonValue(toJson(*files[static_cast<size_t>(i)]));
    });
    QJsonObject body = result.body.toObject();
    body.insert(s("searchID"), static_cast<qint64>(searchID));
    body.insert(s("foundFiles"),
                std::max<qint64>(0, static_cast<qint64>(m_searchList->foundFiles(searchID)) - hidden));
    body.insert(s("foundSources"), static_cast<qint64>(m_searchList->foundSources(searchID)));
    // Whether there is more to wait for: queued / running / finished / failed.
    if (status) {
        body.insert(s("state"), searchRunStateName(status->state));
        if (!status->reason.isEmpty())
            body.insert(s("reason"), status->reason);
        if (!status->error.isEmpty())
            body.insert(s("error"), status->error);
        // a further page the server holds: POST /search/{id}/more
        body.insert(s("hasMore"), status->hasMore);
    }
    result.body = body;
    return result;
}

QFuture<Result> WebServer::apiSearchDownload(const Call& c)
{
    if (!m_searchList)
        return Registry::finished(unavailable("Search list"));
    const QString hash = c.str(L("hash"));
    const auto searchID = static_cast<uint32>(c.integer(L("searchID")));
    std::array<uint8, 16> raw{};
    if (decodeBase16(hash, raw.data(), 16) != 16)
        return Registry::finished(error(400, s("Invalid hash")));
    const SearchFile* result = m_searchList->searchFileByHash(raw.data(), searchID);
    if (!result)
        return Registry::finished(error(404, s("No such result in this search")));
    const auto status = m_searchList->queue().status(searchID);
    const std::optional<bool> paused = c.has(L("paused")) ? std::optional<bool>(c.flag(L("paused"))) : std::nullopt;

    if (result->isEd3kResult()) {
        if (!m_ed3kBackend || !m_ed3kBackend->available())
            return Registry::finished(error(503, s("ed3k is not available")));
        const QString root = QString::fromLatin1(result->ed3kRoot().toHex());
        const Ed3kWebBackend::AddResult r = m_ed3kBackend->add(
            root, static_cast<qint64>(result->fileSize()), result->fileName(), int(c.integer(L("category"))),
            paused.value_or(thePrefs.addNewFilesPaused()));
        if (r.root.isEmpty())
            return Registry::finished(error(409, r.error.isEmpty() ? s("Not added") : r.error));
        return Registry::finished(ok(QJsonObject{{s("hash"), hash}, {s("ed3kRoot"), r.root}, {s("added"), true}}));
    }

    if (result->isMetaResult()) {
        // rows blended into an eD2K / Kad search: only when the caller asked to see them
        if (!c.flag(L("withMeta")) && (!status || !listsMetaRows(status->type)))
            return Registry::finished(error(404, s("No such result in this search")));
        if (!m_metaGrabBackend)
            return Registry::finished(error(503, s("Grabbing releases is not available")));
        const qint64 category = c.integer(L("category"));
        if (category >= qint64(thePrefs.categoryCount()))
            return Registry::finished(error(400, s("Unknown category")));
        auto promise = std::make_shared<QPromise<Result>>();
        promise->start();
        QFuture<Result> future = promise->future();
        const QString name = result->fileName();
        m_metaGrabBackend->grab(searchID, {raw}, int(category), [promise, hash, name](bool done, const QString& message) {
            promise->addResult(done ? ok(QJsonObject{{s("hash"), hash}, {s("fileName"), name}, {s("grabbed"), true}})
                                    : error(409, message.isEmpty() ? s("Could not be grabbed") : message));
            promise->finish();
        });
        return future;
    }

    const ops::AddOutcome out = ops::addDownloadFromSearch(
        hash, result->fileName(), static_cast<uint64>(result->fileSize()), {},
        c.integer(L("category")), searchID, paused);
    if (!out.status.ok())
        return Registry::finished(error(out.status.code, out.status.message));
    return Registry::finished(ok(QJsonObject{{s("hash"), hash},
                                             {s("added"), out.added},
                                             {s("alreadyQueued"), !out.added}}));
}

Result WebServer::apiSearchList(const Call& call) const
{
    if (!m_searchList)
        return unavailable("Search list");

    const std::vector<uint32> ids = m_searchList->searchIDs();
    const auto searches = static_cast<qsizetype>(ids.size());
    const auto peers = m_searchList->clientLists();   // after the searches, so their places stay
    return page(call, searches + static_cast<qsizetype>(peers.size()), [this, &ids, &peers, searches](qsizetype i) {
        if (i >= searches) {
            const auto& [peerID, title] = peers[static_cast<size_t>(i - searches)];
            return QJsonValue(QJsonObject{
                {s("searchID"), static_cast<qint64>(peerID)},
                {s("resultCount"), static_cast<qint64>(m_searchList->resultCount(peerID))},
                {s("type"), s("client")},
                {s("title"), title}});
        }
        const uint32 id = ids[static_cast<size_t>(i)];
        QJsonObject row{
            {s("searchID"), static_cast<qint64>(id)},
            {s("resultCount"), static_cast<qint64>(m_searchList->resultCount(id))},
        };
        if (const auto status = m_searchList->queue().status(id)) {
            row.insert(s("state"), searchRunStateName(status->state));
            row.insert(s("type"), searchTypeName(status->type));
            row.insert(s("hasMore"), status->hasMore);
            if (!status->primaryKeyword.isEmpty())
                row.insert(s("keyword"), status->primaryKeyword);
        }
        return QJsonValue(row);
    });
}

Result WebServer::apiCategoryEdit(const Call& call, int mode)
{
    if (!m_apiBackend)
        return unavailable("Categories");

    // The store takes the whole list; `oldIndex` tells it which entry is which, so
    // the downloads of a moved or removed category are renumbered with it.
    QJsonArray list;
    const QJsonArray current = m_apiBackend->categories();
    for (qsizetype i = 0; i < current.size(); ++i) {
        QJsonObject entry = current.at(i).toObject();
        entry.insert(s("oldIndex"), i);
        entry.remove(L("resolvedIncoming"));
        list.append(entry);
    }

    const auto applyFields = [&call](QJsonObject& entry) {
        for (const L key : {L("title"), L("incoming"), L("comment"), L("autocat"), L("prio")}) {
            if (call.has(key))
                entry.insert(key, call.args.value(key));
        }
    };

    const qsizetype index = call.integer(L("index"), -1);
    if (mode != 0 && (index < 1 || index >= list.size()))
        return error(404, s("Category not found"));

    if (mode == 0) {
        QJsonObject entry;
        applyFields(entry);
        list.append(entry);
    } else if (mode == 1) {
        QJsonObject entry = list.at(index).toObject();
        const QJsonObject untouched = entry;
        applyFields(entry);
        if (entry == untouched)
            return error(400, s("Nothing to change"));
        list[index] = entry;
    } else {
        list.removeAt(index);
    }

    if (const ops::Status st = m_apiBackend->setCategories(list); !st.ok())
        return error(st.code, st.message);
    return ok(QJsonObject{{s("items"), m_apiBackend->categories()}});
}

Result WebServer::apiPreviewLink(const Call& call, const QString& streamPath)
{
    using namespace std::chrono_literals;
    const QString token = m_streamTokens.mint(s("api"), 6h);
    const QString path = streamPath + s("?token=") + token;
    QJsonObject body{{s("path"), path}, {s("token"), token}};
    // absolute when asked over HTTP (scheme and Host of the request); MCP gets the path only
    if (call.request) {
        QUrl url = call.request->url();
        url.setPath(streamPath, QUrl::StrictMode);
        url.setQuery(s("token=") + token);
        url.setFragment({});
        url.setUserInfo({});
        body.insert(s("url"), url.toString(QUrl::FullyEncoded));
    }
    return ok(body);
}

void WebServer::saveFriends() const
{
    if (!m_friendList || !m_preferences)
        return;
    if (const QString dir = m_preferences->configDir(); !dir.isEmpty())
        m_friendList->save(dir);
}

} // namespace eMule
