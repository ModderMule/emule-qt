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
#include "utils/Log.h"
#include "utils/Opcodes.h"
#include "utils/OwnerOnly.h"
#include "utils/PathUtils.h"
#include "utils/SafeRemove.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QRandomGenerator>
#include <QRegularExpression>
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

QStringList candidateWords(const QString& name)
{
    static const QRegularExpression separators(QStringLiteral("[^\\p{L}\\p{N}]+"));
    const qsizetype dot = name.lastIndexOf(u'.');
    const QString base = (dot > 0 ? name.left(dot) : name).normalized(QString::NormalizationForm_KC).toCaseFolded();
    QStringList words;
    for (const QString& w : base.split(separators, Qt::SkipEmptyParts))
        if (!words.contains(w))
            words << w;
    return words;
}

bool candidateNameMatches(const QString& a, const QString& b)
{
    if (QFileInfo(a).suffix().compare(QFileInfo(b).suffix(), Qt::CaseInsensitive) != 0)
        return false;
    const QStringList wa = candidateWords(a);
    const QStringList wb = candidateWords(b);
    const QStringList& shorter = wa.size() <= wb.size() ? wa : wb;
    const QStringList& longer = wa.size() <= wb.size() ? wb : wa;
    if (shorter.isEmpty())
        return false;
    const auto same = std::ranges::count_if(shorter, [&](const QString& w) { return longer.contains(w); });
    return same * 10 >= shorter.size() * 6;
}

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
        // queued: the join is in the middle of its own state
        connect(m_join, &Ed3kEd2kJoin::pairChanged, this, [this](const QByteArray& md4, Ed3kEd2kJoin::Pair pair) {
            const auto it = m_jobs.find(md4);
            if (pair == Ed3kEd2kJoin::Pair::Trusted && it != m_jobs.end() && it->second.current && !it->second.feed)
                confirm(it->second);
        }, Qt::QueuedConnection);
        connect(m_join, &Ed3kEd2kJoin::candidateFalse, this, [this](const QByteArray& md4, const ::ed3k::Root& root) {
            const auto it = m_jobs.find(md4);
            if (it != m_jobs.end() && it->second.current && !it->second.feed && it->second.current->id == rootBytes(root))
                wrong(it->second, QStringLiteral("a part failed its eD2K hash"));
        }, Qt::QueuedConnection);
    }
}

Ed3kCandidates::~Ed3kCandidates()
{
    for (auto& [target, job] : m_jobs)
        dropCurrent(job, !job.isConfirmed);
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
        dropCurrent(job, !job.isConfirmed);
    m_jobs.clear();
    if (m_join)
        m_join->withdrawCandidates();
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
    if (it == m_jobs.end() || !it->second.feed || it->second.ed3kTarget)
        return;
    Job& job = it->second;
    const std::uint64_t from = std::uint64_t(part) * PARTSIZE;
    const std::uint64_t to = std::min<std::uint64_t>(from + PARTSIZE, job.size);
    // a block crossing a part border counts only for the part it was written to
    const auto first = job.offered.lower_bound(from);
    if (first == job.offered.end() || *first >= to)
        return;   // none of its bytes in there
    // judged: what is written there from now on counts anew
    const auto judged = [&] {
        for (auto b = job.offered.lower_bound(from); b != job.offered.end() && *b < to;)
            b = job.offered.erase(b);
    };
    if (ok) {
        judged();
        if (!job.isConfirmed)
            confirm(job);
        return;
    }
    // proven: bad eD2K bytes in a mixed part may do this once
    if (job.isConfirmed && ++job.lateFails < 2) {
        judged();
        return;
    }
    wrong(job, QStringLiteral("part %1 failed its eD2K hash").arg(part));
}

std::optional<CandidateHit> Ed3kCandidates::current(const QByteArray& target) const
{
    const auto it = m_jobs.find(target);
    return it == m_jobs.end() ? std::nullopt : it->second.current;
}

