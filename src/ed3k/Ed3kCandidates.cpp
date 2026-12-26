/// @file Ed3kCandidates.cpp
/// @brief Candidate files — implementation.

#include "Ed3kCandidates.h"

#include "Ed3kHide.h"
#include "Ed3kPlumbing.h"
#include "Ed3kSession.h"
#include "Ed3kStore.h"

#include "files/PartFile.h"
#include "prefs/Preferences.h"
#include "transfer/DownloadQueue.h"
#include "utils/ArgStr.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/FileRelocate.h"
#include "utils/HashReads.h"
#include "utils/Log.h"
#include "utils/Opcodes.h"
#include "utils/OwnerOnly.h"
#include "utils/PathUtils.h"
#include "utils/SafeRemove.h"

#ifdef EMULE_HAVE_BITTORRENT
#include "BtSession.h"
#endif

#include <QCoreApplication>
#include <QDateTime>
#include <QBitArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QRandomGenerator>
#include <QThreadPool>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <utility>

namespace eMule::ed3k {

namespace {

constexpr std::uint64_t kBlock = 256 * 1024;
constexpr int kTickMs = 2000;
/// blocks read per round
constexpr std::size_t kReadBlocks = 16;
/// an unproven candidate without a byte this long makes room for the next
constexpr qint64 kIdleMs = 30 * 60 * 1000;
/// other units are tried when nothing of the chosen ones came
constexpr qint64 kRepickMs = 5 * 60 * 1000;
/// targets kept in candidates.json
constexpr qsizetype kMaxStates = 2000;
/// torrent target: bytes of pieces read per round (at least one piece)
constexpr std::uint64_t kReadPieceBytes = 16 * 1024 * 1024;
/// torrent target: a piece handed to libtorrent without a verdict this long is asked again
/// (add_piece is ignored for a piece it has or while it checks)
constexpr qint64 kVerdictWaitMs = 2 * 60 * 1000;
const QString kStateFile = QStringLiteral("candidates.json");

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

QString hexOf(const QByteArray& b)
{
    return QString::fromLatin1(b.toHex());
}

QByteArray rootBytes(const ::ed3k::Root& root)
{
    return QByteArray(reinterpret_cast<const char*>(root.bytes.data()), qsizetype(root.bytes.size()));
}

std::optional<::ed3k::Root> rootOf(const QByteArray& b)
{
    ::ed3k::Root r;
    if (b.size() != qsizetype(r.bytes.size()))
        return std::nullopt;
    std::memcpy(r.bytes.data(), b.constData(), r.bytes.size());
    return r;
}

bool covered(const std::vector<CandidateRange>& ranges, std::uint64_t from, std::uint64_t to)
{
    return std::ranges::any_of(ranges, [&](const CandidateRange& r) { return r.first <= from && r.second >= to; });
}

/// Where a block of Job::offered ends (exclusive): the block, its part or the file.
std::uint64_t offeredEnd(std::uint64_t off, std::uint64_t size)
{
    return std::min({(off / kBlock + 1) * kBlock, (off / std::uint64_t(PARTSIZE) + 1) * std::uint64_t(PARTSIZE), size});
}

/// Pieces of a file at @p off whose bytes are all in it or in padding (@p pads, sorted, torrent
/// space): [first, last]; first > last: none.
std::pair<int, int> usableRange(std::uint64_t off, std::uint64_t size, std::uint64_t pieceLength, std::uint64_t total,
                                const std::vector<CandidateRange>& pads)
{
    if (pieceLength == 0 || size == 0)
        return {1, 0};
    const std::uint64_t end = off + size;
    const auto padded = [&](std::uint64_t from, std::uint64_t to) {
        for (const auto& [ps, pe] : pads)
            if (ps <= from && pe > from)
                from = pe;
        return from >= to;
    };
    int first = int(off / pieceLength);
    int last = int((end - 1) / pieceLength);
    if (!padded(std::uint64_t(first) * pieceLength, off))
        ++first;
    if (!padded(end, std::min<std::uint64_t>((std::uint64_t(last) + 1) * pieceLength, total)))
        --last;
    return {first, last};
}

#ifdef EMULE_HAVE_BITTORRENT
std::vector<CandidateRange> padsOf(const bt::BtLayout& layout)
{
    std::vector<CandidateRange> pads;
    for (const auto& g : layout.files)
        if (g.pad && g.size > 0)
            pads.emplace_back(std::uint64_t(g.offset), std::uint64_t(g.offset + g.size));
    return pads;
}

std::pair<int, int> usableOf(const bt::BtLayout& layout, int index)
{
    if (index < 0 || index >= layout.files.size() || layout.pieceLength <= 0 || layout.files[index].pad)
        return {1, 0};
    const auto& f = layout.files[index];
    return usableRange(std::uint64_t(f.offset), std::uint64_t(std::max<qint64>(0, f.size)), std::uint64_t(layout.pieceLength),
                       std::uint64_t(layout.total), padsOf(layout));
}
#endif

QString networkOf(CandidateHit::Kind kind)
{
    switch (kind) {
    case CandidateHit::Kind::Ed3k: return QStringLiteral("ed3k");
    case CandidateHit::Kind::Ed2k: return QStringLiteral("eD2K");
    case CandidateHit::Kind::Torrent: return QStringLiteral("BitTorrent");
    }
    return {};
}

} // namespace

// was: candidateWords, candidateNameMatches here; now utils/CandidateName.cpp (the search rows use them too)

Ed3kCandidates::Ed3kCandidates(Ed3kSession& session, DownloadQueue* queue, Ed3kEd2kJoin* join, Ed3kDownloads& downloads,
                               const QString& configDir, const QString& dir, QObject* parent)
    : QObject(parent)
    , m_session(session)
    , m_queue(queue)
    , m_join(join)
    , m_downloads(&downloads)
    , m_statePath(QDir(stateDir(configDir)).filePath(kStateFile))
    , m_dir(dir)
{
    m_stateLoaded = load(10);
    // what a run left: proven bytes are in the downloads, the rest is worth nothing
    if (QFileInfo::exists(m_dir))
        (void)removeDirTree(m_dir);
    m_tick.setInterval(kTickMs);
    connect(&m_tick, &QTimer::timeout, this, &Ed3kCandidates::tick);
    if (m_join) {
        // a root guess keeps out of what a hidden download tests or wrote into
        m_join->setPartsTaken([this](const QByteArray& md4) {
            std::set<std::uint32_t> out;
            const auto it = m_jobs.find(md4);
            if (it == m_jobs.end())
                return out;
            for (const auto& c : it->second.cands) {
                if (!c->feed)
                    continue;
                out.insert(c->parts.begin(), c->parts.end());
                for (const std::uint64_t off : c->offered)
                    out.insert(std::uint32_t(off / PARTSIZE));
            }
            return out;
        });
        // queued: the join is in the middle of its own state
        connect(m_join, &Ed3kEd2kJoin::pairChanged, this, [this](const QByteArray& md4, Ed3kEd2kJoin::Pair pair) {
            const auto it = m_jobs.find(md4);
            if (pair != Ed3kEd2kJoin::Pair::Trusted || it == m_jobs.end())
                return;
            if (Cand* c = it->second.rootCand())
                confirm(it->second, *c);
        }, Qt::QueuedConnection);
        connect(m_join, &Ed3kEd2kJoin::candidateFalse, this, [this](const QByteArray& md4, const ::ed3k::Root& root) {
            const auto it = m_jobs.find(md4);
            if (it == m_jobs.end())
                return;
            if (Cand* c = it->second.rootCand(); c && c->hit.id == rootBytes(root))
                wrong(it->second, *c, CandidateDrop::Part, QStringLiteral("a part failed its eD2K hash"));
        }, Qt::QueuedConnection);
    }
}

Ed3kCandidates::~Ed3kCandidates()
{
    if (m_join)
        m_join->setPartsTaken({});
    for (auto& [target, job] : m_jobs)
        dropAll(job);
}

void Ed3kCandidates::setEnabled(bool on)
{
    if (on == m_enabled)
        return;
    m_enabled = on;
    if (m_join)
        m_join->setCandidateAliasPercent(on ? m_aliasPercent : 0);
    if (on) {
        m_tick.start();
        return;
    }
    m_tick.stop();
    for (auto& [target, job] : m_jobs)
        dropAll(job);
    m_jobs.clear();
    if (m_join)
        m_join->withdrawCandidates();
}

void Ed3kCandidates::setTorrents(bt::BtSession* bt, std::function<bool(const bt::BtTorrentRow&)> allowed,
                                 std::function<bool(const QString&)> waits)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (m_bt)
        disconnect(m_bt, nullptr, this, nullptr);
    m_bt = bt;
    m_torrentAllowed = std::move(allowed);
    m_torrentWaits = std::move(waits);
    m_torrentPick.clear();
    if (m_bt)
        connect(m_bt, &bt::BtSession::pieceResult, this, [this](const QString& id, int piece, bool passed) { onPieceResult(id, piece, passed); });
#else
    Q_UNUSED(bt)
    Q_UNUSED(allowed)
    Q_UNUSED(waits)
#endif
}

