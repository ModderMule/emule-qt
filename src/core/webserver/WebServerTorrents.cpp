#include "pch.h"
/// @file WebServerTorrents.cpp
/// @brief The /api/v1/torrents operations. Only a BitTorrent build has them: without
///        EMULE_HAVE_BITTORRENT the table gains nothing and the routes do not exist.

#include "webserver/WebServer.h"
#include "utils/ArgStr.h"

#ifdef EMULE_HAVE_BITTORRENT

#include "prefs/PreferenceSchema.h"
#include "webserver/ApiBackend.h"
#include "webserver/ApiRowFilter.h"
#include "webserver/JsonSerializers.h"
#include "prefs/Preferences.h"

#include <QCborArray>
#include <QHttpServerRequest>
#include <QJsonDocument>
#include <QUrl>
#include <QUrlQuery>

#include <cmath>
#include <expected>

#endif

namespace eMule {

#ifndef EMULE_HAVE_BITTORRENT

void WebServer::addTorrentOperations()
{
}

#else

using namespace api;

namespace {

using L = QLatin1StringView;

[[nodiscard]] QString s(const char* text) { return QString::fromUtf8(text); }

[[nodiscard]] Operation make(const char* id, Method method, const char* path,
                             const char* summary, const char* description = "")
{
    Operation op;
    op.id = s(id);
    op.method = method;
    op.path = s(path);
    op.tag = s("Torrents");
    op.summary = s(summary);
    op.description = s(description);
    return op;
}

/// bt::BtState, which core cannot name. Index = wire value.
const QStringList& stateNames()
{
    static const QStringList names{
        s("queued"), s("checkingFiles"), s("downloadingMetadata"), s("downloading"),
        s("finished"), s("seeding"), s("checkingResume"), s("paused"), s("error"), s("moving"),
    };
    return names;
}

enum WireState { Queued = 0, CheckingFiles = 1, DownloadingMetadata = 2, Downloading = 3,
                 Finished = 4, Seeding = 5, CheckingResume = 6, ErrorState = 8 };

/// bt::BtLimitMode. Index = wire value.
const QStringList& limitModeNames()
{
    static const QStringList names{s("global"), s("unlimited"), s("custom")};
    return names;
}

const QStringList& filterNames()
{
    static const QStringList names{s("all"), s("downloading"), s("seeding"), s("paused"),
                                   s("active"), s("error")};
    return names;
}

const QStringList& actionNames()
{
    static const QStringList names{s("pause"), s("resume"), s("recheck"), s("reannounce")};
    return names;
}

[[nodiscard]] Param idParam()
{
    return pathStr(s("id"), s("Torrent id: bt:v1:<40 hex> or bt:v2:<64 hex>.")).range(46, 70);
}

[[nodiscard]] Result notRunning()
{
    return error(503, s("BitTorrent is switched off"));
}

[[nodiscard]] Result notFound()
{
    return error(404, s("Torrent not found"));
}

[[nodiscard]] bool isComplete(const QCborMap& row)
{
    const qint64 state = row.value(L("state")).toInteger();
    if (state == Finished || state == Seeding)
        return true;
    const qint64 size = row.value(L("size")).toInteger();
    return row.value(L("hasMetadata")).toBool() && size > 0 && row.value(L("done")).toInteger() >= size;
}

/// The GUI's filter buttons (TorrentFilterProxy::matches), on a wire row.
[[nodiscard]] bool matchesFilter(const QCborMap& row, const QString& filter)
{
    const qint64 state = row.value(L("state")).toInteger();
    const bool paused = row.value(L("paused")).toBool();
    if (filter == L("downloading")) {
        switch (state) {
        case Downloading:
        case DownloadingMetadata:
        case CheckingFiles:
        case CheckingResume:
            return true;
        case Queued:
            return !isComplete(row);
        default:
            return false;
        }
    }
    if (filter == L("seeding"))
        return isComplete(row) && !paused;
    if (filter == L("paused"))
        return paused;
    if (filter == L("active"))
        return row.value(L("rateDown")).toInteger() > 0 || row.value(L("rateUp")).toInteger() > 0;
    if (filter == L("error"))
        return state == ErrorState || !row.value(L("error")).toString().isEmpty();
    return true;
}

/// A wire row as JSON: state by name, the piece map left to GET {id}.
[[nodiscard]] QJsonObject rowJson(const QCborMap& row, bool withMaps)
{
    QJsonObject o = row.toJsonObject();
    const auto state = row.value(L("state")).toInteger();
    o.insert(L("state"), stateNames().value(static_cast<qsizetype>(state), s("unknown")));
    o.insert(L("complete"), isComplete(row));
    {
        const qint64 size = row.value(L("size")).toInteger();
        const bool known = row.value(L("hasMetadata")).toBool() && size > 0;
        const qint64 eta = row.value(L("paused")).toBool() ? -1 : row.value(L("eta")).toInteger(-1);
        insertRemaining(o, isComplete(row), known ? std::max<qint64>(size - row.value(L("done")).toInteger(), 0) : -1,
                        eta);
    }
    if (!withMaps) {
        o.remove(L("pieceMap"));
        o.remove(L("lackMap"));
    }
    return o;
}

[[nodiscard]] QJsonObject optionsJson(const QCborMap& m)
{
    const auto mode = [&m](const char* key) {
        return limitModeNames().value(static_cast<qsizetype>(m.value(L(key)).toInteger()), s("global"));
    };
    return QJsonObject{
        {s("downloadLimitKb"), m.value(L("downloadLimitKb")).toInteger()},
        {s("uploadLimitKb"), m.value(L("uploadLimitKb")).toInteger()},
        {s("maxPeers"), m.value(L("maxPeers")).toInteger()},
        {s("maxUploads"), m.value(L("maxUploads")).toInteger()},
        {s("ratioMode"), mode("ratioMode")},
        {s("ratio"), static_cast<double>(m.value(L("ratioPercent")).toInteger(100)) / 100.0},
        {s("seedTimeMode"), mode("seedTimeMode")},
        {s("seedTimeMinutes"), m.value(L("seedTimeMinutes")).toInteger()},
        {s("minSeedsMode"), mode("minSeedsMode")},
        {s("minSeeds"), m.value(L("minSeeds")).toInteger(2)},
    };
}

[[nodiscard]] QJsonArray listJson(const QCborMap& details, const char* key)
{
    return details.value(L(key)).toArray().toJsonArray();
}

[[nodiscard]] QString addOutcomeName(TorrentWebAddOutcome outcome)
{
    switch (outcome) {
    case TorrentWebAddOutcome::Added:      return s("added");
    case TorrentWebAddOutcome::Duplicate:  return s("duplicate");
    case TorrentWebAddOutcome::Invalid:    return s("invalid");
    case TorrentWebAddOutcome::NotRunning: return s("notRunning");
    case TorrentWebAddOutcome::Failed:     break;
    }
    return s("failed");
}

[[nodiscard]] Result addReply(const TorrentWebAddResult& r)
{
    const QJsonObject body{{s("id"), r.id}, {s("outcome"), addOutcomeName(r.outcome)},
                           {s("message"), r.message}};
    switch (r.outcome) {
    case TorrentWebAddOutcome::Added:      return ok(body);
    case TorrentWebAddOutcome::Duplicate:  return {409, body};
    case TorrentWebAddOutcome::Invalid:    return {400, body};
    case TorrentWebAddOutcome::NotRunning: return {503, body};
    case TorrentWebAddOutcome::Failed:     break;
    }
    return {500, body};
}

[[nodiscard]] QStringList stringList(const QJsonValue& v)
{
    QStringList out;
    for (const QJsonValue& item : v.toArray()) {
        if (const QString url = item.toString().trimmed(); !url.isEmpty())
            out.append(url);
    }
    return out;
}

[[nodiscard]] Result prefsUnavailable()
{
    return error(503, s("Preferences not available"));
}

/// Announce URLs of a JSON array: trimmed, deduped. Error: an English reason.
[[nodiscard]] std::expected<QStringList, QString> announceUrls(const QJsonValue& v, const char* field)
{
    if (!v.isArray())
        return std::unexpected(s("\"%1\" must be an array of announce URLs").arg(s(field)));
    QStringList out;
    for (const QJsonValue& item : v.toArray()) {
        if (!item.isString())
            return std::unexpected(s("\"%1\" holds a value that is no string").arg(s(field)));
        if (const QString url = item.toString().trimmed(); !url.isEmpty() && !out.contains(url))
            out.append(url);
    }
    if (const QString bad = Preferences::badAnnounceUrl(out); !bad.isEmpty())
        return std::unexpected(s("Not an announce URL: %1").arg(bad));
    return out;
}

} // namespace

void WebServer::addTorrentOperations()
{
    const auto add = [this](Operation op) { m_api.add(std::move(op)); };

    // Every per-torrent route: 503 without the engine, 404 for an unknown id.
    const auto withTorrent = [this](const Call& c, auto&& body) -> Result {
        if (!m_torrentBackend)
            return error(503, s("BitTorrent engine not available"));
        if (!m_torrentBackend->running())
            return notRunning();
        const QString id = c.str(L("id"));
        const QCborMap row = m_torrentBackend->torrent(id);
        if (row.isEmpty())
            return notFound();
        return body(id, row);
    };

    {
        Operation op = make("torrents.status", Method::Get, "/api/v1/torrents/status",
                            "BitTorrent engine state",
                            "Whether the engine runs (the bittorrent.enabled preference), its "
                            "listen port, DHT nodes, torrent count and total rates in bytes/s.");
        op.flags = ReadOnly;
        op.handler = [this](const Call&) {
            if (!m_torrentBackend)
                return error(503, s("BitTorrent engine not available"));
            return ok(m_torrentBackend->status().toJsonObject());
        };
        add(op);
    }
    // --- Default trackers (#302): before /torrents/{id}, the first matching route wins ---
    const auto defaultTrackers = [this] {
        return ok(QJsonObject{{s("items"), QJsonArray::fromStringList(m_preferences->btDefaultTrackers())}});
    };
    // stored as a GUI save does; the engine picks the list up for the next torrent
    const auto storeDefaultTrackers = [this, defaultTrackers](const QStringList& urls) -> Result {
        if (urls != m_preferences->btDefaultTrackers()) {
            const ApiBackend::PrefApplyReport report =
                m_apiBackend->applyPreferences({{s("btDefaultTrackers"), QCborArray::fromStringList(urls)}});
            if (!report.status.ok())
                return error(report.status.code, report.status.message);
        }
        return defaultTrackers();
    };
    const QString defaultTrackersNote = s(
        "Added to new public torrents (.torrent files and magnet links, from the GUI or "
        "here): each URL in a tier of its own after the torrent's trackers, duplicates "
        "skipped. Private (ALT) and I2P torrents get none; a magnet gets them once its "
        "metadata shows it is public. Torrents already in the list stay as they are. "
        "Announce URLs: http, https or udp. One bad URL and nothing is changed. The "
        "reply holds the list now.");
    {
        Operation op = make("torrents.defaultTrackers", Method::Get, "/api/v1/torrents/default-trackers",
                            "Default trackers for new torrents");
        op.description = defaultTrackersNote;
        op.flags = ReadOnly;
        op.mcpTool = s("torrents_default_trackers");
        op.handler = [this, defaultTrackers](const Call&) {
            return m_preferences ? defaultTrackers() : prefsUnavailable();
        };
        add(op);
    }
    {
        Operation op = make("torrents.setDefaultTrackers", Method::Put, "/api/v1/torrents/default-trackers",
                            "Replace the default trackers");
        op.description = s("One bad URL and nothing is changed. An empty array clears the list. The reply holds the list now.");
        op.mcpTool = s("torrents_default_trackers_set");
        op.params = {bodyArray(s("trackers"), s("Announce URLs, in order.")).req().range(0, 1000).of(ParamType::String)};
        op.handler = [this, storeDefaultTrackers](const Call& c) -> Result {
            if (!m_preferences || !m_apiBackend)
                return prefsUnavailable();
            const auto urls = announceUrls(c.args.value(L("trackers")), "trackers");
            if (!urls)
                return error(400, urls.error());
            return storeDefaultTrackers(*urls);
        };
        add(op);
    }
    {
        Operation op = make("torrents.editDefaultTrackers", Method::Patch, "/api/v1/torrents/default-trackers",
                            "Add or remove default trackers");
        op.description = s("One bad URL and nothing is changed. Added URLs go to the end of the list. The reply holds the list now.");
        op.mcpTool = s("torrents_default_trackers_edit");
        op.params = {
            bodyArray(s("add"), s("Announce URLs to add.")).of(ParamType::String),
            bodyArray(s("remove"), s("Announce URLs to remove.")).of(ParamType::String),
        };
        op.handler = [this, storeDefaultTrackers](const Call& c) -> Result {
            if (!m_preferences || !m_apiBackend)
                return prefsUnavailable();
            const QJsonValue addArg = c.args.value(L("add"));
            const QJsonValue removeArg = c.args.value(L("remove"));
            const auto added = addArg.isUndefined() ? QStringList{} : announceUrls(addArg, "add");
            if (!added)
                return error(400, added.error());
            const QStringList removed = stringList(removeArg);
            if (added->isEmpty() && removed.isEmpty())
                return error(400, s("Nothing to change"));
            QStringList list = m_preferences->btDefaultTrackers();
            list.removeIf([&removed](const QString& u) { return removed.contains(u); });
            for (const QString& url : *added)
                if (!list.contains(url))
                    list.append(url);
            return storeDefaultTrackers(list);
        };
        add(op);
    }
    {
        Operation op = make("torrents.clearDefaultTrackers", Method::Delete, "/api/v1/torrents/default-trackers",
                            "Clear the default trackers");
        op.description = s("New torrents get no trackers but their own. Torrents already in the "
                           "list keep theirs. The reply holds the (empty) list.");
        op.mcpTool = s("torrents_default_trackers_clear");
        op.handler = [this, storeDefaultTrackers](const Call&) -> Result {
            if (!m_preferences || !m_apiBackend)
                return prefsUnavailable();
            return storeDefaultTrackers({});
        };
        add(op);
    }
    {
        Operation op = make("torrents.list", Method::Get, "/api/v1/torrents", "List torrents",
                            "One row per torrent: state, progress, rates in bytes/s, peers, "
                            "seeds, ratio totals and dates (unix seconds); remaining: bytes "
                            "left, remainingTime: seconds (-1 = unknown). \"filter\" picks the "
                            "same groups as the filter bar of the Torrents tab. Empty while "
                            "BitTorrent is switched off.");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("torrents_list");
        op.params = {queryStr(s("filter"), s("Which torrents.")).oneOf(filterNames()).def(s("all")),
                     queryParam(), categoryParam()};
        op.handler = [this](const Call& c) {
            if (!m_torrentBackend)
                return error(503, s("BitTorrent engine not available"));
            const QString filter = c.str(L("filter"));
            const RowFilter names(c);
            QJsonArray rows;
            if (m_torrentBackend->running()) {
                for (const QCborValue& v : m_torrentBackend->torrents()) {
                    const QCborMap row = v.toMap();
                    if (matchesFilter(row, filter)
                        && names.matches({row.value(L("name")).toString(), row.value(L("category")).toInteger()}))
                        rows.append(rowJson(row, false));
                }
            }
            return pageOf(c, rows);
        };
        add(op);
    }
    {
        Operation op = make("torrents.add", Method::Post, "/api/v1/torrents", "Add a torrent",
                            "Either post the .torrent file itself as the request body (\"paused\", "
                            "\"category\" in the query string), or a JSON object with a magnet link. Saved to "
                            "the BitTorrent download folder. 409: already there (the reply "
                            "carries its id).");
        op.flags = RawBody;
        op.mcpTool = s("torrents_add_magnet");
        op.params = {
            bodyStr(s("magnet"), s("magnet: link.")).range(8, 65536),
            bodyBool(s("paused"), s("Add paused.")),
            bodyInt(s("category"), s("Category index; 0 = by the name.")).atLeast(0),
        };
        op.handler = [this](const Call& c) -> Result {
            if (!m_torrentBackend)
                return error(503, s("BitTorrent engine not available"));
            if (!m_torrentBackend->running())
                return notRunning();

            QString magnet = c.str(L("magnet"));
            bool paused = c.flag(L("paused"));
            QJsonValue category = c.args.value(L("category"));
            QByteArray torrentFile;
            if (c.request) {
                const QByteArray contentType =
                    c.request->headers().combinedValue(QByteArrayLiteral("Content-Type")).toLower();
                const QByteArray body = c.request->body();
                if (contentType.startsWith("application/json")) {
                    const QJsonDocument doc = QJsonDocument::fromJson(body);
                    if (!doc.isObject())
                        return error(400, s("Invalid JSON body"));
                    magnet = doc.object().value(L("magnet")).toString();
                    paused = doc.object().value(L("paused")).toBool();
                    category = doc.object().value(L("category"));
                } else {
                    torrentFile = body;
                    const QString p = QUrlQuery(c.request->query()).queryItemValue(s("paused"));
                    if (const QString cat = QUrlQuery(c.request->query()).queryItemValue(s("category")); !cat.isEmpty()) {
                        bool number = false;
                        category = cat.toInt(&number);
                        if (!number)
                            return error(400, s("Unknown category"));
                    }
                    paused = p == L("1") || p.compare(L("true"), Qt::CaseInsensitive) == 0;
                }
            }
            // checked here: a raw body goes past the parameter checks
            const int cat = category.isUndefined() || category.isNull() ? 0 : category.toInt(-1);
            if (cat < 0 || cat >= thePrefs.categoryCount())
                return error(400, s("Unknown category"));
            if (!torrentFile.isEmpty())
                return addReply(m_torrentBackend->addTorrentFile(torrentFile, {}, paused, cat));
            if (!magnet.startsWith(L("magnet:"), Qt::CaseInsensitive))
                return error(400, s("Post the .torrent as the request body, or a JSON "
                                    "object with a \"magnet\" link"));
            return addReply(m_torrentBackend->addMagnet(magnet, {}, paused, cat));
        };
        add(op);
    }
    {
        Operation op = make("torrents.get", Method::Get, "/api/v1/torrents/{id}", "One torrent",
                            "The list row plus its options, \"pieceMap\" (download progress) and "
                            "\"availabilityMap\" (peers having each piece): base64url, one byte "
                            "per bucket of pieces, 255 = all. The availability map is empty while "
                            "seeding.");
        op.flags = ReadOnly;
        op.mcpTool = s("torrents_get");
        op.params = {idParam()};
        op.handler = [withTorrent, this](const Call& c) {
            return withTorrent(c, [this](const QString& id, const QCborMap& row) {
                const QCborMap details = m_torrentBackend->details(id);
                QJsonObject o = rowJson(row, true);
                o.insert(L("availabilityMap"), details.value(L("availabilityMap")).toJsonValue());
                o.insert(L("options"), optionsJson(details.value(L("options")).toMap()));
                return ok(o);
            });
        };
        add(op);
    }
    {
        Operation op = make("torrents.edit", Method::Patch, "/api/v1/torrents/{id}",
                            "Change a torrent's category or options",
                            "Only the fields sent change. Speed limits in KiB/s, 0 = the global "
                            "limit; maxPeers / maxUploads 0 = the default. ratioMode / seedTimeMode / minSeedsMode: "
                            "global (the preferences), unlimited (seed forever) or custom (stop at "
                            "\"ratio\" / \"seedTimeMinutes\" / \"minSeeds\" other seeds). The reply "
                            "holds the options now.");
        op.mcpTool = s("torrents_set_options");
        op.params = {
            idParam(),
            bodyInt(s("downloadLimitKb"), s("KiB/s; 0 = global limit.")).range(0, 1048576),
            bodyInt(s("uploadLimitKb"), s("KiB/s; 0 = global limit.")).range(0, 1048576),
            bodyInt(s("maxPeers"), s("Connections; 0 = default.")).range(0, 65535),
            bodyInt(s("maxUploads"), s("Upload slots; 0 = default.")).range(0, 65535),
            bodyStr(s("ratioMode"), s("Seed ratio limit.")).oneOf(limitModeNames()),
            bodyNum(s("ratio"), s("Stop seeding at this ratio (custom).")).range(0.01, 1000),
            bodyStr(s("seedTimeMode"), s("Seed time limit.")).oneOf(limitModeNames()),
            bodyInt(s("seedTimeMinutes"), s("Stop seeding after (custom).")).range(1, 5256000),
            bodyStr(s("minSeedsMode"), s("Minimum seeds limit.")).oneOf(limitModeNames()),
            bodyInt(s("minSeeds"), s("Stop seeding once this many other seeds (custom).")).range(1, 100000),
            bodyInt(s("category"), s("Category index; 0 = none. The files stay where they are.")).atLeast(0),
        };
        op.handler = [withTorrent, this](const Call& c) {
            return withTorrent(c, [&c, this](const QString& id, const QCborMap&) -> Result {
                QCborMap options = m_torrentBackend->details(id).value(L("options")).toMap();
                bool any = false;
                const auto setInt = [&](const char* key) {
                    if (c.has(L(key))) {
                        options.insert(QString::fromLatin1(key), c.integer(L(key)));
                        any = true;
                    }
                };
                const auto setMode = [&](const char* key) {
                    if (c.has(L(key))) {
                        options.insert(QString::fromLatin1(key), limitModeNames().indexOf(c.str(L(key))));
                        any = true;
                    }
                };
                setInt("downloadLimitKb");
                setInt("uploadLimitKb");
                setInt("maxPeers");
                setInt("maxUploads");
                setMode("ratioMode");
                setMode("seedTimeMode");
                setInt("seedTimeMinutes");
                setMode("minSeedsMode");
                setInt("minSeeds");
                if (c.has(L("ratio"))) {
                    options.insert(s("ratioPercent"),
                                   static_cast<qint64>(std::lround(c.args.value(L("ratio")).toDouble() * 100)));
                    any = true;
                }
                if (!any && !c.has(L("category")))
                    return error(400, s("Nothing to change"));
                if (!categoryFits(c))
                    return error(400, s("Unknown category"));
                if (any && !m_torrentBackend->setOptions(id, options))
                    return error(409, s("The engine refused the options"));
                if (c.has(L("category")) && !m_torrentBackend->setCategory({id}, int(c.integer(L("category")))))
                    return error(409, s("The category was not taken"));
                QJsonObject now = optionsJson(m_torrentBackend->details(id).value(L("options")).toMap());
                now.insert(s("category"), m_torrentBackend->torrent(id).value(L("category")).toInteger());
                return ok(now);
            });
        };
        add(op);
    }
    {
        Operation op = make("torrents.remove", Method::Delete, "/api/v1/torrents/{id}",
                            "Remove a torrent", "With deleteFiles the downloaded data goes too.");
        op.flags = Destructive;
        op.mcpTool = s("torrents_remove");
        op.params = {idParam(),
                     queryBool(s("deleteFiles"), s("Also delete what was downloaded.")).def(false)};
        op.handler = [withTorrent, this](const Call& c) {
            return withTorrent(c, [&c, this](const QString& id, const QCborMap&) -> Result {
                if (!m_torrentBackend->remove(id, c.flag(L("deleteFiles"))))
                    return error(409, s("The engine refused to remove it"));
                return ok(QJsonObject{{s("ok"), true}, {s("id"), id}});
            });
        };
        add(op);
    }
    {
        Operation op = make("torrents.files", Method::Get, "/api/v1/torrents/{id}/files",
                            "Files of a torrent",
                            "index, path, size, done (bytes) and priority: 0 = not downloaded, "
                            "1 = low, 4 = normal, 7 = high. \"pad\" marks alignment padding. "
                            "\"availability\": share of the file's pieces some connected peer has, "
                            "0..1; -1 = N/A (seeding).");
        op.flags = ReadOnly;
        op.mcpTool = s("torrents_files");
        op.params = {idParam()};
        op.handler = [withTorrent, this](const Call& c) {
            return withTorrent(c, [this](const QString& id, const QCborMap&) {
                return ok(QJsonObject{{s("items"), listJson(m_torrentBackend->details(id), "files")}});
            });
        };
        add(op);
    }
    {
        Operation op = make("torrents.setFiles", Method::Patch, "/api/v1/torrents/{id}/files",
                            "Choose which files download",
                            "Gives the files listed one priority: 0 skips them, 1-7 downloads "
                            "them (4 = normal). The reply holds every file.");
        op.mcpTool = s("torrents_set_file_priority");
        op.params = {
            idParam(),
            bodyArray(s("files"), s("File indices.")).of(ParamType::Integer).atLeast(1).req(),
            bodyInt(s("priority"), s("0 = skip, 1 = low, 4 = normal, 7 = high.")).range(0, 7).req(),
        };
        op.handler = [withTorrent, this](const Call& c) {
            return withTorrent(c, [&c, this](const QString& id, const QCborMap&) -> Result {
                const QCborArray files = m_torrentBackend->details(id).value(L("files")).toArray();
                QList<int> priorities;
                priorities.reserve(files.size());
                for (const QCborValue& f : files)
                    priorities.append(static_cast<int>(f.toMap().value(L("priority")).toInteger(4)));
                const int priority = static_cast<int>(c.integer(L("priority")));
                for (const QJsonValue& v : c.args.value(L("files")).toArray()) {
                    const qint64 index = static_cast<qint64>(v.toDouble(-1));
                    if (index < 0 || index >= priorities.size())
                        return error(400, s("No file %1").arg(index));
                    priorities[static_cast<qsizetype>(index)] = priority;
                }
                if (!m_torrentBackend->setFilePriorities(id, priorities))
                    return error(409, s("The engine refused the priorities"));
                return ok(QJsonObject{{s("items"), listJson(m_torrentBackend->details(id), "files")}});
            });
        };
        add(op);
    }
    {
        Operation op = make("torrents.peers", Method::Get, "/api/v1/torrents/{id}/peers",
                            "Connected peers of a torrent",
                            "Rates in bytes/s. \"flags\" uses Transmission's letters: T uTP, O "
                            "optimistic unchoke, D/d downloading / interested but choked, U/u "
                            "uploading / they are interested but choked, K unchoked us, not "
                            "interested, ? we unchoked them, they are not interested, E encrypted, "
                            "h holepunched, H from DHT, X from PEX, I incoming.");
        op.flags = ReadOnly;
        op.mcpTool = s("torrents_peers");
        op.params = {idParam()};
        op.handler = [withTorrent, this](const Call& c) {
            return withTorrent(c, [this](const QString& id, const QCborMap&) {
                return ok(QJsonObject{{s("items"), listJson(m_torrentBackend->details(id), "peers")}});
            });
        };
        add(op);
    }
    {
        Operation op = make("torrents.trackers", Method::Get, "/api/v1/torrents/{id}/trackers",
                            "Trackers of a torrent",
                            "url, tier, working, message, the last scrape (seeds, peers, "
                            "downloaded; -1 = unknown) and nextAnnounce (unix seconds, -1 = none).");
        op.flags = ReadOnly;
        op.mcpTool = s("torrents_trackers");
        op.params = {idParam()};
        op.handler = [withTorrent, this](const Call& c) {
            return withTorrent(c, [this](const QString& id, const QCborMap&) {
                return ok(QJsonObject{{s("items"), listJson(m_torrentBackend->details(id), "trackers")}});
            });
        };
        add(op);
    }
    {
        Operation op = make("torrents.editTrackers", Method::Patch, "/api/v1/torrents/{id}/trackers",
                            "Add or remove trackers",
                            "Announce URLs; a new one joins a tier of its own. The reply holds "
                            "every tracker.");
        op.mcpTool = s("torrents_edit_trackers");
        op.params = {
            idParam(),
            bodyArray(s("add"), s("Announce URLs to add.")).of(ParamType::String),
            bodyArray(s("remove"), s("Announce URLs to remove.")).of(ParamType::String),
        };
        op.handler = [withTorrent, this](const Call& c) {
            return withTorrent(c, [&c, this](const QString& id, const QCborMap&) -> Result {
                const QStringList added = stringList(c.args.value(L("add")));
                const QStringList removed = stringList(c.args.value(L("remove")));
                if (added.isEmpty() && removed.isEmpty())
                    return error(400, s("Nothing to change"));
                if (const QString bad = Preferences::badAnnounceUrl(added); !bad.isEmpty())
                    return error(400, s("Not an announce URL: %1").arg(bad));
                if (!added.isEmpty() && !m_torrentBackend->addTrackers(id, added))
                    return error(409, s("The engine refused the trackers"));
                if (!removed.isEmpty() && !m_torrentBackend->removeTrackers(id, removed))
                    return error(409, s("The engine refused to remove the trackers"));
                return ok(QJsonObject{{s("items"), listJson(m_torrentBackend->details(id), "trackers")}});
            });
        };
        add(op);
    }
    {
        Operation op = make("torrents.action", Method::Post, "/api/v1/torrents/{id}/{action}",
                            "Pause, resume, recheck or reannounce a torrent",
                            "The new state shows in the list within about a second.");
        op.mcpTool = s("torrents_action");
        op.params = {idParam(), pathStr(s("action"), s("What to do.")).oneOf(actionNames())};
        op.handler = [withTorrent, this](const Call& c) {
            return withTorrent(c, [&c, this](const QString& id, const QCborMap&) -> Result {
                const QString action = c.str(L("action"));
                const bool done = action == L("pause")   ? m_torrentBackend->pause(id)
                                : action == L("resume")  ? m_torrentBackend->resume(id)
                                : action == L("recheck") ? m_torrentBackend->recheck(id)
                                                         : m_torrentBackend->reannounce(id);
                if (!done)
                    return error(409, s("The engine refused to %1 it").arg(action));
                return ok(QJsonObject{{s("ok"), true}, {s("id"), id}});
            });
        };
        add(op);
    }

    // Stream: token in the query, routed outside the table (WebServer.cpp)
    const auto fileIndexParam = [] {
        return pathInt(s("fileIndex"), s("Index of the file in the torrent; -1 = its largest video or audio file, else its largest.")).atLeast(-1);
    };
    {
        Operation op = make("torrents.preview", Method::Get, "/api/v1/torrents/{id}/{fileIndex}/preview",
                            "Byte-range stream of a torrent file",
                            "For media players. Authenticated by ?token=, a stream token (from "
                            "GET .../preview-link), not by the API key. A range not yet on disk waits "
                            "up to 60 seconds and its pieces are fetched first, \"Enable seeking in "
                            "downloads\" on or off. A file not selected for download: 406.");
        op.tag = s("Streams");
        op.flags = ReadOnly | RawStream;
        op.params = {idParam(), fileIndexParam(), queryStr(s("token"), s("Stream token.")).req()};
        add(op);
    }
    {
        Operation op = make("torrents.previewLink", Method::Get,
                            "/api/v1/torrents/{id}/{fileIndex}/preview-link",
                            "Player link for a torrent file",
                            "A URL of GET /torrents/{id}/{fileIndex}/preview with a new stream "
                            "token, as downloads.previewLink.");
        op.tag = s("Streams");
        op.flags = ReadOnly;
        op.mcpTool = s("torrents_preview_link");
        op.params = {idParam(), fileIndexParam()};
        op.handler = [withTorrent, this](const Call& c) {
            return withTorrent(c, [&c, this](const QString& id, const QCborMap&) -> Result {
                return apiPreviewLink(c, s("/api/v1/torrents/%1/%2/preview")
                                             .arg(QString::fromLatin1(QUrl::toPercentEncoding(id, ":")),
                                                  argStr(c.integer(L("fileIndex")))));
            });
        };
        add(op);
    }
}

#endif // EMULE_HAVE_BITTORRENT

} // namespace eMule
