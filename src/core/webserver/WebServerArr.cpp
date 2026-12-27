#include "pch.h"
/// @file WebServerArr.cpp
/// @brief Sonarr/Radarr bridge: a qBittorrent Web API v2 subset (/api/v2) over the
///        eD2K download queue and the real torrents (TorrentWebBackend), and a Torznab
///        indexer (/torznab/api) over eD2K/Kad searches plus the synthetic feed
///        (ArrSearchBridge).
///
/// Arr setup: download client "qBittorrent", host/port of this web server, any user
/// name, password = the REST API key. Indexer "Torznab", URL http://host:port/torznab,
/// API key = the same key. An eD2K file poses as a torrent whose info hash is the
/// MD4 plus eight zeros (ArrCompat.h); a real torrent is itself, its v1 hash (v2 cut
/// to 40 hex) as qBittorrent shows it. Both share the download categories.

#include "webserver/WebServer.h"

#include "app/AppContext.h"
#include "app/CoreOps.h"
#include "crypto/SecretCompare.h"
#include "files/PartFile.h"
#include "prefs/Preferences.h"
#include "transfer/DownloadQueue.h"
#include "utils/ShareRatio.h"
#include "webserver/ApiBackend.h"
#include "webserver/ApiOpBuilder.h"
#include "webserver/ArrCompat.h"
#include "webserver/ArrSearchBridge.h"
#include "webserver/FormParts.h"
#include "webserver/WebSessionManager.h"
#include "utils/Log.h"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHash>
#include <QHttpServer>
#include <QHttpServerRequest>
#include <QHttpServerResponse>
#include <QCborArray>
#include <QCborMap>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPromise>
#include <QRandomGenerator>
#include <QSet>
#include <QUrlQuery>

#include <memory>

namespace eMule {

using api::build::s;

namespace {

using L = QLatin1StringView;

/// What Arr is told it talks to: qBittorrent 4.6, Web API 2.9
constexpr auto kQBitVersion = "v4.6.7";
constexpr auto kQBitApiVersion = "2.9.3";
constexpr qint64 kQBitSessionIdleMs = 60LL * 60 * 1000;
constexpr int kQBitMaxSessions = 64;
/// qBittorrent's "infinite" ETA
constexpr qint64 kEtaInfinite = 8640000;

[[nodiscard]] QHttpServerResponse text(const QByteArray& body,
                                       QHttpServerResponse::StatusCode code = QHttpServerResponse::StatusCode::Ok)
{
    return QHttpServerResponse(QByteArrayLiteral("text/plain; charset=UTF-8"), body, code);
}

[[nodiscard]] QHttpServerResponse json(const QJsonDocument& doc)
{
    return QHttpServerResponse(QByteArrayLiteral("application/json"), doc.toJson(QJsonDocument::Compact));
}

[[nodiscard]] QHttpServerResponse xml(const QByteArray& body, const QByteArray& type = "application/xml")
{
    return QHttpServerResponse(type + "; charset=UTF-8", body);
}

[[nodiscard]] QHttpServerResponse forbidden()
{
    return text(QByteArrayLiteral("Forbidden"), QHttpServerResponse::StatusCode::Forbidden);
}

[[nodiscard]] QByteArray cookieValue(const QHttpServerRequest& req, QByteArrayView name)
{
    const QByteArray header = req.headers().combinedValue(QByteArrayLiteral("Cookie"));
    for (const QByteArray& part : header.split(';')) {
        const QByteArray kv = part.trimmed();
        if (kv.startsWith(name) && kv.size() > name.size() && kv.at(name.size()) == '=')
            return kv.mid(name.size() + 1);
    }
    return {};
}

/// The URL's query; '+' is a space (form encoding, Prowlarr), a real '+' comes as %2B.
[[nodiscard]] QUrlQuery urlArgs(const QHttpServerRequest& req)
{
    return QUrlQuery(req.url().query(QUrl::FullyEncoded).replace(u'+', QStringLiteral("%20")));
}

/// Query string for GET, form body (urlencoded or multipart text fields) for POST.
[[nodiscard]] QUrlQuery requestArgs(const QHttpServerRequest& req)
{
    QUrlQuery args = urlArgs(req);
    if (req.method() != QHttpServerRequest::Method::Post)
        return args;
    const QList<FormPart> parts =
        multipartParts(req.headers().combinedValue(QByteArrayLiteral("Content-Type")), req.body());
    if (parts.isEmpty()) {
        const QUrlQuery form = urlencodedForm(req.body());
        for (const auto& [k, v] : form.queryItems(QUrl::FullyEncoded))
            args.addQueryItem(k, v);
        return args;
    }
    for (const FormPart& part : parts) {
        if (part.fileName)   // a .torrent upload: torrentUploads()
            continue;
        args.addQueryItem(QString::fromLatin1(QUrl::toPercentEncoding(part.name)),
                          QString::fromLatin1(QUrl::toPercentEncoding(QString::fromUtf8(part.data))));
    }
    return args;
}

/// The .torrent files of a multipart torrents/add (Sonarr fetches them itself).
[[nodiscard]] QList<QByteArray> torrentUploads(const QHttpServerRequest& req)
{
    QList<QByteArray> out;
    if (req.method() != QHttpServerRequest::Method::Post)
        return out;
    for (const FormPart& part : multipartParts(req.headers().combinedValue(QByteArrayLiteral("Content-Type")),
                                               req.body())) {
        if (part.fileName && !part.data.isEmpty())
            out.append(part.data);
    }
    return out;
}

[[nodiscard]] QString arg(const QUrlQuery& args, const char* key)
{
    return args.queryItemValue(QString::fromLatin1(key), QUrl::FullyDecoded);
}

[[nodiscard]] bool truthy(const QString& v)
{
    return v.compare(L("true"), Qt::CaseInsensitive) == 0 || v == L("1");
}

/// "hash1|hash2" (40-hex padded or 32-hex) -> MD4 hex list; "all" -> {"all"}
[[nodiscard]] QStringList md4List(const QString& hashes)
{
    QStringList out;
    for (const QString& h : hashes.split(u'|', Qt::SkipEmptyParts)) {
        const QString t = h.trimmed().toLower();
        if (t == L("all"))
            return {QStringLiteral("all")};
        if (const QString md4 = arr::md4FromBtih(t); !md4.isEmpty())
            out.append(md4);
        else if (t.size() == 32)
            out.append(t);
    }
    return out;
}

[[nodiscard]] QString md4Hex(const PartFile& file)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(file.fileHash()), 16).toHex());
}