QByteArray Ed3kCandidates::torrentTarget(const QString& id, int fileIndex)
{
    return QStringLiteral("bt:%1:%2").arg(id).arg(fileIndex).toUtf8();
}

void Ed3kCandidates::setLimits(int sources, int aliasPercent)
{
    m_enoughSources = std::max(1, sources);
    m_aliasPercent = std::clamp(aliasPercent, 0, 100);
    if (m_join)
        m_join->setCandidateAliasPercent(m_enabled ? m_aliasPercent : 0);
}

void Ed3kCandidates::onPartVerdict(const QByteArray& md4, std::uint32_t part, bool ok)
{
    const auto it = m_jobs.find(md4);
    if (it == m_jobs.end() || it->second.ed3kTarget || it->second.torrentTarget)
        return;
    Job& job = it->second;
    const std::uint64_t from = std::uint64_t(part) * PARTSIZE;
    const std::uint64_t to = std::min<std::uint64_t>(from + PARTSIZE, job.size);
    // #320: every candidate with bytes in the part; by key, a wrong one goes
    std::vector<QString> keys;
    for (const auto& c : job.cands)
        if (c->feed)
            keys.push_back(c->hit.key());
    for (const QString& key : keys) {
        Cand* cand = job.candOf(key);
        if (!cand)
            continue;
        // a block crossing a part border counts only for the part it was written to
        const auto first = cand->offered.lower_bound(from);
        if (first == cand->offered.end() || *first >= to)
            continue;   // none of its bytes in there
        // judged: what is written there from now on counts anew
        const auto judged = [&] {
            for (auto b = cand->offered.lower_bound(from); b != cand->offered.end() && *b < to;)
                b = cand->offered.erase(b);
        };
        if (ok) {
            judged();
            if (!cand->isConfirmed)
                confirm(job, *cand);
            continue;
        }
        // proven: bad eD2K bytes (or another proven candidate's) in a mixed part may do this once
        if (cand->isConfirmed && ++cand->lateFails < 2) {
            judged();
            continue;
        }
        wrong(job, *cand, CandidateDrop::Part, QStringLiteral("part %1 failed its eD2K hash").arg(part));
    }
}

std::optional<CandidateHit> Ed3kCandidates::current(const QByteArray& target) const
{
    const auto it = m_jobs.find(target);
    if (it == m_jobs.end() || it->second.cands.empty())
        return std::nullopt;
    return it->second.cands.front()->hit;
}

std::vector<CandidateInfo> Ed3kCandidates::candidatesOf(const QByteArray& target) const
{
    std::vector<CandidateInfo> out;
    const auto it = m_jobs.find(target);
    if (it == m_jobs.end())
        return out;
    for (const auto& c : it->second.cands)
        out.push_back(infoOf(*c));
    return out;
}

void Ed3kCandidates::forEachCandidate(const std::function<void(const QByteArray&, const QString&, const CandidateInfo&)>& visit) const
{
    for (const auto& [target, job] : m_jobs)
        visitJob(target, job, visit);
}

void Ed3kCandidates::forCandidatesOf(const QByteArray& target, const std::function<void(const QByteArray&, const QString&, const CandidateInfo&)>& visit) const
{
    if (const auto it = m_jobs.find(target); it != m_jobs.end())
        visitJob(it->first, it->second, visit);
}

void Ed3kCandidates::forTorrentCandidates(const QString& id, const std::function<void(const QByteArray&, const QString&, const CandidateInfo&)>& visit) const
{
    // "bt:<id>:": its files lie side by side in the map
    const QByteArray prefix = torrentTarget(id, 0).chopped(1);
    for (auto it = m_jobs.lower_bound(prefix); it != m_jobs.end() && it->first.startsWith(prefix); ++it)
        visitJob(it->first, it->second, visit);
}

std::optional<CandidateLookup> Ed3kCandidates::lookupOf(const QByteArray& target) const
{
    const auto it = m_jobs.find(target);
    if (!active() || it == m_jobs.end())
        return std::nullopt;
    const Job& job = it->second;
    const QJsonObject kept = stateOf(target);
    CandidateLookup l;
    l.searching = job.searching;
    l.enoughSources = sourcesOf(job) >= m_enoughSources;
    l.lookups = kept.value(QLatin1String("lookups")).toInt();
    l.searchedAt = kept.value(QLatin1String("searched")).toInteger();
    l.nextAt = std::max({gapEnd(target), job.retryAt, job.since + m_warmupMs});
    l.found = job.found;
    return l;
}

std::vector<DroppedCandidate> Ed3kCandidates::droppedOf(const QByteArray& target) const
{
    std::vector<DroppedCandidate> out;
    const QJsonArray list = stateOf(target).value(QLatin1String("dropped")).toArray();
    for (const auto& v : list) {
        const QJsonObject o = v.toObject();
        DroppedCandidate d;
        d.kind = CandidateHit::Kind(std::clamp(o.value(QLatin1String("kind")).toInt(), 0, 2));
        d.id = QByteArray::fromHex(o.value(QLatin1String("id")).toString().toLatin1());
        d.name = o.value(QLatin1String("name")).toString();
        d.reason = CandidateDrop(std::clamp(o.value(QLatin1String("why")).toInt(), 0, int(CandidateDrop::Piece)));
        d.at = o.value(QLatin1String("at")).toInteger();
        out.push_back(std::move(d));
    }
    return out;
}

std::vector<QByteArray> Ed3kCandidates::targetsOfTorrent(const QString& id) const
{
    std::vector<QByteArray> out;
    const QByteArray prefix = torrentTarget(id, 0).chopped(1);
    for (auto it = m_jobs.lower_bound(prefix); it != m_jobs.end() && it->first.startsWith(prefix); ++it)
        out.push_back(it->first);
    return out;
}

bool Ed3kCandidates::isConfirmed(const QByteArray& target) const
{
    const auto it = m_jobs.find(target);
    return it != m_jobs.end() && it->second.anyConfirmed();
}

bool Ed3kCandidates::isRefused(const QByteArray& target, const CandidateHit& hit) const
{
    return stateOf(target).value(QLatin1String("refused")).toArray().contains(hit.key());
}

Ed3kCandidates::Step Ed3kCandidates::stepOf(const QByteArray& target) const
{
    const auto it = m_jobs.find(target);
    return it == m_jobs.end() ? Step::Done : it->second.step;
}

std::uint64_t Ed3kCandidates::bytesOf(const QByteArray& target) const
{
    const auto it = m_jobs.find(target);
    return it == m_jobs.end() ? 0 : it->second.bytes;
}

