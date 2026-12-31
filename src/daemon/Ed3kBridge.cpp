/// @file Ed3kBridge.cpp
/// @brief The daemon's ed3k requests — implementation.

#include "Ed3kBridge.h"

#include "BandwidthCoordinator.h"
#include "Ed3kCreditBridge.h"
#include "Ed3kFiltersBridge.h"
#include "Ed3kDownloadsBridge.h"
#include "Ed3kHosterBridge.h"
#include "Ed3kKadBridge.h"
#include "Ed3kLinksBridge.h"
#include "Ed3kFriendsBridge.h"
#include "Ed3kNamesBridge.h"
#include "Ed3kOwnSetsBridge.h"
#include "Ed3kProxyBridge.h"
#include "Ed3kHosterUploadBridge.h"
#include "Ed3kRoomsBridge.h"
#include "Ed3kSetsBridge.h"
#include "Ed3kUploadsBridge.h"
#include "Ed3kPaidBridge.h"
#include "Ed3kPaidSellerBridge.h"
#include "app/AppContext.h"
#include "files/KnownFile.h"
#include "files/SharedFileList.h"
#include "stats/NetworkCounters.h"
#include "stats/RouteCensus.h"
#include "stats/Statistics.h"
#include "utils/Ed3kNat.h"

#include <QCborArray>
#include <QCborMap>
#include <QFileInfo>

#include <algorithm>
#include <array>
#include <optional>

#ifdef EMULE_HAVE_ED3K
#include "Ed3kBootstrap.h"
#include "Ed3kCandidates.h"
#include "Ed3kEd2kJoin.h"
#include "Ed3kHide.h"
#include "Ed3kSession.h"
#include "Ed3kShared.h"
#endif

namespace eMule::Ed3kBridge {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

ed3k::Ed3kSession* s_session = nullptr;
bool s_connectWanted = false;
ed3k::Ed3kBootstrap* s_bootstrap = nullptr;
ed3k::Ed3kEd2kJoin* s_ed2kJoin = nullptr;
ed3k::Ed3kShared* s_shared = nullptr;
ed3k::Ed3kCandidates* s_candidates = nullptr;

#ifdef EMULE_HAVE_ED3K
QString candidateNet(ed3k::CandidateHit::Kind kind)
{
    switch (kind) {
    case ed3k::CandidateHit::Kind::Ed3k:    return QStringLiteral("ed3k");
    case ed3k::CandidateHit::Kind::Ed2k:    return QStringLiteral("ed2k");
    case ed3k::CandidateHit::Kind::Torrent: return QStringLiteral("torrent");
    }
    return {};
}

/// candidates of @p target, or of every file of torrent @p torrentId (target "bt:<id>:<file>")
void forCandidates(const QByteArray& target, const QString& torrentId,
                   const std::function<void(const QString&, const ed3k::CandidateInfo&)>& visit)
{
    if (!s_candidates || !s_candidates->isEnabled())
        return;
    // was: forEachCandidate with a filter; once per list row, so quadratic
    const auto each = [&visit](const QByteArray&, const QString& name, const ed3k::CandidateInfo& c) { visit(name, c); };
    if (torrentId.isEmpty())
        s_candidates->forCandidatesOf(target, each);
    else
        s_candidates->forTorrentCandidates(torrentId, each);
}

QCborMap candidateSummary(const ed3k::CandidateInfo& c)
{
    return QCborMap{{QStringLiteral("net"), candidateNet(c.kind)},
                    {QStringLiteral("proven"), c.proven},
                    {QStringLiteral("name"), c.name},
                    {QStringLiteral("bytes"), qint64(c.bytes)},
                    {QStringLiteral("rate"), qint64(c.rate)}};
}

/// a candidate as a source row (Transfers, Downloading list, torrent peers)
QCborMap candidateSourceRow(const ed3k::CandidateInfo& c, const QString& fileName)
{
    const QString net = candidateNet(c.kind);
    return QCborMap{
        {QStringLiteral("network"), QStringLiteral("candidate")},
        {QStringLiteral("candNet"), net},
        {QStringLiteral("candProven"), c.proven},
        {QStringLiteral("candSources"), c.sources},
        {QStringLiteral("userName"), c.name},
        {QStringLiteral("userHash"), QStringLiteral("cand:%1:%2").arg(net, QString::fromLatin1(c.id.toHex()))},
        {QStringLiteral("softwareId"), -1},
        {QStringLiteral("downloadState"), c.rate > 0 ? QStringLiteral("Downloading") : QStringLiteral("None")},
        {QStringLiteral("transferredDown"), qint64(c.bytes)},
        {QStringLiteral("sessionDown"), qint64(c.bytes)},
        {QStringLiteral("fileDown"), qint64(c.bytes)},
        {QStringLiteral("datarate"), qint64(c.rate)},
        {QStringLiteral("noViewSharedFiles"), true},
        {QStringLiteral("sourceFrom"), -1},
        {QStringLiteral("fileName"), fileName},
        {QStringLiteral("reqFileName"), fileName},   // Downloading list: the file it feeds
    };
}
#endif

/// OpenEd3kNodesLink, AnswerEd3kBootstrapAsk (1030-1031). False: not one of them.
bool handleBootstrap(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    const IpcMsgType t = msg.type();
    if (t != IpcMsgType::OpenEd3kNodesLink && t != IpcMsgType::AnswerEd3kBootstrapAsk)
        return false;
#ifdef EMULE_HAVE_ED3K
    if (!s_bootstrap) {
        reply(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("ed3k is not running")));
        return true;
    }
    if (t == IpcMsgType::OpenEd3kNodesLink) {
        const auto ask = s_bootstrap->openLink(msg.fieldString(0));
        if (ask)
            reply(IpcMessage::makeResult(msg.seqId(), true, QCborMap{{QStringLiteral("ask"), qint64(*ask)}}));
        else
            reply(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Not a usable ed3k:nodes link")));
    } else {
        const bool ok = s_bootstrap->answer(std::uint64_t(msg.fieldInt(0)), msg.fieldBool(1));
        reply(ok ? IpcMessage::makeResult(msg.seqId(), true)
                 : IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("No such ask")));
    }
#else
    reply(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("ed3k is not built in")));