/// Preferences::incomingDirForCategory stats the folder: a list of rows asks once per
/// category, held for 2 s. Core thread
[[nodiscard]] QString incomingDirOf(int category)
{
    struct Known {
        QString configured;
        QString global;
        QString dir;
        QElapsedTimer age;
    };
    static QHash<int, Known> s_known;
    const QString configured = thePrefs.category(category).incomingPath;
    if (configured.isEmpty())
        return thePrefs.incomingDir();
    Known& k = s_known[category];
    if (const QString global = thePrefs.incomingDir();
        !k.age.isValid() || k.age.hasExpired(2000) || k.configured != configured || k.global != global) {
        k.configured = configured;
        k.global = global;
        k.dir = thePrefs.incomingDirForCategory(category);
        k.age.start();
    }
    return k.dir;
}

[[nodiscard]] QString savePathOf(const PartFile& file)
{
    if (file.status() == PartFileStatus::Complete)
        return QDir::toNativeSeparators(QFileInfo(file.filePath()).absolutePath());
    return QDir::toNativeSeparators(incomingDirOf(int(file.category())));
}

[[nodiscard]] QString contentPathOf(const PartFile& file)
{
    if (file.status() == PartFileStatus::Complete)
        return QDir::toNativeSeparators(file.filePath());
    return QDir::toNativeSeparators(incomingDirOf(int(file.category())) + u'/' + file.fileName());
}

[[nodiscard]] QString categoryTitle(const Preferences& prefs, int category)
{
    return category > 0 && category < prefs.categoryCount() ? prefs.category(category).title : QString();
}

// --- real torrents: GetTorrents rows (BtBridge toCbor) ---

[[nodiscard]] QString str(const QCborMap& row, const char* key)
{
    return row.value(QLatin1StringView(key)).toString();
}

[[nodiscard]] qint64 i64(const QCborMap& row, const char* key, qint64 def = 0)
{
    return row.value(QLatin1StringView(key)).toInteger(def);
}

[[nodiscard]] QString torrentIdOf(const QCborMap& row)
{
    return str(row, "id");
}

[[nodiscard]] QString qbitHashOf(const QCborMap& row)
{
    return arr::qbitTorrentHash(str(row, "hashV1"), str(row, "hashV2"));
}

[[nodiscard]] QStringList torrentIdsOf(const QList<QCborMap>& rows)
{
    QStringList out;
    for (const QCborMap& row : rows)
        out.append(torrentIdOf(row));
    return out;
}

/// bt::isComplete() on a row: every wanted byte here
[[nodiscard]] bool torrentComplete(const QCborMap& row)
{
    const qint64 state = i64(row, "state");
    const qint64 size = i64(row, "size");
    return state == 4 || state == 5 || (row.value(L("hasMetadata")).toBool() && size > 0 && i64(row, "done") >= size);
}

[[nodiscard]] QString magnetOf(const QCborMap& row)
{
    QString out = QStringLiteral("magnet:?");
    if (const QString v1 = str(row, "hashV1"); !v1.isEmpty())
        out += QStringLiteral("xt=urn:btih:") + v1;
    if (const QString v2 = str(row, "hashV2"); !v2.isEmpty())
        out += (out.endsWith(u'?') ? QString() : QStringLiteral("&")) + QStringLiteral("xt=urn:btmh:1220") + v2;
    return out + QStringLiteral("&dn=") + QString::fromLatin1(QUrl::toPercentEncoding(str(row, "name")));
}

/// A magnet's dn, for the log
[[nodiscard]] QString magnetName(const QString& magnet)
{
    const QString dn = QUrlQuery(QUrl(magnet).query()).queryItemValue(QStringLiteral("dn"), QUrl::FullyDecoded);
    return dn.isEmpty() ? magnet.left(80) : dn;
}

} // namespace

// ---------------------------------------------------------------------------
// Routes
// ---------------------------------------------------------------------------

void WebServer::registerArrRoutes()
{
    for (const auto method : {QHttpServerRequest::Method::Get, QHttpServerRequest::Method::Post}) {
        m_server->route(QStringLiteral("/api/v2/<arg>/<arg>"), method,
            [this](const QString& group, const QString& name, const QHttpServerRequest& req) {
                return handleQBit(group, name, req);
            });
    }
    m_server->route(QStringLiteral("/torznab/api"), QHttpServerRequest::Method::Get,
        [this](const QHttpServerRequest& req) { return handleTorznab(req); });
}

// ---------------------------------------------------------------------------
// qBittorrent Web API v2
// ---------------------------------------------------------------------------