void Ed3kCandidates::tick()
{
    if (!active()) {
        // ed3k off or hiding: nothing of it goes on
        for (auto& [target, job] : m_jobs)
            dropAll(job);
        m_jobs.clear();
        if (m_join)
            m_join->withdrawCandidates();
        return;
    }
    const qint64 now = nowMs();
    collect(now);
    std::vector<QByteArray> targets;   // a step may end a job
    for (const auto& [target, job] : m_jobs)
        targets.push_back(target);
    // the fewest sources first: they need the lookup and the hidden downloads most
    std::map<QByteArray, int> sources;
    for (const auto& [target, job] : m_jobs)
        sources[target] = sourcesOf(job);
    std::ranges::stable_sort(targets, {}, [&](const QByteArray& t) { return sources[t]; });
    for (const QByteArray& target : targets)
        if (const auto it = m_jobs.find(target); it != m_jobs.end())
            advance(it->second, now);
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void Ed3kCandidates::visitJob(const QByteArray& target, const Job& job,
                              const std::function<void(const QByteArray&, const QString&, const CandidateInfo&)>& visit)
{
    for (const auto& c : job.cands)
        visit(target, job.name, infoOf(*c));
}

CandidateInfo Ed3kCandidates::infoOf(const Cand& c)
{
    return CandidateInfo{c.hit.kind, c.hit.id, c.hit.name, c.isConfirmed, c.bytes, c.rate, c.feed ? c.feed->sources() : -1};
}

bool Ed3kCandidates::active() const
{
    return m_enabled && m_session.isRunning() && m_session.hide().keyForUse() != ::ed3k::KeyKind::Anon;
}

PartFile* Ed3kCandidates::partFile(const Job& job) const
{
    return m_queue && !job.ed3kTarget && !job.torrentTarget ? m_queue->userFileByID(reinterpret_cast<const uint8*>(job.target.constData())) : nullptr;
}

void Ed3kCandidates::collect(qint64 now)
{
    std::set<QByteArray> live;
    const auto add = [&](const QByteArray& target, bool ed3kTarget, const QString& name, std::uint64_t size) -> Job& {
        live.insert(target);
        auto [it, fresh] = m_jobs.try_emplace(target);
        Job& job = it->second;
        if (!fresh && job.size != size) {   // size corrected: another file to look for
            dropAll(job, true);
            job = Job{};
            fresh = true;
        }
        if (fresh) {
            job.ed3kTarget = ed3kTarget;
            job.target = target;
            if (ed3kTarget)
                job.root = *rootOf(target);
            job.size = size;
            job.since = now;
        }
        job.name = name;
        return job;
    };
    if (m_join && m_join->isStarted() && m_queue) {
        for (const PartFile* pf : m_queue->files()) {
            const QByteArray md4(reinterpret_cast<const char*>(pf->fileHash()), 16);
            const auto st = pf->status();
            if (uint64(pf->fileSize()) >= kMinSize && (st == PartFileStatus::Ready || st == PartFileStatus::Empty)
                && !pf->isSizeContradicted())
                add(md4, false, pf->fileName(), uint64(pf->fileSize()));
        }
    }
    if (m_downloads && m_downloads->isStarted())
        // was: list(), every row with its bitmaps and availability made for four fields
        m_downloads->forEachDownloading([&](const ::ed3k::Root& root, const QString& name, std::uint64_t size) {
            if (size >= kMinSize && m_downloads->keyOfRoot(root) != ::ed3k::KeyKind::Anon && !(m_rootServed && m_rootServed(root)))
                add(rootBytes(root), true, name, size);
        });
#ifdef EMULE_HAVE_BITTORRENT
    // #300: the largest unfinished files of a torrent being downloaded
    std::set<QString> seen;
    if (m_bt && m_bt->isRunning())
        for (const bt::BtTorrentRow& row : m_bt->torrents()) {
            // private: its tracker's rules; I2P: the name search would leave the tunnel
            if (row.state != bt::BtState::Downloading || !row.hasMetadata || row.isPrivate || row.i2p
                || (m_torrentAllowed && !m_torrentAllowed(row)))
                continue;
            // nearly done needs no guess; one that a candidate feeds is soon done because of it
            const bool feeding = std::ranges::any_of(m_jobs, [&row](const auto& j) {
                return j.second.torrentTarget && j.second.torrentId == row.id && !j.second.cands.empty();
            });
            if (!feeding && row.eta >= 0 && row.eta < kTorrentNearlyDoneS)
                continue;
            seen.insert(row.id);
            auto pick = m_torrentPick.find(row.id);
            if (pick == m_torrentPick.end()) {
                const auto layout = m_bt->layout(row.id);
                if (!layout)
                    continue;
                std::vector<TorrentFile> files;
                for (int i = 0; i < layout->files.size(); ++i) {
                    const auto& f = layout->files[i];
                    const auto [first, last] = usableOf(*layout, i);
                    if (!f.pad && std::uint64_t(f.size) >= kMinSize && first <= last)
                        files.push_back(TorrentFile{i, QFileInfo(f.path).fileName(), std::uint64_t(f.size)});
                }
                std::ranges::stable_sort(files, std::greater{}, &TorrentFile::size);
                pick = m_torrentPick.emplace(row.id, std::move(files)).first;
            }
            // skipped or complete files are not looked for; the rows may come a second later
            const QList<bt::BtFileRow> rows = m_bt->files(row.id);
            int taken = 0;
            for (const TorrentFile& f : pick->second) {
                const auto fr = std::ranges::find(rows, f.index, &bt::BtFileRow::index);
                if (fr != rows.end() && (fr->priority == 0 || fr->done >= fr->size))
                    continue;
                if (taken++ >= kTorrentFiles)
                    break;
                const QByteArray target = torrentTarget(row.id, f.index);
                Job& job = add(target, false, f.name, f.size);
                job.torrentTarget = true;
                if (job.torrentId.isEmpty() && !setupTorrent(job, row.id, f.index)) {
                    live.erase(target);   // ended below
                    continue;
                }
            }
        }
    std::erase_if(m_torrentPick, [&](const auto& p) { return !seen.contains(p.first); });
#endif
    std::vector<QByteArray> gone;
    for (const auto& [target, job] : m_jobs)
        if (!live.contains(target))
            gone.push_back(target);
    for (const QByteArray& target : gone)
        endJob(target);
}

int Ed3kCandidates::sourcesOf(const Job& job) const
{
#ifdef EMULE_HAVE_BITTORRENT
    if (job.torrentTarget) {
        // connected peers: seeds and the others
        const auto row = m_bt ? m_bt->torrent(job.torrentId) : std::nullopt;
        return row ? row->peers : m_enoughSources;
    }
#endif
    if (job.ed3kTarget) {
        return m_downloads ? m_downloads->sourceCountOf(job.root).value_or(m_enoughSources) : m_enoughSources;
    }
    const PartFile* pf = partFile(job);
    if (!pf)
        return m_enoughSources;
    const auto info = m_join ? m_join->infoOf(job.target) : std::nullopt;
    return pf->validSourcesCount() + (info ? info->sources : 0);
}

void Ed3kCandidates::advance(Job& job, qint64 now)
{
    // by key: a candidate may go while pumped
    std::vector<QString> keys;
    for (const auto& c : job.cands)
        keys.push_back(c->hit.key());
    for (const QString& key : keys)
        if (Cand* c = job.candOf(key))
            (void)pump(job, *c, now);
    // was: a candidate in use ended the turn here; #320: once every one in use is proven,
    // the other networks are looked at too (one candidate per network)
    if (!roomForMore(job) || job.searching)
        return;
    if (job.step == Step::Done)
        job.ranNetwork = false;   // its lookup ended
    const auto info = !job.ed3kTarget && !job.torrentTarget && m_join ? m_join->infoOf(job.target) : std::nullopt;
    if (!info || !info->root || info->sources > 0 || m_join->candidateOf(job.target))
        job.aliasIdle = 0;
    else if (job.aliasIdle == 0)
        job.aliasIdle = now;
    // an ALIAS (or its search) comes first
    if (!mayTry(job))
        return;
    if (!job.hits.empty() && openNext(job, now))
        return;
    if (job.step != Step::Done) {
        // the open search results went first; the networks once short of sources a while,
        // the lookup's gap passed, and nobody else asks them
        if (job.step != Step::Memory && !job.ranNetwork) {
            // enough sources meanwhile: no guess needed
            if (sourcesOf(job) >= m_enoughSources) {
                job.since = now;
                job.step = Step::Done;
                return;
            }
            if (now - job.since < m_warmupMs)
                return;
            if (!gapPassed(job, now)) {
                job.step = Step::Done;
                return;
            }
            if (networkBusy(job))
                return;
        }
        runStep(job, now);
        return;
    }
    // candidates proven in an earlier run need no search
    if (job.tried.empty()) {
        bool any = false;
        for (CandidateHit& hit : keptProven(job))
            if (!job.candOf(hit.key())) {
                job.hits.push_back(std::move(hit));
                any = true;
            }
        if (any && openNext(job, now))
            return;
    }
    const bool enough = sourcesOf(job) >= m_enoughSources;
    if (enough)
        job.since = now;
    // #320: the open search results cost nothing: looked at once also with enough sources
    // (the merged search rows); the network steps check the sources again
    // was: if (enough) return;
    if (enough && job.memoryDone)
        return;
    // was: warm-up, then one lookup a day; the open search results now at once (#300: a row of
    // another network the same search found), the networks on a ladder
    // if (now - job.since < m_warmupMs || now < kept.value(QLatin1String("searched")).toInteger() + m_searchGapMs)
    //     return;
    if (now < job.retryAt || (job.memoryDone && !gapPassed(job, now)))
        return;
    job.memoryDone = true;
    job.tried.clear();
    job.ranNetwork = false;
    job.swept = false;
    job.step = Step::Memory;
    runStep(job, now);
}

bool Ed3kCandidates::gapPassed(const Job& job, qint64 now) const
{
    return now >= gapEnd(job.target);
}

qint64 Ed3kCandidates::gapEnd(const QByteArray& target) const
{
    const QJsonObject kept = stateOf(target);
    const qint64 lookups = kept.value(QLatin1String("lookups")).toInteger();
    const qint64 searched = kept.value(QLatin1String("searched")).toInteger();
    if (searched == 0)
        return 0;
    // an older state has a time but no count: a day as before
    const qint64 ladder = lookups > 0 && lookups <= qint64(kLookupLadderMs.size()) ? kLookupLadderMs[std::size_t(lookups - 1)] : m_searchGapMs;
    return searched + std::min(ladder, m_searchGapMs);
}

bool Ed3kCandidates::networkBusy(const Job& job)
{
    // was: && !o.current (a job with a candidate asked nobody); #320: one looks on once its
    // candidates are proven
    // was: any_of over m_jobs, for each job each tick
    std::erase_if(m_askers, [this](const QByteArray& target) {
        const auto it = m_jobs.find(target);
        return it == m_jobs.end() || !it->second.ranNetwork;
    });
    return std::ranges::any_of(m_askers, [this, &job](const QByteArray& target) {
        const Job& o = m_jobs.find(target)->second;
        return &o != &job && roomForMore(o) && (o.searching || o.step != Step::Done);
    });
}

bool Ed3kCandidates::mayTry(const Job& job) const
{
    if (job.ed3kTarget)
        return true;
    // a torrent: its §4.2 set search first
    if (job.torrentTarget)
        return !m_torrentWaits || !m_torrentWaits(job.torrentId);
    if (!m_join)
        return false;
    if (m_join->wantsCandidate(job.target))
        return true;
    // an ALIAS whose publishers are gone gives nothing
    // was: m_warmupMs
    if (job.aliasIdle > 0 && nowMs() - job.aliasIdle >= m_aliasWaitMs)
        return true;
    // #320: an ALIAS root with sources: torrents beside it too (was: only once it had none
    // for kAliasWaitMs); its search still goes first
    const auto info = m_join->infoOf(job.target);
    return info && info->root && !info->searching;
}

void Ed3kCandidates::runStep(Job& job, qint64 now)
{
    if (!m_search) {
        job.step = Step::Done;
        return;
    }
    Query q;
    q.name = job.name;
    q.words = candidateWords(job.name);
    q.words.removeIf([](const QString& w) { return w.toUtf8().size() < 3; });
    std::ranges::stable_sort(q.words, std::greater{}, [](const QString& w) { return w.size(); });
    q.words = q.words.mid(0, 2);
    q.size = job.size;
    q.ed3kTarget = job.ed3kTarget;
    q.torrentTarget = job.torrentTarget;
#ifdef EMULE_HAVE_BITTORRENT
    if (job.torrentTarget && m_bt) {
        if (const auto row = m_bt->torrent(job.torrentId)) {
            for (const QString& hex : {row->hashV1, row->hashV2})
                if (!hex.isEmpty())
                    q.ownTorrent.append(QByteArray::fromHex(hex.toLatin1()));
        }
    }
#endif
    const QByteArray target = job.target;
    while (job.step != Step::Done) {
        const Step step = job.step;
        job.step = Step(int(step) + 1);
        // an eD2K download's other MD4 is another file, an ed3k one's other root too; a
        // torrent takes no ed3k root (its ed3k peers come by its set, Ed3kTorrentJoin)
        if ((step == Step::Ed3kKad && (job.ed3kTarget || job.torrentTarget)) || (step == Step::Ed2kKad && !job.ed3kTarget && !job.torrentTarget))
            continue;
        // an ALIAS root without sources: no second root beside it, only torrents
        if (step == Step::Ed3kKad && !m_join->wantsCandidate(job.target))
            continue;
        // #320: a network with a candidate in use is not asked again
        const auto inUse = [&job](CandidateHit::Kind kind) {
            return std::ranges::any_of(job.cands, [kind](const auto& c) { return c->hit.kind == kind; });
        };
        if (((step == Step::Ed2kKad || step == Step::Global || step == Step::Server) && inUse(CandidateHit::Kind::Ed2k))
            || (step == Step::Torrents && inUse(CandidateHit::Kind::Torrent)))
            continue;
        if (step != Step::Memory && q.words.isEmpty())
            continue;
        // the sweep once per file and run; it sends our server's TCP request too
        if (step == Step::Global && m_swept.contains(target))
            continue;
        if (step == Step::Server && job.swept)
            continue;
        job.searching = true;
        job.generation = ++m_generation;
        const auto generation = job.generation;
        const bool ran = m_search(step, q, [self = QPointer(this), target, generation](Hits hits) {
            if (self)
                self->onFound(target, generation, std::move(hits));
        });
        const auto it = m_jobs.find(target);
        if (it == m_jobs.end() || &it->second != &job)
            return;
        if (ran) {
            if (step == Step::Global) {
                // also when a user's search cuts it short (SearchQueue lets that one go first)
                m_swept.insert(target);
                job.swept = true;
            }
            // the first network asked makes it a lookup: the ladder counts from here
            if (step != Step::Memory && !job.ranNetwork) {
                job.ranNetwork = true;
                job.found = 0;
                m_askers.insert(target);
                changeState(target, [now](QJsonObject& s) {
                    s[QLatin1String("searched")] = now;
                    s[QLatin1String("lookups")] = s.value(QLatin1String("lookups")).toInteger() + 1;
                });
            }
            return;   // onFound() goes on (or did)
        }
        job.searching = false;
        // the networks on the next tick: warm-up, gap, one lookup at a time (advance)
        if (step == Step::Memory)
            return;
    }
    // no network could run (none connected): soon again, not a day later
    if (!job.ranNetwork)
        job.retryAt = now + m_offlineRetryMs;
    job.ranNetwork = false;
}

void Ed3kCandidates::onFound(const QByteArray& target, std::uint64_t generation, Hits hits)
{
    const auto it = m_jobs.find(target);
    if (it == m_jobs.end() || it->second.generation != generation || !it->second.searching)
        return;
    Job& job = it->second;
    job.searching = false;
    std::size_t taken = 0;
    std::ranges::stable_sort(hits, [](const CandidateHit& a, const CandidateHit& b) { return a.sources > b.sources; });
    for (CandidateHit& hit : hits) {
        if (!wanted(job, hit) || !job.tried.insert(hit.key()).second)
            continue;
        job.hits.push_back(std::move(hit));
        ++taken;
    }
    if (job.ranNetwork)
        job.found = std::max(job.found, 0) + int(taken);
    logEd3kDebug([&]() -> QString { return QStringLiteral("\"%1\": candidates, step %2: %3 of %4 hits match")
                     .arg(argStr(job.name), argStr(int(job.step) - 1), argStr(taken), argStr(hits.size())); });
    // the next tick opens the first or runs the next step
}

void Ed3kCandidates::publishAlias(Job& job, Cand& cand)
{
    // what the feed gives passed the MD4 of its part, and the root when it was taken
    if (m_aliasPercent <= 0 || !job.ed3kTarget || !cand.isConfirmed || cand.hit.kind != CandidateHit::Kind::Ed2k || !m_downloads
        || m_downloads->ed2kAliasOut(job.root) || cand.both < job.size / 100 * std::uint64_t(m_aliasPercent))
        return;
    (void)m_downloads->publishEd2kAlias(job.root, cand.hit.id);
}

bool Ed3kCandidates::wanted(const Job& job, const CandidateHit& hit) const
{
    using Kind = CandidateHit::Kind;
    if (hit.size != job.size || !candidateNameMatches(hit.name, job.name) || isRefused(job.target, hit))
        return false;
    if (job.wrong[int(hit.kind)] >= kMaxWrong)
        return false;
    // #320: one per network
    if (std::ranges::any_of(job.cands, [&hit](const auto& c) { return c->hit.kind == hit.kind; }))
        return false;
    const auto& declined = m_session.declined();
    if (hit.kind == Kind::Ed3k) {
        const auto root = rootOf(hit.id);
        // its publisher names another eD2K file: no guess needed to know
        return root && !job.ed3kTarget && !job.torrentTarget && (hit.md4.isEmpty() || hit.md4 == job.target) && !declined.listsRoot(*root);
    }
    if (hit.kind == Kind::Ed2k) {
        ::ed3k::Ed2kHash md4{};
        if ((!job.ed3kTarget && !job.torrentTarget) || hit.id.size() != qsizetype(md4.size()) || !m_queue)
            return false;
        std::memcpy(md4.data(), hit.id.constData(), md4.size());
        // a download of the user's, or a candidate of another one
        return !declined.listsEd2k(md4) && !m_queue->isFileExisting(md4.data()) && !m_queue->fileByID(md4.data());
    }
    return bool(hit.fetch);
}

bool Ed3kCandidates::openNext(Job& job, qint64 now)
{
    // was: over m_jobs, for each job with a hit waiting each tick
    std::size_t feeds = 0;
    std::erase_if(m_feeders, [this, &feeds](const QByteArray& target) {
        const auto it = m_jobs.find(target);
        const auto n = it == m_jobs.end() ? 0 : std::ranges::count_if(it->second.cands, [](const auto& c) { return bool(c->feed); });
        feeds += std::size_t(n);
        return n == 0;
    });
    while (!job.hits.empty()) {
        const bool ed3kRoot = job.hits.front().kind == CandidateHit::Kind::Ed3k;
        if (!ed3kRoot && feeds >= std::size_t(kMaxFeeds))
            return true;   // waits for its turn
        CandidateHit hit = std::move(job.hits.front());
        job.hits.pop_front();
        job.tried.insert(hit.key());
        if (!wanted(job, hit))
            continue;
        auto cand = std::make_unique<Cand>();
        if (ed3kRoot) {
            if (!m_join || !m_join->offerCandidate(job.target, *rootOf(hit.id)))
                continue;
        } else {
            // a second copy of the file
            QDir().mkpath(m_dir);
            const auto free = tryFreeDiskSpace(m_dir);
            if (!m_openFeed || (free && *free < job.size + thePrefs.minFreeDiskSpace()))
                continue;
            // one of its own: the files of the last one may still be held (Windows)
            const QString dir = QDir(m_dir).filePath(QStringLiteral("%1-%2").arg(hexOf(job.target.left(16))).arg(++m_feedSerial));
            cand->feed = m_openFeed(hit, Query{job.name, {}, job.size, job.ed3kTarget, job.torrentTarget}, dir);
            if (!cand->feed || !cand->feed->alive()) {
                cand->feed.reset();
                (void)removeDirTreeWhenFree(dir);
                continue;
            }
            cand->feedDir = dir;
            logEd3k(QStringLiteral("\"%1\": %2 file \"%3\" tried as a candidate (same size, like name)")
                        .arg(argStr(job.name), argStr(networkOf(hit.kind)), argStr(hit.name)));
        }
        cand->hit = std::move(hit);
        cand->openedAt = cand->progressAt = cand->rateAt = now;
        Cand& c = *job.cands.emplace_back(std::move(cand));
        if (c.feed) {
            m_feeders.insert(job.target);
            allow(job, c);
        }
        return true;
    }
    return false;
}

bool Ed3kCandidates::roomForMore(const Job& job)
{
    // was: a guess under test stayed alone (all_of isConfirmed); each one's units are its own,
    // so a failed part still names it: one per network, proven or not
    return job.cands.size() < kMaxPerDownload;
}

bool Ed3kCandidates::pump(Job& job, Cand& cand, qint64 now)
{
    const std::uint64_t received = cand.feed ? cand.feed->received() : (m_join ? m_join->ed3kBytes(job.target) : 0);
    if (received != cand.lastReceived) {
        cand.lastReceived = received;
        cand.progressAt = now;
    }
    // its network's rate, for the GUI (#320)
    if (now - cand.rateAt >= 4 * kTickMs || received < cand.rateBase) {
        cand.rate = received > cand.rateBase && now > cand.rateAt ? (received - cand.rateBase) * 1000 / std::uint64_t(now - cand.rateAt) : 0;
        cand.rateBase = received;
        cand.rateAt = now;
    }
    if (!cand.feed) {
        // an ed3k root: the join downloads and judges; its root may have gone for other reasons
        const auto root = m_join ? m_join->candidateOf(job.target) : std::nullopt;
        if (!root || rootBytes(*root) != cand.hit.id) {
            // candidateFalse is queued: it comes first when it was one
            if (now - cand.progressAt > 2 * kTickMs) {
                dropCand(job, cand, false);
                return false;
            }
            return true;
        }
        if (!cand.isConfirmed && now - cand.progressAt > kIdleMs) {
            m_join->withdrawCandidate(job.target);
            dropCand(job, cand, false);
            return false;
        }
        return true;
    }
    if (!cand.feed->alive() || (!cand.isConfirmed && now - cand.progressAt > kIdleMs)) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("\"%1\": candidate \"%2\" given up").arg(argStr(job.name), argStr(cand.hit.name)); });
        dropCand(job, cand, !cand.isConfirmed);
        return false;
    }
    // pieces libtorrent never judged (it had them, or was checking): free to send again
    std::erase_if(cand.sent, [now](const auto& p) { return now - p.second > kVerdictWaitMs; });
    // nothing of the chosen units at its sources: others
    if (!cand.isConfirmed && received == 0 && now - cand.openedAt > kRepickMs && (now - cand.openedAt) % kRepickMs < kTickMs) {
        cand.units.clear();
        cand.unitPieces.clear();
    }
    allow(job, cand);
    publishAlias(job, cand);
    readMore(job, cand);
    return true;
}

