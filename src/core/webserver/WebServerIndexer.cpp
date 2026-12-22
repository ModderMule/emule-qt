#include "pch.h"
/// @file WebServerIndexer.cpp
/// @brief The /api/v1/indexers and /api/v1/indexer operations: newznab (Usenet) and
///        torznab (torrent) indexer searches. Core never links the indexer module;
///        the searches go through a backend DaemonApp installs.

#include "webserver/WebServer.h"
#include "webserver/ApiOpBuilder.h"
#include "prefs/IndexerConfig.h"
#include "prefs/Preferences.h"

#include <QCborMap>
#include <QJsonArray>
#include <QPromise>

#include <algorithm>
#include <memory>

namespace eMule {

using namespace api;
using namespace api::build;

namespace {

using L = QLatin1StringView;

[[nodiscard]] QString indexerKindName(IndexerKind kind)
{
    switch (kind) {
    case IndexerKind::Torznab: return s("torrent");
    case IndexerKind::Both:    return s("both");
    case IndexerKind::Newznab: break;
    }
    return s("usenet");
}

[[nodiscard]] IndexerKind indexerKindOf(const QString& network)
{
    if (network == L("torrent") || network == L("torznab"))
        return IndexerKind::Torznab;
    if (network == L("both"))
        return IndexerKind::Both;
    return IndexerKind::Newznab;
}

/// The list's row; the key is write-only, only whether one is stored shows.
[[nodiscard]] QJsonObject indexerRow(const IndexerConfig& config)
{
    return QJsonObject{{s("name"), config.name},
                       {s("network"), indexerKindName(config.kind)},
                       {s("enabled"), config.enabled},
                       {s("hasApiKey"), !config.apiKey.isEmpty()}};
}

/// Index of the account called @p name (case-insensitive, as the prefs match), or -1.
[[nodiscard]] qsizetype indexerIndex(const QList<IndexerConfig>& configs, const QString& name)
{
    const QString key = IndexerConfig{.name = name}.key();
    const auto it = std::ranges::find(configs, key, &IndexerConfig::key);
    return it == configs.end() ? -1 : it - configs.begin();
}

[[nodiscard]] QStringList networkNames()
{
    return {s("usenet"), s("torrent"), s("both"), s("newznab"), s("torznab")};
}

[[nodiscard]] Param indexerNameParam()
{
    return pathStr(s("name"), s("The indexer's name, as GET /indexers lists it.")).range(1, 100);
}

[[nodiscard]] Param searchIdParam()
{
    return pathInt(s("id"), s("Id returned by POST /indexer/searches.")).atLeast(1);
}

[[nodiscard]] Result indexerUnavailable()
{
    return error(503, s("Indexer searches are not available yet"));
}

[[nodiscard]] QList<int> intsOf(const QJsonValue& array)
{
    QList<int> out;
    for (const QJsonValue& v : array.toArray())
        out.append(v.toInt());
    return out;
}

[[nodiscard]] QStringList stringsOf(const QJsonValue& array)
{
    QStringList out;
    for (const QJsonValue& v : array.toArray())
        if (const QString t = v.toString().trimmed(); !t.isEmpty())
            out.append(t);
    return out;
}

/// A grab's answer: 200 with where it went, else the Usenet add's codes (409 asks
/// a question "force" answers), 422 a refused torrent, 502 a failed fetch.
[[nodiscard]] Result grabResult(const IndexerWebBackend::GrabResult& r)
{
    if (r.ok) {
        QJsonObject body{{s("target"), r.target}, {s("id"), r.id}};
        if (r.usenetOutcome >= 0)
            body.insert(L("outcome"), r.usenetOutcome);
        return ok(body);
    }
    int code = 502;
    if (r.target == L("usenet")) {
        switch (UsenetWebAddOutcome(r.usenetOutcome)) {
        case UsenetWebAddOutcome::Duplicate:
        case UsenetWebAddOutcome::AlreadyDownloaded:
        case UsenetWebAddOutcome::EpisodeDuplicate: code = 409; break;
        case UsenetWebAddOutcome::Invalid:          code = 422; break;
        default:                                    code = 500; break;
        }
    } else if (r.target == L("torrent")) {
        code = 422;
    }
    QJsonObject body{{s("error"), QJsonObject{{s("code"), code}, {s("message"), r.error}}}};
    if (!r.target.isEmpty())
        body.insert(L("target"), r.target);
    if (r.usenetOutcome >= 0)
        body.insert(L("outcome"), r.usenetOutcome);
    return {code, body};
}

} // namespace

void WebServer::addIndexerOperations()
{
    const auto add = [this](Operation op) { m_api.add(std::move(op)); };

    {
        Operation op = make("indexers.list", Method::Get, "/api/v1/indexers", "Indexers",
                            "List the configured indexers",
                            "newznab (usenet) and torznab (torrent) accounts set up in Options; "
                            "\"both\" serves either search. Names go in the \"indexers\" of a search.");
        op.flags = ReadOnly;
        op.mcpTool = s("indexers_list");
        op.handler = [](const Call&) {
            QJsonArray rows;
            for (const IndexerConfig& config : thePrefs.indexers())
                rows.append(indexerRow(config));
            return ok(rows);
        };
        add(op);
    }
    addIndexerAccountOperations();
    {
        Operation op = make("indexer.searches", Method::Get, "/api/v1/indexer/searches", "Indexers",
                            "List indexer searches",
                            "Every newznab/torznab search, the app's own included: running says "
                            "whether accounts are still paging, count is the rows so far.");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("indexer_searches_list");
        op.handler = [this](const Call& c) {
            if (!m_indexerBackend || !m_indexerBackend->available())
                return indexerUnavailable();
            QJsonArray rows;
            for (const QCborValue& v : m_indexerBackend->searches())
                rows.append(v.toMap().toJsonObject());
            return pageOf(c, rows);
        };
        add(op);
    }
    {
        Operation op = make("indexer.start", Method::Post, "/api/v1/indexer/searches", "Indexers",
                            "Search the indexers",
                            "Asks every enabled newznab (network usenet) or torznab (network "
                            "torrent) account at once; rows arrive as each answers, so poll the "
                            "results until running is false. Needs a query, categories or an "
                            "IMDb id. 409 when no indexer serves the network.");
        op.mcpTool = s("indexer_search_start");
        op.params = {
            bodyStr(s("query"), s("Words to search for.")).range(0, 255),
            bodyStr(s("network"), s("usenet (newznab) or torrent (torznab).")).oneOf({s("usenet"), s("torrent")})
                .def(s("usenet")),
            bodyStr(s("mode"), s("search; tvsearch and movie take season/episode and imdb.")).oneOf(
                {s("search"), s("tvsearch"), s("movie")}).def(s("search")),
            bodyArray(s("categories"), s("newznab category ids, e.g. 2000 movies, 5000 TV.")).of(ParamType::Integer)
                .range(0, 50),
            bodyStr(s("season"), s("tvsearch: season number.")).range(0, 10),
            bodyStr(s("episode"), s("tvsearch: episode number.")).range(0, 10),
            bodyStr(s("imdb"), s("IMDb id, with or without \"tt\".")).range(0, 20),
            bodyInt(s("minSize"), s("Smallest size in bytes.")).atLeast(0),
            bodyInt(s("maxSize"), s("Largest size in bytes; 0 = no limit.")).atLeast(0),
            bodyArray(s("indexers"), s("Only these indexer names (GET /indexers); default all.")).range(0, 50),
        };
        op.handler = [this](const Call& c) {
            if (!m_indexerBackend || !m_indexerBackend->available())
                return indexerUnavailable();
            IndexerWebBackend::Query q;
            q.text = c.str(L("query"));
            q.torrents = c.str(L("network")) == L("torrent");
            q.mode = c.str(L("mode"));
            q.categories = intsOf(c.args.value(L("categories")));
            q.season = c.str(L("season"));
            q.episode = c.str(L("episode"));
            q.imdbId = c.str(L("imdb"));
            q.minSize = c.integer(L("minSize"));
            q.maxSize = c.integer(L("maxSize"));
            q.indexers = stringsOf(c.args.value(L("indexers")));
            const IndexerWebBackend::StartResult r = m_indexerBackend->start(q);
            if (r.id == 0)
                return error(r.noIndexer ? 409 : 400, r.error);
            return ok(QJsonObject{{s("id"), qint64(r.id)}});
        };
        add(op);
    }
    {
        Operation op = make("indexer.get", Method::Get, "/api/v1/indexer/searches/{id}", "Indexers",
                            "One indexer search");
        op.flags = ReadOnly;
        op.mcpTool = s("indexer_search_get");
        op.params = {searchIdParam()};
        op.handler = [this](const Call& c) {
            if (!m_indexerBackend || !m_indexerBackend->available())
                return indexerUnavailable();
            const auto summary = m_indexerBackend->search(quint32(c.integer(L("id"))));
            if (!summary)
                return error(404, s("Search not found"));
            return ok(summary->toJsonObject());
        };
        add(op);
    }
    {
        Operation op = make("indexer.results", Method::Get, "/api/v1/indexer/searches/{id}/results",
                            "Indexers", "Results of an indexer search",
                            "In arrival order. isUsenet false: a torrent row. grabs and seeders "
                            "say how popular a release is; password: the indexer flags an "
                            "archive password; confidence and fakeReasons judge the row.");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("indexer_search_results");
        op.params = {searchIdParam()};
        op.handler = [this](const Call& c) {
            if (!m_indexerBackend || !m_indexerBackend->available())
                return indexerUnavailable();
            const auto rows = m_indexerBackend->results(quint32(c.integer(L("id"))));
            if (!rows)
                return error(404, s("Search not found"));
            return pageOf(c, rows->toJsonArray());
        };
        add(op);
    }
    {
        Operation op = make("indexer.download", Method::Post, "/api/v1/indexer/searches/{id}/download",
                            "Indexers", "Download an indexer result",
                            "Fetches the row's .nzb, .torrent or magnet (one of the indexer's "
                            "daily grabs) and adds it: an NZB to the Usenet queue, a torrent to "
                            "Torrents. Answers once it is added. 409 asks a question — already "
                            "downloaded — that \"force\" answers.");
        op.mcpTool = s("indexer_download");
        op.params = {
            searchIdParam(),
            bodyStr(s("result"), s("The row's id from the results.")).req().range(1, 1024),
            bodyInt(s("category"), s("Category index from GET /categories; 0 = none.")).atLeast(0).def(0),
            bodyInt(s("priority"), s("Usenet: -2 (lowest) to 2 (highest).")).range(-2, 2).def(0),
            bodyBool(s("paused"), s("Add paused.")).def(false),
            bodyBool(s("force"), s("Usenet: add even though downloaded before.")).def(false),
        };
        op.asyncHandler = [this](const Call& c) -> QFuture<Result> {
            if (!m_indexerBackend || !m_indexerBackend->available())
                return Registry::finished(indexerUnavailable());
            const auto id = quint32(c.integer(L("id")));
            if (!m_indexerBackend->search(id))
                return Registry::finished(error(404, s("Search not found")));
            if (c.integer(L("category")) >= qint64(thePrefs.categoryCount()))
                return Registry::finished(error(400, s("Unknown category")));
            auto promise = std::make_shared<QPromise<Result>>();
            promise->start();
            QFuture<Result> future = promise->future();
            m_indexerBackend->grab(id, c.str(L("result")),
                                   {.force = c.flag(L("force")), .category = int(c.integer(L("category"))),
                                    .priority = int(c.integer(L("priority"))), .paused = c.flag(L("paused"))},
                                   [promise](const IndexerWebBackend::GrabResult& r) {
                promise->addResult(grabResult(r));
                promise->finish();
            });
            return future;
        };
        add(op);
    }
    {
        Operation op = make("indexer.stop", Method::Post, "/api/v1/indexer/searches/{id}/stop", "Indexers",
                            "Stop an indexer search", "The rows so far stay.");
        op.mcpTool = s("indexer_search_stop");
        op.params = {searchIdParam()};
        op.handler = [this](const Call& c) {
            if (!m_indexerBackend || !m_indexerBackend->available())
                return indexerUnavailable();
            if (!m_indexerBackend->stop(quint32(c.integer(L("id")))))
                return error(404, s("Search not found"));
            return ok(QJsonObject{{s("stopped"), true}});
        };
        add(op);
    }
    {
        Operation op = make("indexer.remove", Method::Delete, "/api/v1/indexer/searches/{id}", "Indexers",
                            "Stop an indexer search and drop its results");
        op.mcpTool = s("indexer_search_remove");
        op.params = {searchIdParam()};
        op.handler = [this](const Call& c) {
            if (!m_indexerBackend || !m_indexerBackend->available())
                return indexerUnavailable();
            if (!m_indexerBackend->remove(quint32(c.integer(L("id")))))
                return error(404, s("Search not found"));
            return ok(QJsonObject{{s("removed"), true}});
        };
        add(op);
    }
}

/// Add, change, remove and test accounts. Stored through the backend, so the
/// Options page's validation applies; API keys are write-only.
void WebServer::addIndexerAccountOperations()
{
    const auto add = [this](Operation op) { m_api.add(std::move(op)); };
    // the whole list goes back, like the Options page saves it: 422 = refused
    const auto save = [this](const QList<IndexerConfig>& configs) -> std::optional<Result> {
        if (const QString why = m_indexerBackend->saveAccounts(configs); !why.isEmpty())
            return error(422, why);
        return std::nullopt;
    };

    {
        Operation op = make("indexers.add", Method::Post, "/api/v1/indexers", "Indexers",
                            "Add an indexer",
                            "A newznab (usenet), torznab (torrent) or \"both\" account, e.g. "
                            "Prowlarr. 409 when the name is taken; 422 when the URL is unusable "
                            "or the list is full.");
        op.mcpTool = s("indexer_add");
        op.params = {
            bodyStr(s("name"), s("Display name; unique, case ignored.")).req().range(1, 100),
            bodyStr(s("url"), s("API URL; a bare host gets /api appended.")).req().range(1, 2048),
            bodyStr(s("network"), s("usenet (newznab), torrent (torznab) or both.")).oneOf(networkNames())
                .def(s("usenet")),
            bodyBool(s("enabled"), s("Used by searches.")).def(true),
            bodyStr(s("apiKey"), s("Provider API key; write-only.")).range(0, 512),
        };
        op.handler = [this, save](const Call& c) {
            if (!m_indexerBackend)
                return indexerUnavailable();
            QList<IndexerConfig> configs = thePrefs.indexers();
            const QString name = c.str(L("name")).trimmed();
            if (indexerIndex(configs, name) >= 0)
                return error(409, s("An indexer called \"%1\" exists already").arg(name));
            IndexerConfig config{.name = name,
                                 .url = c.str(L("url")).trimmed(),
                                 .apiKey = c.str(L("apiKey")).trimmed(),
                                 .kind = indexerKindOf(c.str(L("network"))),
                                 .enabled = c.flag(L("enabled")),
                                 .timeoutMs = thePrefs.indexerTimeoutSeconds() * 1000};
            configs.append(config);
            if (auto refused = save(configs))
                return *refused;
            return ok(indexerRow(config));
        };
        add(op);
    }
    {
        Operation op = make("indexers.edit", Method::Patch, "/api/v1/indexers/{name}", "Indexers",
                            "Change an indexer",
                            "Only the fields sent change. No apiKey keeps the stored one, an "
                            "empty one clears it. A url with another scheme, host or port drops "
                            "the stored key: send apiKey again. A new name must not be taken (409).");
        op.mcpTool = s("indexer_edit");
        op.params = {
            indexerNameParam(),
            bodyStr(s("newName"), s("Rename to this.")).range(1, 100),
            bodyStr(s("url"), s("API URL; a bare host gets /api appended.")).range(1, 2048),
            bodyStr(s("network"), s("usenet (newznab), torrent (torznab) or both.")).oneOf(networkNames()),
            bodyBool(s("enabled"), s("Used by searches.")),
            bodyStr(s("apiKey"), s("Provider API key; write-only. Empty clears it.")).range(0, 512),
        };
        op.handler = [this, save](const Call& c) {
            if (!m_indexerBackend)
                return indexerUnavailable();
            QList<IndexerConfig> configs = thePrefs.indexers();
            const qsizetype i = indexerIndex(configs, c.str(L("name")));
            if (i < 0)
                return error(404, s("Indexer not found"));
            IndexerConfig& config = configs[i];
            if (c.has(L("newName"))) {
                const QString name = c.str(L("newName")).trimmed();
                if (const qsizetype other = indexerIndex(configs, name); other >= 0 && other != i)
                    return error(409, s("An indexer called \"%1\" exists already").arg(name));
                config.name = name;
            }
            if (c.has(L("url"))) {
                const QString url = c.str(L("url")).trimmed();
                if (!sameUrlOrigin(url, config.url))   // the stored key stays with its server
                    config.apiKey.clear();
                config.url = url;
            }
            if (c.has(L("network")))
                config.kind = indexerKindOf(c.str(L("network")));
            if (c.has(L("enabled")))
                config.enabled = c.flag(L("enabled"));
            if (c.has(L("apiKey")))
                config.apiKey = c.str(L("apiKey")).trimmed();
            const IndexerConfig changed = config;
            if (auto refused = save(configs))
                return *refused;
            return ok(indexerRow(changed));
        };
        add(op);
    }
    {
        Operation op = make("indexers.delete", Method::Delete, "/api/v1/indexers/{name}", "Indexers",
                            "Remove an indexer", "Its stored API key and cached categories go too.");
        op.mcpTool = s("indexer_delete");
        op.params = {indexerNameParam()};
        op.handler = [this, save](const Call& c) {
            if (!m_indexerBackend)
                return indexerUnavailable();
            QList<IndexerConfig> configs = thePrefs.indexers();
            const qsizetype i = indexerIndex(configs, c.str(L("name")));
            if (i < 0)
                return error(404, s("Indexer not found"));
            configs.removeAt(i);
            if (auto refused = save(configs))
                return *refused;
            return ok(QJsonObject{{s("removed"), true}});
        };
        add(op);
    }
    {
        Operation op = make("indexers.test", Method::Post, "/api/v1/indexers/test", "Indexers",
                            "Test an indexer connection",
                            "Reads the indexer's capabilities. With only a name: the stored "
                            "account. Fields sent override it, so an account can be checked "
                            "before it is added; no apiKey uses the stored one unless url "
                            "changes. Answers 200 "
                            "either way: ok says whether the indexer answered.");
        op.mcpTool = s("indexer_test");
        op.params = {
            bodyStr(s("name"), s("A stored account to test, or start from.")).range(0, 100),
            bodyStr(s("url"), s("API URL; needed when no stored account is named.")).range(0, 2048),
            bodyStr(s("network"), s("usenet (newznab), torrent (torznab) or both.")).oneOf(networkNames()),
            bodyStr(s("apiKey"), s("Provider API key; never echoed.")).range(0, 512),
        };
        op.asyncHandler = [this](const Call& c) -> QFuture<Result> {
            if (!m_indexerBackend || !m_indexerBackend->available())
                return Registry::finished(indexerUnavailable());
            const QList<IndexerConfig> configs = thePrefs.indexers();
            const QString name = c.str(L("name")).trimmed();
            const qsizetype i = name.isEmpty() ? -1 : indexerIndex(configs, name);
            IndexerConfig config;
            if (i >= 0)
                config = configs[i];
            else if (!c.has(L("url")))
                return Registry::finished(error(name.isEmpty() ? 400 : 404,
                    name.isEmpty() ? s("Send a url, or the name of a stored indexer")
                                   : s("Indexer not found")));
            else
                config = {.name = name, .timeoutMs = thePrefs.indexerTimeoutSeconds() * 1000};
            if (c.has(L("url"))) {
                const QString url = c.str(L("url")).trimmed();
                // the stored key only ever goes to its own URL: write-only means no
                // test against a URL of the caller's choosing can read it back
                if (url != config.url)
                    config.apiKey.clear();
                config.url = url;
            }
            if (c.has(L("network")))
                config.kind = indexerKindOf(c.str(L("network")));
            if (c.has(L("apiKey")))
                config.apiKey = c.str(L("apiKey")).trimmed();

            auto promise = std::make_shared<QPromise<Result>>();
            promise->start();
            QFuture<Result> future = promise->future();
            const QString why = m_indexerBackend->testAccount(
                config, [promise](const IndexerWebBackend::TestResult& r) {
                QJsonObject body{{s("ok"), r.ok}};
                if (r.ok)
                    body.insert(L("message"), r.message);
                else
                    body.insert(L("error"), r.error);
                promise->addResult(ok(body));
                promise->finish();
            });
            if (!why.isEmpty())
                return Registry::finished(error(422, why));
            return future;
        };
        add(op);
    }
}

} // namespace eMule