QHttpServerResponse WebServer::handleQBit(const QString& group, const QString& name,
                                          const QHttpServerRequest& req)
{
    const QUrlQuery args = requestArgs(req);
    const bool isPost = req.method() == QHttpServerRequest::Method::Post;
    const auto methodNotAllowed = []() {
        return text("Method Not Allowed", QHttpServerResponse::StatusCode::MethodNotAllowed);
    };

    if (group == L("auth")) {
        if (name == L("login"))
            return isPost ? qbitLogin(req, args) : methodNotAllowed();
        if (name == L("logout")) {
            if (!isPost)
                return methodNotAllowed();
            m_qbitSessions.remove(cookieValue(req, "SID"));
            return text("Ok.");
        }
        return text({}, QHttpServerResponse::StatusCode::NotFound);
    }
    if (!qbitAuthorized(req))
        return forbidden();

    if (group == L("app")) {
        if (name == L("version"))
            return text(kQBitVersion);
        if (name == L("webapiVersion"))
            return text(kQBitApiVersion);
        if (name == L("buildInfo")) {
            return json(QJsonDocument(QJsonObject{{s("qt"), QString::fromLatin1(qVersion())},
                                                  {s("libtorrent"), s("eD2K")}, {s("bitness"), 64}}));
        }
        if (name == L("preferences")) {
            // the BitTorrent seed limits: what a torrent row's -2 ("global") limits mean.
            // eD2K rows carry their own (ratio_limit 0), max_ratio_act 0 = pause
            const Preferences& prefs = m_preferences ? *m_preferences : thePrefs;
            const int ratioPercent = prefs.btSeedRatioPercent();
            const int seedMinutes = prefs.btSeedTimeLimitMinutes();
            return json(QJsonDocument(QJsonObject{
                {s("save_path"), QDir::toNativeSeparators(prefs.incomingDir())},
                {s("temp_path_enabled"), false},
                {s("max_ratio_enabled"), ratioPercent > 0},
                {s("max_ratio"), ratioPercent > 0 ? ratioPercent / 100.0 : -1.0},
                {s("max_seeding_time_enabled"), seedMinutes > 0},
                {s("max_seeding_time"), seedMinutes > 0 ? seedMinutes : -1},
                {s("max_inactive_seeding_time_enabled"), false},
                {s("max_inactive_seeding_time"), -1},
                {s("max_ratio_act"), 0},
                {s("queueing_enabled"), false},
                {s("dht"), true},
                {s("auto_tmm_enabled"), false},
            }));
        }
        if (name == L("setPreferences"))
            return isPost ? text({}) : methodNotAllowed();
        return text({}, QHttpServerResponse::StatusCode::NotFound);
    }
    if (group == L("torrents"))
        return qbitTorrents(name, args, req);
    if (group == L("transfer") && name == L("info")) {
        qint64 down = 0;
        qint64 up = 0;
        if (m_downloadQueue) {
            for (const auto& f : m_downloadQueue->files())
                down += qint64(f->shownDatarate());
        }
        for (const QCborMap& row : qbitTorrentRows(QStringLiteral("all"))) {
            down += i64(row, "rateDown");
            up += i64(row, "rateUp");
        }
        return json(QJsonDocument(QJsonObject{{s("dl_info_speed"), down}, {s("up_info_speed"), up},
                                              {s("connection_status"), s("connected")}}));
    }
    return text({}, QHttpServerResponse::StatusCode::NotFound);
}

bool WebServer::qbitAuthorized(const QHttpServerRequest& req)
{
    if (m_config.apiKey.isEmpty())
        return false;
    if (apiKeyMatches(req.headers()))
        return true;
    const QByteArray sid = cookieValue(req, "SID");
    const auto it = m_qbitSessions.find(sid);
    if (sid.isEmpty() || it == m_qbitSessions.end())
        return false;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - it.value() > kQBitSessionIdleMs) {
        m_qbitSessions.erase(it);
        return false;
    }
    it.value() = now;
    return true;
}

bool WebServer::hasQBitSession(const QHttpServerRequest& req) const
{
    const auto it = m_qbitSessions.constFind(cookieValue(req, "SID"));
    return !m_config.apiKey.isEmpty() && it != m_qbitSessions.cend()
        && QDateTime::currentMSecsSinceEpoch() - it.value() <= kQBitSessionIdleMs;
}

QHttpServerResponse WebServer::qbitLogin(const QHttpServerRequest& req, const QUrlQuery& form)
{
    const QString client = QStringLiteral("qbit:") + req.remoteAddress().toString();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_sessionManager) {
        if (m_sessionManager->loginWaitSeconds(client, now) > 0)
            return forbidden();   // qBittorrent bans with 403 too
    }
    const QByteArray password = arg(form, "password").toUtf8();
    if (m_config.apiKey.isEmpty() || password.isEmpty()
        || !constantTimeEquals(password, m_config.apiKey.toUtf8())) {
        if (m_sessionManager && !password.isEmpty())
            m_sessionManager->noteLoginFailure(client, now);
        logWarning(QStringLiteral("WebServer: qBittorrent API login refused for %1").arg(req.remoteAddress().toString()));
        return text("Fails.");
    }
    if (m_sessionManager)
        m_sessionManager->noteLoginSuccess(client);

    // oldest out when full
    m_qbitSessions.removeIf([now](const auto& it) { return now - it.value() > kQBitSessionIdleMs; });
    while (m_qbitSessions.size() >= kQBitMaxSessions)
        m_qbitSessions.erase(std::ranges::min_element(m_qbitSessions));
    QByteArray sid(32, Qt::Uninitialized);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32*>(sid.data()), sid.size() / 4);
    sid = sid.toHex();
    m_qbitSessions.insert(sid, now);

    QHttpServerResponse resp = text("Ok.");
    QHttpHeaders headers = resp.headers();
    QByteArray cookie = QByteArrayLiteral("SID=") + sid
        + QByteArrayLiteral("; HttpOnly; SameSite=Strict; path=/");
    if (m_config.httpsEnabled)
        cookie += QByteArrayLiteral("; Secure");
    headers.append(QHttpHeaders::WellKnownHeader::SetCookie, cookie);
    resp.setHeaders(std::move(headers));
    return resp;
}