void Ed3kCandidates::allow(Job& job, Cand& cand)
{
    if (job.torrentTarget) {
        allowTorrent(job, cand);
        return;
    }
    const auto [share, shares] = shareOf(job, cand);
    std::vector<CandidateRange> ranges;
    if (job.ed3kTarget) {
        const auto missing = m_downloads ? m_downloads->missingBlocks(job.root) : std::vector<std::uint64_t>{};
        const std::uint64_t unit = std::max<std::uint64_t>(cand.feed->unit(), kBlock);
        std::set<std::uint64_t> open;
        for (const auto off : missing)
            for (std::uint64_t u = off / unit; u * unit < std::min(off + kBlock, job.size); ++u)
                open.insert(u);
        // no block values and nobody to send them: only the whole file can be judged
        const bool provisional = !m_downloads->hasBlockValues(job.root) && nowMs() - cand.openedAt > m_provisionalMs;
        if (!cand.isConfirmed && !provisional) {
            // units another candidate tests are not this one's
            std::set<std::uint64_t> others;
            for (const auto& c : job.cands)
                if (c.get() != &cand)
                    others.insert(c->units.begin(), c->units.end());
            std::erase_if(cand.units, [&](std::uint64_t u) { return !open.contains(u) || others.contains(u); });
            // ed3k asks from the start: two neighbours elsewhere, at random
            for (const auto u : others)
                open.erase(u);
            if (cand.units.empty() && !open.empty()) {
                auto it = std::next(open.begin(), QRandomGenerator::global()->bounded(qint64(open.size())));
                if (std::next(it) == open.end() && it != open.begin())
                    --it;
                for (; it != open.end() && cand.units.size() < kUnproven; ++it)
                    cand.units.push_back(*it);
            }
            open = std::set<std::uint64_t>(cand.units.begin(), cand.units.end());
        } else if (shares > 1) {
            // #320: proven ones fetch a share each; any reads what it has (readMore)
            std::erase_if(open, [&](std::uint64_t u) { return u % shares != share; });
        }
        for (const auto u : open)
            ranges.emplace_back(u * unit, std::min((u + 1) * unit, job.size));
        fetchedElsewhere(job);
    } else if (const PartFile* pf = partFile(job)) {
        // parts another candidate (or the join's root guess) tests: not this one's
        std::set<std::uint32_t> others = m_join ? m_join->candidatePartsOf(job.target) : std::set<std::uint32_t>{};
        for (const auto& c : job.cands)
            if (c.get() != &cand && !c->isConfirmed)
                others.insert(c->parts.begin(), c->parts.end());
        std::set<std::uint32_t> fetch;
        if (cand.isConfirmed) {
            cand.parts.clear();
            for (std::uint32_t p = 0; p < pf->partCount(); ++p)
                if (pf->totalGapSizeInPart(p) > 0 && !others.contains(p)) {
                    cand.parts.insert(p);
                    if (shares <= 1 || p % shares == share)
                        fetch.insert(p);
                }
        } else {
            if (std::ranges::all_of(cand.parts, [pf](std::uint32_t p) { return pf->isPartVerified(p); })) {
                // bytes of another candidate in a part would make its verdict a mixed one
                const auto touched = [&](std::uint32_t p) {
                    const std::uint64_t from = std::uint64_t(p) * PARTSIZE;
                    return std::ranges::any_of(job.cands, [&](const auto& c) {
                        const auto b = c->offered.lower_bound(from);
                        return c.get() != &cand && b != c->offered.end() && *b < from + PARTSIZE;
                    });
                };
                // the emptiest ones: a wrong guess costs no eD2K bytes
                cand.parts.clear();
                std::vector<std::pair<std::uint64_t, std::uint32_t>> gaps;
                for (std::uint32_t p = 0; p < pf->partCount(); ++p)
                    if (const auto gap = pf->totalGapSizeInPart(p); gap > 0 && !others.contains(p) && !touched(p))
                        gaps.emplace_back(gap, p);
                std::ranges::stable_sort(gaps, std::greater{}, [](const auto& g) { return g.first; });
                for (std::size_t i = 0; i < gaps.size() && i < kUnproven; ++i)
                    cand.parts.insert(gaps[i].second);
            }
            fetch = cand.parts;
        }
        for (const std::uint32_t p : fetch)
            ranges.emplace_back(std::uint64_t(p) * PARTSIZE, std::min<std::uint64_t>(std::uint64_t(p + 1) * PARTSIZE, job.size));
    }
    cand.feed->allow(ranges);
}