#endif
    return true;
}

/// GetEd3kFileLinks (1149): one ed3k:file link per {h, n, s}; "" without a root. A pure
/// function of the root, so it answers while the node is stopped too.
void handleFileLinks(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    QCborArray links;
#ifdef EMULE_HAVE_ED3K
    // options (link tab): ed2k= unless told not to
    const QCborValue ed2kOpt = msg.fieldCount() > 1 ? msg.fieldMap(1).value(QStringLiteral("ed2k")) : QCborValue();
    const bool withEd2k = !ed2kOpt.isBool() || ed2kOpt.toBool();
    for (const auto& v : msg.fieldArray(0)) {
        const QCborMap m = v.toMap();
        const QByteArray raw = QByteArray::fromHex(m.value(QStringLiteral("h")).toString().toLatin1());
        std::optional<::ed3k::Root> root;
        std::optional<::ed3k::Ed2kHash> ed2k;
        if (const QByteArray r = rootOfFile(raw); r.size() == 32) {
            root.emplace();
            std::copy_n(reinterpret_cast<const std::uint8_t*>(r.constData()), 32, root->bytes.begin());
        }
        if (raw.size() == 16) {
            // an ed3k-only file's key is no eD2K hash: no ed2k= in its link
            const KnownFile* kf = theApp.sharedFileList
                ? theApp.sharedFileList->getFileByID(reinterpret_cast<const uint8*>(raw.constData())) : nullptr;
            if (withEd2k && (!kf || kf->hasEd2kHash())) {
                ed2k.emplace();
                std::copy_n(reinterpret_cast<const std::uint8_t*>(raw.constData()), 16, ed2k->begin());
            }
        }
        QString text;
        if (root) {
            ::ed3k::FileLink link;
            link.root = *root;
            link.size = std::uint64_t(std::max<qint64>(0, m.value(QStringLiteral("s")).toInteger()));
            if (const QString name = m.value(QStringLiteral("n")).toString(); !name.isEmpty())
                link.name = name.toStdString();
            link.ed2k = ed2k;
            if (const auto written = ::ed3k::writeFileLink(link))
                text = QString::fromStdString(*written);
        }
        links.append(text);
    }
#endif
    reply(IpcMessage::makeResult(msg.seqId(), true, QCborMap{{QStringLiteral("links"), links}}));
}

#ifdef EMULE_HAVE_ED3K
QCborMap statsToCbor(const ::ed3k::Stats& s)
{
    return QCborMap{
        {QStringLiteral("connections"), qint64(s.connections)},
        {QStringLiteral("lookups"), qint64(s.lookups)},
        {QStringLiteral("records"), qint64(s.records)},
        {QStringLiteral("recordBytes"), qint64(s.record_bytes)},
        {QStringLiteral("published"), qint64(s.published)},
        {QStringLiteral("queueLen"), qint64(s.queue_len)},
        {QStringLiteral("bannedNodes"), qint64(s.banned_nodes)},
        {QStringLiteral("bannedHosts"), qint64(s.banned_hosts)},
        {QStringLiteral("sentFile"), qint64(s.sent_file)},
        {QStringLiteral("sentOther"), qint64(s.sent_other)},
        {QStringLiteral("recvFile"), qint64(s.recv_file)},
        {QStringLiteral("recvOther"), qint64(s.recv_other)},
        {QStringLiteral("hashRamBytes"), qint64(s.hash_ram)},
        {QStringLiteral("heapBytes"), qint64(s.heap)},
    };
}
#endif

} // namespace

void setSession(ed3k::Ed3kSession* session)
{
    s_session = session;
    Ed3kLinksBridge::setSession(session);   // its cache servers (batch 15)
    Ed3kKadBridge::setSession(session);
}

ed3k::Ed3kSession* session()
{
    return s_session;
}

void setBootstrap(ed3k::Ed3kBootstrap* bootstrap)
{
    s_bootstrap = bootstrap;
    Ed3kKadBridge::setBootstrap(bootstrap);
}

void setEd2kJoin(ed3k::Ed3kEd2kJoin* join)
{
    s_ed2kJoin = join;
}

void setCandidates(ed3k::Ed3kCandidates* candidates)
{
    s_candidates = candidates;
}