QHttpServerResponse WebServer::qbitTorrents(const QString& name, const QUrlQuery& args,
                                            const QHttpServerRequest& req)
{
    if (!m_downloadQueue)
        return text({}, QHttpServerResponse::StatusCode::ServiceUnavailable);

    if (name == L("info")) {
        const QString category = arg(args, "category");
        const bool anyCategory = !args.hasQueryItem(QStringLiteral("category"));
        const QString filter = arg(args, "filter");
        const QString hashes = args.hasQueryItem(QStringLiteral("hashes")) ? arg(args, "hashes") : QStringLiteral("all");
        QJsonArray rows;
        const auto keep = [&](const QJsonObject& row, bool done) {
            if (!anyCategory && row.value(L("category")).toString() != category)
                return;
            if ((filter == L("completed") && !done) || (filter == L("downloading") && done))
                return;
            rows.append(row);
        };
        for (const PartFile* file : qbitFiles(hashes))
            keep(qbitTorrentJson(*file), file->status() == PartFileStatus::Complete);
        const QList<QCborMap> torrents = qbitTorrentRows(hashes);
        const QCborMap options = torrents.isEmpty() ? QCborMap{} : m_torrentBackend->options(torrentIdsOf(torrents));
        for (const QCborMap& row : torrents)
            keep(qbitTorrentRowJson(row, options.value(torrentIdOf(row)).toMap()), torrentComplete(row));
        return json(QJsonDocument(rows));
    }
    if (name == L("categories")) {
        QJsonObject cats;
        for (int i = 1; i < thePrefs.categoryCount(); ++i) {
            const QString title = thePrefs.category(i).title;
            cats.insert(title, QJsonObject{{s("name"), title},
                                           {s("savePath"), QDir::toNativeSeparators(incomingDirOf(i))}});
        }
        return json(QJsonDocument(cats));
    }
    if (name == L("createCategory")) {
        if (req.method() != QHttpServerRequest::Method::Post)
            return text("Method Not Allowed", QHttpServerResponse::StatusCode::MethodNotAllowed);
        const QString title = arg(args, "category").trimmed();
        if (title.isEmpty())
            return text("Invalid category name", QHttpServerResponse::StatusCode::BadRequest);
        if (qbitCategoryIndex(title, false) >= 0)
            return text("Category already exists", QHttpServerResponse::StatusCode::Conflict);
        return qbitCategoryIndex(title, true) >= 0
            ? text({}) : text("Fails.", QHttpServerResponse::StatusCode::Conflict);
    }
    if (name == L("add")) {
        if (req.method() != QHttpServerRequest::Method::Post)
            return text("Method Not Allowed", QHttpServerResponse::StatusCode::MethodNotAllowed);
        return qbitAdd(args, req);
    }

    if (name == L("properties") || name == L("files")) {
        if (arg(args, "hash").compare(L("all"), Qt::CaseInsensitive) != 0) {
            if (const QList<QCborMap> torrents = qbitTorrentRows(arg(args, "hash")); !torrents.isEmpty()) {
                return name == L("files") ? json(QJsonDocument(qbitTorrentFiles(torrents.first())))
                                          : json(QJsonDocument(qbitTorrentProperties(torrents.first())));
            }
        }
        const QList<PartFile*> files = qbitFiles(arg(args, "hash"));
        if (files.isEmpty() || arg(args, "hash").compare(L("all"), Qt::CaseInsensitive) == 0)
            return text("Not Found", QHttpServerResponse::StatusCode::NotFound);
        const PartFile& f = *files.first();
        if (name == L("files")) {
            const double progress = f.status() == PartFileStatus::Complete ? 1.0 : f.percentCompleted() / 100.0;
            return json(QJsonDocument(QJsonArray{QJsonObject{
                {s("index"), 0}, {s("name"), f.fileName()}, {s("size"), qint64(f.fileSize())},
                {s("progress"), progress}, {s("priority"), 1},
                {s("is_seed"), f.status() == PartFileStatus::Complete}}}));
        }
        const QJsonObject row = qbitTorrentJson(f);
        QJsonObject props{
            {s("save_path"), row.value(L("save_path"))},
            {s("total_size"), row.value(L("size"))},
            {s("seeding_time"), 0},
            {s("share_ratio"), 0},
            {s("addition_date"), row.value(L("added_on"))},
            {s("completion_date"), row.value(L("completion_on"))},
            {s("dl_speed"), row.value(L("dlspeed"))},
            {s("eta"), row.value(L("eta"))},
            {s("pieces_have"), 0},
            {s("hash"), row.value(L("hash"))},
            {s("name"), f.fileName()},
        };
        return json(QJsonDocument(props));
    }

    if (name == L("delete") || name == L("pause") || name == L("stop") || name == L("resume")
        || name == L("start") || name == L("setCategory") || name == L("topPrio")
        || name == L("bottomPrio") || name == L("increasePrio") || name == L("decreasePrio")
        || name == L("setShareLimits") || name == L("setForceStart") || name == L("setSuperSeeding")
        || name == L("addTags") || name == L("removeTags") || name == L("setAutoManagement")
        || name == L("recheck") || name == L("reannounce") || name == L("setLocation")) {
        if (req.method() != QHttpServerRequest::Method::Post)
            return text("Method Not Allowed", QHttpServerResponse::StatusCode::MethodNotAllowed);
    }
    // the real torrents among the hashes; the eD2K files come from qbitFiles()
    const QList<QCborMap> torrents = qbitTorrentRows(arg(args, "hashes"));
    if (name == L("delete")) {
        const bool deleteFiles = truthy(arg(args, "deleteFiles"));
        for (PartFile* file : qbitFiles(arg(args, "hashes"))) {
            const QString hash = md4Hex(*file);
            if (file->status() == PartFileStatus::Complete) {
                if (!deleteFiles) {
                    ops::clearCompletedDownloads({hash});
                } else if (const ops::Status st = ops::deleteSharedFile(hash); !st.ok()) {
                    logWarning(QStringLiteral("Arr: delete %1 failed: %2").arg(file->fileName(), st.message));
                    ops::clearCompletedDownloads({hash});
                }
            } else {
                // eD2K has no "remove, keep the part file": cancel deletes it
                const ops::Status st = ops::cancelDownload(hash);
                if (!st.ok())
                    logWarning(QStringLiteral("Arr: cancel %1 failed: %2").arg(file->fileName(), st.message));
            }
        }
        for (const QCborMap& row : torrents) {
            if (!m_torrentBackend->remove(torrentIdOf(row), deleteFiles))
                logWarning(QStringLiteral("Arr: remove torrent %1 failed").arg(str(row, "name")));
        }
        return text({});
    }
    if (name == L("pause") || name == L("stop") || name == L("resume") || name == L("start")) {
        const bool pause = name == L("pause") || name == L("stop");
        for (PartFile* file : qbitFiles(arg(args, "hashes"))) {
            if (file->status() == PartFileStatus::Complete)
                continue;
            const QString hash = md4Hex(*file);
            (void)(pause ? ops::pauseDownload(hash) : ops::resumeDownload(hash));
        }
        for (const QCborMap& row : torrents)
            (void)(pause ? m_torrentBackend->pause(torrentIdOf(row)) : m_torrentBackend->resume(torrentIdOf(row)));
        return text({});
    }
    if (name == L("setCategory")) {
        const QString title = arg(args, "category");
        const int index = title.isEmpty() ? 0 : qbitCategoryIndex(title, false);
        if (index < 0)
            return text("Category does not exist", QHttpServerResponse::StatusCode::Conflict);
        for (PartFile* file : qbitFiles(arg(args, "hashes")))
            (void)ops::setDownloadCategory(md4Hex(*file), uint32(index));
        if (!torrents.isEmpty())
            (void)m_torrentBackend->setCategory(torrentIdsOf(torrents), index);
        return text({});
    }
    if (name == L("recheck") || name == L("reannounce")) {
        for (const QCborMap& row : torrents) {
            (void)(name == L("recheck") ? m_torrentBackend->recheck(torrentIdOf(row))
                                        : m_torrentBackend->reannounce(torrentIdOf(row)));
        }
        return text({});
    }
    if (name == L("setShareLimits")) {
        qbitTorrentShareLimits(torrents, args);   // eD2K files: no seeding
        return text({});
    }
    if (name == L("topPrio") || name == L("bottomPrio") || name == L("increasePrio")
        || name == L("decreasePrio")) {
        // no queue order in eD2K: the priority stands in for it; torrents: queueing is off (preferences)
        const bool up = name == L("topPrio") || name == L("increasePrio");
        for (PartFile* file : qbitFiles(arg(args, "hashes"))) {
            if (file->status() != PartFileStatus::Complete)
                (void)ops::setDownloadPriority(md4Hex(*file), up ? 2 : 0, false);   // PR_HIGH / PR_LOW
        }
        return text({});
    }
    // accepted, nothing to do
    if (name == L("setForceStart") || name == L("setSuperSeeding") || name == L("addTags")
        || name == L("removeTags") || name == L("setAutoManagement") || name == L("setLocation")) {
        return text({});
    }
    return text({}, QHttpServerResponse::StatusCode::NotFound);
}

