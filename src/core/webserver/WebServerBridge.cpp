#include "pch.h"
/// @file WebServerBridge.cpp
/// @brief The web pages' way to the REST operation table: POST /ui/api and GET /ui/events on
///        the session cookie, plus the operations the pages needed and the table lacked.
///
/// Only operations listed in kBridgeOps run here. The REST API itself gains no new
/// credential: its routes still take the API key and nothing else.

#include "webserver/WebServer.h"
#include "webserver/ApiBackend.h"
#include "webserver/ApiEventHub.h"
#include "webserver/ApiOpBuilder.h"
#include "webserver/JsonSerializers.h"
#include "webserver/WebSessionManager.h"
#include "webserver/WebTemplateStrings.h"

#include "app/AppContext.h"
#include "app/CoreInfo.h"
#include "app/CoreOps.h"
#include "app/TranslationRouter.h"
#include "client/ClientCredits.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "files/KnownFile.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "friends/Friend.h"
#include "friends/FriendList.h"
#include "geo/GeoIpUpdater.h"
#include "geo/IP2Country.h"
#include "ipfilter/IPFilter.h"
#include "ipfilter/IpFilterUpdater.h"
#include "kademlia/KadSearchManager.h"
#include "kademlia/KadUInt128.h"
#include "kademlia/Kademlia.h"
#include "net/EMSocket.h"
#include "prefs/Preferences.h"
#include "search/SearchList.h"
#include "search/SearchStarter.h"
#include "server/Server.h"
#include "server/ServerList.h"
#include "stats/StatsHistory.h"
#include "stats/StatsSnapshot.h"
#include "transfer/DownloadQueue.h"
#include "utils/ArgStr.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"

#include <QCborMap>
#include <QDir>
#include <QHttpServer>
#include <QHttpServerRequest>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPromise>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <memory>