void appendCandidates([[maybe_unused]] QCborMap& row, [[maybe_unused]] const QByteArray& target)
{
#ifdef EMULE_HAVE_ED3K
    QCborArray list;
    forCandidates(target, {}, [&list](const QString&, const ed3k::CandidateInfo& c) { list.append(candidateSummary(c)); });
    if (!list.isEmpty())
        row.insert(QLatin1StringView("candidates"), list);
#endif
}

void appendTorrentCandidates([[maybe_unused]] QCborMap& row, [[maybe_unused]] const QString& id)
{
#ifdef EMULE_HAVE_ED3K
    QCborArray list;
    forCandidates({}, id, [&list](const QString&, const ed3k::CandidateInfo& c) { list.append(candidateSummary(c)); });
    if (!list.isEmpty())
        row.insert(QLatin1StringView("candidates"), list);
#endif
}

QCborArray candidateSources([[maybe_unused]] const QByteArray& target)
{
    QCborArray out;
#ifdef EMULE_HAVE_ED3K
    forCandidates(target, {}, [&out](const QString& name, const ed3k::CandidateInfo& c) { out.append(candidateSourceRow(c, name)); });
#endif
    return out;
}

QCborArray torrentCandidateSources([[maybe_unused]] const QString& id)
{
    QCborArray out;
#ifdef EMULE_HAVE_ED3K
    forCandidates({}, id, [&out](const QString& name, const ed3k::CandidateInfo& c) { out.append(candidateSourceRow(c, name)); });
#endif
    return out;
}

QCborArray candidateInfoRows([[maybe_unused]] const QByteArray& target, [[maybe_unused]] const QString& torrentId)
{
    QCborArray out;
#ifdef EMULE_HAVE_ED3K
    if (!s_candidates || !s_candidates->isEnabled())
        return out;
    const auto targets = torrentId.isEmpty() ? std::vector{target} : s_candidates->targetsOfTorrent(torrentId);
    // a torrent: one row for its files, the one looked up next
    std::optional<ed3k::CandidateLookup> shown;
    QCborArray dropped;
    for (const QByteArray& t : targets) {
        if (const auto l = s_candidates->lookupOf(t);
            l && (!shown || (l->searching && !shown->searching)
                  || (l->searching == shown->searching && l->nextAt < shown->nextAt)))
            shown = l;
        for (const auto& d : s_candidates->droppedOf(t)) {
            const QString net = candidateNet(d.kind);
            dropped.append(QCborMap{
                {QStringLiteral("info"), QStringLiteral("dropped")},
                {QStringLiteral("userHash"), QStringLiteral("info:dropped:%1:%2").arg(net, QString::fromLatin1(d.id.toHex()))},
                {QStringLiteral("candNet"), net},
                {QStringLiteral("userName"), d.name},
                {QStringLiteral("why"), int(d.reason)},
                {QStringLiteral("at"), d.at / 1000},
            });
        }
    }
    if (shown)
        out.append(QCborMap{
            {QStringLiteral("info"), QStringLiteral("lookup")},
            {QStringLiteral("userHash"), QStringLiteral("info:lookup")},
            {QStringLiteral("searching"), shown->searching},
            {QStringLiteral("enough"), shown->enoughSources},
            {QStringLiteral("lookups"), shown->lookups},
            {QStringLiteral("found"), shown->found},
            {QStringLiteral("searchedAt"), shown->searchedAt / 1000},
            // seconds: the GUI's clock may differ
            {QStringLiteral("nextSecs"), std::max<qint64>(0, (shown->nextAt - QDateTime::currentMSecsSinceEpoch()) / 1000)},
        });
    for (const auto& row : std::as_const(dropped))
        out.append(row);
#endif
    return out;
}

void appendCandidateDownloading([[maybe_unused]] QCborArray& out)
{
#ifdef EMULE_HAVE_ED3K
    if (s_candidates && s_candidates->isEnabled())
        s_candidates->forEachCandidate([&out](const QByteArray&, const QString& name, const ed3k::CandidateInfo& c) {
            out.append(candidateSourceRow(c, name));
        });
#endif
}

void setShared(ed3k::Ed3kShared* shared)
{
    s_shared = shared;
}

HeapEstimate::Parts memoryParts()
{
#ifdef EMULE_HAVE_ED3K
    if (s_shared)
        return s_shared->memoryParts();
#endif
    return {};
}

HeapEstimate::Parts engineMemoryParts()
{
#ifdef EMULE_HAVE_ED3K
    if (s_session) {
        const ed3k::Ed3kStatus st = s_session->status();
        return {{"heap", 0, std::size_t(st.stats.heap)},
                {"of it Kad records", std::size_t(st.stats.records), std::size_t(st.stats.record_bytes)},
                {"of it block hashes", 0, std::size_t(st.stats.hash_ram)},
                {"connections", std::size_t(st.stats.connections), 0}};
    }
#endif
    return {};
}

void insertMemory([[maybe_unused]] QCborMap& stats)
{
#ifdef EMULE_HAVE_ED3K
    if (s_shared)
        stats.insert(QStringLiteral("memEd3kShares"), qint64(s_shared->memoryBytes()));
#endif
}