QHttpServerResponse WebServer::qbitAdd(const QUrlQuery& args, const QHttpServerRequest& req)
{
    const QString category = arg(args, "category").trimmed();
    int categoryIndex = 0;
    if (!category.isEmpty()) {
        // qBittorrent creates a missing category on add
        categoryIndex = qbitCategoryIndex(category, true);
        if (categoryIndex < 0)   // list full: without its category Arr never sees the download
            return text("Fails.", QHttpServerResponse::StatusCode::Conflict);
    }
    const bool paused = truthy(arg(args, "paused")) || truthy(arg(args, "stopped"));

    int added = 0;
    int failed = 0;
    QStringList magnets;
    for (const QString& raw : arg(args, "urls").split(u'\n', Qt::SkipEmptyParts)) {
        const QString line = raw.trimmed();
        const auto ref = arr::parseArrLink(line);
        if (!ref) {
            // a real torrent's magnet (a padded btih is an eD2K file, parsed above)
            if (line.startsWith(L("magnet:"), Qt::CaseInsensitive)) {
                magnets.append(line);
                continue;
            }
            ++failed;
            logWarning(QStringLiteral("Arr: neither an eD2K link nor a magnet: %1").arg(line.left(120)));
            continue;
        }
        const ops::AddOutcome out = ops::addDownloadFromLink(arr::ed2kLinkFor(*ref), categoryIndex, paused);
        if (!out.status.ok()) {
            ++failed;
            logWarning(QStringLiteral("Arr: %1 not added: %2").arg(ref->name, out.status.message));
            continue;
        }
        ++added;
        logInfo(QStringLiteral("Arr: added %1%2").arg(ref->name, out.added ? QString()
                                                                           : QStringLiteral(" (already queued)")));
        // queued already under another category: Arr looks for it in its own
        if (!out.added && categoryIndex > 0)
            (void)ops::setDownloadCategory(ref->hashHex, uint32(categoryIndex));
    }
    if (const QList<QByteArray> files = torrentUploads(req); !magnets.isEmpty() || !files.isEmpty())
        qbitAddTorrents(magnets, files, arg(args, "savepath").trimmed(), categoryIndex, paused, added, failed);
    if (added == 0 && failed > 0)
        return text("Fails.");
    if (added == 0)
        return text("Fails.", QHttpServerResponse::StatusCode::UnsupportedMediaType);
    return text("Ok.");
}

int WebServer::qbitCategoryIndex(const QString& title, bool create, Qt::CaseSensitivity cs)
{
    const Preferences& prefs = m_preferences ? *m_preferences : thePrefs;
    for (int i = 1; i < prefs.categoryCount(); ++i) {
        // case matters to Arr, as in qBittorrent: Sonarr / Radarr look for their exact name in
        // torrents/categories and ask torrents/info by it. A lookup in any case put downloads
        // into "TV-Sonarr" that "tv-sonarr" then never found
        if (prefs.category(i).title.compare(title, cs) == 0)
            return i;
    }
    if (!create || !m_apiBackend)
        return -1;
    QJsonArray list;
    const QJsonArray current = m_apiBackend->categories();
    for (qsizetype i = 0; i < current.size(); ++i) {
        QJsonObject entry = current.at(i).toObject();
        entry.insert(s("oldIndex"), i);
        entry.remove(L("resolvedIncoming"));
        list.append(entry);
    }
    list.append(QJsonObject{{s("title"), title}});
    if (const ops::Status st = m_apiBackend->setCategories(list); !st.ok()) {
        logWarning(QStringLiteral("Arr: category %1 not created: %2").arg(title, st.message));
        return -1;
    }
    logInfo(QStringLiteral("Arr: created download category %1").arg(title));
    return qbitCategoryIndex(title, false, cs);
}

