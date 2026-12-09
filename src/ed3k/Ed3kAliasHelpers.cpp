/// @file Ed3kAliasHelpers.cpp
/// @brief Torrent, Usenet and hoster helpers of ed3k downloads — implementation.

#include "Ed3kAliasHelpers.h"

#include "Ed3kDownloads.h"
#include "Ed3kHide.h"
#include "Ed3kSession.h"

#include "utils/ArgStr.h"
#include "utils/FileRelocate.h"
#include "utils/SafeRemove.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QRandomGenerator>

#include <algorithm>

namespace eMule::ed3k {

namespace {

constexpr int kTickMs = 2000;
/// blocks read per round
constexpr std::size_t kReadBlocks = 16;

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

bool covered(const std::vector<CandidateRange>& ranges, std::uint64_t from, std::uint64_t to)
{
    return std::ranges::any_of(ranges, [&](const CandidateRange& r) { return r.first <= from && r.second >= to; });
}

QString shortHex(const ::ed3k::Root& root)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(root.bytes.data()), 8).toHex());
}

} // namespace

QString Ed3kAliasHelpers::Helper::key() const
{
    return QStringLiteral("%1:%2:%3").arg(int(network)).arg(QString::fromLatin1(
        QByteArray(reinterpret_cast<const char*>(set.bytes.data()), qsizetype(set.bytes.size())).toHex())).arg(member);
}

QString Ed3kAliasHelpers::networkName(Network network)
{
    switch (network) {
    case Network::Torrent: return QStringLiteral("BitTorrent");
    case Network::Usenet: return QStringLiteral("Usenet");
    case Network::Hoster: return QStringLiteral("hoster");
    }
    return {};
}

Ed3kAliasHelpers::Ed3kAliasHelpers(Ed3kSession& session, Ed3kDownloads& downloads, const QString& configDir,
                                   const QString& dir, QObject* parent)
    : Ed3kJoinBase(session, configDir, QStringLiteral("helper"), parent)
    , m_downloads(downloads)
    , m_dir(dir)
{
    // what a run left is worth nothing: the bytes that passed are in the downloads
    if (QFileInfo::exists(m_dir))
        (void)removeDirTree(m_dir);
    m_tick.setInterval(kTickMs);
    connect(&m_tick, &QTimer::timeout, this, &Ed3kAliasHelpers::tick);
    connect(&m_downloads, &Ed3kJoinBase::sourceLinksFound, this, &Ed3kAliasHelpers::sourceLinks);
}

Ed3kAliasHelpers::~Ed3kAliasHelpers()
{
    std::vector<::ed3k::Root> roots;
    for (const auto& [root, job] : m_jobs)
        roots.push_back(root);
    for (const auto& root : roots)
        endJob(root);
}

void Ed3kAliasHelpers::start()
{
    if (m_started || !m_session.isRunning())
        return;
    beginStart();
    m_tick.start();
}

void Ed3kAliasHelpers::stop()
{
    if (!m_started)
        return;
    m_tick.stop();
    std::vector<::ed3k::Root> roots;
    for (const auto& [root, job] : m_jobs)
        roots.push_back(root);
    for (const auto& root : roots)
        endJob(root);
    closeAll();
    m_started = false;
}

bool Ed3kAliasHelpers::serves(const ::ed3k::Root& root) const
{
    const auto it = m_jobs.find(root);
    return it != m_jobs.end() && !it->second.feeds.empty();
}

std::optional<Ed3kAliasHelpers::Helper> Ed3kAliasHelpers::helperOf(const ::ed3k::Root& root, Network network) const
{
    const auto it = m_jobs.find(root);
    if (it == m_jobs.end())
        return std::nullopt;
    const auto f = it->second.feeds.find(network);
    return f == it->second.feeds.end() ? std::nullopt : std::optional(f->second.helper);
}

bool Ed3kAliasHelpers::isConfirmed(const ::ed3k::Root& root, Network network) const
{
    const auto it = m_jobs.find(root);
    if (it == m_jobs.end())
        return false;
    const auto f = it->second.feeds.find(network);
    return f != it->second.feeds.end() && f->second.confirmed;
}