void appendDownloadInfo([[maybe_unused]] QCborMap& details, [[maybe_unused]] const QByteArray& md4)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_ed2kJoin)
        return;
    details.insert(QLatin1StringView("ed3kEnabled"), s_ed2kJoin->isEnabled());
    const auto info = s_ed2kJoin->isEnabled() ? s_ed2kJoin->infoOf(md4) : std::nullopt;
    if (!info)
        return;
    details.insert(QLatin1StringView("ed3kTracked"), true);
    details.insert(QLatin1StringView("ed3kSearching"), info->searching);
    if (info->root) {
        const QByteArray root(reinterpret_cast<const char*>(info->root->bytes.data()), qsizetype(info->root->bytes.size()));
        details.insert(QLatin1StringView("ed3kRoot"), QString::fromLatin1(root.toHex()));
        // its other names here, but this download itself
        QCborArray aliases;
        const QString self = QString::fromLatin1(md4.toHex());
        for (const auto& a : Ed3kUploadsBridge::aliasesOf(root))
            if (const QCborMap m = a.toMap(); m.value(QStringLiteral("network")).toString() != QLatin1String("ed2k")
                                              || m.value(QStringLiteral("id")).toString() != self)
                aliases.append(m);
        if (!aliases.isEmpty())
            details.insert(QLatin1StringView("ed3kAliases"), aliases);
    }
    if (info->root)
        if (QCborArray joins = Ed3kUploadsBridge::joinsOf(QByteArray(reinterpret_cast<const char*>(info->root->bytes.data()),
                                                                      qsizetype(info->root->bytes.size())));
            !joins.isEmpty())
            details.insert(QLatin1StringView("ed3kJoins"), joins);
    details.insert(QLatin1StringView("ed3kPair"), static_cast<int>(info->pair));
    details.insert(QLatin1StringView("ed3kBytes"), static_cast<qint64>(info->bytes));
    details.insert(QLatin1StringView("ed3kSources"), info->sources);
    details.insert(QLatin1StringView("ed3kTransferring"), info->transferring);
#endif
}

QByteArray rootOfFile(const QByteArray& raw)
{
    if (raw.size() == 32)
        return raw;
#ifdef EMULE_HAVE_ED3K
    if (raw.size() == 16) {
        // shared (hashed by Ed3kShared), else a running eD2K download's joint root
        std::optional<::ed3k::Root> root = s_shared ? s_shared->rootOf(raw) : std::nullopt;
        if (!root && s_ed2kJoin && s_ed2kJoin->isEnabled())
            root = s_ed2kJoin->rootOf(raw);
        if (root)
            return QByteArray(reinterpret_cast<const char*>(root->bytes.data()), qsizetype(root->bytes.size()));
    }
#endif
    return {};
}

QByteArray jointRoot([[maybe_unused]] const QByteArray& md4)
{
#ifdef EMULE_HAVE_ED3K
    if (s_ed2kJoin && s_ed2kJoin->isEnabled())
        if (const auto root = s_ed2kJoin->rootOf(md4))
            return QByteArray(reinterpret_cast<const char*>(root->bytes.data()), qsizetype(root->bytes.size()));
#endif
    return {};
}

void appendJointCounts([[maybe_unused]] QCborMap& row, [[maybe_unused]] const QByteArray& md4)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_ed2kJoin || !s_ed2kJoin->isEnabled())
        return;
    const auto info = s_ed2kJoin->infoOf(md4);
    if (!info)
        return;
    // Networks column (#261): ed3k root found and not proven false
    if (info->root && info->pair != ed3k::Ed3kEd2kJoin::Pair::False)
    {
        row.insert(QLatin1StringView("ed3kJoined"), true);
        // the root's other networks: a torrent, Usenet or hoster job has the file too
        QStringList nets;
        for (const auto& a : Ed3kUploadsBridge::aliasesOf(QByteArray(reinterpret_cast<const char*>(info->root->bytes.data()), qsizetype(info->root->bytes.size()))))
            if (const QString n = a.toMap().value(QStringLiteral("network")).toString(); n != u"ed2k" && !nets.contains(n))
                nets.append(n);
        if (!nets.isEmpty())
            row.insert(QLatin1StringView("ed3kNets"), QCborArray::fromStringList(nets));
    }
    if (info->sources > 0)
        row.insert(QLatin1StringView("ed3kSources"), info->sources);
    if (info->transferring > 0)
        row.insert(QLatin1StringView("ed3kTransferring"), info->transferring);
    if (info->a4af > 0)
        row.insert(QLatin1StringView("ed3kA4af"), info->a4af);
    // file bar: ed3k peers count as sources of the parts they hold (was: eD2K sources only → red)
    if (!info->partSources.empty()) {
        const auto& extra = info->partSources;
        QCborArray freq = row.value(QLatin1StringView("partFreq")).toArray();
        for (qsizetype p = 0; p < freq.size() && std::size_t(p) < extra.size(); ++p)
            freq[p] = freq[p].toInteger() + extra[std::size_t(p)];
        row.insert(QLatin1StringView("partFreq"), freq);
        // partMap: 0 complete, 1 no sources, 2..254 sources + 1, 255 downloading (buildPartMap)
        QCborArray map = row.value(QLatin1StringView("partMap")).toArray();
        for (qsizetype p = 0; p < map.size() && std::size_t(p) < extra.size(); ++p) {
            const qint64 v = map[p].toInteger();
            if (v >= 1 && v <= 254 && extra[std::size_t(p)] > 0)
                map[p] = std::clamp<qint64>(v + extra[std::size_t(p)], 2, 254);
        }
        row.insert(QLatin1StringView("partMap"), map);
    }