QJsonObject WebServer::qbitTorrentJson(const PartFile& file) const
{
    const bool complete = file.status() == PartFileStatus::Complete;
    arr::DownloadState state;
    state.complete = complete;
    state.missing = !file.missingFolder().isEmpty();
    state.completing = file.status() == PartFileStatus::Completing;
    state.hashing = file.status() == PartFileStatus::Hashing || file.status() == PartFileStatus::WaitingForHash;
    state.error = file.status() == PartFileStatus::Error || file.status() == PartFileStatus::Insufficient;
    state.paused = file.isPaused() || file.isStopped();
    state.datarate = qint64(file.shownDatarate());
    state.sources = int(file.sourceCount());

    const qint64 size = qint64(file.fileSize());
    const qint64 done = complete ? size : qint64(file.completedSize());
    const double progress = size > 0 ? double(done) / double(size) : 0.0;
    const qint64 remaining = file.shownTimeRemaining();
    const QString hash = md4Hex(file);
    const QString catTitle = categoryTitle(m_preferences ? *m_preferences : thePrefs, int(file.category()));
    const qint64 now = QDateTime::currentSecsSinceEpoch();

    return QJsonObject{
        {s("hash"), arr::btihForMd4(hash)},
        {s("infohash_v1"), arr::btihForMd4(hash)},
        {s("name"), file.fileName()},
        {s("size"), size},
        {s("total_size"), size},
        {s("progress"), complete ? 1.0 : progress},
        {s("downloaded"), done},
        {s("amount_left"), size - done},
        {s("completed"), done},
        {s("dlspeed"), state.datarate},
        {s("upspeed"), 0},
        {s("eta"), complete ? 0 : (state.datarate > 0 && remaining > 0 ? remaining : kEtaInfinite)},
        {s("state"), arr::qbitState(state)},
        {s("category"), catTitle},
        {s("tags"), QString()},
        {s("save_path"), savePathOf(file)},
        {s("content_path"), contentPathOf(file)},
        {s("download_path"), QString()},
        {s("ratio"), 0},
        // 0: reached at once, so Arr may remove a finished file after import
        {s("ratio_limit"), complete ? 0 : -2},
        {s("seeding_time"), 0},
        {s("seeding_time_limit"), -2},
        {s("inactive_seeding_time_limit"), -2},
        {s("num_seeds"), int(file.transferringSrcCount())},
        {s("num_complete"), int(file.sourceCount())},
        {s("num_leechs"), 0},
        {s("num_incomplete"), 0},
        {s("priority"), 0},
        {s("added_on"), now},
        {s("completion_on"), complete ? now : -1},
        {s("last_activity"), now},
        {s("auto_tmm"), false},
        {s("force_start"), false},
        {s("super_seeding"), false},
        {s("magnet_uri"), arr::magnetFor(hash, file.fileName(), quint64(size))},
    };
}

QList<PartFile*> WebServer::qbitFiles(const QString& hashes) const
{
    QList<PartFile*> out;
    if (!m_downloadQueue)
        return out;
    const QStringList wanted = md4List(hashes);
    const bool all = wanted == QStringList{QStringLiteral("all")};
    for (const auto& f : m_downloadQueue->files()) {
        PartFile* file = &*f;
        if (all || wanted.contains(md4Hex(*file)))
            out.append(file);
    }
    return out;
}

QList<QCborMap> WebServer::qbitTorrentRows(const QString& hashes) const
{
    QList<QCborMap> out;
    if (!m_torrentBackend || !m_torrentBackend->running())
        return out;
    QSet<QString> wanted;
    bool all = false;
    for (const QString& h : hashes.split(u'|', Qt::SkipEmptyParts)) {
        const QString t = h.trimmed().toLower();
        all = all || t == L("all");
        wanted.insert(t);
    }
    if (wanted.isEmpty())
        return out;
    for (const QCborValue& v : m_torrentBackend->torrents()) {
        const QCborMap row = v.toMap();
        // the full v2 hash too: a client may keep it
        if (all || wanted.contains(qbitHashOf(row)) || wanted.contains(str(row, "hashV2").toLower()))
            out.append(row);
    }
    return out;
}

