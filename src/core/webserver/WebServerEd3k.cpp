#include "pch.h"
/// @file WebServerEd3k.cpp
/// @brief The /api/v1/ed3k and /api/v1/hoster operations: the two joins of the ed3k
///        module. Core never links it; both talk to a backend DaemonApp installs.

#include "webserver/WebServer.h"
#include "webserver/ApiOpBuilder.h"
#include "webserver/ApiRowFilter.h"
#include "webserver/JsonSerializers.h"
#include "utils/HosterLinkPrivacy.h"

#include <QCborMap>
#include <QCborValue>
#include <QJsonArray>
#include <QPromise>
#include <QRegularExpression>

#include <memory>

namespace eMule {

using namespace api;
using namespace api::build;

namespace {

using L = QLatin1StringView;

// --- ed3k ------------------------------------------------------------------

/// Ed3kDownloadInfo::State. Index = wire value.
const QStringList& ed3kStateNames()
{
    static const QStringList names{s("downloading"), s("paused"), s("verifying"), s("complete"), s("failed")};
    return names;
}

/// eMule's kPr* as the ed3k downloads take them. Index = wire value.
const QStringList& ed3kPriorityNames()
{
    static const QStringList names{s("low"), s("normal"), s("high"), s("veryHigh"), s("veryLow")};
    return names;
}

[[nodiscard]] Param rootParam()
{
    return pathStr(s("root"), s("ed3k root: 64 hexadecimal digits.")).range(64, 64);
}

[[nodiscard]] bool isHexRoot(const QString& root)
{
    static const QRegularExpression hex(QStringLiteral("^[0-9a-fA-F]{64}$"));
    return hex.match(root).hasMatch();
}

/// A GetEd3kDownloads row without the progress-bar bytes, plus state and priority as words.
[[nodiscard]] QJsonObject ed3kRowJson(const QCborMap& row)
{
    QCborMap m = row;
    for (const char* bar : {"blocks", "pending", "avail", "unverified", "blockSize", "pieceSize"})
        m.remove(QString::fromLatin1(bar));
    QJsonObject o = m.toJsonObject();
    const auto state = row.value(L("state")).toInteger();
    o.insert(L("state"), ed3kStateNames().value(int(state), s("unknown")));
    const auto priority = row.value(L("priority")).toInteger();
    o.insert(L("priority"), ed3kPriorityNames().value(int(priority), s("normal")));
    const qint64 size = row.value(L("size")).toInteger();
    insertRemainingAt(o, state == 3, size > 0 ? size - row.value(L("done")).toInteger() : -1,
                      row.value(L("rate")).toInteger());
    return o;
}

[[nodiscard]] Result ed3kUnavailable()
{
    return error(503, s("ed3k is not available: switched off, or not built"));
}

// --- hoster ----------------------------------------------------------------

/// Ed3kHosterJoin::State. Index = wire value.
const QStringList& hosterStateNames()
{
    static const QStringList names{s("matching"), s("lookingUp"), s("checking"), s("queued"), s("waiting"),
                                   s("downloading"), s("puzzle"), s("paused"), s("complete"), s("gone"),
                                   s("needsUser"), s("noResolver"), s("failed")};
    return names;
}

[[nodiscard]] QJsonObject hosterRowJson(const QCborMap& row)
{
    QJsonObject o = row.toJsonObject();
    const auto state = row.value(L("state")).toInteger();
    o.insert(L("state"), hosterStateNames().value(int(state), s("unknown")));
    o.insert(L("linkLooksPrivate"), linkLooksPrivate(row.value(L("url")).toString()));
    const qint64 size = row.value(L("size")).toInteger();
    insertRemainingAt(o, state == 8, size > 0 ? size - row.value(L("done")).toInteger() : -1,
                      row.value(L("speed")).toInteger());
    return o;
}

/// GetHosterProxyBuy as JSON; phase named (Ed3kProxyBuyer::Phase).
[[nodiscard]] QJsonObject proxyBuyJson(const QCborMap& info)
{
    static const QStringList names{s("idle"), s("searching"), s("noProxies"), s("overPrice"), s("noCredits"), s("hiding"),
                                   s("checking"), s("queued"), s("downloading"), s("paused"), s("spendCap"), s("tooLarge"),
                                   s("disputed"), s("verifying"), s("changed"), s("gone"), s("badLink"), s("ledgerDown")};
    QJsonObject o = info.toJsonObject();
    o.insert(L("phase"), names.value(int(info.value(L("phase")).toInteger()), s("unknown")));
    return o;
}

/// The hoster item @p id as GetHosterItems has it; empty: none.
[[nodiscard]] QCborMap hosterItem(const HosterWebBackend& backend, quint32 id)
{
    for (const QCborValue& v : backend.items())
        if (v.toMap().value(L("id")).toInteger() == qint64(id))
            return v.toMap();
    return {};
}

[[nodiscard]] Result hosterUnavailable()
{
    return error(503, s("Hoster downloads not available: ed3k off, or no hoster resolver"));
}

/// The links of a request: "link" and/or "links", trimmed, empty ones dropped.
[[nodiscard]] QStringList linksOf(const Call& c)
{
    QStringList links;
    if (c.has(L("link")))
        links.append(c.str(L("link")).trimmed());
    for (const QJsonValue& v : c.args.value(L("links")).toArray())
        links.append(v.toString().trimmed());
    links.removeAll(QString());
    return links;
}

} // namespace

// ---------------------------------------------------------------------------
// ed3k downloads
// ---------------------------------------------------------------------------

void WebServer::addEd3kOperations()
{
    const auto add = [this](Operation op) { m_api.add(std::move(op)); };

    // The row of @p root, else an error; the backend's state is checked first.
    const auto withDownload = [this](const Call& c, auto&& then) -> Result {
        if (!m_ed3kBackend || !m_ed3kBackend->available())
            return ed3kUnavailable();
        const QString root = c.str(L("root")).toLower();
        if (!isHexRoot(root))
            return error(400, s("Invalid root: 64 hexadecimal digits"));
        for (const QCborValue& v : m_ed3kBackend->downloads()) {
            const QCborMap row = v.toMap();
            if (row.value(L("root")).toString().compare(root, Qt::CaseInsensitive) == 0)
                return then(root, row);
        }
        return error(404, s("No such ed3k download"));
    };
    const auto rowOf = [this](const QString& root) -> QJsonObject {
        for (const QCborValue& v : m_ed3kBackend->downloads())
            if (v.toMap().value(L("root")).toString().compare(root, Qt::CaseInsensitive) == 0)
                return ed3kRowJson(v.toMap());
        return {};
    };

    {
        Operation op = make("ed3k.downloads", Method::Get, "/api/v1/ed3k/downloads", "ed3k",
                            "List ed3k downloads",
                            "The ed3k download queue (files named by a 64-hex BLAKE3 root). Sizes "
                            "are bytes, rate is bytes per second. remaining: bytes left, remainingTime: "
                            "seconds left at the current rate (-1 = unknown). A completed download stays "
                            "listed until cleared.");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("ed3k_downloads_list");
        op.params = {queryParam(), stateParam(), categoryParam()};
        op.handler = [this](const Call& c) {
            if (!m_ed3kBackend || !m_ed3kBackend->available())
                return ed3kUnavailable();
            const RowFilter filter(c);
            QJsonArray rows;
            for (const QCborValue& v : m_ed3kBackend->downloads()) {
                const QCborMap row = v.toMap();
                // single transfer mode lists torrent/Usenet/hoster rows here too: not ours
                const qint64 state = row.value(L("state")).toInteger();
                if (isHexRoot(row.value(L("root")).toString())
                    && filter.matches({row.value(L("name")).toString(), row.value(L("category")).toInteger(),
                                       row.value(L("rate")).toInteger(), state == 1, state == 3, state == 4}))
                    rows.append(ed3kRowJson(row));
            }
            return pageOf(c, rows);
        };
        add(op);
    }
    {
        Operation op = make("ed3k.add", Method::Post, "/api/v1/ed3k/downloads", "ed3k",
                            "Add ed3k downloads by link",
                            "Takes one ed3k file link or several. Answers per link whether it was "
                            "added, with the download's root.");
        op.mcpTool = s("ed3k_download_add");
        op.params = {
            bodyStr(s("link"), s("One ed3k file link.")).range(1, 8192),
            bodyArray(s("links"), s("Several ed3k file links.")).range(1, 100),
            bodyInt(s("category"), s("Category index from GET /categories; 0 = none.")).atLeast(0).def(0),
            bodyBool(s("paused"), s("Add in the paused state.")).def(false),
        };
        op.handler = [this](const Call& c) {
            if (!m_ed3kBackend || !m_ed3kBackend->available())
                return ed3kUnavailable();
            const QStringList links = linksOf(c);
            if (links.isEmpty())
                return error(400, s("Send 'link' or 'links'"));
            QJsonArray items;
            int added = 0;
            QString lastError;
            for (const QString& link : links) {
                const Ed3kWebBackend::AddResult r =
                    m_ed3kBackend->addLink(link, int(c.integer(L("category"))), c.flag(L("paused")));
                QJsonObject row{{s("link"), link}, {s("added"), !r.root.isEmpty()}};
                if (!r.root.isEmpty()) {
                    row.insert(s("root"), r.root);
                    ++added;
                } else {
                    row.insert(s("error"), r.error);
                    lastError = r.error;
                }
                items.append(row);
            }
            // one link that failed: its error, not a 200 with a row saying so
            if (links.size() == 1 && added == 0)
                return error(400, lastError.isEmpty() ? s("Not added") : lastError);
            return ok(QJsonObject{{s("added"), added}, {s("items"), items}});
        };
        add(op);
    }
    {
        Operation op = make("ed3k.clearCompleted", Method::Post, "/api/v1/ed3k/downloads/clear-completed",
                            "ed3k", "Remove completed ed3k downloads from the list",
                            "The files stay on disk and shared.");
        op.mcpTool = s("ed3k_downloads_clear_completed");
        op.handler = [this](const Call&) {
            if (!m_ed3kBackend || !m_ed3kBackend->available())
                return ed3kUnavailable();
            m_ed3kBackend->control({}, Ed3kWebBackend::Control::ClearCompleted, 0);
            return ok(QJsonObject{{s("ok"), true}});
        };
        add(op);
    }
    {
        Operation op = make("ed3k.nodes", Method::Get, "/api/v1/ed3k/nodes", "ed3k",
                            "ed3k Kad routing table contacts",
                            "One row per node: id, ip, port, family (4 or 6, the one dialled first), dual "
                            "(known over both), cc, distance (hex), fails, checkInS (seconds to the next "
                            "check) and agent (empty: not connected since the start).");
        op.flags = ReadOnly | Paged;
        op.handler = [this](const Call& c) {
            if (!m_ed3kBackend || !m_ed3kBackend->available())
                return ed3kUnavailable();
            return pageOf(c, m_ed3kBackend->kadContacts().toJsonArray());
        };
        add(op);
    }
    {
        // no MCP tool: ties peers to ledger accounts
        Operation op = make("ed3k.creditPeers", Method::Get, "/api/v1/ed3k/credit-peers", "ed3k",
                            "Credit addresses of connected peers",
                            "Peers connected now that stated a credit address (chain account) on a file "
                            "stream: node (hex), address (0x…), queued (it waits or downloads here; else it "
                            "is downloaded from) and proved (it showed that it holds the key). Hiding peers "
                            "are left out. Nothing is kept.");
        op.flags = ReadOnly | Paged;
        op.handler = [this](const Call& c) {
            if (!m_ed3kBackend || !m_ed3kBackend->available())
                return ed3kUnavailable();
            return pageOf(c, m_ed3kBackend->creditPeers().toJsonArray());
        };
        add(op);
    }
    {
        Operation op = make("ed3k.get", Method::Get, "/api/v1/ed3k/downloads/{root}", "ed3k",
                            "One ed3k download");
        op.flags = ReadOnly;
        op.mcpTool = s("ed3k_download_get");
        op.params = {rootParam()};
        op.handler = [withDownload](const Call& c) {
            return withDownload(c, [](const QString&, const QCborMap& row) { return ok(ed3kRowJson(row)); });
        };
        add(op);
    }
    {
        Operation op = make("ed3k.edit", Method::Patch, "/api/v1/ed3k/downloads/{root}", "ed3k",
                            "Change an ed3k download",
                            "Rename it, set its priority or category, or have the first and last "
                            "parts fetched first for a preview.");
        op.mcpTool = s("ed3k_download_edit");
        op.params = {
            rootParam(),
            bodyStr(s("name"), s("New file name.")).range(1, 255),
            bodyStr(s("priority"), s("Download priority.")).oneOf(ed3kPriorityNames()),
            bodyInt(s("category"), s("Category index from GET /categories; 0 = none.")).atLeast(0),
            bodyBool(s("previewFirst"), s("Fetch the parts a preview needs first.")),
        };
        op.handler = [this, withDownload, rowOf](const Call& c) {
            return withDownload(c, [&](const QString& root, const QCborMap&) -> Result {
                if (!c.has(L("name")) && !c.has(L("priority")) && !c.has(L("category"))
                    && !c.has(L("previewFirst")))
                    return error(400, s("Nothing to change: send name, priority, category or previewFirst"));
                using C = Ed3kWebBackend::Control;
                if (c.has(L("name"))) {
                    if (const QString why = m_ed3kBackend->rename(root, c.str(L("name"))); !why.isEmpty())
                        return error(409, why);
                }
                if (c.has(L("priority"))
                    && !m_ed3kBackend->control(root, C::Priority, ed3kPriorityNames().indexOf(c.str(L("priority")))))
                    return error(409, s("The priority was not taken"));
                if (c.has(L("category")) && !m_ed3kBackend->control(root, C::Category, c.integer(L("category"))))
                    return error(409, s("The category was not taken"));
                if (c.has(L("previewFirst"))
                    && !m_ed3kBackend->control(root, C::PreviewFirst, c.flag(L("previewFirst")) ? 1 : 0))
                    return error(409, s("Preview parts first was not taken"));
                return ok(rowOf(root));
            });
        };
        add(op);
    }
    {
        Operation op = make("ed3k.move", Method::Post, "/api/v1/ed3k/downloads/{root}/move", "ed3k",
                            "Move an unfinished ed3k download to another temp folder",
                            "Copies the part file over in the background; the download goes on.");
        op.mcpTool = s("ed3k_download_move");
        op.params = {rootParam(), bodyStr(s("folder"), s("Existing, writable folder.")).req().range(1, 4096)};
        op.handler = [this, withDownload](const Call& c) {
            return withDownload(c, [&](const QString& root, const QCborMap&) -> Result {
                if (const QString why = m_ed3kBackend->moveTo(root, c.str(L("folder"))); !why.isEmpty())
                    return error(409, why);
                return ok(QJsonObject{{s("ok"), true}, {s("root"), root}});
            });
        };
        add(op);
    }
    {
        Operation op = make("ed3k.cancel", Method::Post, "/api/v1/ed3k/downloads/{root}/cancel", "ed3k",
                            "Cancel an ed3k download",
                            "Removes it and its part file. A completed one leaves the list; with "
                            "deleteFile its file is deleted from disk too.");
        op.flags = Destructive;
        op.mcpTool = s("ed3k_download_cancel");
        op.params = {rootParam(), bodyBool(s("deleteFile"), s("A completed download: delete its file.")).def(false)};
        op.handler = [this, withDownload](const Call& c) {
            return withDownload(c, [&](const QString& root, const QCborMap&) -> Result {
                const auto action = c.flag(L("deleteFile")) ? Ed3kWebBackend::Control::CancelDelete
                                                            : Ed3kWebBackend::Control::Cancel;
                if (!m_ed3kBackend->control(root, action, 0))
                    return error(409, s("Not cancelled"));
                return ok(QJsonObject{{s("cancelled"), true}, {s("root"), root}});
            });
        };
        add(op);
    }
    {
        Operation op = make("ed3k.action", Method::Post, "/api/v1/ed3k/downloads/{root}/{action}", "ed3k",
                            "Pause or resume an ed3k download");
        op.mcpTool = s("ed3k_download_action");
        op.params = {rootParam(), pathStr(s("action"), s("What to do.")).oneOf({s("pause"), s("resume")})};
        op.handler = [this, withDownload, rowOf](const Call& c) {
            return withDownload(c, [&](const QString& root, const QCborMap&) -> Result {
                const bool pause = c.str(L("action")) == L("pause");
                m_ed3kBackend->control(root, pause ? Ed3kWebBackend::Control::Pause
                                                   : Ed3kWebBackend::Control::Resume, 0);
                return ok(rowOf(root));
            });
        };
        add(op);
    }
}

// ---------------------------------------------------------------------------
// Hoster downloads
// ---------------------------------------------------------------------------

void WebServer::addHosterOperations()
{
    const auto add = [this](Operation op) { m_api.add(std::move(op)); };
    const auto idParam = [] { return pathInt(s("id"), s("Hoster item id from GET /hoster.")).atLeast(0); };

    {
        Operation op = make("hoster.list", Method::Get, "/api/v1/hoster", "Hoster",
                            "List hoster downloads",
                            "Downloads from one-click hosters and web links, resolved by the "
                            "hoster plugins: state, size and done in bytes, speed in bytes/s, "
                            "package; remaining: bytes left, remainingTime: seconds at the current speed "
                            "(-1 = unknown). \"needsUser\" waits for a captcha or password in the app. viaProxy: "
                            "downloaded through hoster proxies; unverified: complete, downloaded that way and not proven, "
                            "so not shared; linkLooksPrivate: the link may carry a login or session; "
                            "missing: the folder of its files that is not available (disk unplugged), empty when there.");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("hoster_list");
        op.params = {queryParam(), stateParam(), categoryParam()};
        op.handler = [this](const Call& c) {
            if (!m_hosterBackend || !m_hosterBackend->available())
                return hosterUnavailable();
            const RowFilter filter(c);
            QJsonArray rows;
            for (const QCborValue& v : m_hosterBackend->items()) {
                const QCborMap row = v.toMap();
                const qint64 state = row.value(L("state")).toInteger();
                if (filter.matches({row.value(L("name")).toString(), row.value(L("category")).toInteger(),
                                    row.value(L("speed")).toInteger(), state == 7, state == 8, state == 9 || state == 12}))
                    rows.append(hosterRowJson(row));
            }
            return pageOf(c, rows);
        };
        add(op);
    }
    {
        Operation op = make("hoster.add", Method::Post, "/api/v1/hoster", "Hoster",
                            "Add hoster links",
                            "Links of file hosters, folders or web pages; each is resolved by a "
                            "hoster plugin. With \"package\" they form one new package.");
        op.mcpTool = s("hoster_add");
        op.params = {
            bodyStr(s("link"), s("One http(s) link.")).range(1, 8192),
            bodyArray(s("links"), s("Several links.")).range(1, 500),
            bodyStr(s("package"), s("Name of a new package for them.")).range(0, 255),
            bodyInt(s("category"), s("Category index; 0 = none.")).atLeast(0),
        };
        op.handler = [this](const Call& c) {
            if (!m_hosterBackend || !m_hosterBackend->available())
                return hosterUnavailable();
            const QStringList links = linksOf(c);
            if (links.isEmpty())
                return error(400, s("Send 'link' or 'links'"));
            if (!categoryFits(c))
                return error(400, s("Unknown category"));
            const int added = m_hosterBackend->addLinks(links.join(QLatin1Char('\n')), c.str(L("package")).trimmed(),
                                                        int(c.integer(L("category"))));
            if (added == 0)
                return error(400, s("No link was taken"));
            return ok(QJsonObject{{s("added"), added}});
        };
        add(op);
    }
    {
        Operation op = make("hoster.container", Method::Post, "/api/v1/hoster/container", "Hoster",
                            "Open a link container",
                            "A DLC, RSDF or CCF file, base64 in \"data\": all its links are "
                            "added. Answers once the container is decrypted.");
        op.mcpTool = s("hoster_open_container");
        op.params = {
            bodyStr(s("data"), s("The container file, base64.")).req().range(4, 16 * 1024 * 1024),
            bodyStr(s("fileName"), s("Its file name; the extension says the format.")).req().range(5, 255),
        };
        op.asyncHandler = [this](const Call& c) -> QFuture<Result> {
            if (!m_hosterBackend || !m_hosterBackend->available())
                return Registry::finished(hosterUnavailable());
            const auto decoded = QByteArray::fromBase64Encoding(c.str(L("data")).toLatin1(),
                                                                QByteArray::AbortOnBase64DecodingErrors);
            if (!decoded || decoded.decoded.isEmpty())
                return Registry::finished(error(400, s("'data' is not base64")));
            auto promise = std::make_shared<QPromise<Result>>();
            promise->start();
            QFuture<Result> future = promise->future();
            m_hosterBackend->openContainer(decoded.decoded, c.str(L("fileName")),
                [promise](int added, const QString& why) {
                    promise->addResult(added > 0 ? ok(QJsonObject{{s("added"), added}})
                                                 : error(422, why.isEmpty() ? s("No links in it") : why));
                    promise->finish();
                });
            return future;
        };
        add(op);
    }
    {
        Operation op = make("hoster.remove", Method::Post, "/api/v1/hoster/{id}/remove", "Hoster",
                            "Remove a hoster download",
                            "With deleteFile its file is deleted from disk too.");
        op.flags = Destructive;
        op.mcpTool = s("hoster_remove");
        op.params = {idParam(), bodyBool(s("deleteFile"), s("Delete its file too.")).def(false)};
        op.handler = [this](const Call& c) {
            if (!m_hosterBackend || !m_hosterBackend->available())
                return hosterUnavailable();
            const auto id = quint32(c.integer(L("id")));
            if (!m_hosterBackend->action(id, c.flag(L("deleteFile")) ? s("delete") : s("remove")))
                return error(404, s("No such hoster download"));
            return ok(QJsonObject{{s("removed"), true}, {s("id"), qint64(id)}});
        };
        add(op);
    }
    {
        Operation op = make("hoster.action", Method::Post, "/api/v1/hoster/{id}/{action}", "Hoster",
                            "Pause, resume or retry a hoster download");
        op.mcpTool = s("hoster_action");
        op.params = {idParam(),
                     pathStr(s("action"), s("What to do.")).oneOf({s("pause"), s("resume"), s("retry")})};
        op.handler = [this](const Call& c) {
            if (!m_hosterBackend || !m_hosterBackend->available())
                return hosterUnavailable();
            const auto id = quint32(c.integer(L("id")));
            if (!m_hosterBackend->action(id, c.str(L("action"))))
                return error(404, s("No such hoster download"));
            return ok(QJsonObject{{s("ok"), true}, {s("id"), qint64(id)}});
        };
        add(op);
    }
    {
        Operation op = make("hoster.priority", Method::Post, "/api/v1/hoster/{id}/priority", "Hoster",
                            "Set the priority of a hoster download",
                            "JDownloader's Priority: which queued download gets the next free stream. "
                            "-3 (lowest) to 3 (highest), 0 = default. With package the item's whole "
                            "package gets it; its items at 0 follow it.");
        op.mcpTool = s("hoster_priority");
        op.params = {idParam(), bodyInt(s("priority"), s("-3 (lowest) to 3 (highest), 0 = default.")).req().range(-3, 3),
                     bodyBool(s("package"), s("Set it on the item's package instead.")).def(false)};
        op.handler = [this](const Call& c) {
            if (!m_hosterBackend || !m_hosterBackend->available())
                return hosterUnavailable();
            const auto id = quint32(c.integer(L("id")));
            const QCborMap item = hosterItem(*m_hosterBackend, id);
            if (item.isEmpty())
                return error(404, s("No such hoster download"));
            const int prio = int(c.integer(L("priority")));
            const auto pkg = quint32(item.value(L("packageId")).toInteger());
            if (c.flag(L("package")) && pkg == 0)
                return error(400, s("The download is in no package"));
            const int done = c.flag(L("package")) ? m_hosterBackend->setPriority({pkg}, {}, prio)
                                                  : m_hosterBackend->setPriority({}, {id}, prio);
            if (done == 0)
                return error(409, s("Not taken"));
            return ok(QJsonObject{{s("ok"), true}, {s("id"), qint64(id)}, {s("priority"), prio}});
        };
        add(op);
    }
    {
        Operation op = make("hoster.edit", Method::Patch, "/api/v1/hoster/{id}", "Hoster",
                            "Set the category of a hoster download");
        op.mcpTool = s("hoster_category");
        op.params = {idParam(), bodyInt(s("category"), s("Category index; 0 = none.")).req().atLeast(0)};
        op.handler = [this](const Call& c) {
            if (!m_hosterBackend || !m_hosterBackend->available())
                return hosterUnavailable();
            if (!categoryFits(c))
                return error(400, s("Unknown category"));
            const auto id = quint32(c.integer(L("id")));
            if (m_hosterBackend->setCategory({id}, int(c.integer(L("category")))) == 0)
                return error(404, s("No such hoster download"));
            return ok(hosterRowJson(hosterItem(*m_hosterBackend, id)));
        };
        add(op);
    }
    addHosterProxyOperations();
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    addHosterUploadOperations();
#endif
}

#ifdef EMULE_HAVE_HOSTER_UPLOAD
void WebServer::addHosterUploadOperations()
{
    const auto add = [this](Operation op) { m_api.add(std::move(op)); };
    const auto unavailable = [] { return error(503, s("Hoster uploads not available: ed3k off, or turned off in Options")); };
    // shared files by eD2K hash, never by path
    const auto md4sOf = [](const Call& c) {
        QStringList out;
        if (c.has(L("hash")))
            out.append(c.str(L("hash")).trimmed().toLower());
        for (const QJsonValue& v : c.args.value(L("hashes")).toArray())
            out.append(v.toString().trimmed().toLower());
        out.removeAll(QString());
        return out;
    };
    const auto hashParams = [] {
        return QList<Param>{bodyStr(s("hash"), s("eD2K hash (32 hex) of a shared file.")).range(32, 32),
                            bodyArray(s("hashes"), s("More eD2K hashes of shared files."))};
    };
    {
        Operation op = make("hosterUpload.list", Method::Get, "/api/v1/hoster/upload", "Hoster",
                            "Uploads to file hosters",
                            "enabled, auto, dayBytes, keep (eD2K hashes) and jobs: id, md4, root, name, size, mode "
                            "(plain|sealed|original), partSize, hosts, copies, state (queued|packing|uploading|done|paused|failed), "
                            "uploaded, error, auto, why, volumes with name, size, root and links (host, url, at, offline).");
        op.flags = ReadOnly;
        op.mcpTool = s("hoster_uploads");
        op.handler = [this, unavailable](const Call&) {
            const auto r = m_hosterBackend ? m_hosterBackend->uploads() : std::nullopt;
            return r ? ok(r->toJsonObject()) : unavailable();
        };
        add(op);
    }
    {
        Operation op = make("hosterUpload.hosts", Method::Get, "/api/v1/hoster/upload/hosts", "Hoster",
                            "Hosters uploads can go to",
                            "ready, and hosts: host, domains, login (api|web|none), maxSize (bytes, 0 unknown), "
                            "videoOnly (takes video files only, sent as they are), manualOnly (like videoOnly ones never used by "
                            "automatic uploads), account (the account domain in Options › Hoster, empty: none), chosen.");
        op.flags = ReadOnly;
        op.mcpTool = s("hoster_upload_hosts");
        op.handler = [this, unavailable](const Call&) {
            const auto r = m_hosterBackend ? m_hosterBackend->uploadHosts() : std::nullopt;
            return r ? ok(r->toJsonObject()) : unavailable();
        };
        add(op);
    }
    {
        Operation op = make("hosterUpload.start", Method::Post, "/api/v1/hoster/upload", "Hoster",
                            "Upload shared files to file hosters",
                            "Packed into volumes of the part size, uploaded to the hosters with accounts, then the "
                            "links published over ed3k. hosts empty: the ones chosen in Options; mode: plain (any "
                            "unpacker) or sealed (encrypted, only ed3k clients read it). Video-only hosts get the "
                            "file itself, in a job of its own whose links are not published.");
        op.mcpTool = s("hoster_upload_start");
        op.params = hashParams() << bodyArray(s("hosts"), s("Account domains, in order; empty: the chosen ones."))
                                 << bodyStr(s("mode"), s("plain or sealed; empty: the Options default."))
                                        .oneOf({s("plain"), s("sealed"), QString()});
        op.handler = [this, unavailable, md4sOf](const Call& c) {
            if (!m_hosterBackend)
                return unavailable();
            const QStringList md4s = md4sOf(c);
            if (md4s.isEmpty())
                return error(400, s("hash or hashes required"));
            QStringList hosts;
            for (const QJsonValue& v : c.args.value(L("hosts")).toArray())
                hosts.append(v.toString());
            const QString mode = c.str(L("mode"));
            const int m = mode == L("plain") ? 0 : mode == L("sealed") ? 1 : -1;
            const auto ids = m_hosterBackend->startUpload(md4s, hosts, m);
            if (!ids)
                return error(409, ids.error());
            return ok(QJsonObject{{s("ok"), true}, {s("ids"), QJsonArray::fromStringList(*ids)}});
        };
        add(op);
    }
    {
        Operation op = make("hosterUpload.action", Method::Post, "/api/v1/hoster/upload/{id}/{op}", "Hoster",
                            "Pause, resume, retry, cancel or remove an upload",
                            "remove: the job dropped and its links withdrawn from ed3k; deleteRemote: removed at the "
                            "hosters too.");
        op.flags = Destructive;
        op.mcpTool = s("hoster_upload_action");
        op.params = {pathStr(s("id"), s("Job id from GET /hoster/upload.")).range(16, 16),
                     pathStr(s("op"), s("The action."))
                         .oneOf({s("pause"), s("resume"), s("retry"), s("cancel"), s("remove"), s("deleteRemote")})};
        op.handler = [this, unavailable](const Call& c) {
            if (!m_hosterBackend)
                return unavailable();
            if (const QString why = m_hosterBackend->uploadAction(c.str(L("id")), c.str(L("op"))); !why.isEmpty())
                return error(409, why);
            return ok(QJsonObject{{s("ok"), true}});
        };
        add(op);
    }
    {
        Operation op = make("hosterUpload.keep", Method::Post, "/api/v1/hoster/upload/keep", "Hoster",
                            "Mark shared files to keep on hosters",
                            "Automatic uploads take marked files first (Options › ed3k › Hoster Upload).");
        op.mcpTool = s("hoster_upload_keep");
        op.params = hashParams() << bodyBool(s("keep"), s("Mark, or unmark.")).req();
        op.handler = [this, unavailable, md4sOf](const Call& c) {
            if (!m_hosterBackend)
                return unavailable();
            const QStringList md4s = md4sOf(c);
            if (md4s.isEmpty())
                return error(400, s("hash or hashes required"));
            if (const QString why = m_hosterBackend->uploadKeep(md4s, c.flag(L("keep"))); !why.isEmpty())
                return error(409, why);
            return ok(QJsonObject{{s("ok"), true}});
        };
        add(op);
    }
}
#endif

void WebServer::addHosterProxyOperations()
{
    const auto add = [this](Operation op) { m_api.add(std::move(op)); };
    const auto idParam = [] { return pathInt(s("id"), s("Hoster item id from GET /hoster.")).atLeast(0); };
    {
        Operation op = make("hoster.proxy", Method::Get, "/api/v1/hoster/{id}/proxy", "Hoster",
                            "Proxies of a hoster download",
                            "What came through hoster proxies: phase, spent and spentToday (µ credits), "
                            "open samples, disputes, ownChecked (pieces fetched with the own account to compare), "
                            "ownInconclusive (of them other, too late to count), and per proxy node, site, floor and price (µ credits per MiB), "
                            "paid, pieces, state, note, resumeAt (unix s), sampled, ownSampled, host (the mirror it fetches). "
                            "mirrors: other links of the file with host, state, by (root, checksum or kad), note, pieces; "
                            "kadOnly: only Kad records say the links are one file.");
        op.flags = ReadOnly;
        op.mcpTool = s("hoster_proxy");
        op.params = {idParam()};
        op.handler = [this](const Call& c) {
            if (!m_hosterBackend || !m_hosterBackend->available())
                return hosterUnavailable();
            const auto info = m_hosterBackend->proxyBuy(quint32(c.integer(L("id"))));
            return info ? ok(proxyBuyJson(*info)) : error(404, s("Nothing downloaded through proxies"));
        };
        add(op);
    }
    {
        Operation op = make("hoster.proxyStart", Method::Post, "/api/v1/hoster/{id}/proxy", "Hoster",
                            "Download a hoster link through proxies",
                            "Other users' premium accounts fetch it, paid with credits within the proxy "
                            "preferences. The proxies learn the link and this node's address. Bytes fetched so far "
                            "without a known root are thrown away. A link with linkLooksPrivate (GET /hoster) "
                            "is refused with 409 unless allowPrivateLink is sent too.");
        op.flags = Destructive;
        op.mcpTool = s("hoster_proxy_start");
        op.params = {idParam(),
                     bodyBool(s("allowPrivateLink"), s("Send the link although it may carry a login or session.")).def(false)};
        op.handler = [this](const Call& c) {
            if (!m_hosterBackend || !m_hosterBackend->available())
                return hosterUnavailable();
            const auto id = quint32(c.integer(L("id")));
            const QCborMap item = hosterItem(*m_hosterBackend, id);
            if (item.isEmpty())
                return error(404, s("No such hoster download"));
            if (!c.flag(L("allowPrivateLink")) && linkLooksPrivate(item.value(L("url")).toString())) {
                Result r = error(409, s("The link may carry your login or session; send allowPrivateLink to go on"));
                QJsonObject body = r.body.toObject();
                body.insert(L("linkLooksPrivate"), true);
                r.body = body;
                return r;
            }
            if (const QString why = m_hosterBackend->setViaProxy(id, true); !why.isEmpty())
                return error(409, why);
            return ok(QJsonObject{{s("ok"), true}, {s("id"), qint64(id)}});
        };
        add(op);
    }
    {
        Operation op = make("hoster.proxyStop", Method::Post, "/api/v1/hoster/{id}/proxy/stop", "Hoster",
                            "Stop using proxies for a hoster download",
                            "Downloaded from the hoster again. What came through proxies and is not verified is "
                            "thrown away.");
        op.flags = Destructive;
        op.mcpTool = s("hoster_proxy_stop");
        op.params = {idParam()};
        op.handler = [this](const Call& c) {
            if (!m_hosterBackend || !m_hosterBackend->available())
                return hosterUnavailable();
            const auto id = quint32(c.integer(L("id")));
            if (hosterItem(*m_hosterBackend, id).isEmpty())
                return error(404, s("No such hoster download"));
            if (const QString why = m_hosterBackend->setViaProxy(id, false); !why.isEmpty())
                return error(409, why);
            return ok(QJsonObject{{s("ok"), true}, {s("id"), qint64(id)}});
        };
        add(op);
    }
    {
        Operation op = make("hosterProxy.cache", Method::Get, "/api/v1/hoster-proxy/cache", "Hoster",
                            "The proxy cache",
                            "Files this node's premium accounts fetched for others: running, cap and used (bytes), "
                            "seed (the default), rows with link id (hex), size, name, host, have and total (pieces), "
                            "lastUse, pinnedUntil (unix s), seed, whole, root, sold, uploaded, onDisk (bytes), users, error (why the last "
                            "fetch failed: captcha, login, quota, gone, private, plugin, hoster; empty: it did not).");
        op.flags = ReadOnly;
        op.mcpTool = s("hoster_proxy_cache");
        op.handler = [this](const Call&) {
            const QCborMap cache = m_hosterBackend ? m_hosterBackend->proxyCache() : QCborMap{};
            return cache.isEmpty() ? hosterUnavailable() : ok(cache.toJsonObject());
        };
        add(op);
    }
    // one entry of the cache: link id + size
    const auto entryParams = [] {
        return QList<Param>{pathStr(s("link"), s("Link id from the cache list.")).range(64, 64),
                            bodyInt(s("size"), s("Size from the cache list.")).req().atLeast(1)};
    };
    const auto act = [this](const Call& c, HosterWebBackend::CacheAction action) -> Result {
        if (!m_hosterBackend || !m_hosterBackend->available())
            return hosterUnavailable();
        const QString why = m_hosterBackend->proxyCacheAction(action, c.str(L("link")).toLower(), c.integer(L("size")),
                                                              c.str(L("folder")));
        if (!why.isEmpty())
            return error(409, why);
        return ok(QJsonObject{{s("ok"), true}});
    };
    {
        Operation op = make("hosterProxy.cacheSeed", Method::Post, "/api/v1/hoster-proxy/cache/{link}/seed", "Hoster",
                            "Seed a file of the proxy cache, or stop",
                            "Only whole files are seeded over ed3k.");
        op.mcpTool = s("hoster_proxy_cache_seed");
        op.params = entryParams() << bodyBool(s("on"), s("Seed it.")).req();
        op.handler = [act](const Call& c) {
            return act(c, c.flag(L("on")) ? HosterWebBackend::CacheAction::SeedOn : HosterWebBackend::CacheAction::SeedOff);
        };
        add(op);
    }
    {
        Operation op = make("hosterProxy.cacheRemove", Method::Post, "/api/v1/hoster-proxy/cache/{link}/remove", "Hoster",
                            "Remove a file from the proxy cache");
        op.flags = Destructive;
        op.mcpTool = s("hoster_proxy_cache_remove");
        op.params = entryParams();
        op.handler = [act](const Call& c) { return act(c, HosterWebBackend::CacheAction::Remove); };
        add(op);
    }
    {
        Operation op = make("hosterProxy.cacheExport", Method::Post, "/api/v1/hoster-proxy/cache/{link}/export", "Hoster",
                            "Write a decrypted copy of a cached file to a folder of the server",
                            "Whole files only, under the name the hoster tells; in the background, a log line tells "
                            "the end.");
        op.mcpTool = s("hoster_proxy_cache_export");
        op.params = entryParams() << bodyStr(s("folder"), s("Existing, writable folder.")).req().range(1, 4096);
        op.handler = [act](const Call& c) { return act(c, HosterWebBackend::CacheAction::Export); };
        add(op);
    }
}

} // namespace eMule