std::uint64_t Ed3kAliasHelpers::bytesOf(const ::ed3k::Root& root) const
{
    const auto it = m_jobs.find(root);
    return it == m_jobs.end() ? 0 : it->second.bytes;
}

void Ed3kAliasHelpers::sourceLinks(const ::ed3k::Root& root, const QStringList& links)
{
    if (!active())
        return;
    collect(nowMs());
    const auto it = m_jobs.find(root);
    if (it == m_jobs.end())
        return;
    Job& job = it->second;
    const QStringList usable = gated(links);
    if (usable.isEmpty()) {
        logDebug([&]() -> QString { return QStringLiteral("\"%1\": %2 hoster link(s) from sources, none may be used").arg(job.name).arg(links.size()); });
        return;
    }
    // the file itself at the hoster: its own root names the helper
    addFound(job, Helper{Network::Hoster, job.root, job.name, job.size, -2, {}, {}, usable, {}, {}, {}});
}

bool Ed3kAliasHelpers::tryPacked(const ::ed3k::Root& download, const ::ed3k::Root& manifest, std::uint64_t size, const QString& password)
{
    if (!active())
        return false;
    const qint64 now = nowMs();
    collect(now);
    const auto it = m_jobs.find(download);
    if (it == m_jobs.end())
        return false;
    it->second.packedSets.push_back(PackedCandidate{manifest, size, password});
    if (!it->second.packedFetch)
        fetchPacked(it->second, now);
    return true;
}

bool Ed3kAliasHelpers::trySet(const ::ed3k::Root& download, const ::ed3k::Root& set, std::uint64_t size)
{
    if (!active())
        return false;
    const qint64 now = nowMs();
    collect(now);
    const auto it = m_jobs.find(download);
    if (it == m_jobs.end())
        return false;
    it->second.sets.push_back(SetCandidate{set, size, {}});
    if (!it->second.fetching && !it->second.listFetch)
        fetchNext(it->second, now);
    return true;
}

void Ed3kAliasHelpers::tick()
{
    if (!active()) {
        std::vector<::ed3k::Root> roots;
        for (const auto& [root, job] : m_jobs)
            roots.push_back(root);
        for (const auto& root : roots)
            endJob(root);
        return;
    }
    const qint64 now = nowMs();
    collect(now);
    std::vector<::ed3k::Root> roots;
    for (const auto& [root, job] : m_jobs)
        roots.push_back(root);
    for (const auto& root : roots) {
        const auto it = m_jobs.find(root);
        if (it == m_jobs.end())
            continue;
        Job& job = it->second;
        // a manifest or list nobody serves: the next set
        if (job.fetching && now - job.fetchSince > kFetchTimeoutMs) {
            logInfo(QStringLiteral("set %1 of \"%2\" not fetched in time").arg(shortHex(job.fetching->root), job.name));
            stopDownload(job.fetching->root);
            job.fetching.reset();
            fetchNext(job, now);
        }
        if (job.packedFetch && now - job.packedSince > kFetchTimeoutMs) {
            logInfo(QStringLiteral("volumes manifest %1 of \"%2\" not fetched in time").arg(shortHex(job.packedFetch->root), job.name));
            stopDownload(job.packedFetch->root);
            job.packedFetch.reset();
            fetchPacked(job, now);
        }
        if (job.listFetch && now - job.fetchSince > kFetchTimeoutMs) {
            stopDownload(job.listFetch->second);
            job.listFetch.reset();
            fetchNext(job, now);
        }
        const bool idle = !job.searching && !job.fetching && !job.listFetch && job.sets.empty();
        if (idle && job.feeds.empty() && job.found.empty() && now >= job.nextLookup)
            lookUp(job, now);
        openFeeds(job, now);
        std::vector<Network> nets;
        for (const auto& [net, f] : job.feeds)
            nets.push_back(net);
        for (const Network net : nets) {
            const auto f = job.feeds.find(net);
            if (f == job.feeds.end())
                continue;
            // a switch changed (hiding, the network off): no more of it
            if (m_allowed && !m_allowed(net, m_downloads.keyOfRoot(job.root))) {
                drop(job, net, false, QStringLiteral("not allowed any more"));
                continue;
            }
            pump(job, f->second, now);
        }
    }
}

// ---------------------------------------------------------------------------
// protected
// ---------------------------------------------------------------------------