bool Ed3kCandidates::isConfirmed(const QByteArray& target) const
{
    const auto it = m_jobs.find(target);
    return it != m_jobs.end() && it->second.isConfirmed;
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
            dropCurrent(job, !job.isConfirmed);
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

bool Ed3kCandidates::active() const
{
    return m_enabled && m_session.isRunning() && m_session.hide().keyForUse() != ::ed3k::KeyKind::Anon;
}

PartFile* Ed3kCandidates::partFile(const Job& job) const
{
    return m_queue && !job.ed3kTarget ? m_queue->userFileByID(reinterpret_cast<const uint8*>(job.target.constData())) : nullptr;
}

void Ed3kCandidates::collect(qint64 now)
{
    std::set<QByteArray> live;
    const auto add = [&](const QByteArray& target, bool ed3kTarget, const QString& name, std::uint64_t size) {
        live.insert(target);
        auto [it, fresh] = m_jobs.try_emplace(target);
        Job& job = it->second;
        if (!fresh && job.size != size) {   // size corrected: another file to look for
            dropCurrent(job, true);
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
        for (const Ed3kDownloadInfo& d : m_downloads->list())
            if (d.state == Ed3kDownloadInfo::State::Downloading && d.size >= kMinSize
                && m_downloads->keyOfRoot(d.root) != ::ed3k::KeyKind::Anon)
                add(rootBytes(d.root), true, d.name, d.size);
    std::vector<QByteArray> gone;
    for (const auto& [target, job] : m_jobs)
        if (!live.contains(target))
            gone.push_back(target);
    for (const QByteArray& target : gone)
        endJob(target);
}

int Ed3kCandidates::sourcesOf(const Job& job) const
{
    if (job.ed3kTarget) {
        const auto d = m_downloads ? m_downloads->info(job.root) : std::nullopt;
        return d ? d->sources : m_enoughSources;
    }
    const PartFile* pf = partFile(job);
    if (!pf)
        return m_enoughSources;
    const auto info = m_join ? m_join->infoOf(job.target) : std::nullopt;
    return pf->validSourcesCount() + (info ? info->sources : 0);
}

void Ed3kCandidates::advance(Job& job, qint64 now)
{
    if (job.current) {
        pump(job, now);
        return;
    }
    if (job.searching)
        return;
    const auto info = !job.ed3kTarget && m_join ? m_join->infoOf(job.target) : std::nullopt;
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
        runStep(job, now);
        return;
    }
    // a candidate proven in an earlier run needs no search
    const QJsonObject kept = stateOf(job.target);
    if (const QJsonObject c = kept.value(QLatin1String("confirmed")).toObject(); !c.isEmpty() && job.tried.empty()) {
        CandidateHit hit;
        hit.kind = CandidateHit::Kind(std::clamp(c.value(QLatin1String("kind")).toInt(), 0, 2));
        hit.id = QByteArray::fromHex(c.value(QLatin1String("id")).toString().toLatin1());
        hit.name = c.value(QLatin1String("name")).toString();
        hit.magnet = c.value(QLatin1String("magnet")).toString();
        hit.size = job.size;
        if (hit.kind == CandidateHit::Kind::Torrent && !hit.magnet.isEmpty())
            hit.fetch = [magnet = hit.magnet.toUtf8()](const auto& done) { done(magnet); };
        job.hits.push_back(hit);
        if (openNext(job, now))
            return;
    }
    if (sourcesOf(job) >= m_enoughSources) {
        job.since = now;
        return;
    }
    if (now - job.since < m_warmupMs || now < kept.value(QLatin1String("searched")).toInteger() + m_searchGapMs)
        return;
    // one lookup at a time
    if (std::ranges::any_of(m_jobs, [this](const auto& j) {
            const Job& o = j.second;
            return o.searching || (o.step != Step::Done && !o.current && mayTry(o));
        }))
        return;
    changeState(job.target, [now](QJsonObject& s) { s[QLatin1String("searched")] = now; });
    job.tried.clear();
    job.step = Step::Memory;
    runStep(job, now);
}

bool Ed3kCandidates::mayTry(const Job& job) const
{
    if (job.ed3kTarget)
        return true;
    if (!m_join)
        return false;
    if (m_join->wantsCandidate(job.target))
        return true;
    // an ALIAS whose publishers are gone gives nothing
    return job.aliasIdle > 0 && nowMs() - job.aliasIdle >= m_warmupMs;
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
    const QByteArray target = job.target;
    while (job.step != Step::Done) {
        const Step step = job.step;
        job.step = Step(int(step) + 1);
        // an eD2K download's other MD4 is another file, an ed3k one's other root too
        if ((step == Step::Ed3kKad && job.ed3kTarget) || (step == Step::Ed2kKad && !job.ed3kTarget))
            continue;
        // an ALIAS root without sources: no second root beside it, only torrents
        if (step == Step::Ed3kKad && !m_join->wantsCandidate(job.target))
            continue;
        if (step != Step::Memory && q.words.isEmpty())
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
        if (ran)
            return;   // onFound() goes on (or did)
        job.searching = false;
    }
    Q_UNUSED(now)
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
    logEd3kDebug([&]() -> QString { return QStringLiteral("\"%1\": candidates, step %2: %3 of %4 hits match")
                     .arg(argStr(job.name), argStr(int(job.step) - 1), argStr(taken), argStr(hits.size())); });
    // the next tick opens the first or runs the next step
}

void Ed3kCandidates::publishAlias(Job& job)
{
    // what the feed gives passed the MD4 of its part, and the root when it was taken
    if (m_aliasPercent <= 0 || !job.ed3kTarget || !job.isConfirmed || job.current->kind != CandidateHit::Kind::Ed2k || !m_downloads
        || m_downloads->ed2kAliasOut(job.root) || job.both < job.size / 100 * std::uint64_t(m_aliasPercent))
        return;
    (void)m_downloads->publishEd2kAlias(job.root, job.current->id);
}

bool Ed3kCandidates::wanted(const Job& job, const CandidateHit& hit) const
{
    using Kind = CandidateHit::Kind;
    if (hit.size != job.size || !candidateNameMatches(hit.name, job.name) || isRefused(job.target, hit))
        return false;
    if (job.wrong[int(hit.kind)] >= kMaxWrong)
        return false;
    const auto& declined = m_session.declined();
    if (hit.kind == Kind::Ed3k) {
        const auto root = rootOf(hit.id);
        // its publisher names another eD2K file: no guess needed to know
        return root && !job.ed3kTarget && (hit.md4.isEmpty() || hit.md4 == job.target) && !declined.listsRoot(*root);
    }
    if (hit.kind == Kind::Ed2k) {
        ::ed3k::Ed2kHash md4{};
        if (!job.ed3kTarget || hit.id.size() != qsizetype(md4.size()) || !m_queue)
            return false;
        std::memcpy(md4.data(), hit.id.constData(), md4.size());
        // a download of the user's, or a candidate of another one
        return !declined.listsEd2k(md4) && !m_queue->isFileExisting(md4.data()) && !m_queue->fileByID(md4.data());
    }
    return bool(hit.fetch);
}

bool Ed3kCandidates::openNext(Job& job, qint64 now)
{
    const auto feeds = std::ranges::count_if(m_jobs, [](const auto& j) { return bool(j.second.feed); });
    while (!job.hits.empty()) {
        const bool ed3kRoot = job.hits.front().kind == CandidateHit::Kind::Ed3k;
        if (!ed3kRoot && feeds >= kMaxFeeds)
            return true;   // waits for its turn
        CandidateHit hit = std::move(job.hits.front());
        job.hits.pop_front();
        job.tried.insert(hit.key());
        if (!wanted(job, hit))
            continue;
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
            job.feed = m_openFeed(hit, Query{job.name, {}, job.size, job.ed3kTarget}, dir);
            if (!job.feed || !job.feed->alive()) {
                job.feed.reset();
                (void)removeDirTreeWhenFree(dir);
                continue;
            }
            job.feedDir = dir;
            logEd3k(QStringLiteral("\"%1\": %2 file \"%3\" tried as a candidate (same size, like name)")
                        .arg(argStr(job.name), argStr(networkOf(hit.kind)), argStr(hit.name)));
        }
        job.current = std::move(hit);
        job.isConfirmed = false;
        job.openedAt = job.progressAt = now;
        job.lastReceived = 0;
        job.lateFails = 0;
        job.units.clear();
        job.parts.clear();
        job.rootProven = false;
        if (job.feed)
            allow(job);
        return true;
    }
    return false;
}

void Ed3kCandidates::pump(Job& job, qint64 now)
{
    const std::uint64_t received = job.feed ? job.feed->received() : (m_join ? m_join->ed3kBytes(job.target) : 0);
    if (received != job.lastReceived) {
        job.lastReceived = received;
        job.progressAt = now;
    }
    if (!job.feed) {
        // an ed3k root: the join downloads and judges; its root may have gone for other reasons
        const auto root = m_join ? m_join->candidateOf(job.target) : std::nullopt;
        if (!root || rootBytes(*root) != job.current->id) {
            // candidateFalse is queued: it comes first when it was one
            if (now - job.progressAt > 2 * kTickMs)
                dropCurrent(job, false);
            return;
        }
        if (!job.isConfirmed && now - job.progressAt > kIdleMs) {
            m_join->withdrawCandidate(job.target);
            dropCurrent(job, false);
        }
        return;
    }
    if (!job.feed->alive() || (!job.isConfirmed && now - job.progressAt > kIdleMs)) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("\"%1\": candidate \"%2\" given up").arg(argStr(job.name), argStr(job.current->name)); });
        dropCurrent(job, !job.isConfirmed);
        return;
    }
    // nothing of the chosen units at its sources: others
    if (!job.isConfirmed && received == 0 && now - job.openedAt > kRepickMs && (now - job.openedAt) % kRepickMs < kTickMs)
        job.units.clear();
    allow(job);
    publishAlias(job);
    readMore(job);
}