namespace eMule {

using namespace api;
using namespace api::build;

namespace {

using L = QLatin1StringView;

/// An operation a web page may run. Guests get the ones that show nothing about
/// other peers, folders or settings.
struct BridgeOp {
    L id;
    bool guest = false;
};

constexpr BridgeOp kBridgeOps[] = {
    {L("downloads.edit")}, {L("downloads.sources")}, {L("downloads.details"), true}, {L("downloads.a4af")},
    {L("uploads.list")}, {L("uploads.queue")},
    {L("clients.list")}, {L("clients.get")}, {L("clients.browse")}, {L("clients.unban")},
    {L("shared.details"), true}, {L("shared.edit")}, {L("shared.reload")},
    {L("shared.directories")}, {L("shared.setDirectories")},
    {L("search.list")}, {L("search.start")}, {L("search.results")}, {L("search.more")},
    {L("search.stop")}, {L("search.remove")}, {L("search.download")},
    {L("servers.add")}, {L("servers.import")}, {L("servers.edit")}, {L("servers.messages")},
    {L("kad.status"), true}, {L("kad.stats"), true}, {L("kad.nodes")}, {L("kad.bootstrap")},
    {L("kad.importNodes")}, {L("kad.notes")}, {L("ed3k.nodes")},
    {L("categories.list")}, {L("categories.add")}, {L("categories.edit")}, {L("categories.remove")},
    {L("friends.list")}, {L("friends.edit")}, {L("chat.end")},
    {L("stats.snapshot"), true}, {L("stats.history"), true},
    {L("logs.list")}, {L("network.get")}, {L("nat.refresh")},
    {L("ipfilter.reload")}, {L("ipfilter.update")}, {L("geoip.update")},
    {L("preferences.schema")}, {L("preferences.get")}, {L("preferences.patch")},
};

/// Body cap of POST /ui/api: the longest is a list of shared directories.
constexpr qsizetype kMaxBridgeBody = 256 * 1024;

[[nodiscard]] Result fromStatus(const ops::Status& st,
                                const QJsonObject& body = {{QStringLiteral("ok"), true}})
{
    return st.ok() ? ok(body) : error(st.code, st.message);
}

[[nodiscard]] Param fileHash()
{
    return pathStr(s("hash"), s("eD2K file hash: 32 hexadecimal digits.")).range(32, 32);
}

[[nodiscard]] Param userHash()
{
    return pathStr(s("hash"), s("eD2K user hash: 32 hexadecimal digits.")).range(32, 32);
}

using Hash = std::array<uint8, 16>;

[[nodiscard]] bool toHash(const QString& hex, Hash& out)
{
    return hex.size() == 32 && decodeBase16(hex, out.data(), 16) == 16;
}

/// Known peer by user hash; null with @p failure set.
[[nodiscard]] UpDownClient* clientOf(const Call& c, Result& failure)
{
    Hash hash{};
    if (!toHash(c.str(L("hash")), hash)) {
        failure = error(400, s("Invalid hash"));
        return nullptr;
    }
    if (!theApp.clientList) {
        failure = error(503, s("Client list not available"));
        return nullptr;
    }
    UpDownClient* client = theApp.clientList->findByUserHash(hash.data(), 0, 0);
    if (!client)
        failure = error(404, s("Client not found"));
    return client;
}

[[nodiscard]] QString sourceOriginName(SourceFrom from)
{
    switch (from) {
    case SourceFrom::Server:         return s("server");
    case SourceFrom::Kademlia:       return s("kad");
    case SourceFrom::SourceExchange: return s("sourceExchange");
    case SourceFrom::Passive:        return s("passive");
    case SourceFrom::Link:           return s("link");
    case SourceFrom::SLS:            return s("saved");
    case SourceFrom::HttpCache:      break;
    }
    return s("other");
}

[[nodiscard]] QString identStateName(IdentState state)
{
    switch (state) {
    case IdentState::Identified: return s("identified");
    case IdentState::IdFailed:   return s("failed");
    case IdentState::IdBadGuy:   return s("badGuy");
    case IdentState::IdNeeded:   return s("needed");
    default:                     return s("notAvailable");
    }
}

/// One row of the client list: the peer plus its credits, country and origin.
[[nodiscard]] QJsonObject clientJson(const UpDownClient& c)
{
    QJsonObject o = toJson(c);
    o.insert(s("country"), countryCodeOf(c.connectAddress().isNull() ? c.userAddress() : c.connectAddress()));
    o.insert(s("origin"), sourceOriginName(c.sourceFrom()));
    o.insert(s("connected"), c.socket() && c.socket()->isConnected());
    o.insert(s("sharesViewable"), c.viewSharedFilesSupport());
    o.insert(s("remoteQueueFull"), c.remoteQueueFull());
    const auto* credits = c.credits();
    o.insert(s("creditUp"), credits ? static_cast<qint64>(credits->uploadedTotal()) : 0);
    o.insert(s("creditDown"), credits ? static_cast<qint64>(credits->downloadedTotal()) : 0);
    o.insert(s("creditRatio"), credits ? static_cast<double>(credits->scoreRatio(c.userAddress())) : 1.0);
    o.insert(s("identity"), credits ? identStateName(credits->currentIdentState(c.userAddress()))
                                    : s("notAvailable"));
    return o;
}

/// The parts bar, one number per 9.28 MB part: 0 = complete, 1 = missing and nobody has it,
/// 2-254 = missing, sources + 1, 255 = downloading now. Same code as the GUI's bar.
[[nodiscard]] QJsonArray partMapJson(const PartFile& f)
{
    const uint16 parts = f.partCount();
    const auto& freq = f.srcPartFrequency();
    std::vector<bool> requested(parts, false);
    for (const auto* block : f.requestedBlockList()) {
        const uint64 last = block->endOffset / PARTSIZE;
        for (uint64 p = block->startOffset / PARTSIZE; p <= last && p < parts; ++p)
            requested[p] = true;
    }
    QJsonArray out;
    for (uint16 p = 0; p < parts; ++p) {
        const int sources = p < freq.size() ? freq[p] : 0;
        out.append(f.isComplete(p) ? 0 : requested[p] ? 255 : std::clamp(sources + 1, 1, 254));
    }
    return out;
}

[[nodiscard]] QJsonObject commentJson(const QString& user, int rating, const QString& comment)
{
    return {{s("userName"), user}, {s("rating"), rating}, {s("comment"), comment}};
}

/// File names, comments, media and own comment of a file: what both detail views share.
void insertCommonDetails(QJsonObject& o, KnownFile& file, std::map<QString, int> names, QJsonArray comments)
{
    for (const auto& [publisher, note] : file.kadNotes()) {
        if (!note.fileName.isEmpty())
            ++names[note.fileName];
        if (!note.comment.isEmpty() || note.rating > 0)
            comments.append(commentJson(s("Kad"), static_cast<int>(note.rating), note.comment));
    }
    QJsonArray nameRows;
    for (const auto& [name, count] : names)
        nameRows.append(QJsonObject{{s("name"), name}, {s("count"), count}});
    o.insert(s("sourceNames"), nameRows);
    o.insert(s("comments"), comments);
    o.insert(s("notesSearchRunning"), file.isKadCommentSearchRunning());
    o.insert(s("kadConnected"), kad::Kademlia::instance() && kad::Kademlia::instance()->isConnected());
    o.insert(s("ed2kLink"), file.getED2kLink(false, false, false));

    // a comment is published with the shared file, so only a shared one takes it
    KnownFile* own = theApp.sharedFileList ? theApp.sharedFileList->getFileByID(file.fileHash()) : nullptr;
    o.insert(s("canComment"), own != nullptr);
    o.insert(s("myComment"), own ? own->getFileComment() : QString());
    o.insert(s("myRating"), own ? static_cast<int>(own->getFileRating()) : 0);

    // tags the core already holds; the file itself is not read
    o.insert(s("media"), QJsonObject{
        {s("artist"), file.getStrTagValue(FT_MEDIA_ARTIST)},
        {s("album"), file.getStrTagValue(FT_MEDIA_ALBUM)},
        {s("title"), file.getStrTagValue(FT_MEDIA_TITLE)},
        {s("length"), static_cast<qint64>(file.getIntTagValue(FT_MEDIA_LENGTH))},
        {s("bitrate"), static_cast<qint64>(file.getIntTagValue(FT_MEDIA_BITRATE))},
        {s("codec"), file.getStrTagValue(FT_MEDIA_CODEC)}});
}

[[nodiscard]] qint64 unixTime(time_t t) { return t > 0 ? static_cast<qint64>(t) : 0; }

/// One series of the graphs.
struct GraphSeries {
    const char* name;
    double (*value)(const StatsGraphSample&);
};

constexpr GraphSeries kGraphSeries[] = {
    {"timestamp",        [](const StatsGraphSample& g) { return double(g.timestamp); }},
    {"downCurrent",      [](const StatsGraphSample& g) { return double(g.downCurrent); }},
    {"downAvgSession",   [](const StatsGraphSample& g) { return double(g.downAvgSession); }},
    {"downAvgTime",      [](const StatsGraphSample& g) { return double(g.downAvgTime); }},
    {"upCurrent",        [](const StatsGraphSample& g) { return double(g.upCurrent); }},
    {"upAvgSession",     [](const StatsGraphSample& g) { return double(g.upAvgSession); }},
    {"upAvgTime",        [](const StatsGraphSample& g) { return double(g.upAvgTime); }},
    {"upNoOverhead",     [](const StatsGraphSample& g) { return double(g.upNoOverhead); }},
    {"upFriend",         [](const StatsGraphSample& g) { return double(g.upFriend); }},
    {"connActive",       [](const StatsGraphSample& g) { return double(g.connActive); }},
    {"upActive",         [](const StatsGraphSample& g) { return double(g.upActive); }},
    {"upTotal",          [](const StatsGraphSample& g) { return double(g.upTotal); }},
    {"downTransferring", [](const StatsGraphSample& g) { return double(g.downTransferring); }},
    {"usenetDown",       [](const StatsGraphSample& g) { return double(g.usenetDown); }},
    {"btDown",           [](const StatsGraphSample& g) { return double(g.btDown); }},
    {"btUp",             [](const StatsGraphSample& g) { return double(g.btUp); }},
    {"ed3kDown",         [](const StatsGraphSample& g) { return double(g.ed3kDown); }},
    {"ed3kUp",           [](const StatsGraphSample& g) { return double(g.ed3kUp); }},
    {"hosterDown",       [](const StatsGraphSample& g) { return double(g.hosterDown); }},
};

} // namespace

// ---------------------------------------------------------------------------
// Operations
// ---------------------------------------------------------------------------

void WebServer::addDetailOperations()
{
    const auto add = [this](Operation op) { m_api.add(std::move(op)); };

    {
        Operation op = make("downloads.details", Method::Get, "/api/v1/downloads/{hash}/details", "Downloads",
                            "Parts, file names, comments and history of one download",
                            "partMap has one number per part: 0 complete, 1 missing with no source, 2-254 "
                            "missing with that many sources plus one, 255 downloading now.");
        op.flags = ReadOnly;
        op.mcpTool = s("download_details");
        op.params = {fileHash()};
        op.handler = [](const Call& c) {
            ops::Status st;
            PartFile* file = ops::findDownload(c.str(L("hash")), st);
            if (!file)
                return error(st.code, st.message);
            QJsonObject o = toJson(*file);
            o.insert(s("partMap"), partMapJson(*file));
            o.insert(s("partCount"), file->partCount());
            o.insert(s("availablePartCount"), static_cast<qint64>(file->availablePartCount()));
            o.insert(s("validSourceCount"), file->validSourcesCount());
            o.insert(s("noNeededPartsCount"), file->nnpSourceCount());
            o.insert(s("compressionGain"), static_cast<qint64>(file->compressionGain()));
            o.insert(s("corruptionLoss"), static_cast<qint64>(file->corruptionLoss()));
            o.insert(s("recoveredParts"), static_cast<qint64>(file->ichPartsSaved()));
            o.insert(s("activeSeconds"), static_cast<qint64>(file->dlActiveTime()));
            o.insert(s("added"), unixTime(file->createdDate()));
            o.insert(s("lastReceived"), unixTime(file->lastReceptionDate()));
            o.insert(s("lastSeenComplete"), unixTime(file->lastSeenComplete()));
            o.insert(s("partMetFile"), file->partMetFileName());
            o.insert(s("aichHash"), file->aichRecoveryHashSet().hasValidMasterHash()
                                        ? file->aichRecoveryHashSet().getMasterHash().getString() : QString());
            QJsonArray comments;
            for (const UpDownClient* client : file->srcList()) {
                if (!client->fileComment().isEmpty() || client->fileRating() > 0)
                    comments.append(commentJson(client->userName(), client->fileRating(), client->fileComment()));
            }
            insertCommonDetails(o, *file, file->sourceNameCounts(false), comments);
            return ok(o);
        };
        add(op);
    }
    {
        Operation op = make("downloads.a4af", Method::Post, "/api/v1/downloads/{hash}/a4af", "Downloads",
                            "Move sources that are asked for another file",
                            "toThis: every such source is asked for this download. toOthers: this download's "
                            "idle sources go to their other files. With client only that peer moves, to this download.");
        op.mcpTool = s("download_a4af");
        op.params = {fileHash(),
                     bodyStr(s("direction"), s("Where the sources go.")).oneOf({s("toThis"), s("toOthers")})
                         .def(s("toThis")),
                     bodyStr(s("client"), s("User hash of one source.")).range(32, 32)};
        op.handler = [](const Call& c) {
            ops::Status st;
            PartFile* file = ops::findDownload(c.str(L("hash")), st);
            if (!file)
                return error(st.code, st.message);
            int moved = 0;
            if (c.has(L("client"))) {
                Hash user{};
                if (!toHash(c.str(L("client")), user))
                    return error(400, s("Invalid client hash"));
                const std::vector<UpDownClient*> sources = file->a4afSrcList();   // a swap edits the list
                const auto it = std::ranges::find_if(sources, [&user](const UpDownClient* client) {
                    return client && md4equ(client->userHash(), user.data());
                });
                if (it == sources.end())
                    return error(404, s("Not a source asked for another file"));
                if ((*it)->swapToAnotherFile(s("Manual swap of one A4AF source"), false, true, false, file, false, false)) {
                    (*it)->grantManualSwapGrace();
                    ++moved;
                }
            } else if (c.str(L("direction")) == L("toOthers")) {
                const std::vector<UpDownClient*> sources(file->srcList().begin(), file->srcList().end());
                for (UpDownClient* client : sources) {
                    // the ones delivering now stay
                    if (client && client->downloadState() != DownloadState::Downloading
                        && client->swapToAnotherFile(s("Manual swap away from a download"), false, true, false,
                                                     nullptr, false, false)) {
                        client->grantManualSwapGrace();
                        ++moved;
                    }
                }
            } else {
                st = ops::swapA4AFToDownload(c.str(L("hash")), &moved);
            }
            return fromStatus(st, {{s("moved"), moved}});
        };
        add(op);
    }
    {
        Operation op = make("shared.details", Method::Get, "/api/v1/shared/{hash}/details", "Shared files",
                            "Statistics, file names and comments of one shared file");
        op.flags = ReadOnly;
        op.mcpTool = s("shared_details");
        op.params = {fileHash()};
        op.handler = [](const Call& c) {
            Hash hash{};
            if (!toHash(c.str(L("hash")), hash))
                return error(400, s("Invalid hash"));
            KnownFile* file = theApp.sharedFileList ? theApp.sharedFileList->getFileByID(hash.data()) : nullptr;
            // a download with no complete part yet is listed but not in the shared list
            if (!file && theApp.downloadQueue)
                file = theApp.downloadQueue->fileByID(hash.data());
            if (!file)
                return error(404, s("Shared file not found"));
            QJsonObject o{
                {s("hash"), md4str(file->fileHash())},
                {s("fileName"), file->fileName()},
                {s("fileSize"), static_cast<qint64>(file->fileSize())},
                {s("fileType"), file->fileType()},
                {s("isPartFile"), file->isPartFile()},
                {s("upPriority"), priorityToString(file->upPriority())},
                {s("isAutoUpPriority"), file->isAutoUpPriority()},
                {s("requests"), static_cast<qint64>(file->statistic.requests())},
                {s("accepts"), static_cast<qint64>(file->statistic.accepts())},
                {s("transferred"), static_cast<qint64>(file->statistic.transferred())},
                {s("allTimeRequests"), static_cast<qint64>(file->statistic.allTimeRequests())},
                {s("allTimeAccepts"), static_cast<qint64>(file->statistic.allTimeAccepts())},
                {s("allTimeTransferred"), static_cast<qint64>(file->statistic.allTimeTransferred())},
                {s("completeSources"), static_cast<qint64>(file->completeSourcesCount())},
            };
            insertCommonDetails(o, *file, {}, {});
            return ok(o);
        };
        add(op);
    }
    {
        Operation op = make("kad.notes", Method::Post, "/api/v1/kad/notes", "Kad",
                            "Ask Kad for the comments on a file",
                            "They arrive over the next seconds in the file's details or its search result; "
                            "notesSearchRunning there says when the search is over.");
        op.mcpTool = s("kad_notes");
        op.params = {bodyStr(s("hash"), s("eD2K file hash: 32 hexadecimal digits.")).range(32, 32).req(),
                     bodyStr(s("name"), s("File name, shown in the Kad search list."))};
        op.handler = [this](const Call& c) {
            Hash hash{};
            if (!toHash(c.str(L("hash")), hash))
                return error(400, s("Invalid hash"));
            // an ed3k row: its notes are on ed3k Kad (its hash is half its root)
            if (const QByteArray root = m_searchList ? m_searchList->ed3kRootOf(hash.data()) : QByteArray(); !root.isEmpty()) {
                if (!theApp.ed3kConnected || !theApp.ed3kConnected())
                    return error(409, tr("ed3k is not connected."));
                if (!theApp.ed3kSearchNotes || !theApp.ed3kSearchNotes(root))
                    return error(409, tr("Another search is already in progress. Please try again later!"));
                return accepted({{s("ok"), true}});
            }
            if (!kad::Kademlia::instance() || !kad::Kademlia::instance()->isConnected())
                return error(409, tr("Kad is not connected."));
            kad::UInt128 target;
            target.setValueBE(hash.data());
            if (!kad::SearchManager::prepareLookup(kad::SearchType::Notes, true, target, c.str(L("name"))))
                return error(409, tr("Another search is already in progress. Please try again later!"));
            if (m_searchList)
                m_searchList->setNotesSearchStatus(hash.data(), true);
            return accepted({{s("ok"), true}});
        };
        add(op);
    }
}

void WebServer::addClientOperations()
{
    const auto add = [this](Operation op) { m_api.add(std::move(op)); };

    {
        Operation op = make("clients.list", Method::Get, "/api/v1/clients", "Clients", "Every peer the core knows",
                            "Sources, uploads, the queue and anyone who connected lately, with credits, country "
                            "and identity check.");
        op.flags = ReadOnly | Paged;
        op.mcpTool = s("clients_list");
        op.handler = [](const Call& c) {
            if (!theApp.clientList)
                return error(503, s("Client list not available"));
            std::vector<const UpDownClient*> clients;
            theApp.clientList->forEachClient([&clients](UpDownClient* client) {
                if (client)
                    clients.push_back(client);
            });
            // busy ones first, so the first page is the useful one
            std::ranges::stable_sort(clients, std::greater{}, [](const UpDownClient* client) {
                return uint64{client->downDatarate()} + client->upDatarate();
            });
            QJsonArray items;
            const auto total = static_cast<qsizetype>(clients.size());
            const qsizetype from = std::min<qsizetype>(c.offset(), total);
            for (qsizetype i = from; i < std::min<qsizetype>(from + c.limit(), total); ++i)
                items.append(clientJson(*clients[static_cast<size_t>(i)]));
            return ok(QJsonObject{{s("items"), items}, {s("total"), static_cast<qint64>(total)},
                                  {s("limit"), c.limit()}, {s("offset"), c.offset()}});
        };
        add(op);
    }
    {
        Operation op = make("clients.get", Method::Get, "/api/v1/clients/{hash}", "Clients", "One peer in full");
        op.flags = ReadOnly;
        op.params = {userHash()};
        op.handler = [](const Call& c) {
            Result failure;
            const UpDownClient* client = clientOf(c, failure);
            if (!client)
                return failure;
            QJsonObject o = clientJson(*client);
            o.insert(s("serverAddr"), client->serverAddress().isNull() ? QString() : client->serverAddress().toString());
            o.insert(s("serverPort"), client->serverPort());
            o.insert(s("kadPort"), client->kadPort());
            o.insert(s("kadVersion"), client->kadVersion());
            o.insert(s("fileComment"), client->fileComment());
            o.insert(s("fileRating"), client->fileRating());
            return ok(o);
        };
        add(op);
    }
    {
        Operation op = make("clients.browse", Method::Post, "/api/v1/clients/{hash}/browse", "Clients",
                            "Ask a peer or friend for its shared files",
                            "The answer, if the peer allows it, arrives as a search (GET /search) titled with "
                            "its name. An offline friend is dialled first.");
        op.params = {userHash()};
        op.handler = [](const Call& c) {
            Result failure;
            UpDownClient* client = clientOf(c, failure);
            if (!client && failure.status == 404 && theApp.friendList) {
                Hash hash{};
                (void)toHash(c.str(L("hash")), hash);
                if (Friend* f = theApp.friendList->searchFriend(hash.data()))
                    client = f->ensureLinkedClient();
            }
            if (!client)
                return failure;
            client->requestSharedFileList();
            return accepted({{s("ok"), true}, {s("searchID"), static_cast<qint64>(client->searchID())}});
        };
        add(op);
    }
    {
        Operation op = make("clients.unban", Method::Post, "/api/v1/clients/{hash}/unban", "Clients",
                            "Lift the ban on a peer");
        op.params = {userHash()};
        op.handler = [](const Call& c) {
            Result failure;
            UpDownClient* client = clientOf(c, failure);
            if (!client)
                return failure;
            if (client->isBanned())
                client->unBan();
            return ok(QJsonObject{{s("ok"), true}});
        };
        add(op);
    }
    {
        Operation op = make("friends.edit", Method::Patch, "/api/v1/friends/{hash}", "Friends",
                            "Give a friend the friend slot, or take it back",
                            "One friend at a time holds it: giving it takes it from the one before.");
        op.params = {userHash(), bodyBool(s("friendSlot"), s("Whether this friend holds the slot.")).req()};
        op.handler = [this](const Call& c) {
            Hash hash{};
            if (!toHash(c.str(L("hash")), hash))
                return error(400, s("Invalid hash"));
            Friend* f = m_friendList ? m_friendList->searchFriend(hash.data()) : nullptr;
            if (!f)
                return error(404, s("Friend not found"));
            m_friendList->removeAllFriendSlots();
            const bool on = c.flag(L("friendSlot"));
            f->setFriendSlot(on);
            if (on && m_apiBackend)
                m_apiBackend->clearEd3kFriendSlot();   // one slot for both networks
            saveFriends();
            return ok(toJson(*f));
        };
        add(op);
    }
    {
        Operation op = make("chat.end", Method::Post, "/api/v1/friends/{hash}/end-chat", "Friends",
                            "End the chat with a peer", "Also gives up a connection attempt that a message started.");
        op.params = {userHash()};
        op.handler = [this](const Call& c) {
            Hash hash{};
            if (!toHash(c.str(L("hash")), hash))
                return error(400, s("Invalid hash"));
            bool ended = false;
            // both sides: a friend still being dialled would re-open the chat
            if (auto* client = theApp.clientList ? theApp.clientList->findByUserHash(hash.data(), 0, 0) : nullptr) {
                client->endChatSession();
                ended = true;
            }
            if (Friend* f = m_friendList ? m_friendList->searchFriend(hash.data()) : nullptr) {
                f->endChatSession();
                ended = true;
            }
            return ended ? ok(QJsonObject{{s("ok"), true}}) : error(404, s("Client not found"));
        };
        add(op);
    }
}

void WebServer::addMaintenanceOperations()
{
    const auto add = [this](Operation op) { m_api.add(std::move(op)); };

    {
        Operation op = make("servers.edit", Method::Patch, "/api/v1/servers/{address}/{port}", "Servers",
                            "Change a server's priority, static mark or switch it off",
                            "A disabled server stays listed but is not connected to or asked.");
        op.params = {pathStr(s("address"), s("IP address or host name, as listed.")),
                     pathInt(s("port"), s("TCP port.")).range(1, 65535),
                     bodyStr(s("priority"), s("Order of connecting.")).oneOf({s("low"), s("normal"), s("high")}),
                     bodyBool(s("static"), s("Keep it across server list updates.")),
                     bodyBool(s("enabled"), s("false: never connect to it."))};
        op.handler = [this](const Call& c) {
            Server* server = ops::findServer(c.str(L("address")), static_cast<uint16>(c.integer(L("port"))));
            if (!server || !m_serverList)
                return error(404, s("Server not found"));
            if (!c.has(L("priority")) && !c.has(L("static")) && !c.has(L("enabled")))
                return error(400, s("Nothing to change"));
            const bool wasStatic = server->isStaticMember();
            if (const QString p = c.str(L("priority")); !p.isEmpty())
                server->setPreference(p == L("low") ? ServerPriority::Low
                                      : p == L("high") ? ServerPriority::High : ServerPriority::Normal);
            if (c.has(L("static")))
                server->setStaticMember(c.flag(L("static")));
            if (c.has(L("enabled"))) {
                if (c.flag(L("enabled")))
                    server->resetFailedCount();   // or the next failure disables it again
                else
                    server->setDisabled(true);
            }
            if (wasStatic || server->isStaticMember())
                m_serverList->saveStaticServers(
                    QDir(thePrefs.configDir()).filePath(QStringLiteral("staticservers.dat")));
            m_serverList->notifyServerUpdated(server);
            return ok(toJson(*server));
        };
        add(op);
    }
    {
        Operation op = make("servers.messages", Method::Get, "/api/v1/servers/messages", "Servers",
                            "What the servers said: welcome text, warnings, status lines");
        op.flags = ReadOnly;
        op.params = {queryInt(s("since"), s("Only lines with a higher id.")).atLeast(0).def(0)};
        op.handler = [this](const Call& c) {
            if (!m_apiBackend)
                return error(503, s("Server messages not available"));
            return ok(QJsonObject{{s("items"), m_apiBackend->serverMessages(c.integer(L("since")))}});
        };
        add(op);
    }
    {
        Operation op = make("search.stop", Method::Post, "/api/v1/search/{searchID}/stop", "Search",
                            "Stop a search and keep its results");
        op.mcpTool = s("search_stop");
        op.params = {pathInt(s("searchID"), s("From the start of the search.")).atLeast(1)};
        op.handler = [this](const Call& c) {
            const auto id = static_cast<uint32>(c.integer(L("searchID")));
            if (!m_searchList)
                return error(503, s("Search list not available"));
            const std::vector<uint32> ids = m_searchList->searchIDs();
            if (std::ranges::find(ids, id) == ids.end())
                return error(404, s("Search not found"));
            stopSearch(*m_searchList, id);
            return ok(QJsonObject{{s("ok"), true}});
        };
        add(op);
    }
    {
        Operation op = make("stats.snapshot", Method::Get, "/api/v1/stats/snapshot", "Diagnostics",
                            "Every counter of the Statistics window",
                            "Session and all-time transfers, overhead, connections, clients, servers and memory. "
                            "Byte counts are bytes, rates KB/s, times seconds.");
        op.flags = ReadOnly;
        op.handler = [this](const Call&) {
            QCborMap stats = toCborMap(collectStatsSnapshot());
            if (m_apiBackend)
                m_apiBackend->addToStats(stats);   // ed3k nodes in Client Software
            QJsonObject o = stats.toJsonObject();
            o.remove(L("saveFolders"));   // names folders, and guests read this
            return ok(o);
        };
        add(op);
    }
    {
        Operation op = make("stats.history", Method::Get, "/api/v1/stats/history", "Diagnostics",
                            "The samples behind the statistics graphs",
                            "One array per series, oldest first; rates in KB/s. Ask again with since = the last "
                            "seq for what is new, and start over when epoch changes or reset is true.");
        op.flags = ReadOnly;
        op.params = {queryInt(s("since"), s("Sequence number of the last sample held.")).atLeast(0).def(0),
                     queryInt(s("points"), s("Most samples wanted, the newest ones.")).range(1, 4096).def(600)};
        op.handler = [this](const Call& c) {
            if (!m_statsHistory)
                return error(503, s("Statistics history not available"));
            const auto since = static_cast<uint32>(c.integer(L("since")));
            const std::vector<StatsGraphSample> samples = m_statsHistory->statsSince(since);
            const size_t want = static_cast<size_t>(c.integer(L("points"), 600));
            const size_t first = samples.size() > want ? samples.size() - want : 0;
            QJsonObject series;
            for (const GraphSeries& g : kGraphSeries) {
                QJsonArray values;
                for (size_t i = first; i < samples.size(); ++i)
                    values.append(std::round(g.value(samples[i]) * 100.0) / 100.0);
                series.insert(s(g.name), values);
            }
            return ok(QJsonObject{
                {s("epoch"), static_cast<qint64>(m_statsHistory->epoch())},
                {s("seq"), static_cast<qint64>(m_statsHistory->lastStatsSeq())},
                {s("reset"), since > 0 && since + 1 < m_statsHistory->oldestStatsSeq()},
                {s("interval"), static_cast<qint64>(thePrefs.graphsUpdateSec())},
                {s("series"), series}});
        };
        add(op);
    }
    {
        Operation op = make("ipfilter.reload", Method::Post, "/api/v1/ipfilter/reload", "Security",
                            "Load the IP filter list again");
        op.asyncHandler = [](const Call&) {
            if (!theApp.ipFilter)
                return Registry::finished(error(503, s("IP filter not running")));
            auto promise = std::make_shared<QPromise<Result>>();
            promise->start();
            theApp.ipFilter->loadFromDefaultFileAsync(thePrefs.configDir(), [promise](int entries) {
                const IPFilter* filter = theApp.ipFilter;
                promise->addResult(filter && filter->refusedBytes() > 0
                                       ? error(413, filter->refusedText())
                                       : ok(QJsonObject{{s("entries"), entries}}));
                promise->finish();
            });
            return promise->future();
        };
        add(op);
    }
    {
        Operation op = make("ipfilter.update", Method::Post, "/api/v1/ipfilter/update", "Security",
                            "Download the IP filter list now", "From the address set in the preferences.");
        op.asyncHandler = [](const Call&) {
            if (!theApp.ipFilterUpdater)
                return Registry::finished(error(503, s("IP filter not running")));
            auto promise = std::make_shared<QPromise<Result>>();
            promise->start();
            theApp.ipFilterUpdater->updateNow({}, [promise](bool done, int entries, const QString& message) {
                promise->addResult(done ? ok(QJsonObject{{s("entries"), entries}, {s("message"), message}})
                                        : error(502, message));
                promise->finish();
            });
            return promise->future();
        };
        add(op);
    }
    {
        Operation op = make("geoip.update", Method::Post, "/api/v1/geoip/update", "Security",
                            "Download the country database now");
        op.asyncHandler = [](const Call&) {
            if (!theApp.geoIpUpdater)
                return Registry::finished(error(503, s("Country database not available")));
            auto promise = std::make_shared<QPromise<Result>>();
            promise->start();
            theApp.geoIpUpdater->updateNow([promise](bool done, const QString& message) {
                promise->addResult(done ? ok(QJsonObject{{s("message"), message}}) : error(502, message));
                promise->finish();
            });
            return promise->future();
        };
        add(op);
    }
}

// ---------------------------------------------------------------------------
// Routes on the session cookie
// ---------------------------------------------------------------------------

void WebServer::registerBridgeRoutes()
{
    m_server->route(QStringLiteral("/ui/api"), QHttpServerRequest::Method::Post,
        [this](const QHttpServerRequest& req) { return handleBridgeCall(req); });
    m_server->route(QStringLiteral("/ui/strings.js"), QHttpServerRequest::Method::Get,
        [this](const QHttpServerRequest& req) { return handleUiStrings(req); });
    m_server->route(QStringLiteral("/ui/events"), QHttpServerRequest::Method::Get,
        [this](const QHttpServerRequest& req, QHttpServerResponder& responder) {
            // peers and file names in the events: not for guests, whose pages keep polling
            const WebSessionCheck ses = webSession(req);
            if (!ses.valid || !ses.admin) {
                responder.sendResponse(toResponse(error(ses.valid ? 403 : 401, s("Not for this session"))));
                return;
            }
            openEventStream(req, responder, ses.id);
        });
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

QFuture<QHttpServerResponse> WebServer::handleBridgeCall(const QHttpServerRequest& req)
{
    const auto answer = [](const Result& result) {
        QPromise<QHttpServerResponse> promise;
        promise.start();
        promise.addResult(toResponse(result));
        promise.finish();
        return promise.future();
    };

    const WebSessionCheck ses = webSession(req);
    const TranslationRouter::Scope language(m_translations, webLanguage(ses.id));
    if (!ses.valid)
        return answer(error(401, tr("Session expired — log in again")));
    if (!sameOrigin(req))
        return answer(error(403, s("Cross-site request refused")));
    if (req.body().size() > kMaxBridgeBody)
        return answer(error(413, s("Request too large")));

    const QJsonDocument body = QJsonDocument::fromJson(req.body());
    const QString id = body.object().value(L("op")).toString();
    const auto* allowed = std::ranges::find_if(kBridgeOps, [&id](const BridgeOp& b) { return b.id == id; });
    const Operation* op = allowed != std::end(kBridgeOps) ? m_api.findById(id) : nullptr;
    if (!op)
        return answer(error(404, s("Unknown operation")));
    if (!ses.admin && !(allowed->guest && op->is(ReadOnly)))
        return answer(error(403, tr("Guests cannot change anything.")));

    const Registry::Parsed parsed = m_api.parseArgs(*op, body.object().value(L("args")).toObject());
    if (!parsed.ok)
        return answer(parsed.failure);
    Call call;
    call.args = parsed.args;
    return m_api.invoke(*op, call).then([](const Result& result) { return toResponse(result); });
}

QHttpServerResponse WebServer::handleUiStrings(const QHttpServerRequest& req)
{
    const TranslationRouter::Scope language(m_translations, webLanguage(webSession(req).id));
    QJsonObject map;
    for (const char* text : kWebScriptStrings)
        map.insert(QString::fromUtf8(text), tr(text));
    QHttpServerResponse resp(QByteArrayLiteral("text/javascript; charset=utf-8"),
                             "var EMQ_T=" + QJsonDocument(map).toJson(QJsonDocument::Compact) + ";\n");
    QHttpHeaders headers = resp.headers();
    headers.append(QHttpHeaders::WellKnownHeader::CacheControl, QByteArrayLiteral("no-cache"));
    resp.setHeaders(std::move(headers));
    return resp;
}

void WebServer::noteChatCaptcha(const QString& userHash, const QString& name, const QByteArray& png)
{
    noteChatMessage(userHash, name, {}, /*incoming*/ true);
    if (!m_chatLog.empty())
        m_chatLog.back().imagePng = png;
}

void WebServer::noteChatCaptchaResult(const QString& userHash, const QString& name, bool solved)
{
    noteChatMessage(userHash, name, solved ? tr("The answer was right: your message was delivered.")
                                           : tr("The answer was wrong: your message was not delivered."),
                    /*incoming*/ true);
}

} // namespace eMule