std::pair<std::size_t, std::size_t> Ed3kCandidates::shareOf(const Job& job, const Cand& cand)
{
    if (!cand.isConfirmed)
        return {0, 1};
    std::size_t index = 0;
    std::size_t count = 0;
    for (const auto& c : job.cands) {
        if (!c->isConfirmed || !c->feed)
            continue;
        if (c.get() == &cand)
            index = count;
        ++count;
    }
    return {index, std::max<std::size_t>(count, 1)};
}

void Ed3kCandidates::fetchedElsewhere(Job& job)
{
    if (!job.ed3kTarget || !m_downloads)
        return;
    std::vector<CandidateRange> busy;
    for (const auto& c : job.cands)
        if (c->isConfirmed && c->feed) {
            const auto b = c->feed->busy();
            busy.insert(busy.end(), b.begin(), b.end());
        }
    m_downloads->setFetchedElsewhere(job.root, std::move(busy));
}

void Ed3kCandidates::readMore(Job& job, Cand& cand)
{
    if (cand.reading || cand.hashing)
        return;
    if (job.torrentTarget) {
        readPieces(job, cand);
        return;
    }
    const auto ready = cand.feed->ready();
    const QString path = cand.feed->path();
    if (ready.empty() || path.isEmpty())
        return;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> want;
    if (job.ed3kTarget) {
        if (!cand.rootProven && !m_downloads->hasBlockValues(job.root)) {
            if (covered(ready, 0, job.size))
                hashWhole(job, cand);
            return;
        }
        for (const auto off : m_downloads->missingBlocks(job.root)) {
            const std::uint64_t len = std::min(kBlock, job.size - off);
            if (covered(ready, off, off + len))
                want.emplace_back(off, std::uint32_t(len));
            if (want.size() >= kReadBlocks)
                break;
        }
    } else if (const PartFile* pf = partFile(job)) {
        // pieces that touch a gap of the allowed parts; cut where the candidate ends
        std::set<std::uint64_t> seen;
        for (const Gap& g : pf->gapList()) {
            for (std::uint64_t off = g.start - (g.start % kBlock); off <= g.end && want.size() < kReadBlocks; off += kBlock) {
                if (!seen.insert(off).second)
                    continue;
                for (const auto& [from, to] : ready) {
                    const std::uint64_t s = std::max(from, off);
                    const std::uint64_t e = std::min({to, off + kBlock, job.size});
                    if (s >= e || pf->totalGapSizeInRange(s, e - 1) == 0)
                        continue;
                    const bool inside = std::ranges::any_of(cand.parts, [&](std::uint32_t p) {
                        const std::uint64_t ps = std::max<std::uint64_t>(s, std::uint64_t(p) * PARTSIZE);
                        const std::uint64_t pe = std::min<std::uint64_t>(e, std::uint64_t(p + 1) * PARTSIZE);
                        return ps < pe && pf->totalGapSizeInRange(ps, pe - 1) > 0;
                    });
                    if (inside)
                        want.emplace_back(s, std::uint32_t(e - s));
                }
            }
        }
    }
    if (want.empty())
        return;
    cand.reading = true;
    HashReads::pool()->start([self = QPointer(this), target = job.target, key = cand.hit.key(), path, want] {
        std::vector<Chunk> chunks;
        QFile f(path);
        const bool open = f.open(QIODevice::ReadOnly);
        for (const auto& [off, len] : want) {
            Chunk c{off, {}};
            if (open && f.seek(qint64(off)))
                c.data = f.read(qint64(len));
            if (c.data.size() != qsizetype(len))
                c.data.clear();
            chunks.push_back(std::move(c));
        }
        QMetaObject::invokeMethod(qApp, [self, target, key, chunks = std::move(chunks)]() mutable {
            if (self)
                self->onRead(target, key, std::move(chunks));
        }, Qt::QueuedConnection);
    });
}