void Ed3kCandidates::allow(Job& job)
{
    std::vector<CandidateRange> ranges;
    if (job.ed3kTarget) {
        const auto missing = m_downloads ? m_downloads->missingBlocks(job.root) : std::vector<std::uint64_t>{};
        const std::uint64_t unit = std::max<std::uint64_t>(job.feed->unit(), kBlock);
        std::set<std::uint64_t> open;
        for (const auto off : missing)
            for (std::uint64_t u = off / unit; u * unit < std::min(off + kBlock, job.size); ++u)
                open.insert(u);
        // no block values and nobody to send them: only the whole file can be judged
        const bool provisional = !m_downloads->hasBlockValues(job.root) && nowMs() - job.openedAt > m_provisionalMs;
        if (!job.isConfirmed && !provisional) {
            std::erase_if(job.units, [&](std::uint64_t u) { return !open.contains(u); });
            // ed3k asks from the start: two neighbours elsewhere, at random
            if (job.units.empty() && !open.empty()) {
                auto it = std::next(open.begin(), QRandomGenerator::global()->bounded(qint64(open.size())));
                if (std::next(it) == open.end() && it != open.begin())
                    --it;
                for (; it != open.end() && job.units.size() < kUnproven; ++it)
                    job.units.push_back(*it);
            }
            open = std::set<std::uint64_t>(job.units.begin(), job.units.end());
        }
        for (const auto u : open)
            ranges.emplace_back(u * unit, std::min((u + 1) * unit, job.size));
        if (m_downloads)
            m_downloads->setFetchedElsewhere(job.root, job.isConfirmed ? job.feed->busy() : std::vector<CandidateRange>{});
    } else if (const PartFile* pf = partFile(job)) {
        if (job.isConfirmed) {
            job.parts.clear();
            for (std::uint32_t p = 0; p < pf->partCount(); ++p)
                if (pf->totalGapSizeInPart(p) > 0)
                    job.parts.insert(p);
        } else if (std::ranges::all_of(job.parts, [pf](std::uint32_t p) { return pf->isPartVerified(p); })) {
            // the emptiest ones: a wrong guess costs no eD2K bytes
            job.parts.clear();
            std::vector<std::pair<std::uint64_t, std::uint32_t>> gaps;
            for (std::uint32_t p = 0; p < pf->partCount(); ++p)
                if (const auto gap = pf->totalGapSizeInPart(p); gap > 0)
                    gaps.emplace_back(gap, p);
            std::ranges::stable_sort(gaps, std::greater{}, [](const auto& g) { return g.first; });
            for (std::size_t i = 0; i < gaps.size() && i < kUnproven; ++i)
                job.parts.insert(gaps[i].second);
        }
        for (const std::uint32_t p : job.parts)
            ranges.emplace_back(std::uint64_t(p) * PARTSIZE, std::min<std::uint64_t>(std::uint64_t(p + 1) * PARTSIZE, job.size));
    }
    job.feed->allow(ranges);
}