QJsonObject WebServer::qbitTorrentRowJson(const QCborMap& row, const QCborMap& options) const
{
    arr::TorrentState state;
    state.btState = int(i64(row, "state"));
    state.paused = row.value(L("paused")).toBool();
    state.complete = torrentComplete(row);
    state.error = !str(row, "error").isEmpty();
    state.rateDown = i64(row, "rateDown");
    state.rateUp = i64(row, "rateUp");

    const QString hash = qbitHashOf(row);
    const qint64 size = i64(row, "size");
    const qint64 done = state.complete ? size : i64(row, "done");
    const qint64 downloaded = i64(row, "downloaded");
    const qint64 uploaded = i64(row, "uploaded");
    const double ratio = shareRatio(uploaded, downloaded, i64(row, "haveBytes"));
    const qint64 eta = i64(row, "eta", -1);
    const qint64 completedAt = i64(row, "completedAt");
    const int seeds = int(i64(row, "seeds"));
    const int leechs = std::max(0, int(i64(row, "peers")) - seeds);
    const qint64 seedsTotal = i64(row, "seedsTotal", -1);
    const qint64 peersTotal = i64(row, "peersTotal", -1);
    const qint64 queuePosition = i64(row, "queuePosition", -1);
    const QString savePath = str(row, "savePath");

    return QJsonObject{
        {s("hash"), hash},
        {s("infohash_v1"), str(row, "hashV1").toLower()},
        {s("infohash_v2"), str(row, "hashV2").toLower()},
        {s("name"), str(row, "name")},
        {s("size"), size},
        {s("total_size"), i64(row, "totalSize", size)},
        {s("progress"), size > 0 ? double(done) / double(size) : (state.complete ? 1.0 : 0.0)},
        {s("downloaded"), downloaded},
        {s("uploaded"), uploaded},
        {s("amount_left"), std::max<qint64>(0, size - done)},
        {s("completed"), done},
        {s("dlspeed"), state.rateDown},
        {s("upspeed"), state.rateUp},
        {s("eta"), state.complete ? 0 : (eta >= 0 ? eta : kEtaInfinite)},
        {s("state"), arr::qbitTorrentState(state)},
        {s("category"), categoryTitle(m_preferences ? *m_preferences : thePrefs, int(i64(row, "category")))},
        {s("tags"), QString()},
        {s("save_path"), QDir::toNativeSeparators(savePath)},
        // multi-file: the root folder, named as the torrent; one file: that file
        {s("content_path"), QDir::toNativeSeparators(QDir(savePath).filePath(str(row, "name")))},
        {s("download_path"), QString()},
        {s("ratio"), ratio == kShareRatioInfinite ? kMaxShareRatio : std::max(0.0, ratio)},
        // -2 = the global limits of app/preferences; the engine pauses at them (max_ratio_act 0)
        {s("ratio_limit"), arr::qbitLimit(int(options.value(L("ratioMode")).toInteger()),
                                          options.value(L("ratioPercent")).toInteger() / 100.0)},
        {s("seeding_time"), i64(row, "finishedSeconds")},
        {s("seeding_time_limit"), arr::qbitLimit(int(options.value(L("seedTimeMode")).toInteger()),
                                                 double(options.value(L("seedTimeMinutes")).toInteger()))},
        {s("inactive_seeding_time_limit"), -2},
        {s("num_seeds"), seeds},
        {s("num_complete"), seedsTotal >= 0 ? seedsTotal : qint64(seeds)},
        {s("num_leechs"), leechs},
        {s("num_incomplete"), peersTotal >= 0 ? peersTotal : qint64(leechs)},
        {s("priority"), !state.complete && queuePosition >= 0 ? queuePosition + 1 : 0},
        {s("added_on"), i64(row, "addedAt")},
        {s("completion_on"), completedAt > 0 ? completedAt : -1},
        {s("last_activity"), i64(row, "lastActivity")},
        {s("availability"), row.value(L("availability")).toDouble(-1)},
        {s("auto_tmm"), false},
        {s("force_start"), false},
        {s("super_seeding"), false},
        {s("magnet_uri"), magnetOf(row)},
    };
}

QJsonObject WebServer::qbitTorrentProperties(const QCborMap& row) const
{
    const QJsonObject r = qbitTorrentRowJson(row, {});
    return QJsonObject{
        {s("save_path"), r.value(L("save_path"))},
        {s("total_size"), r.value(L("total_size"))},
        {s("total_downloaded"), r.value(L("downloaded"))},
        {s("total_uploaded"), r.value(L("uploaded"))},
        {s("seeding_time"), r.value(L("seeding_time"))},
        {s("share_ratio"), r.value(L("ratio"))},
        {s("addition_date"), r.value(L("added_on"))},
        {s("completion_date"), r.value(L("completion_on"))},
        {s("dl_speed"), r.value(L("dlspeed"))},
        {s("up_speed"), r.value(L("upspeed"))},
        {s("eta"), r.value(L("eta"))},
        {s("seeds"), r.value(L("num_seeds"))},
        {s("seeds_total"), r.value(L("num_complete"))},
        {s("peers"), r.value(L("num_leechs"))},
        {s("peers_total"), r.value(L("num_incomplete"))},
        {s("nb_connections"), int(i64(row, "peers"))},
        {s("pieces_num"), int(i64(row, "pieces"))},
        {s("piece_size"), int(i64(row, "pieceLength"))},
        {s("comment"), str(row, "comment")},
        {s("hash"), r.value(L("hash"))},
        {s("name"), r.value(L("name"))},
    };
}

QJsonArray WebServer::qbitTorrentFiles(const QCborMap& row) const
{
    QJsonArray out;
    for (const QCborValue& v : m_torrentBackend->details(torrentIdOf(row)).value(L("files")).toArray()) {
        const QCborMap f = v.toMap();
        if (f.value(L("pad")).toBool())
            continue;
        const qint64 size = i64(f, "size");
        const qint64 done = i64(f, "done");
        out.append(QJsonObject{
            {s("index"), i64(f, "index")},
            {s("name"), str(f, "path")},
            {s("size"), size},
            {s("progress"), size > 0 ? double(done) / double(size) : 1.0},
            {s("priority"), std::clamp<qint64>(i64(f, "priority"), 0, 7)},
            {s("is_seed"), done >= size},
            {s("availability"), f.value(L("availability")).toDouble(-1)},
        });
    }
    return out;
}

void WebServer::qbitTorrentShareLimits(const QList<QCborMap>& rows, const QUrlQuery& args)
{
    if (rows.isEmpty())
        return;
    const bool ratio = args.hasQueryItem(QStringLiteral("ratioLimit"));
    const bool time = args.hasQueryItem(QStringLiteral("seedingTimeLimit"));
    if (!ratio && !time)
        return;
    const QCborMap current = m_torrentBackend->options(torrentIdsOf(rows));
    for (const QCborMap& row : rows) {
        const QString id = torrentIdOf(row);
        QCborMap o = current.value(id).toMap();
        if (o.isEmpty())
            continue;
        // a limit of 0 = stop at once; the engine reads 0 as none, so the least it knows
        if (ratio) {
            const auto [mode, percent] = arr::btLimit(arg(args, "ratioLimit").toDouble(), 100.0, 1);
            o.insert(QStringLiteral("ratioMode"), mode);
            if (mode == 2)
                o.insert(QStringLiteral("ratioPercent"), percent);
        }
        if (time) {
            const auto [mode, minutes] = arr::btLimit(arg(args, "seedingTimeLimit").toDouble(), 1.0, 1);
            o.insert(QStringLiteral("seedTimeMode"), mode);
            if (mode == 2)
                o.insert(QStringLiteral("seedTimeMinutes"), minutes);
        }
        if (!m_torrentBackend->setOptions(id, o))
            logWarning(QStringLiteral("Arr: seed limits of %1 not set").arg(str(row, "name")));
    }
}