void Ed3kCandidates::onRead(const QByteArray& target, const QString& key, std::vector<Chunk> chunks)
{
    const auto it = m_jobs.find(target);
    if (it == m_jobs.end())
        return;
    Job& job = it->second;
    // dropped since: another one may have its key later, not its read
    Cand* cand = job.candOf(key);
    if (!cand || !cand->reading)
        return;
    cand->reading = false;
    if (!cand->feed)
        return;
    for (const Chunk& c : chunks) {
        if (c.data.isEmpty())
            continue;
        if (!job.ed3kTarget) {
            writeToPartFile(job, *cand, c);
            continue;
        }
        if (!m_downloads)
            return;
        const std::span data{reinterpret_cast<const std::byte*>(c.data.constData()), std::size_t(c.data.size())};
        switch (m_downloads->offerBlock(job.root, c.offset, data, cand->rootProven)) {
        case Ed3kDownloads::Outside::Taken:
            job.bytes += std::uint64_t(c.data.size());
            cand->bytes += std::uint64_t(c.data.size());
            cand->both += std::uint64_t(c.data.size());
            if (!cand->isConfirmed)
                confirm(job, *cand);
            break;
        case Ed3kDownloads::Outside::Wrong:
            // it passed the candidate's own hash, so the candidate is another file
            wrong(job, *cand, CandidateDrop::Block, QStringLiteral("the block at %1 fails under the root").arg(c.offset));
            return;
        case Ed3kDownloads::Outside::NoValues:
        case Ed3kDownloads::Outside::NotWanted:
            break;
        }
    }
}

void Ed3kCandidates::hashWhole(Job& job, Cand& cand)
{
    cand.hashing = true;
    cand.hashCancel = std::make_shared<std::atomic<bool>>(false);
    logEd3k(QStringLiteral("\"%1\": candidate complete, checked against the root").arg(job.name));
    HashReads::drivePool(cand.feed->path(), HashReads::Use::Check)->start([self = QPointer(this), target = job.target, key = cand.hit.key(), path = cand.feed->path(),
                                          size = job.size, cancel = cand.hashCancel] {
        const auto hashed = Ed3kJoinBase::hashFileRoot(path, *cancel);
        if (*cancel)
            return;
        QMetaObject::invokeMethod(qApp, [self, target, key, hashed, size] {
            if (!self)
                return;
            const auto it = self->m_jobs.find(target);
            if (it == self->m_jobs.end())
                return;
            Job& job = it->second;
            Cand* cand = job.candOf(key);
            if (!cand)
                return;
            cand->hashing = false;
            if (!hashed)
                return;   // unreadable: again at the next tick
            if (hashed->first != job.root || hashed->second != size) {
                self->wrong(job, *cand, CandidateDrop::Whole, QStringLiteral("the whole file does not hash to the root"));
                return;
            }
            cand->rootProven = true;
            cand->both = job.size;
            self->confirm(job, *cand);
        }, Qt::QueuedConnection);
    });
}

void Ed3kCandidates::writeToPartFile(Job& job, Cand& cand, const Chunk& chunk)
{
    PartFile* pf = partFile(job);
    if (!pf || (pf->status() != PartFileStatus::Ready && pf->status() != PartFileStatus::Empty))
        return;
    const std::uint64_t start = chunk.offset;
    const std::uint64_t end = start + std::uint64_t(chunk.data.size()) - 1;
    std::vector<Gap> spans;
    for (const Gap& g : pf->gapList())
        for (const std::uint32_t p : cand.parts) {
            const std::uint64_t s = std::max({std::uint64_t(g.start), start, std::uint64_t(p) * PARTSIZE});
            const std::uint64_t e = std::min({std::uint64_t(g.end), end, std::uint64_t(p + 1) * PARTSIZE - 1});
            if (s <= e)
                spans.push_back(Gap{s, e});
        }
    const auto* base = reinterpret_cast<const uint8*>(chunk.data.constData());
    for (const Gap& s : spans) {
        const std::uint64_t written = pf->writeToBuffer(s.end - s.start + 1, base + (s.start - start), s.start, s.end, nullptr, Address{});
        if (written == 0)
            continue;
        job.bytes += written;
        cand.bytes += written;
        cand.offered.insert(std::max<std::uint64_t>(s.start - (s.start % kBlock), s.start - (s.start % PARTSIZE)));
    }
}