void Ed3kCandidates::readMore(Job& job)
{
    if (job.reading || job.hashing)
        return;
    const auto ready = job.feed->ready();
    const QString path = job.feed->path();
    if (ready.empty() || path.isEmpty())
        return;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> want;
    if (job.ed3kTarget) {
        if (!job.rootProven && !m_downloads->hasBlockValues(job.root)) {
            if (covered(ready, 0, job.size))
                hashWhole(job);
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
                    const bool inside = std::ranges::any_of(job.parts, [&](std::uint32_t p) {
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
    job.reading = true;
    QThreadPool::globalInstance()->start([self = QPointer(this), target = job.target, key = job.current->key(), path, want] {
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
    if (it == m_jobs.end() || !it->second.reading)
        return;
    Job& job = it->second;
    job.reading = false;
    // another candidate since
    if (!job.current || !job.feed || job.current->key() != key)
        return;
    for (const Chunk& c : chunks) {
        if (c.data.isEmpty())
            continue;
        if (!job.ed3kTarget) {
            writeToPartFile(job, c);
            continue;
        }
        if (!m_downloads)
            return;
        const std::span data{reinterpret_cast<const std::byte*>(c.data.constData()), std::size_t(c.data.size())};
        switch (m_downloads->offerBlock(job.root, c.offset, data, job.rootProven)) {
        case Ed3kDownloads::Outside::Taken:
            job.bytes += std::uint64_t(c.data.size());
            job.both += std::uint64_t(c.data.size());
            if (!job.isConfirmed)
                confirm(job);
            break;
        case Ed3kDownloads::Outside::Wrong:
            // it passed the candidate's own hash, so the candidate is another file
            wrong(job, QStringLiteral("the block at %1 fails under the root").arg(c.offset));
            return;
        case Ed3kDownloads::Outside::NoValues:
        case Ed3kDownloads::Outside::NotWanted:
            break;
        }
    }
}

void Ed3kCandidates::hashWhole(Job& job)
{
    job.hashing = true;
    job.hashCancel = std::make_shared<std::atomic<bool>>(false);
    logEd3k(QStringLiteral("\"%1\": candidate complete, checked against the root").arg(job.name));
    QThreadPool::globalInstance()->start([self = QPointer(this), target = job.target, key = job.current->key(), path = job.feed->path(),
                                          size = job.size, cancel = job.hashCancel] {
        const auto hashed = Ed3kJoinBase::hashFileRoot(path, *cancel);
        if (*cancel)
            return;
        QMetaObject::invokeMethod(qApp, [self, target, key, hashed, size] {
            if (!self)
                return;
            const auto it = self->m_jobs.find(target);
            if (it == self->m_jobs.end() || !it->second.current || it->second.current->key() != key)
                return;
            Job& job = it->second;
            job.hashing = false;
            if (!hashed)
                return;   // unreadable: again at the next tick
            if (hashed->first != job.root || hashed->second != size) {
                self->wrong(job, QStringLiteral("the whole file does not hash to the root"));
                return;
            }
            job.rootProven = true;
            job.both = job.size;
            self->confirm(job);
        }, Qt::QueuedConnection);
    });
}

void Ed3kCandidates::writeToPartFile(Job& job, const Chunk& chunk)
{
    PartFile* pf = partFile(job);
    if (!pf || (pf->status() != PartFileStatus::Ready && pf->status() != PartFileStatus::Empty))
        return;
    const std::uint64_t start = chunk.offset;
    const std::uint64_t end = start + std::uint64_t(chunk.data.size()) - 1;
    std::vector<Gap> spans;
    for (const Gap& g : pf->gapList())
        for (const std::uint32_t p : job.parts) {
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
        job.offered.insert(std::max<std::uint64_t>(s.start - (s.start % kBlock), s.start - (s.start % PARTSIZE)));
    }
}

void Ed3kCandidates::confirm(Job& job)
{
    if (job.isConfirmed || !job.current)
        return;
    job.isConfirmed = true;
    const CandidateHit hit = *job.current;
    logEd3k(QStringLiteral("\"%1\": the %2 file \"%3\" is the same file, its bytes are used")
                .arg(argStr(job.name), argStr(networkOf(hit.kind)), argStr(hit.name)));
    changeState(job.target, [&hit](QJsonObject& s) {
        s[QLatin1String("confirmed")] = QJsonObject{{QStringLiteral("kind"), int(hit.kind)},
                                                    {QStringLiteral("id"), hexOf(hit.id)},
                                                    {QStringLiteral("name"), hit.name},
                                                    {QStringLiteral("magnet"), hit.magnet}};
    });
    const QByteArray target = job.target;
    if (job.feed)
        allow(job);
    emit confirmed(target, hit.key());
}

void Ed3kCandidates::wrong(Job& job, const QString& why)
{
    if (!job.current)
        return;
    const CandidateHit hit = *job.current;
    logEd3kWarning(QStringLiteral("\"%1\": the %2 file \"%3\" is another file (%4): discarded")
                       .arg(argStr(job.name), argStr(networkOf(hit.kind)), argStr(hit.name), argStr(why)));
    ++job.wrong[int(hit.kind)];
    changeState(job.target, [&hit](QJsonObject& s) {
        QJsonArray list = s.value(QLatin1String("refused")).toArray();
        if (!list.contains(hit.key()))
            list.append(hit.key());
        s[QLatin1String("refused")] = list;
        s.remove(QLatin1String("confirmed"));
    });
    if (job.ed3kTarget && m_downloads)
        m_downloads->withdrawEd2kAlias(job.root);
    const QByteArray target = job.target;
    // every byte not proven by the download's own hash goes, also of a once proven one
    dropCurrent(job, true);
    emit refused(target, hit.key());
}

void Ed3kCandidates::dropCurrent(Job& job, bool unproven)
{
    const bool hadFeed = bool(job.feed);
    // a reader keeps the file on Windows
    if (job.hashCancel)
        *std::exchange(job.hashCancel, nullptr) = true;
    job.feed.reset();
    if (!job.feedDir.isEmpty())
        (void)removeDirTreeWhenFree(std::exchange(job.feedDir, {}));
    job.current.reset();
    job.isConfirmed = false;
    job.reading = false;
    job.hashing = false;
    job.rootProven = false;
    job.both = 0;
    job.parts.clear();
    job.units.clear();
    if (job.ed3kTarget && m_downloads)
        m_downloads->setFetchedElsewhere(job.root, {});
    if (hadFeed && unproven && !job.offered.empty())
        if (PartFile* pf = partFile(job)) {
            std::vector<Gap> ranges;
            for (const auto off : job.offered)
                ranges.push_back(Gap{off, offeredEnd(off, job.size) - 1});
            (void)pf->reopenUnverified(ranges);
        }
    job.offered.clear();
}

void Ed3kCandidates::endJob(const QByteArray& target)
{
    const auto it = m_jobs.find(target);
    if (it == m_jobs.end())
        return;
    Job& job = it->second;
    if (job.bytes > 0)
        logEd3k(QStringLiteral("\"%1\": %2 bytes came from a candidate").arg(argStr(job.name), argStr(job.bytes)));
    dropCurrent(job, !job.isConfirmed);
    m_jobs.erase(it);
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
    QDir().mkpath(QFileInfo(m_statePath).absolutePath());
    BackgroundFileWriter::instance().write(m_statePath, QJsonDocument(m_state).toJson(QJsonDocument::Compact), &BackgroundFileWriter::saveFile);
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