#endif
}

bool feedsDownload([[maybe_unused]] const QByteArray& md4)
{
#ifdef EMULE_HAVE_ED3K
    if (s_ed2kJoin && s_ed2kJoin->isEnabled())
        if (const auto info = s_ed2kJoin->infoOf(md4); info && info->root)
            return true;
    bool any = false;
    forCandidates(md4, {}, [&any](const QString&, const ed3k::CandidateInfo&) { any = true; });
    return any;
#else
    return false;
#endif
}

void appendSharedCounts([[maybe_unused]] QCborMap& shared)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_shared || !s_shared->isEnabled())
        return;
    const auto c = s_shared->counts();
    shared.insert(QLatin1StringView("ed3kTotal"), static_cast<qint64>(c.total));
    shared.insert(QLatin1StringView("ed3kHashing"), static_cast<qint64>(c.hashing));
    shared.insert(QLatin1StringView("ed3kPublished"), static_cast<qint64>(c.published));
#endif
}

void appendHashQueue([[maybe_unused]] QCborArray& rows, [[maybe_unused]] qsizetype limit,
                     [[maybe_unused]] qint64& total)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_shared || !s_shared->isEnabled())
        return;
    total += static_cast<qint64>(s_shared->hashingFiles());
    if (limit <= 0)
        return;
    for (const auto& row : s_shared->hashQueue(static_cast<std::size_t>(limit))) {
        QCborMap m;
        m.insert(QStringLiteral("path"), row.path);
        m.insert(QStringLiteral("size"), static_cast<qint64>(row.size));
        m.insert(QStringLiteral("done"), static_cast<qint64>(row.done));
        // GetHashingFiles states: 0 being read, 2 waiting
        m.insert(QStringLiteral("state"), row.reading ? 0 : 2);
        m.insert(QStringLiteral("net"), 1);
        rows.append(m);
    }
#endif
}

HashingBytes hashingBytes()
{
#ifdef EMULE_HAVE_ED3K
    if (!s_shared || !s_shared->isEnabled())
        return {};
    const qint64 files = static_cast<qint64>(s_shared->hashingFiles());
    if (files == 0)
        return {};
    const auto b = s_shared->hashBytes();
    return {files, b.done, b.left};
#else
    return {};
#endif
}

QHash<QByteArray, QByteArray> sharedRootIndex()
{
    QHash<QByteArray, QByteArray> index;
#ifdef EMULE_HAVE_ED3K
    if (s_shared)
        s_shared->forEachSharedRoot([&index](const QByteArray& md4, const ::ed3k::Root& root) {
            if (md4.size() != 16)
                return;   // no eD2K hash (eD2K disabled): no KnownFile to name
            index.insert(QByteArray(reinterpret_cast<const char*>(root.bytes.data()), qsizetype(root.bytes.size())), md4);
        });
#endif
    return index;
}


void appendSharedInfo([[maybe_unused]] QCborMap& details, [[maybe_unused]] const QByteArray& md4)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_shared)
        return;
    details.insert(QLatin1StringView("ed3kEnabled"), s_shared->isEnabled());
    if (!s_shared->isEnabled())
        return;
    const auto root = s_shared->rootOf(md4);
    if (root)
        details.insert(QLatin1StringView("ed3kRoot"), QString::fromLatin1(
            QByteArray(reinterpret_cast<const char*>(root->bytes.data()), qsizetype(root->bytes.size())).toHex()));
    details.insert(QLatin1StringView("ed3kAliasPublished"), s_shared->aliasPublished(md4));
    details.insert(QLatin1StringView("ed3kKeywordsPublished"), s_shared->keywordsPublished(md4));
    const auto key = s_shared->keyOfFile(md4);
    if (key)
        details.insert(QLatin1StringView("ed3kKey"), ed3k::Ed3kHide::keyName(*key));
    if (!root)
        return;
    QCborArray joins = Ed3kUploadsBridge::joinsOf(QByteArray(reinterpret_cast<const char*>(root->bytes.data()), qsizetype(root->bytes.size())));
    // eD2K of a shared file: its `ed2k` ALIAS, not the eD2K download join
    const auto entry = s_shared->entryOfRoot(*root);
    for (qsizetype i = 0; i < joins.size(); ++i) {
        QCborMap row = joins.at(i).toMap();
        if (row.value(QStringLiteral("network")).toString() != QLatin1String("ed2k"))
            continue;
        row.remove(QStringLiteral("jobs"));
        row.remove(QStringLiteral("reason"));
        if (entry && entry->ed3kOnly) {
            row.insert(QStringLiteral("state"), QStringLiteral("off"));
            row.insert(QStringLiteral("reason"), QStringLiteral("noEd2kHash"));
        } else if (key == ::ed3k::KeyKind::Anon) {
            // hops.md §1: nothing names a file of the anonymous key for eD2K
            row.insert(QStringLiteral("state"), QStringLiteral("skipped"));
            row.insert(QStringLiteral("reason"), QStringLiteral("anonKey"));
        } else {
            row.insert(QStringLiteral("state"), s_shared->aliasPublished(md4) ? QStringLiteral("joined") : QStringLiteral("available"));
        }
        joins[i] = row;
    }
    if (!joins.isEmpty())
        details.insert(QLatin1StringView("ed3kJoins"), joins);
