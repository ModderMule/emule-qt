/// @file DownloadInsight.cpp
/// @brief What feeds a download, and why it is slow — implementation.

#include "DownloadInsight.h"

#include "BtBridge.h"
#include "Ed3kBridge.h"
#include "Ed3kDownloadsBridge.h"
#include "Ed3kHosterBridge.h"
#include "Ed3kUploadsBridge.h"
#include "SingleTransfer.h"
#include "UsenetBridge.h"
#include "ipc/CborSerializers.h"

#include "app/AppContext.h"
#include "files/PartFile.h"
#include "kademlia/Kademlia.h"
#include "prefs/Preferences.h"
#include "server/ServerConnect.h"
#include "stats/StatsHistory.h"
#include "transfer/DownloadQueue.h"
#include "utils/OtherFunctions.h"

#include <algorithm>
#include <array>

namespace eMule::DownloadInsight {

namespace {

const QString kTorrent = QStringLiteral("torrent");
const QString kUsenet = QStringLiteral("usenet");
const QString kHoster = QStringLiteral("hoster");

QByteArray rawOf(const QString& key)
{
    return QByteArray::fromHex(key.toLatin1());
}

const PartFile* partFileOf(const QString& key)
{
    const QByteArray md4 = rawOf(key);
    return theApp.downloadQueue && md4.size() == 16
        ? theApp.downloadQueue->fileByID(reinterpret_cast<const uint8*>(md4.constData())) : nullptr;
}

std::optional<SingleTransfer::Job> jobOf(const QString& tag, const QString& owner)
{
    return tag == kTorrent ? BtBridge::transferJob(owner)
         : tag == kUsenet  ? UsenetBridge::transferJob(owner)
                           : Ed3kHosterBridge::transferJob(owner);
}

qint64 rateOfJobs(const QString& tag, const QStringList& ids)
{
    qint64 rate = 0;
    for (const QString& id : ids)
        if (const auto j = jobOf(tag, id))
            rate += j->rate;
    return rate;
}

/// The limit the network of @p tag (empty: eD2K, ed3k) runs under and what it takes of it.
void addLimit(DownloadFacts& f, const QString& tag)
{
    const auto shared = [] {
        const auto* h = theApp.statsHistory;
        return (theApp.downloadQueue ? qint64(theApp.downloadQueue->datarate()) : 0)
             + (h ? qint64(h->ed3kDownRate() * 1024) : 0);
    };
    if (tag.isEmpty()) {
        f.limit = qint64(thePrefs.maxDownloadForEd2k()) * 1024;
        f.totalRate = shared();
        return;
    }
    const qint64 torrents = rateOfJobs(kTorrent, BtBridge::jobIds(true));
    const qint64 usenet = rateOfJobs(kUsenet, UsenetBridge::jobIds(true));
    const qint64 hoster = rateOfJobs(kHoster, Ed3kHosterBridge::owners());
    const bool global = tag == kTorrent ? thePrefs.globalLimitBt()
                      : tag == kUsenet  ? thePrefs.globalLimitUsenet() : thePrefs.globalLimitHoster();
    f.limit = 1024 * qint64(tag == kTorrent ? thePrefs.btMaxDownloadKb()
                          : tag == kUsenet  ? thePrefs.usenetMaxDownloadKb() : uint32(thePrefs.ed3kHoster().downMaxRate));
    f.totalRate = tag == kTorrent ? torrents : tag == kUsenet ? usenet : hoster;
    // its own limit has room: the one of all networks may be used up
    const qint64 all = 1024 * qint64(thePrefs.maxDownload());
    if (global && all > 0 && (f.limit == 0 || f.totalRate * 10 < f.limit * 9)) {
        f.limit = all;
        f.totalRate = shared() + torrents + usenet + hoster;
    }
}

DownloadFacts::State stateOf(SingleTransfer::RowState state)
{
    using R = SingleTransfer::RowState;
    using S = DownloadFacts::State;
    switch (state) {
    case R::Paused:   return S::Paused;
    case R::Checking: return S::Checking;
    case R::Complete: return S::Complete;
    case R::Error:    return S::Error;
    case R::Running:  break;
    }
    return S::Running;
}

DownloadFacts::State stateOf(const PartFile& pf)
{
    using S = DownloadFacts::State;
    if (!pf.missingFolder().isEmpty())
        return S::Missing;
    switch (pf.status()) {
    case PartFileStatus::Complete:   return S::Complete;
    case PartFileStatus::Error:      return S::Error;
    case PartFileStatus::WaitingForHash:
    case PartFileStatus::Hashing:
    case PartFileStatus::Completing: return S::Checking;
    default:                         break;
    }
    return pf.isStopped() ? S::Stopped : pf.isPaused() ? S::Paused : S::Running;
}

void addEd2kFacts(DownloadFacts& f, const PartFile& pf)
{
    f.state = stateOf(pf);
    f.usesEd2k = true;
    f.serverUp = theApp.serverConnect && theApp.serverConnect->isConnected();
    f.lowId = f.serverUp && theApp.serverConnect->isLowID();
    const auto* kad = kad::Kademlia::instance();
    f.kadUp = kad && kad->isConnected();
    f.networkUp = f.serverUp || f.kadUp;
    const auto& freq = pf.srcPartFrequency();
    for (uint32 p = 0; p < freq.size(); ++p)
        f.partsMissing += freq[p] == 0 && !pf.isPartComplete(p);
}

/// FirewalledNet bits: the networks that find our ports closed.
int firewalledNets()
{
    int nets = 0;
    if (theApp.serverConnect && theApp.serverConnect->isConnected() && theApp.serverConnect->isLowID())
        nets |= FirewalledEd2k;
    // a finished check only: Kad reads firewalled until then
    if (const auto* kad = kad::Kademlia::instance(); kad && kad->isConnected() && kad->isFirewalledVerified())
        nets |= FirewalledKad;
    if (Ed3kBridge::firewalled())
        nets |= FirewalledEd3k;
    return nets;
}

} // namespace

std::optional<QCborArray> sourcesOf(const QString& key, int& code)
{
    code = 400;
    if (SingleTransfer::isKey(key)) {
        const QString tag = key.section(u'|', 0, 0);
        const QString owner = key.section(u'|', 1);
        if (!jobOf(tag, owner)) {
            code = 404;
            return std::nullopt;
        }
        QCborArray rows;
        if (tag == kTorrent)
            BtBridge::appendDownloading(rows, owner);
        else if (tag == kUsenet)
            UsenetBridge::appendDownloading(rows, owner);
        else
            Ed3kHosterBridge::appendDownloading(rows, owner);
        for (const auto& row : Ed3kUploadsBridge::jobSources(tag, owner))
            rows.append(row);
        if (tag == kTorrent)
            for (const auto& row : Ed3kBridge::torrentCandidateSources(owner))
                rows.append(row);
        return rows;
    }
    const QByteArray raw = rawOf(key);
    // an ed3k download (its root, 64 hex): its ed3k sources
    if (key.size() == 64) {
        if (raw.size() != 32)
            return std::nullopt;
        QCborArray rows = Ed3kUploadsBridge::downloadSources(raw);
        // its HTTP (ws=) source, as eD2K's URL sources
        qint64 peerRate = 0;
        for (const auto& row : std::as_const(rows))
            peerRate += row.toMap().value(QStringLiteral("datarate")).toInteger();
        if (auto web = Ed3kDownloadsBridge::webSourceRow(raw, peerRate))
            rows.append(*web);
        for (const auto& row : Ed3kBridge::candidateSources(raw))   // #320
            rows.append(row);
        return rows;
    }
    if (!theApp.downloadQueue) {
        code = 503;
        return std::nullopt;
    }
    if (key.size() != 32 || raw.size() != 16)
        return std::nullopt;
    const auto* pf = partFileOf(key);
    if (!pf) {
        code = 404;
        return std::nullopt;
    }
    QCborArray rows = Ipc::downloadSourcesToCbor(*pf);
    // a joint download (ed3kJointDownloads): its ed3k sources too
    if (const QByteArray root = Ed3kBridge::jointRoot(raw); !root.isEmpty())
        for (const auto& row : Ed3kUploadsBridge::downloadSources(root))
            rows.append(row);
    // #320: its candidate files
    for (const auto& row : Ed3kBridge::candidateSources(raw))
        rows.append(row);
    return rows;
}

QCborArray withInfo(const QString& key, QCborArray rows)
{
    if (const QCborArray nets = networkRows(rows); nets.size() > 1)
        for (const auto& row : nets)
            rows.append(row);
    const bool torrent = SingleTransfer::isKey(key) && key.startsWith(kTorrent);
    if (torrent || !SingleTransfer::isKey(key))
        for (const auto& row : Ed3kBridge::candidateInfoRows(rawOf(torrent ? QString() : key),
                                                             torrent ? key.section(u'|', 1) : QString()))
            rows.append(row);
    return rows;
}

std::optional<QCborMap> insightOf(const QString& key)
{
    int code = 0;
    const auto rows = sourcesOf(key, code);
    if (!rows)
        return std::nullopt;
    DownloadFacts f;
    QString name;
    if (SingleTransfer::isKey(key)) {
        const QString tag = key.section(u'|', 0, 0);
        const auto j = jobOf(tag, key.section(u'|', 1));
        if (!j)
            return std::nullopt;
        name = j->name;
        f.state = stateOf(j->state);
        f.networkUp = tag == kTorrent ? BtBridge::running() : tag != kUsenet || (UsenetBridge::queue() && !UsenetBridge::enginePaused());
        addSourceFacts(f, *rows);
        // the rows are the sending peers only; the job knows all
        f.sources = std::max(f.sources, j->sources);
        f.sending = std::max(f.sending, j->transferring);
        f.rate = std::max(f.rate, j->rate);
        addLimit(f, tag);
    } else if (key.size() == 64) {
        const auto row = Ed3kDownloadsBridge::rowOf(key);
        if (!row)
            return std::nullopt;
        name = row->value(QStringLiteral("name")).toString();
        f.state = !row->value(QStringLiteral("missing")).toString().isEmpty()
            ? DownloadFacts::State::Missing
            : stateOf(SingleTransfer::RowState(std::clamp<qint64>(row->value(QStringLiteral("state")).toInteger(), 0, 4)));
        f.networkUp = Ed3kBridge::session() != nullptr && theApp.isConnectedAnyNetwork();
        addSourceFacts(f, *rows);
        addLimit(f, {});
    } else {
        const PartFile* pf = partFileOf(key);
        name = pf->fileName();
        addEd2kFacts(f, *pf);
        addSourceFacts(f, *rows);
        addLimit(f, {});
        // ed3k peers or a candidate feed it: not eD2K alone decides
        f.networkUp = f.networkUp || f.sending > 0;
    }
    QCborArray reasons;
    for (const SlowFinding& r : diagnoseDownload(f))
        reasons.append(QCborArray{int(r.reason), r.n, r.of});
    // always each network, one too
    QCborArray info = networkRows(*rows);
    for (const auto& row : withInfo(key, {}))
        info.append(row);
    // the ports of eD2K, Kad and ed3k: no matter to other jobs or one that does not run
    const bool portsMatter = !SingleTransfer::isKey(key) && f.state == DownloadFacts::State::Running;
    return QCborMap{{QStringLiteral("name"), name}, {QStringLiteral("reasons"), reasons}, {QStringLiteral("rows"), info},
                    {QStringLiteral("firewalled"), portsMatter ? firewalledNets() : 0}};
}

} // namespace eMule::DownloadInsight