std::vector<std::uint64_t> Ed3kAliasHelpers::wantedBlocks(const Download& d) const
{
    Q_UNUSED(d)
    return {};   // only blobs: manifests and article lists
}

void Ed3kAliasHelpers::onFileBlock(const Download& d, const ::ed3k::event::Block& b)
{
    Q_UNUSED(d)
    Q_UNUSED(b)
}

void Ed3kAliasHelpers::onBlobFetched(const QString& owner, int member, const ::ed3k::Root& root, const QByteArray& data)
{
    Job* job = jobOf(owner);
    if (!job)
        return;
    const qint64 now = nowMs();
    if (member >= kPackedBase) {
        if (job->packedFetch && job->packedFetch->root == root) {
            job->packedFetch.reset();
            onPackedManifest(*job, root, data);
            if (!job->packedFetch)
                fetchPacked(*job, now);
        }
        return;
    }
    if (member >= kListBase) {
        if (job->listFetch && job->listFetch->second == root)
            onArticleList(*job, data);
        if (!job->listFetch && !job->fetching)
            fetchNext(*job, now);
        return;
    }
    if (member >= kManifestBase && job->fetching && job->fetching->root == root) {
        job->fetching.reset();
        onManifest(*job, root, data);
        if (!job->listFetch && !job->fetching)
            fetchNext(*job, now);
    }
}

std::optional<Ed3kJoinBase::FileRead> Ed3kAliasHelpers::sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const
{
    Q_UNUSED(s)
    Q_UNUSED(offset)
    Q_UNUSED(len)
    return std::nullopt;   // shares nothing
}

void Ed3kAliasHelpers::onOtherEvent(const ::ed3k::Event& event)
{
    if (const auto* sets = std::get_if<::ed3k::event::MemberSets>(&event))
        onMemberSets(sets->search, sets->sets);
    else if (const auto* found = std::get_if<::ed3k::event::AliasFound>(&event); found && m_packedSearches.contains(found->search))
        onPackedFound(found->search);
}

bool Ed3kAliasHelpers::hasOwner(const QString& owner) const
{
    return std::ranges::any_of(m_jobs, [&owner](const auto& j) { return j.second.owner == owner; });
}