#endif
}

bool connectWanted()
{
    return s_connectWanted;
}

void setConnectWanted(bool on)
{
    s_connectWanted = on;
}

bool available()
{
#ifdef EMULE_HAVE_ED3K
    return true;
#else
    return false;
#endif
}

bool isEd3kRequest(IpcMsgType type)
{
    const int t = static_cast<int>(type);
    // 1100-1149: second request block (batch 12), the first was full; 1200-1209: Kad window;
    // 1210-1218: the Link Grabber, 1219-1221: account dialogs (Ed3kHosterBridge), 1222-1223: credits, 1250-1259: room media,
    // 1242-1249: the hoster proxy store (Ed3kProxyBridge)
    // 1260-1264: hoster uploads (Ed3kHosterUploadBridge); 1240-1241 set options, 1265-1269 ed3k folders, 1270 friend names,
    // 1271 captcha solvers (Ed3kHosterBridge), 1272 room identities (Ed3kRoomsBridge);
    // 1273 is GetWebAccess, not ed3k; 1274 firewall recheck (Ed3kKadBridge); 1276 browse (Ed3kFriendsBridge)
    return (t >= 1000 && t <= 1049) || (t >= 1100 && t <= 1149) || (t >= 1200 && t <= 1229) || (t >= 1240 && t <= 1272) || t == 1274 || t == 1276;
}