void Ed3kCandidates::confirm(Job& job, Cand& cand)
{
    if (cand.isConfirmed)
        return;
    cand.isConfirmed = true;
    const CandidateHit hit = cand.hit;
    logEd3k(QStringLiteral("\"%1\": the %2 file \"%3\" is the same file, its bytes are used")
                .arg(argStr(job.name), argStr(networkOf(hit.kind)), argStr(hit.name)));
    changeState(job.target, [&hit](QJsonObject& s) {
        // was: s["confirmed"] = one object; #320: every proven one in "proven"
        QJsonArray list = s.value(QLatin1String("proven")).toArray();
        if (const QJsonObject old = s.take(QLatin1String("confirmed")).toObject(); !old.isEmpty())
            list.append(old);
        for (qsizetype i = list.size() - 1; i >= 0; --i)
            if (const QJsonObject o = list.at(i).toObject();
                o.value(QLatin1String("kind")).toInt() == int(hit.kind) && o.value(QLatin1String("id")).toString() == hexOf(hit.id))
                list.removeAt(i);
        list.append(QJsonObject{{QStringLiteral("kind"), int(hit.kind)},
                                {QStringLiteral("id"), hexOf(hit.id)},
                                {QStringLiteral("name"), hit.name},
                                {QStringLiteral("magnet"), hit.magnet}});
        s[QLatin1String("proven")] = list;
    });
    const QByteArray target = job.target;
    if (cand.feed)
        allow(job, cand);
    emit confirmed(target, hit.key());
}

void Ed3kCandidates::wrong(Job& job, Cand& cand, CandidateDrop reason, const QString& why)
{
    const CandidateHit hit = cand.hit;
    logEd3kWarning(QStringLiteral("\"%1\": the %2 file \"%3\" is another file (%4): discarded")
                       .arg(argStr(job.name), argStr(networkOf(hit.kind)), argStr(hit.name), argStr(why)));
    ++job.wrong[int(hit.kind)];
    changeState(job.target, [&hit, reason](QJsonObject& s) {
        QJsonArray list = s.value(QLatin1String("refused")).toArray();
        if (!list.contains(hit.key()))
            list.append(hit.key());
        s[QLatin1String("refused")] = list;
        // told on the download's row
        QJsonArray dropped = s.value(QLatin1String("dropped")).toArray();
        dropped.prepend(QJsonObject{{QStringLiteral("kind"), int(hit.kind)},
                                    {QStringLiteral("id"), hexOf(hit.id)},
                                    {QStringLiteral("name"), hit.name},
                                    {QStringLiteral("why"), int(reason)},
                                    {QStringLiteral("at"), nowMs()}});
        while (dropped.size() > kMaxDropped)
            dropped.removeLast();
        s[QLatin1String("dropped")] = dropped;
        s.remove(QLatin1String("confirmed"));
        QJsonArray proven = s.value(QLatin1String("proven")).toArray();
        for (qsizetype i = proven.size() - 1; i >= 0; --i)
            if (const QJsonObject o = proven.at(i).toObject();
                o.value(QLatin1String("kind")).toInt() == int(hit.kind) && o.value(QLatin1String("id")).toString() == hexOf(hit.id))
                proven.removeAt(i);
        s[QLatin1String("proven")] = proven;
    });
    // was: for any candidate; the early ALIAS is an eD2K candidate's only (#320: others beside it)
    if (job.ed3kTarget && m_downloads && hit.kind == CandidateHit::Kind::Ed2k)
        m_downloads->withdrawEd2kAlias(job.root);
    const QByteArray target = job.target;
    // every byte not proven by the download's own hash goes, also of a once proven one
    dropCand(job, cand, true);
    emit refused(target, hit.key());
}

void Ed3kCandidates::dropCand(Job& job, Cand& cand, bool unproven)
{
    const bool hadFeed = bool(cand.feed);
    // a reader keeps the file on Windows
    if (cand.hashCancel)
        *std::exchange(cand.hashCancel, nullptr) = true;
    cand.feed.reset();
    if (!cand.feedDir.isEmpty())
        (void)removeDirTreeWhenFree(std::exchange(cand.feedDir, {}));
    if (hadFeed && unproven && !cand.offered.empty())
        if (PartFile* pf = partFile(job)) {
            std::vector<Gap> ranges;
            for (const auto off : cand.offered)
                ranges.push_back(Gap{off, offeredEnd(off, job.size) - 1});
            (void)pf->reopenUnverified(ranges);
        }
    const Cand* gone = &cand;
    std::erase_if(job.cands, [gone](const auto& c) { return c.get() == gone; });
    fetchedElsewhere(job);
}

void Ed3kCandidates::dropAll(Job& job, bool everything)
{
    while (!job.cands.empty()) {
        Cand& cand = *job.cands.back();
        dropCand(job, cand, everything || !cand.isConfirmed);
    }
}

std::vector<CandidateHit> Ed3kCandidates::keptProven(const Job& job) const
{
    const QJsonObject kept = stateOf(job.target);
    QJsonArray list = kept.value(QLatin1String("proven")).toArray();
    // was: one "confirmed" object (before #320)
    if (const QJsonObject c = kept.value(QLatin1String("confirmed")).toObject(); !c.isEmpty())
        list.append(c);
    std::vector<CandidateHit> out;
    for (const auto& v : std::as_const(list)) {
        const QJsonObject c = v.toObject();
        CandidateHit hit;
        hit.kind = CandidateHit::Kind(std::clamp(c.value(QLatin1String("kind")).toInt(), 0, 2));
        hit.id = QByteArray::fromHex(c.value(QLatin1String("id")).toString().toLatin1());
        hit.name = c.value(QLatin1String("name")).toString();
        hit.magnet = c.value(QLatin1String("magnet")).toString();
        hit.size = job.size;
        if (hit.kind == CandidateHit::Kind::Torrent && !hit.magnet.isEmpty())
            hit.fetch = [magnet = hit.magnet.toUtf8()](const auto& done) { done(magnet); };
        out.push_back(std::move(hit));
    }
    return out;
}

void Ed3kCandidates::endJob(const QByteArray& target)
{
    const auto it = m_jobs.find(target);
    if (it == m_jobs.end())
        return;
    Job& job = it->second;
    if (job.bytes > 0)
        logEd3k(QStringLiteral("\"%1\": %2 bytes came from a candidate").arg(argStr(job.name), argStr(job.bytes)));
    dropAll(job);
    m_jobs.erase(it);
}

// -- torrent targets (#300) ----------------------------------------------------

bool Ed3kCandidates::setupTorrent(Job& job, const QString& id, int fileIndex) const
{
#ifdef EMULE_HAVE_BITTORRENT
    const auto layout = m_bt ? m_bt->layout(id) : std::nullopt;
    if (!layout || fileIndex < 0 || fileIndex >= layout->files.size())
        return false;
    const auto& f = layout->files[fileIndex];
    job.torrentId = id;
    job.fileIndex = fileIndex;
    job.fileOffset = std::uint64_t(f.offset);
    job.pieceLength = std::uint64_t(layout->pieceLength);
    job.pieceCount = layout->pieces;
    job.torrentTotal = std::uint64_t(layout->total);
    job.pads = padsOf(*layout);
    const auto [first, last] = usablePieces(job);
    return first <= last;
#else
    Q_UNUSED(job)
    Q_UNUSED(id)
    Q_UNUSED(fileIndex)
    return false;
#endif
}

std::pair<int, int> Ed3kCandidates::usablePieces(const Job& job) const
{
    return usableRange(job.fileOffset, job.size, job.pieceLength, job.torrentTotal, job.pads);
}

CandidateRange Ed3kCandidates::pieceInFile(const Job& job, int piece) const
{
    const std::uint64_t ps = std::uint64_t(piece) * job.pieceLength;
    const std::uint64_t pe = std::min(ps + job.pieceLength, job.torrentTotal);
    const std::uint64_t from = std::max(ps, job.fileOffset);
    const std::uint64_t to = std::min(pe, job.fileOffset + job.size);
    return from < to ? CandidateRange{from - job.fileOffset, to - job.fileOffset} : CandidateRange{0, 0};
}

std::vector<int> Ed3kCandidates::openPieces(const Job& job, const Cand& cand) const
{
    std::vector<int> out;
#ifdef EMULE_HAVE_BITTORRENT
    if (!m_bt)
        return out;
    const QBitArray have = m_bt->havePieces(job.torrentId);
    if (have.isEmpty())
        return out;
    // pieces with peer blocks: add_piece keeps those, so a pass or a fail would not be the
    // candidate's alone
    const QBitArray partial = m_bt->partialPieces(job.torrentId);
    // #320: pieces handed on by any candidate, or another one tests
    const auto taken = [&](int p) {
        return std::ranges::any_of(job.cands, [&](const auto& c) {
            return c->sent.contains(p) || (c.get() != &cand && !c->isConfirmed && c->unitPieces.contains(p));
        });
    };
    const auto [first, last] = usablePieces(job);
    for (int p = first; p <= last && p < have.size(); ++p)
        if (!have.testBit(p) && !taken(p) && !(p < partial.size() && partial.testBit(p)))
            out.push_back(p);
#else
    Q_UNUSED(job)
    Q_UNUSED(cand)
#endif
    return out;
}