void Ed3kAliasHelpers::saveOwner(const QString& owner)
{
    Q_UNUSED(owner)   // nothing kept: a lookup again after a restart
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

bool Ed3kAliasHelpers::active() const
{
    return m_started && m_session.isRunning() && m_downloads.isStarted() && bool(m_openFeed);
}

void Ed3kAliasHelpers::collect(qint64 now)
{
    std::set<::ed3k::Root> live;
    for (const Ed3kDownloadInfo& d : m_downloads.list()) {
        if (d.state != Ed3kDownloadInfo::State::Downloading || d.size == 0)
            continue;
        live.insert(d.root);
        auto [it, fresh] = m_jobs.try_emplace(d.root);
        Job& job = it->second;
        if (fresh) {
            job.root = d.root;
            job.owner = hexOf(d.root.bytes);
            job.size = d.size;
            job.nextLookup = now;
        }
        job.name = d.name;
        job.key = m_downloads.keyOfRoot(d.root);
        job.delivering = d.rate > 0 || d.transferring > 0;
    }
    std::vector<::ed3k::Root> gone;
    for (const auto& [root, job] : m_jobs)
        if (!live.contains(root))
            gone.push_back(root);
    for (const auto& root : gone)
        endJob(root);
}

void Ed3kAliasHelpers::lookUp(Job& job, qint64 now)
{
    ++job.lookups;
    const qint64 gap = m_lookupMs > 0 ? m_lookupMs
                                      : kLookupLadderMs[std::min<std::size_t>(std::size_t(job.lookups - 1), kLookupLadderMs.size() - 1)];
    job.nextLookup = now + gap;
    // hops.md §1: a member search names the root under the node key; none for a hidden file
    auto* e = m_session.engine();
    if (!e || !m_searchEnabled || job.key == ::ed3k::KeyKind::Anon)
        return;
    lookUpPacked(job);
    auto s = e->memberSearchStart(m_session.now(), job.root);
    if (!s) {
        logDebug([&]() -> QString { return QStringLiteral("no set lookup of \"%1\" (error %2)").arg(job.name, errorName(s.error())); });
        return;
    }
    ++m_lookupCount;
    job.search = *s;
    job.searching = true;
    m_searches[*s] = job.root;
    logDebug([&]() -> QString { return QStringLiteral("looking up the sets of \"%1\"").arg(job.name); });
    pumpSession();
}

void Ed3kAliasHelpers::onMemberSets(std::uint32_t search, std::uint32_t count)
{
    const auto s = m_searches.find(search);
    if (s == m_searches.end())
        return;
    const auto it = m_jobs.find(s->second);
    if (it == m_jobs.end())
        return;
    Job& job = it->second;
    job.searching = false;
    auto* e = m_session.engine();
    if (count > 0 && e) {
        if (auto sets = e->memberSearchSets(search)) {
            for (const auto& set : *sets) {
                if (job.sets.size() >= std::size_t(kMaxSets))
                    break;
                job.sets.push_back(SetCandidate{set.set, set.size, set.publishers});
            }
        }
    }
    logDebug([&]() -> QString { return QStringLiteral("\"%1\" is in %2 set(s)").arg(job.name).arg(count); });
    fetchNext(job, nowMs());
}

void Ed3kAliasHelpers::fetchNext(Job& job, qint64 now)
{
    while (!job.sets.empty()) {
        SetCandidate c = std::move(job.sets.front());
        job.sets.pop_front();
        if (fetchBlob(c.root, c.size, job.owner, kManifestBase + job.fetchIndex++)) {
            job.fetching = std::move(c);
            job.fetchSince = now;
            return;
        }
    }
    endLookup(job, now);
}

void Ed3kAliasHelpers::endLookup(Job& job, qint64 now)
{
    Q_UNUSED(now)
    if (job.search) {
        if (auto* e = m_session.engine())
            (void)e->memberSearchEnd(*job.search);
        m_searches.erase(*job.search);
        job.search.reset();
    }
    job.searching = false;
}

void Ed3kAliasHelpers::onManifest(Job& job, const ::ed3k::Root& set, const QByteArray& data)
{
    // file-set.md §6: a set that does not list the root is a false claim, its publishers banned
    if (job.search) {
        auto* e = m_session.engine();
        if (!e)
            return;
        std::uint8_t listed = 0;
        ::ed3k::Buffer banned;
        const int code = ed3k_member_search_check(e->raw(), m_session.now().c(), *job.search, set.bytes.data(),
                                                  reinterpret_cast<const std::uint8_t*>(data.constData()), std::size_t(data.size()),
                                                  &listed, banned.raw());
        if (code < 0 || !listed) {
            logInfo(QStringLiteral("set %1 does not list \"%2\": its publishers are ignored").arg(shortHex(set), job.name));
            return;
        }
    }
    const auto m = Ed3kSetManifest::parse(data);
    if (!m)
        return;
    int index = -1;
    for (std::size_t i = 0; i < m->files.size(); ++i) {
        const Ed3kSetEntry& f = m->files[i];
        if (f.root == job.root && f.size == job.size && !f.isSet && !f.isSealed()) {
            index = int(i);
            break;
        }
    }
    if (index < 0)
        return;
    const Ed3kSetEntry& entry = m->files[std::size_t(index)];
    const QString name = entry.path.section(QLatin1Char('/'), -1);
    QStringList networks;
    if (m->torrent) {
        networks << networkName(Network::Torrent);
        addFound(job, Helper{Network::Torrent, set, name, job.size, index, *m->torrent, {}, {}, {}, {}, {}});
    }
    if (m->usenet) {
        networks << networkName(Network::Usenet);
        const bool wanted = !m_allowed || m_allowed(Network::Usenet, job.key);
        const bool taken = m_rootTaken && m_rootTaken(job.root, Network::Usenet);
        const bool have = job.feeds.contains(Network::Usenet)
            || std::ranges::any_of(job.found, [](const Helper& h) { return h.network == Network::Usenet; });
        // usenet.md §3: member i is file i of the article list
        if (wanted && !taken && !have && !job.listFetch && m->usenet->listSize <= kListMax
            && fetchBlob(m->usenet->list, m->usenet->listSize, job.owner, kListBase, kListMax)) {
            job.listFetch = std::pair{Helper{Network::Usenet, set, name, job.size, index, {}, {}, {}, {}, {}, {}}, m->usenet->list};
            job.fetchSince = nowMs();
        }
    }
    if (!entry.links.isEmpty()) {
        networks << networkName(Network::Hoster);
        const QStringList links = gated(entry.links);
        if (links.isEmpty())
            logInfo(QStringLiteral("\"%1\": no hoster link of set %2 may be used (premium hosters only)").arg(job.name, shortHex(set)));
        else
            addFound(job, Helper{Network::Hoster, set, name, job.size, index, {}, {}, links, {}, {}, {}});
    }
    if (networks.isEmpty())
        return;
    logInfo(QStringLiteral("\"%1\" is in set %2 (%3)").arg(job.name, shortHex(set), networks.join(QStringLiteral(", "))));
    // the extended option: other files of the set as ed3k downloads too
    const auto others = std::ranges::count_if(m->files, [&job](const Ed3kSetEntry& f) { return !f.isSet && !f.isSealed() && f.root != job.root; });
    const QByteArray setKey(reinterpret_cast<const char*>(set.bytes.data()), qsizetype(set.bytes.size()));
    if (m_askFiles && others > 0 && job.asked.insert(setKey).second)
        emit askFiles(job.root, job.name, set, m->title.isEmpty() ? name : m->title, networks, m->files);
}

void Ed3kAliasHelpers::onArticleList(Job& job, const QByteArray& data)
{
    Helper helper = std::move(job.listFetch->first);
    job.listFetch.reset();
    const auto list = parseEd3kArticleList(data);
    if (!list || helper.member < 0 || std::size_t(helper.member) >= list->size())
        return;
    Ed3kArticlePost post = (*list)[std::size_t(helper.member)];
    // the list's size is the articles' (§2): another file is no helper
    if (post.size != job.size || post.ids.isEmpty())
        return;
    helper.post = std::move(post);
    addFound(job, std::move(helper));
}

void Ed3kAliasHelpers::addFound(Job& job, Helper helper)
{
    const Network net = helper.network;
    if (m_allowed && !m_allowed(net, job.key))
        return;
    // the other network's join holds the root already: no second download of it
    if (m_rootTaken && m_rootTaken(job.root, net))
        return;
    if (job.refused.contains(helper.key()) || job.feeds.contains(net)
        || std::ranges::any_of(job.found, [net](const Helper& h) { return h.network == net; }))
        return;
    job.found.push_back(std::move(helper));
}

void Ed3kAliasHelpers::openFeeds(Job& job, qint64 now)
{
    std::vector<Helper> found = std::exchange(job.found, {});
    for (Helper& h : found) {
        if (job.feeds.contains(h.network) || job.refused.contains(h.key()))
            continue;
        if (m_allowed && !m_allowed(h.network, job.key))
            continue;
        QDir().mkpath(m_dir);
        const QString dir = QDir(m_dir).filePath(QStringLiteral("%1-%2").arg(shortHex(job.root)).arg(++m_feedSerial));
        auto feed = m_openFeed(h, dir);
        if (!feed || !feed->alive()) {
            (void)removeDirTreeWhenFree(dir);
            job.refused.insert(h.key());   // not again this run
            logInfo(QStringLiteral("\"%1\": the %2 helper could not be opened").arg(job.name, networkName(h.network)));
            continue;
        }
        logInfo(QStringLiteral("\"%1\": also downloading over %2 (set %3)").arg(job.name, networkName(h.network), shortHex(h.set)));
        Feed f;
        f.helper = std::move(h);
        f.feed = std::move(feed);
        f.dir = dir;
        f.openedAt = f.progressAt = now;
        const Network net = f.helper.network;
        auto& slot = job.feeds[net];
        slot = std::move(f);
        allow(job, slot);
    }
}

void Ed3kAliasHelpers::pump(Job& job, Feed& f, qint64 now)
{
    const std::uint64_t received = f.feed->received();
    if (received != f.lastReceived) {
        f.lastReceived = received;
        f.progressAt = now;
    }
    if (!f.feed->alive()) {
        drop(job, f.helper.network, false, QStringLiteral("its download ended"));
        return;
    }
    if (!f.confirmed && now - f.progressAt > kIdleMs) {
        drop(job, f.helper.network, false, QStringLiteral("no byte came"));
        return;
    }
    allow(job, f);
    readMore(job, f);
}

void Ed3kAliasHelpers::allow(Job& job, Feed& f)
{
    const auto missing = m_downloads.missingBlocks(job.root);
    const std::uint64_t unit = std::max<std::uint64_t>(f.feed->unit(), kBlock);
    std::set<std::uint64_t> open;
    for (const auto off : missing)
        for (std::uint64_t u = off / unit; u * unit < std::min(off + kBlock, job.size); ++u)
            open.insert(u);
    // no block values and nobody to send them: only the whole file can be judged
    const bool provisional = !m_downloads.hasBlockValues(job.root) && nowMs() - f.openedAt > m_provisionalMs;
    if (!f.confirmed && !provisional) {
        std::erase_if(f.units, [&](std::uint64_t u) { return !open.contains(u); });
        if (f.units.empty() && !open.empty()) {
            auto it = std::next(open.begin(), QRandomGenerator::global()->bounded(qint64(open.size())));
            if (std::next(it) == open.end() && it != open.begin())
                --it;
            for (; it != open.end() && f.units.size() < kUnproven; ++it)
                f.units.push_back(*it);
        }
        open = std::set<std::uint64_t>(f.units.begin(), f.units.end());
    }
    std::vector<CandidateRange> ranges;
    for (const auto u : open)
        ranges.emplace_back(u * unit, std::min((u + 1) * unit, job.size));
    f.feed->allow(ranges);
    fetchedElsewhere(job);
}

void Ed3kAliasHelpers::readMore(Job& job, Feed& f)
{
    if (f.reading || f.hashing)
        return;
    const auto ready = f.feed->ready();
    const QString path = f.feed->path();
    if (ready.empty() || path.isEmpty())
        return;
    if (!f.rootProven && !m_downloads.hasBlockValues(job.root)) {
        if (covered(ready, 0, job.size))
            hashWhole(job, f);
        return;
    }
    std::vector<FileRead> reads;
    for (const auto off : m_downloads.missingBlocks(job.root)) {
        const std::uint64_t len = std::min(kBlock, job.size - off);
        if (covered(ready, off, off + len))
            reads.push_back(FileRead{path, off, std::uint32_t(len)});
        if (reads.size() >= kReadBlocks)
            break;
    }
    if (reads.empty())
        return;
    f.reading = true;
    std::vector<std::uint64_t> offsets;
    for (const FileRead& r : reads)
        offsets.push_back(r.offset);
    readInBackground(job.owner, std::move(reads),
                     [this, root = job.root, net = f.helper.network, key = f.helper.key(), offsets](ReadResults results) {
        std::vector<std::pair<std::uint64_t, QByteArray>> chunks;
        for (std::size_t i = 0; i < results.size() && i < offsets.size(); ++i)
            if (results[i])
                chunks.emplace_back(offsets[i], std::move(*results[i]));
        onRead(root, net, key, chunks);
    });
}

void Ed3kAliasHelpers::onRead(const ::ed3k::Root& root, Network network, const QString& key,
                              const std::vector<std::pair<std::uint64_t, QByteArray>>& chunks)
{
    const auto it = m_jobs.find(root);
    if (it == m_jobs.end())
        return;
    Job& job = it->second;
    const auto f = job.feeds.find(network);
    if (f == job.feeds.end() || f->second.helper.key() != key)
        return;   // another helper since
    f->second.reading = false;
    for (const auto& [offset, data] : chunks) {
        const std::span bytes{reinterpret_cast<const std::byte*>(data.constData()), std::size_t(data.size())};
        switch (m_downloads.offerBlock(root, offset, bytes, f->second.rootProven)) {
        case Ed3kDownloads::Outside::Taken:
            f->second.bytes += std::uint64_t(data.size());
            job.bytes += std::uint64_t(data.size());
            confirm(job, f->second);
            break;
        case Ed3kDownloads::Outside::Wrong:
            // it passed its own network's hash: the set's claim was false
            drop(job, network, true, QStringLiteral("the block at %1 fails under the root").arg(offset));
            return;
        case Ed3kDownloads::Outside::NoValues:
        case Ed3kDownloads::Outside::NotWanted:
            break;
        }
    }
}

void Ed3kAliasHelpers::hashWhole(Job& job, Feed& f)
{
    f.hashing = true;
    logInfo(QStringLiteral("\"%1\": the %2 file is complete, checked against the root").arg(job.name, networkName(f.helper.network)));
    hashInBackground(f.feed->path(), [this, root = job.root, net = f.helper.network, key = f.helper.key()](std::optional<FileHash> hashed) {
        const auto it = m_jobs.find(root);
        if (it == m_jobs.end())
            return;
        Job& job = it->second;
        const auto f = job.feeds.find(net);
        if (f == job.feeds.end() || f->second.helper.key() != key)
            return;
        f->second.hashing = false;
        if (!hashed)
            return;   // unreadable: again at the next tick
        if (hashed->root != job.root || hashed->size != job.size) {
            drop(job, net, true, QStringLiteral("the whole file does not hash to the root"));
            return;
        }
        f->second.rootProven = true;
        confirm(job, f->second);
    });
}

void Ed3kAliasHelpers::confirm(Job& job, Feed& f)
{
    if (f.confirmed)
        return;
    f.confirmed = true;
    logInfo(QStringLiteral("\"%1\": the %2 file of set %3 is the same, its bytes are used")
                .arg(job.name, networkName(f.helper.network), shortHex(f.helper.set)));
    emit helperConfirmed(job.root, int(f.helper.network));
}

void Ed3kAliasHelpers::drop(Job& job, Network network, bool wrong, const QString& why)
{
    const auto it = job.feeds.find(network);
    if (it == job.feeds.end())
        return;
    const QString dir = it->second.dir;
    if (wrong)
        job.refused.insert(it->second.helper.key());
    logInfo(QStringLiteral("\"%1\": %2 helper dropped: %3").arg(job.name, networkName(network), why));
    job.feeds.erase(it);   // its hidden download and files go
    if (!dir.isEmpty())
        (void)removeDirTreeWhenFree(dir);
    fetchedElsewhere(job);
    if (wrong)
        emit helperRefused(job.root, int(network));
}

void Ed3kAliasHelpers::endJob(const ::ed3k::Root& root)
{
    const auto it = m_jobs.find(root);
    if (it == m_jobs.end())
        return;
    Job& job = it->second;
    if (job.fetching)
        stopDownload(job.fetching->root);
    if (job.listFetch)
        stopDownload(job.listFetch->second);
    if (job.packedFetch)
        stopDownload(job.packedFetch->root);
    endLookup(job, 0);
    endPacked(job);
    QStringList dirs;
    for (const auto& [net, f] : job.feeds)
        dirs << f.dir;
    if (!job.feeds.empty() && m_downloads.contains(root))
        m_downloads.setFetchedElsewhere(root, {});
    m_jobs.erase(it);
    for (const QString& dir : dirs)
        (void)removeDirTreeWhenFree(dir);
}

void Ed3kAliasHelpers::lookUpPacked(Job& job)
{
    // hoster.md §6 "Searcher": only while no source delivers; the hosters must be usable
    auto* e = m_session.engine();
    if (!e || job.delivering || job.packedSearch || job.packedFetch || !job.packedSets.empty())
        return;
    if ((m_allowed && !m_allowed(Network::Hoster, job.key)) || (m_rootTaken && m_rootTaken(job.root, Network::Hoster)))
        return;
    auto s = e->aliasSearchStart(m_session.now(), "b3", std::span<const std::uint8_t>(job.root.bytes.data(), job.root.bytes.size()),
                                 ED3K_REL_PACKED);
    if (!s) {
        logDebug([&]() -> QString { return QStringLiteral("no archive lookup of \"%1\" (error %2)").arg(job.name, errorName(s.error())); });
        return;
    }
    ++m_packedCount;
    job.packedSearch = *s;
    m_packedSearches[*s] = job.root;
    logDebug([&]() -> QString { return QStringLiteral("looking up archives that hold \"%1\"").arg(job.name); });
}

void Ed3kAliasHelpers::onPackedFound(std::uint32_t search)
{
    const auto s = m_packedSearches.find(search);
    if (s == m_packedSearches.end())
        return;
    const auto it = m_jobs.find(s->second);
    auto* e = m_session.engine();
    if (it == m_jobs.end() || !e)
        return;
    Job& job = it->second;
    const auto missing = std::uint64_t(m_downloads.missingBlocks(job.root).size()) * kBlock;
    for (int i = 0; i < kMaxSets; ++i) {
        auto next = e->aliasSearchNext(search);
        if (!next || !*next)
            break;
        const auto& c = **next;
        if (c.rel != ED3K_REL_PACKED || c.size == 0)
            continue;
        // §6: an archive bigger than what is missing (an eighth more) only without a delivering source
        if (job.delivering && c.setSize > missing + missing / 8)
            continue;
        job.packedSets.push_back(PackedCandidate{c.root, c.size, QString::fromStdString(c.password)});
    }
    logDebug([&]() -> QString { return QStringLiteral("\"%1\" is in %2 archive(s)").arg(job.name).arg(job.packedSets.size()); });
    if (!job.packedFetch)
        fetchPacked(job, nowMs());
}

void Ed3kAliasHelpers::fetchPacked(Job& job, qint64 now)
{
    while (!job.packedSets.empty()) {
        PackedCandidate c = std::move(job.packedSets.front());
        job.packedSets.pop_front();
        if (fetchBlob(c.root, c.size, job.owner, kPackedBase + job.packedIndex++)) {
            job.packedFetch = std::move(c);
            job.packedSince = now;
            return;
        }
    }
    endPacked(job);
}

void Ed3kAliasHelpers::endPacked(Job& job)
{
    if (!job.packedSearch)
        return;
    if (auto* e = m_session.engine())
        (void)e->aliasSearchEnd(*job.packedSearch);
    m_packedSearches.erase(*job.packedSearch);
    job.packedSearch.reset();
}

void Ed3kAliasHelpers::onPackedManifest(Job& job, const ::ed3k::Root& manifest, const QByteArray& data)
{
    const QString password = job.packedFetch ? job.packedFetch->password : QString();
    const auto m = Ed3kSetManifest::parse(data);
    if (!m || m->files.empty())
        return;
    std::vector<PackedHosterFeed::Volume> volumes;
    for (const Ed3kSetEntry& f : m->files) {
        if (f.isSet)
            return;
        if (f.isSealed()) {
            logInfo(QStringLiteral("\"%1\": archive %2 has sealed volumes, only ed3k clients fetch those").arg(job.name, shortHex(manifest)));
            return;
        }
        const QStringList links = gated(f.links);
        if (links.isEmpty()) {
            logInfo(QStringLiteral("\"%1\": volume %2 of archive %3 has no hoster link that may be used (premium hosters only)")
                        .arg(job.name, f.path, shortHex(manifest)));
            return;
        }
        volumes.push_back(PackedHosterFeed::Volume{f.path.section(QLatin1Char('/'), -1), f.size, links});
    }
    logInfo(QStringLiteral("\"%1\" is packed in archive %2 (%3 volume(s) at hosters)").arg(job.name, shortHex(manifest)).arg(volumes.size()));
    Helper h{Network::Hoster, manifest, job.name, job.size, -1, {}, {}, {}, std::move(volumes), job.name, password};
    addFound(job, std::move(h));
    endPacked(job);
}

QStringList Ed3kAliasHelpers::gated(const QStringList& links) const
{
    QStringList out;
    for (const QString& l : links)
        if (!m_hosterGate || m_hosterGate(l))
            out << l;
    return out;
}

Ed3kAliasHelpers::Job* Ed3kAliasHelpers::jobOf(const QString& owner)
{
    for (auto& [root, job] : m_jobs)
        if (job.owner == owner)
            return &job;
    return nullptr;
}

void Ed3kAliasHelpers::fetchedElsewhere(Job& job)
{
    // what proven helpers fetch now is left to them by the download
    std::vector<CandidateRange> busy;
    for (const auto& [net, f] : job.feeds)
        if (f.confirmed)
            for (const auto& r : f.feed->busy())
                busy.push_back(r);
    std::ranges::sort(busy);
    m_downloads.setFetchedElsewhere(job.root, std::move(busy));
}

} // namespace eMule::ed3k