void WebServer::qbitAddTorrents(const QStringList& magnets, const QList<QByteArray>& files,
                                const QString& savePath, int category, bool paused, int& added, int& failed)
{
    if (!m_torrentBackend || !m_torrentBackend->running()) {
        failed += int(magnets.size() + files.size());
        logWarning(QStringLiteral("Arr: BitTorrent is off, %1 torrent(s) not added")
                       .arg(magnets.size() + files.size()));
        return;
    }
    const auto note = [&](const TorrentWebAddResult& r, const QString& what) {
        if (r.outcome != TorrentWebAddOutcome::Added && r.outcome != TorrentWebAddOutcome::Duplicate) {
            ++failed;
            logWarning(QStringLiteral("Arr: torrent %1 not added: %2").arg(what, r.message));
            return;
        }
        ++added;
        const bool duplicate = r.outcome == TorrentWebAddOutcome::Duplicate;
        logInfo(QStringLiteral("Arr: added torrent %1%2").arg(what, duplicate ? QStringLiteral(" (already there)")
                                                                              : QString()));
        // there already under another category: Arr looks for it in its own
        if (duplicate && category > 0 && !r.id.isEmpty())
            (void)m_torrentBackend->setCategory({r.id}, category);
    };
    for (const QString& magnet : magnets)
        note(m_torrentBackend->addMagnet(magnet, savePath, paused, category), magnetName(magnet));
    for (const QByteArray& data : files)
        note(m_torrentBackend->addTorrentFile(data, savePath, paused, category), QStringLiteral("(.torrent file)"));
}

// ---------------------------------------------------------------------------
// Torznab
// ---------------------------------------------------------------------------

QFuture<QHttpServerResponse> WebServer::handleTorznab(const QHttpServerRequest& req)
{
    const auto done = [](QHttpServerResponse&& r) {
        QPromise<QHttpServerResponse> promise;
        QFuture<QHttpServerResponse> future = promise.future();
        promise.start();
        promise.addResult(std::move(r));
        promise.finish();
        return future;
    };
    const QUrlQuery args = urlArgs(req);
    QByteArray key = arg(args, "apikey").toUtf8();
    if (key.isEmpty())
        key = requestApiKey(req.headers());
    // as checkAuth(), same counter: a client that keeps guessing waits
    const QString client = QStringLiteral("api:") + req.remoteAddress().toString();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_sessionManager && m_sessionManager->loginWaitSeconds(client, now) > 0)
        return done(xml(arr::torznabError(100, QStringLiteral("Too many wrong API keys; try again later"))));
    if (m_config.apiKey.isEmpty() || key.isEmpty() || !constantTimeEquals(key, m_config.apiKey.toUtf8())) {
        if (m_sessionManager && !key.isEmpty()) {
            m_sessionManager->noteLoginFailure(client, now);
            logWarning(QStringLiteral("WebServer: wrong Torznab API key from %1").arg(req.remoteAddress().toString()));
        }
        return done(xml(arr::torznabError(100, QStringLiteral("Incorrect user credentials"))));
    }
    if (m_sessionManager)
        m_sessionManager->noteLoginSuccess(client);

    const QString t = arg(args, "t");
    if (t == L("caps"))
        return done(xml(arr::torznabCaps()));
    if (t != L("search") && t != L("tvsearch") && t != L("movie") && t != L("music") && t != L("book"))
        return done(xml(arr::torznabError(202, QStringLiteral("No such function"))));

    const QList<int> cats = arr::parseCategories(arg(args, "cat"));
    const int limit = std::clamp(arg(args, "limit").toInt() > 0 ? arg(args, "limit").toInt() : 100, 1, 100);
    const QString self = req.url().toString(QUrl::RemoveQuery);
    QString query = arg(args, "q").trimmed();
    std::optional<arr::WantedTerm> term;
    const bool episode = t == L("tvsearch")
        && (term = arr::termForEpisode(query, arg(args, "season"), arg(args, "ep"))).has_value();
    if (episode)
        query = arr::searchExpression(*term);   // S01E05 or 1x05
    else if (t == L("tvsearch"))
        query = arr::tvQuery(query, arg(args, "season"), arg(args, "ep"));
    else if (t == L("movie") || (!cats.isEmpty() && std::ranges::all_of(cats, [](int c) { return c / 1000 == 2; })))
        term = arr::termForMovie(query);
    const int offset = std::max(0, arg(args, "offset").toInt());

    if (query.isEmpty() || (t == L("tvsearch") && arg(args, "q").trimmed().isEmpty())) {
        // the synthetic feed (Arr RSS sync)
        const QList<arr::TorznabItem> all = m_arrBridge ? m_arrBridge->feed(cats) : QList<arr::TorznabItem>{};
        QList<arr::TorznabItem> items = all.mid(offset, limit);
        if (all.isEmpty() && offset == 0) {
            // Sonarr's indexer test fails on an empty feed: one row it cannot parse
            arr::TorznabItem placeholder;
            placeholder.title = QStringLiteral("eMule Qt feed - no eD2K hits yet");
            placeholder.fileName = placeholder.title;
            placeholder.hashHex = QStringLiteral("31d6cfe0d16ae931b73c59d7e0c089c0");   // MD4 of nothing
            placeholder.size = 1;
            placeholder.category = cats.isEmpty() ? 8000 : cats.first();
            placeholder.published = QDateTime::currentDateTimeUtc();
            items.append(placeholder);
        }
        return done(xml(arr::torznabFeed(items, self, offset, int(std::max(all.size(), items.size()))),
                        "application/rss+xml"));
    }

    // a search answers in one page: eD2K has no paging
    if (!m_arrBridge || offset > 0)
        return done(xml(arr::torznabFeed({}, self), "application/rss+xml"));
    auto promise = std::make_shared<QPromise<QHttpServerResponse>>();
    promise->start();
    QFuture<QHttpServerResponse> future = promise->future();
    m_arrBridge->search({query, cats, limit, term, episode}, m_config.arrSearchWaitSeconds,
                        [promise, self](const QList<arr::TorznabItem>& items) {
                            promise->addResult(xml(arr::torznabFeed(items, self), "application/rss+xml"));
                            promise->finish();
                        });
    return future;
}

} // namespace eMule