bool handleRequest(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    if (!isEd3kRequest(msg.type()))
        return false;
    // hoster proxy store: 1242-1243
    if (Ed3kProxyBridge::handleRequest(msg, reply))
        return true;
    // hoster uploads: 1260-1264
    if (Ed3kHosterUploadBridge::handleRequest(msg, reply))
        return true;
    // file links: 1149, inside the downloads' block, so first
    if (msg.type() == IpcMsgType::GetEd3kFileLinks) {
        handleFileLinks(msg, reply);
        return true;
    }
    // other links (batch 15): 1032, 1049, 1137 (first: 1137 is inside the filter lists' block)
    if (Ed3kLinksBridge::handleRequest(msg, reply))
        return true;
    // hoster links: 1100-1109, and 1139 (AddClickNLoad) inside the filter lists' block, so first;
    // the Link Grabber: 1210-1218
    if (Ed3kHosterBridge::handleRequest(msg, reply))
        return true;
    // Kad window: 1200-1205 (1205 in IpcClientHandler, it re-applies the config)
    if (Ed3kKadBridge::handleRequest(msg, reply))
        return true;
    // friends and chat: 1001-1009, 1270; browse: 1276
    if (Ed3kFriendsBridge::handleRequest(msg, reply))
        return true;
    // readable names and websites: 1010-1019
    if (Ed3kNamesBridge::handleRequest(msg, reply))
        return true;
    // paid subscriptions: 1035-1038 (batch 13), 1028-1029 (batch 14: next to the credits' block)
    if (Ed3kPaidBridge::handleRequest(msg, reply))
        return true;
    // selling: 1033, 1034, 1040, 1041 (batch 14)
    if (Ed3kPaidSellerBridge::handleRequest(msg, reply))
        return true;
    // credits: 1020-1027, 1222-1223, 1225
    if (Ed3kCreditBridge::handleRequest(msg, reply))
        return true;
    // filter lists: 1130-1139 (batch 12)
    if (Ed3kFiltersBridge::handleRequest(msg, reply))
        return true;
    // node list sources: 1030-1031
    if (handleBootstrap(msg, reply))
        return true;
    // hiding: 1047-1048 (batch 15) are Ed3kHideBridge's, called before this (IpcClientHandler)
    // paid subscriptions: 1035-1038 (batch 13); was here, now before the credits (1028-1029)
    // if (Ed3kPaidBridge::handleRequest(msg, reply))
    //     return true;
    // rooms: 1120-1129
    if (Ed3kRoomsBridge::handleRequest(msg, reply))
        return true;
    // My ed3k Sets: 1145-1148 (batch 15; before the downloads' 1140-1149)
    if (Ed3kOwnSetsBridge::handleRequest(msg, reply))
        return true;
    // sets and live: 1110-1119, 1144 (before the downloads' 1140-1149)
    if (Ed3kSetsBridge::handleRequest(msg, reply))
        return true;
    // plain downloads: 1140-1149
    if (Ed3kDownloadsBridge::handleRequest(msg, reply))
        return true;
    if (msg.type() == IpcMsgType::GetEd3kStatus)
        reply(IpcMessage::makeResult(msg.seqId(), true, statusToCbor()));
    else
        reply(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Unknown ed3k request")));
    return true;
}

quint16 udpPort()
{
#ifdef EMULE_HAVE_ED3K
    return s_session ? s_session->udpPort() : 0;
#else
    return 0;
#endif
}

QList<QHostAddress> boundAddresses()
{
#ifdef EMULE_HAVE_ED3K
    return s_session ? s_session->boundAddresses() : QList<QHostAddress>();
#else
    return {};
#endif
}

QByteArray portTestProbe(quint64 nonce)
{
#ifdef EMULE_HAVE_ED3K
    return s_session ? s_session->portTestProbe(nonce) : QByteArray();
#else
    Q_UNUSED(nonce);
    return {};
#endif
}

int portTestSeen(quint64 nonce)
{
#ifdef EMULE_HAVE_ED3K
    return s_session ? s_session->portTestSeen(nonce) : 0;
#else
    Q_UNUSED(nonce);
    return 0;
#endif
}

void sampleCounters()
{
#ifdef EMULE_HAVE_ED3K
    static Ed3kCounterSampler sampler;
    Statistics* stats = theApp.statistics;
    if (!s_session || !stats)
        return;
    const ed3k::Ed3kStatus st = s_session->status();
    const ed3k::Ed3kTraffic t = s_session->traffic();
    std::uint64_t forwarded = 0;
    if (auto* e = s_session->engine())
        if (const auto sum = e->hopsTotals(s_session->now()))
            forwarded = sum->bytes;
    Ed3kCounters now;
    now.wireRecv = t.recv;
    now.wireSent = t.sent;
    now.recvFile = st.stats.recv_file;
    now.recvOther = st.stats.recv_other;
    now.sentFile = st.stats.sent_file;
    now.sentOther = st.stats.sent_other;
    now.forwarded = forwarded;
    now.punchRounds = st.stats.punch_rounds;
    now.punchOk = st.stats.punch_ok;
    now.punchFailed = st.stats.punch_failed;
    Ed3kCounters& c = stats->ed3kSession();
    sampler.sample(c, now);
    if (const auto* bw = BandwidthCoordinator::instance()) {
        const auto snap = bw->snapshot();
        // file rates: the wire never stops while the node runs
        if (snap.ed3kFileDownRate > 0)
            c.downloadTimeMs += 1000;
        if (snap.ed3kFileUpRate > 0)
            c.uploadTimeMs += 1000;
        raiseCounter(c.maxDownRate, uint64(std::max<qint64>(snap.ed3kFileDownRate, 0)));
        raiseCounter(c.maxUpRate, uint64(std::max<qint64>(snap.ed3kFileUpRate, 0)));
    }
    if (theApp.routeCensus) {
        if (auto* e = s_session->engine())
            if (const auto reached = e->takeReached())
                for (const auto& n : *reached)
                    theApp.routeCensus->note(n.family == 6 ? RouteCensus::Route::Ed3kIPv6 : RouteCensus::Route::Ed3kIPv4, n.id);
    }
    raiseCounter(c.peakConnections, st.stats.connections);
    raiseCounter(c.peakContacts, st.contacts);
    raiseCounter(c.peakPublished, st.stats.published);
#endif
}

bool firewalled()
{
#ifdef EMULE_HAVE_ED3K
    if (!s_session)
        return false;
    const ed3k::Ed3kStatus st = s_session->status();
    return st.running && st.kadConnected && ed3kNatFirewalled(st.router, st.natChecking, st.class4, st.class6);
#else
    return false;
#endif
}

QCborMap hideToCbor()
{
#ifdef EMULE_HAVE_ED3K
    if (!s_session)
        return {};
    const ed3k::Ed3kHideStatus h = s_session->hide().status();
    return QCborMap{{QStringLiteral("on"), h.on},
                    {QStringLiteral("running"), h.running},
                    {QStringLiteral("nodeId"), h.nodeId},
                    {QStringLiteral("hops"), h.hops},
                    {QStringLiteral("paths"), h.paths},
                    {QStringLiteral("built"), h.built},
                    {QStringLiteral("waitingForHops"), h.waitingForHops},
                    {QStringLiteral("anonFiles"), h.anonFiles},
                    {QStringLiteral("fallbackDays"), h.fallbackDays},
                    {QStringLiteral("hop"), h.hop},
                    {QStringLiteral("router"), h.router},
                    {QStringLiteral("shares"), h.shares}};
#else
    return {};
#endif
}

QCborMap statusToCbor()
{
    QCborMap out{{QStringLiteral("available"), available()}, {QStringLiteral("running"), false},
                 {QStringLiteral("starting"), nodeStarting}};
#ifdef EMULE_HAVE_ED3K
    if (!s_session)
        return out;
    const ed3k::Ed3kStatus st = s_session->status();
    const ed3k::Ed3kTraffic t = s_session->traffic();
    const ::ed3k::Limits limits = s_session->limits();
    out.insert(QStringLiteral("running"), st.running);
    out.insert(QStringLiteral("udpPort"), st.udpPort);
    out.insert(QStringLiteral("nodeId"), st.nodeId);
    out.insert(QStringLiteral("contacts"), qint64(st.contacts));
    out.insert(QStringLiteral("class4"), qint64(st.class4));
    out.insert(QStringLiteral("class6"), qint64(st.class6));
    out.insert(QStringLiteral("router"), st.router);
    out.insert(QStringLiteral("natChecking"), qint64(st.natChecking));
    out.insert(QStringLiteral("natUntested"), qint64(st.natUntested));
    out.insert(QStringLiteral("kadConnected"), st.kadConnected);
    out.insert(QStringLiteral("endpoint4"), st.endpoint4);
    out.insert(QStringLiteral("endpoint6"), st.endpoint6);
    // relays (§9.4, the Kad buddy): [{address, node}] per family
    const auto relays = [](const QStringList& addrs, const QStringList& ids) {
        QCborArray a;
        for (qsizetype i = 0; i < addrs.size(); ++i)
            a.append(QCborMap{{QStringLiteral("address"), addrs.at(i)}, {QStringLiteral("node"), ids.value(i)}});
        return a;
    };
    out.insert(QStringLiteral("relays4"), relays(st.relays4, st.relayIds4));
    out.insert(QStringLiteral("relays6"), relays(st.relays6, st.relayIds6));
    // leaves we relay for (eMule's buddies served): [{address, node, hop}]
    QCborArray leaves;
    for (const auto& l : st.leavesServed)
        leaves.append(QCborMap{{QStringLiteral("address"), l.address}, {QStringLiteral("node"), l.nodeId},
                               {QStringLiteral("hop"), l.hop}});
    out.insert(QStringLiteral("leavesServed"), leaves);
    // index nodes (§11, the eD2K server list); users/files of an index node: no wire message
    // (a spec change could add them later)
    QCborArray links;
    for (const auto& l : st.indexLinks)
        links.append(QCborMap{{QStringLiteral("address"), l.address}, {QStringLiteral("node"), l.nodeId},
                              {QStringLiteral("state"), l.state}, {QStringLiteral("current"), l.current},
                              {QStringLiteral("tries"), qint64(l.tries)}, {QStringLiteral("upSecs"), qint64(l.upSecs)},
                              {QStringLiteral("rttMs"), qint64(l.rttMs)}, {QStringLiteral("agent"), l.agent},
                              {QStringLiteral("nick"), l.nick}});
    out.insert(QStringLiteral("indexNodes"), links);
    // eMule's two Kad user estimates; files = users × local keyword targets (108..300, as Kad)
    out.insert(QStringLiteral("users"), qint64(st.usersByTable));
    out.insert(QStringLiteral("usersExperimental"), qint64(st.usersByLookups));
    out.insert(QStringLiteral("files"), qint64(st.usersByTable * st.filesPerUser));
    out.insert(QStringLiteral("leafPct"), qint64(st.leafPct));
    out.insert(QStringLiteral("wireSent"), qint64(t.sent));
    out.insert(QStringLiteral("wireRecv"), qint64(t.recv));
    const auto* bw = BandwidthCoordinator::instance();
    out.insert(QStringLiteral("rateUp"), bw ? bw->snapshot().ed3kUpRate : 0);
    out.insert(QStringLiteral("rateDown"), bw ? bw->snapshot().ed3kDownRate : 0);
    out.insert(QStringLiteral("limitUpKb"), qint64(limits.up / 1024));
    out.insert(QStringLiteral("limitDownKb"), qint64(limits.down / 1024));
    if (st.running)
        out.insert(QStringLiteral("stats"), statsToCbor(st.stats));
    if (s_shared && s_shared->isEnabled())
        out.insert(QStringLiteral("hashRamBudget"), qint64(s_shared->hashRamBudget()));
    // batch 15: Kad's own network down (bit 0 IPv4, bit 1 IPv6) and hiding (hops.md §1)
    out.insert(QStringLiteral("kadOffline"), qint64(st.kadOffline));
    if (const QCborMap hide = hideToCbor(); !hide.isEmpty())
        out.insert(QStringLiteral("hide"), hide);
    if (const Statistics* stats = theApp.statistics) {
        const auto scope = [](const Ed3kCounters& counters, CountryCensus::Scope s) {
            QCborMap m = countersToCbor(counters);
            if (theApp.routeCensus) {
                const QCborMap clients = theApp.routeCensus->ed3kToCbor(s);
                for (auto it = clients.cbegin(); it != clients.cend(); ++it)
                    m.insert(it.key(), it.value());
            }
            return m;
        };
        out.insert(QStringLiteral("session"), scope(stats->ed3kSession(), CountryCensus::Scope::Session));
        out.insert(QStringLiteral("cumulative"), scope(stats->cumulativeEd3k(), CountryCensus::Scope::Cumulative));
    }
    // the engine's upload queue policy (not `slots`: a Qt macro)
    if (const auto q = s_session->uploadQueueStats())
        out.insert(QStringLiteral("queue"), QCborMap{{QStringLiteral("slotCount"), qint64(q->slotCount)},
                                                     {QStringLiteral("holders"), qint64(q->holders)},
                                                     {QStringLiteral("waiting"), qint64(q->waiting)}});
    if (const QCborMap credit = Ed3kCreditBridge::statusToCbor(); !credit.isEmpty())
        out.insert(QStringLiteral("credit"), credit);
    if (const QCborMap chain = Ed3kCreditBridge::chainStatusToCbor(); !chain.isEmpty())
        out.insert(QStringLiteral("chain"), chain);   // batch 13
    if (const QCborMap hoster = Ed3kHosterBridge::statusToCbor(); !hoster.isEmpty())
        out.insert(QStringLiteral("hoster"), hoster);
#endif
    return out;
}

} // namespace eMule::Ed3kBridge