void Ed3kCandidates::allowTorrent(Job& job, Cand& cand)
{
    const std::vector<int> open = openPieces(job, cand);
    std::vector<int> pieces;
    if (cand.isConfirmed) {
        // #320: proven ones fetch a share each
        const auto [share, shares] = shareOf(job, cand);
        for (const int p : open)
            if (shares <= 1 || std::size_t(p) % shares == share)
                pieces.push_back(p);
    } else {
        // what libtorrent got elsewhere since is no proof
        std::erase_if(cand.unitPieces, [&](int p) { return !std::ranges::binary_search(open, p) && !cand.sent.contains(p); });
        // two neighbours at random: mostly one eD2K part, a wrong guess costs no BitTorrent bytes
        if (cand.unitPieces.empty() && !open.empty()) {
            auto it = std::next(open.begin(), QRandomGenerator::global()->bounded(qint64(open.size())));
            if (std::next(it) == open.end() && it != open.begin())
                --it;
            for (; it != open.end() && cand.unitPieces.size() < kUnproven; ++it)
                cand.unitPieces.insert(*it);
        }
        pieces.assign(cand.unitPieces.begin(), cand.unitPieces.end());
    }
    std::vector<CandidateRange> ranges;
    for (const int p : pieces) {
        const auto r = pieceInFile(job, p);
        if (r.first >= r.second)
            continue;
        if (!ranges.empty() && ranges.back().second >= r.first)
            ranges.back().second = std::max(ranges.back().second, r.second);
        else
            ranges.push_back(r);
    }
    cand.feed->allow(ranges);
}

void Ed3kCandidates::readPieces(Job& job, Cand& cand)
{
#ifdef EMULE_HAVE_BITTORRENT
    // #264: nothing goes into a torrent before libtorrent checked its files
    if (!m_bt || !m_bt->filesChecked(job.torrentId))
        return;
    // the download queue for the next look; none yet: unknown which pieces peers started
    m_bt->requestPartialPieces(job.torrentId);
    if (m_bt->partialPieces(job.torrentId).isEmpty())
        return;
    const auto ready = cand.feed->ready();
    const QString path = cand.feed->path();
    if (ready.empty() || path.isEmpty())
        return;
    std::vector<int> open = openPieces(job, cand);
    if (!cand.isConfirmed)
        std::erase_if(open, [&](int p) { return !cand.unitPieces.contains(p); });
    struct Want {
        int piece;
        std::uint64_t size;          ///< of the piece
        std::uint64_t at;            ///< where the file's bytes start in it
        CandidateRange inFile;
    };
    std::vector<Want> want;
    std::uint64_t bytes = 0;
    for (const int p : open) {
        const auto r = pieceInFile(job, p);
        if (r.first >= r.second || !covered(ready, r.first, r.second))
            continue;
        const std::uint64_t ps = std::uint64_t(p) * job.pieceLength;
        const std::uint64_t size = std::min(ps + job.pieceLength, job.torrentTotal) - ps;
        if (!want.empty() && bytes + size > kReadPieceBytes)
            break;
        want.push_back(Want{p, size, job.fileOffset + r.first - ps, r});
        bytes += size;
    }
    if (want.empty())
        return;
    cand.reading = true;
    HashReads::pool()->start([self = QPointer(this), target = job.target, key = cand.hit.key(), path, want] {
        std::vector<Piece> pieces;
        QFile f(path);
        const bool open = f.open(QIODevice::ReadOnly);
        for (const Want& w : want) {
            // padding is zeros
            Piece pc{w.piece, QByteArray(qsizetype(w.size), '\0')};
            const qint64 len = qint64(w.inFile.second - w.inFile.first);
            if (!open || !f.seek(qint64(w.inFile.first)) || f.read(pc.data.data() + w.at, len) != len)
                pc.data.clear();
            pieces.push_back(std::move(pc));
        }
        QMetaObject::invokeMethod(qApp, [self, target, key, pieces = std::move(pieces)]() mutable {
            if (self)
                self->onPiecesRead(target, key, std::move(pieces));
        }, Qt::QueuedConnection);
    });
#else
    Q_UNUSED(job)
    Q_UNUSED(cand)
#endif
}

void Ed3kCandidates::onPiecesRead(const QByteArray& target, const QString& key, std::vector<Piece> pieces)
{
#ifdef EMULE_HAVE_BITTORRENT
    const auto it = m_jobs.find(target);
    if (it == m_jobs.end())
        return;
    Job& job = it->second;
    Cand* cand = job.candOf(key);
    if (!cand || !cand->reading)
        return;
    cand->reading = false;
    if (!cand->feed || !m_bt || !m_bt->filesChecked(job.torrentId))
        return;
    const QBitArray have = m_bt->havePieces(job.torrentId);
    const QBitArray partial = m_bt->partialPieces(job.torrentId);
    const qint64 now = nowMs();
    for (const Piece& pc : pieces) {
        if (pc.data.isEmpty() || (pc.index < have.size() && have.testBit(pc.index)))
            continue;
        // peers started it while it was read: not the candidate's alone
        if (pc.index < partial.size() && partial.testBit(pc.index))
            continue;
        // another candidate handed it on meanwhile: one verdict, one owner
        if (std::ranges::any_of(job.cands, [&pc](const auto& c) { return c->sent.contains(pc.index); }))
            continue;
        // libtorrent hashes it as from a peer; pieceResult judges the candidate
        if (m_bt->addPiece(job.torrentId, pc.index, pc.data))
            cand->sent[pc.index] = now;
    }
#else
    Q_UNUSED(target)
    Q_UNUSED(key)
    Q_UNUSED(pieces)
#endif
}

void Ed3kCandidates::onPieceResult(const QString& id, int piece, bool passed)
{
    // "bt:<id>:" side by side, as forTorrentCandidates
    const QByteArray prefix = torrentTarget(id, 0).chopped(1);
    for (auto j = m_jobs.lower_bound(prefix); j != m_jobs.end() && j->first.startsWith(prefix); ++j) {
        Job& job = j->second;
        const auto it = std::ranges::find_if(job.cands, [piece](const auto& c) { return c->sent.contains(piece); });
        if (it == job.cands.end())
            continue;
        Cand& cand = **it;
        cand.sent.erase(piece);
        if (passed) {
            const auto r = pieceInFile(job, piece);
            job.bytes += r.second - r.first;
            cand.bytes += r.second - r.first;
            cand.unitPieces.erase(piece);
            if (!cand.isConfirmed)
                confirm(job, cand);
            continue;
        }
        // proven: a piece mixed with bad BitTorrent bytes may do this once
        if (cand.isConfirmed && ++cand.lateFails < 2)
            continue;
        wrong(job, cand, CandidateDrop::Piece, QStringLiteral("piece %1 failed its torrent hash").arg(piece));
    }
}

bool Ed3kCandidates::load(int tries)
{
    QByteArray raw;
    if (readStateFile(m_statePath, raw, tries) == StateFile::Locked)
        return false;
    // what came up while it could not be read is newer
    QJsonObject read = QJsonDocument::fromJson(raw).object();
    for (auto it = m_state.constBegin(); it != m_state.constEnd(); ++it)
        read[it.key()] = it.value();
    m_state = read;
    return true;
}

void Ed3kCandidates::save()
{
    if (!m_stateLoaded && !(m_stateLoaded = load(1)))
        return;   // again with the next change
    // the JSON is made on the writer too (up to kMaxStates entries per change)
    BackgroundFileWriter::instance().writeProduced(
        m_statePath, [state = m_state] { return QJsonDocument(state).toJson(QJsonDocument::Compact); }, &BackgroundFileWriter::saveFile);
}

QJsonObject Ed3kCandidates::stateOf(const QByteArray& target) const
{
    return m_state.value(hexOf(target)).toObject();
}

void Ed3kCandidates::changeState(const QByteArray& target, const std::function<void(QJsonObject&)>& change)
{
    QJsonObject s = stateOf(target);
    change(s);
    s[QLatin1String("at")] = nowMs();
    m_state[hexOf(target)] = s;
    // the oldest go
    while (m_state.size() > kMaxStates) {
        auto oldest = m_state.begin();
        for (auto it = m_state.begin(); it != m_state.end(); ++it)
            if (it.value().toObject().value(QLatin1String("at")).toInteger()
                < oldest.value().toObject().value(QLatin1String("at")).toInteger())
                oldest = it;
        m_state.erase(oldest);
    }
    save();
}

} // namespace eMule::ed3k
