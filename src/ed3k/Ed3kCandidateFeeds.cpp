/// @file Ed3kCandidateFeeds.cpp
/// @brief Hidden downloads of other networks for Ed3kCandidates — implementation.

#include "Ed3kCandidateFeeds.h"

#include "Ed3kCandidates.h"
#include "archive/ArchiveReader.h"

#include "files/PartFile.h"
#include "nntp/NntpCommand.h"
#include "nzb/NzbInfo.h"
#include "stream/UsenetArticleGrab.h"
#include "transfer/DownloadQueue.h"
#include "utils/Log.h"
#include "utils/Opcodes.h"

#ifdef EMULE_HAVE_BITTORRENT
#include "BtSession.h"
#endif

#include <QDir>
#include <QFileInfo>
#include <QPointer>
#include <QThread>
#include <QUrl>

#include <algorithm>
#include <memory>
#include <optional>

namespace eMule::ed3k {

namespace {

void append(std::vector<CandidateRange>& out, std::uint64_t from, std::uint64_t to)
{
    if (from >= to)
        return;
    if (!out.empty() && out.back().second >= from)
        out.back().second = std::max(out.back().second, to);
    else
        out.emplace_back(from, to);
}

} // namespace

// ---------------------------------------------------------------------------
// eD2K
// ---------------------------------------------------------------------------

Ed2kCandidateFeed::Ed2kCandidateFeed(DownloadQueue& queue, const QByteArray& md4, std::uint64_t size, const QString& name,
                                     const QString& dir)
    : m_queue(queue)
    , m_md4(md4)
{
    auto pf = std::make_unique<PartFile>();
    pf->setCandidate(true);
    pf->setFileName(name, true);
    pf->setFileSize(EMFileSize(size));
    pf->setFileHash(reinterpret_cast<const uint8*>(md4.constData()));
    pf->setAllowedParts(std::set<uint32>{});
    QDir().mkpath(dir);
    if (md4.size() != 16 || !pf->createPartFile(dir))
        return;
    if (!m_queue.addCandidate(pf.get())) {
        pf->stopFile(true);   // its files
        return;
    }
    (void)pf.release();   // the queue's
    m_added = true;
}

Ed2kCandidateFeed::~Ed2kCandidateFeed()
{
    if (PartFile* pf = file())
        m_queue.removeCandidate(pf);
}

std::uint64_t Ed2kCandidateFeed::unit() const
{
    return PARTSIZE;
}

void Ed2kCandidateFeed::allow(const std::vector<CandidateRange>& ranges)
{
    PartFile* pf = file();
    if (!pf)
        return;
    std::set<uint32> parts;
    for (const auto& [from, to] : ranges)
        for (std::uint64_t p = from / PARTSIZE; p * PARTSIZE < to; ++p)
            parts.insert(uint32(p));
    pf->setAllowedParts(std::move(parts));
}

std::vector<CandidateRange> Ed2kCandidateFeed::ready()
{
    std::vector<CandidateRange> out;
    if (const PartFile* pf = file())
        for (uint32 p = 0; p < pf->partCount(); ++p)
            if (pf->isPartVerified(p))
                append(out, std::uint64_t(p) * PARTSIZE, std::min<std::uint64_t>(std::uint64_t(p + 1) * PARTSIZE, uint64(pf->fileSize())));
    return out;
}

std::vector<CandidateRange> Ed2kCandidateFeed::busy() const
{
    std::vector<CandidateRange> out;
    if (const PartFile* pf = file())
        for (uint32 p = 0; p < pf->partCount(); ++p) {
            const std::uint64_t from = std::uint64_t(p) * PARTSIZE;
            const std::uint64_t to = std::min<std::uint64_t>(from + PARTSIZE, uint64(pf->fileSize()));
            if (!pf->isPartVerified(p) && (pf->totalGapSizeInPart(p) < to - from || pf->isAlreadyRequested(from, to - 1)))
                append(out, from, to);
        }
    return out;
}

QString Ed2kCandidateFeed::path() const
{
    const PartFile* pf = file();
    return pf ? pf->dataFilePath() : QString();
}

std::uint64_t Ed2kCandidateFeed::received() const
{
    const PartFile* pf = file();
    return pf ? std::uint64_t(pf->transferred()) : 0;
}

int Ed2kCandidateFeed::sources() const
{
    const PartFile* pf = file();
    return pf ? pf->sourceCount() : -1;
}

bool Ed2kCandidateFeed::alive() const
{
    const PartFile* pf = file();
    // stopped by the disk check, or the hashset contradicts the size: another file
    return pf && pf->status(true) != PartFileStatus::Error && !pf->isSizeContradicted();
}

PartFile* Ed2kCandidateFeed::file() const
{
    if (!m_added)
        return nullptr;
    PartFile* pf = m_queue.fileByID(reinterpret_cast<const uint8*>(m_md4.constData()));
    return pf && pf->isCandidate() ? pf : nullptr;
}

#ifdef EMULE_HAVE_BITTORRENT

// ---------------------------------------------------------------------------
// BitTorrent
// ---------------------------------------------------------------------------

BtCandidateFeed::BtCandidateFeed(bt::BtSession& bt, const Fetch& fetch, std::uint64_t size, const QString& name, const QString& dir,
                                 int member, const QString& magnet)
    : m_bt(&bt)
    , m_name(name)
    , m_dir(dir)
    , m_magnet(magnet)
    , m_size(size)
    , m_member(member)
{
    connect(m_bt, &bt::BtSession::candidateRemoved, this, [this](const QString& id) {
        if (id == m_id) {
            m_id.clear();   // not ours to remove: the user's torrent may have the id now
            m_dead = true;
        }
    });
    connect(m_bt, &bt::BtSession::candidateMetadata, this, [this](const QString& id) {
        if (id == m_id)
            findFile();
    });
    connect(m_bt, &bt::BtSession::cacheFlushed, this, [this](const QString& id) {
        if (id == m_id)
            m_flushed.merge(std::exchange(m_flushing, {}));
    });
    if (!fetch) {
        m_dead = true;
        return;
    }
    fetch([self = QPointer(this)](const QByteArray& torrent) {
        if (self)
            self->add(torrent);
    });
}

BtCandidateFeed::~BtCandidateFeed()
{
    if (m_bt && !m_id.isEmpty() && m_bt->isCandidate(m_id))
        (void)m_bt->remove(m_id, /*deleteFiles*/ true);
}

std::uint64_t BtCandidateFeed::unit() const
{
    // the larger of the piece and what judges it on the other side
    return std::max<std::uint64_t>(m_pieceLength, PARTSIZE);
}

void BtCandidateFeed::allow(const std::vector<CandidateRange>& ranges)
{
    m_allowed = ranges;
    applyAllowed();
}

std::vector<CandidateRange> BtCandidateFeed::ready()
{
    std::vector<CandidateRange> out;
    if (m_pieceLength == 0)
        findFile();
    if (m_pieceLength == 0 || m_dead || !m_bt)
        return out;
    applyAllowed();   // the handle may have come after allow()
    const QBitArray have = m_bt->havePieces(m_id);
    const int first = int(m_offset / m_pieceLength);
    const int last = int((m_offset + m_size - 1) / m_pieceLength);
    std::set<int> inMemory;
    for (int p = first; p <= last && p < have.size(); ++p) {
        if (!have.testBit(p))
            continue;
        if (!m_flushed.contains(p)) {
            inMemory.insert(p);
            continue;
        }
        const std::uint64_t from = std::uint64_t(p) * m_pieceLength;
        append(out, std::max(from, m_offset) - m_offset, std::min(from + m_pieceLength, m_offset + m_size) - m_offset);
    }
    // what is in libtorrent's cache only: readable after its flush
    if (!inMemory.empty() && m_flushing.empty() && m_bt->flushCache(m_id))
        m_flushing = std::move(inMemory);
    return out;
}

QString BtCandidateFeed::path() const
{
    return m_path;
}

std::uint64_t BtCandidateFeed::received() const
{
    const auto row = m_bt ? m_bt->torrent(m_id) : std::nullopt;
    return row ? std::uint64_t(std::max<qint64>(0, row->downloaded)) : 0;
}

int BtCandidateFeed::sources() const
{
    const auto row = m_bt && !m_id.isEmpty() ? m_bt->torrent(m_id) : std::nullopt;
    return row ? row->peers : -1;
}

bool BtCandidateFeed::alive() const
{
    if (m_dead || !m_bt)
        return false;
    if (m_id.isEmpty())
        return true;   // .torrent on its way
    const auto row = m_bt->torrent(m_id);
    return m_bt->isCandidate(m_id) && row && row->error.isEmpty();
}

void BtCandidateFeed::add(const QByteArray& torrent)
{
    if (!m_id.isEmpty() || m_dead || !m_bt)
        return;
    QDir().mkpath(m_dir);
    const bt::BtAddResult r = torrent.isEmpty() ? bt::BtAddResult{bt::BtAddOutcome::Invalid, {}, QStringLiteral("no torrent file")}
                                                : m_bt->addCandidate(torrent, m_dir, m_magnet);
    if (r.outcome != bt::BtAddOutcome::Added) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("candidate torrent for \"%1\" not added: %2").arg(m_name).arg(r.message); });
        m_dead = true;
        return;
    }
    m_id = r.id;
    findFile();
}

void BtCandidateFeed::findFile()
{
    if (m_id.isEmpty() || m_pieceLength != 0 || !m_bt)
        return;
    const auto layout = m_bt->layout(m_id);
    if (!layout || layout->pieceLength <= 0)
        return;   // no metadata yet
    const bt::BtLayout::File* hit = nullptr;
    int member = 0;
    for (const auto& f : layout->files) {
        if (f.pad)
            continue;
        // a set's member: its place among the files without padding (torrent.md §2)
        const bool match = m_member >= 0 ? member == m_member
                                         : candidateNameMatches(QFileInfo(f.path).fileName(), m_name);
        ++member;
        if (match && std::uint64_t(f.size) == m_size) {
            hit = &f;
            break;
        }
        if (match)
            break;   // the member, but of another size: not the file
    }
    // a private torrent has its own tracker's rules: never joined unasked
    if (const auto row = m_bt->torrent(m_id); !hit || (row && row->isPrivate)) {
        m_dead = true;
        return;
    }
    m_path = hit->path;
    m_offset = std::uint64_t(hit->offset);
    m_pieces = layout->pieces;
    m_pieceLength = std::uint64_t(layout->pieceLength);
    applyAllowed();
}

void BtCandidateFeed::applyAllowed()
{
    if (m_pieceLength == 0 || m_id.isEmpty() || !m_bt)
        return;
    std::set<int> pieces;
    QList<int> first;
    for (const auto& [from, to] : m_allowed) {
        const std::uint64_t end = std::min(to, m_size);
        const bool head = pieces.empty() && m_allowed.size() > 1;
        for (std::uint64_t p = (m_offset + from) / m_pieceLength; from < end && p * m_pieceLength < m_offset + end; ++p)
            if (pieces.insert(int(p)).second && head)
                first << int(p);
    }
    QList<int> list(pieces.begin(), pieces.end());
    if ((list != m_asked || first != m_askedFirst) && m_bt->setCandidatePieces(m_id, list, first)) {
        m_asked = std::move(list);
        m_askedFirst = std::move(first);
    }
}

#endif

// ---------------------------------------------------------------------------
// Usenet
// ---------------------------------------------------------------------------

/// The grab of one file (index 0), into the feed's folder.
class UsenetHelperFeed::Grab : public usenet::UsenetArticleGrab {
public:
    Grab(QList<NewsServer> servers, const QNetworkProxy& proxy, QString path)
        : UsenetArticleGrab(std::move(servers), proxy)
        , m_path(std::move(path))
    {
    }

    bool begin(const usenet::NzbInfo& nzb, QString& note)
    {
        m_nzb = nzb;
        return canStart(note);
    }
    /// Articles @p parts (0-based) not fetched or asked yet.
    void want(const std::set<int>& parts)
    {
        QList<Job> jobs;
        bool fresh = false;
        for (const int p : parts) {
            if (m_got.contains(p))
                continue;
            jobs.append(Job{0, p});
            fresh = fresh || !m_asked.contains(p);
        }
        // the list as it stands; those running are not asked twice (a few at most)
        if (!fresh && jobs.size() == m_lastJobs)
            return;
        m_lastJobs = jobs.size();
        for (const int p : parts)
            m_asked.insert(p);
        fetchJobs(std::move(jobs), {});
    }
    [[nodiscard]] std::vector<CandidateRange> ranges() const
    {
        std::vector<CandidateRange> out;
        const auto r = rangesOf(0);
        for (auto it = r.cbegin(); it != r.cend(); ++it)
            append(out, std::uint64_t(it.key()), std::uint64_t(it.key() + it.value()));
        return out;
    }
    [[nodiscard]] std::uint64_t bytes() const { return std::uint64_t(std::max<qint64>(0, received(0))); }
    [[nodiscard]] int missing() const { return missingArticles(); }
    [[nodiscard]] QString path() const { return m_path; }

protected:
    QString targetPath(int file) const override
    {
        Q_UNUSED(file)
        return m_path;
    }
    void articleDone(const Job& job, const usenet::ArticleFetcher& fetcher) override
    {
        Q_UNUSED(fetcher)
        m_got.insert(job.segment);
    }

private:
    QString m_path;
    std::set<int> m_got;
    std::set<int> m_asked;
    qsizetype m_lastJobs = -1;
};

UsenetHelperFeed::UsenetHelperFeed(QList<NewsServer> servers, const QNetworkProxy& proxy, const QString& name, std::uint64_t size,
                                   const QStringList& ids, const QString& dir)
    : m_size(size)
    , m_parts(int(ids.size()))
{
    QDir().mkpath(dir);
    m_grab = std::make_unique<Grab>(std::move(servers), proxy, QDir(dir).filePath(QStringLiteral("file.bin")));
    connect(m_grab.get(), &usenet::UsenetArticleGrab::bytesUsed, this, &UsenetHelperFeed::bytesUsed);
    if (ids.isEmpty() || size == 0) {
        m_note = QStringLiteral("no articles");
        return;
    }
    // §2: an article's bytes are told by its =ypart line; asked as if all were the first's size
    m_part = (size + std::uint64_t(ids.size()) - 1) / std::uint64_t(ids.size());
    usenet::NzbInfo nzb;
    nzb.name = name;
    usenet::NzbFileInfo f;
    f.fileName = name;
    f.subject = name;
    f.partsTotal = int(ids.size());
    int validIds = 0;
    for (qsizetype i = 0; i < ids.size(); ++i) {
        usenet::NzbSegment seg;
        QString msgId = usenet::normalizeMessageId(ids.at(i));
        if (usenet::bracketMessageId(msgId).isEmpty())
            msgId.clear();
        else
            ++validIds;
        seg.messageId = std::move(msgId);
        seg.number = int(i) + 1;
        seg.bytes = qint64(m_part);
        seg.position = int(i);
        f.segments.append(seg);
    }
    if (validIds == 0) {
        m_note = QStringLiteral("no articles");
        return;
    }
    nzb.files.append(f);
    if (!m_grab->begin(nzb, m_note))
        logEd3kDebug([&]() -> QString { return QStringLiteral("Usenet helper of \"%1\" not started: %2").arg(name, m_note); });
}

UsenetHelperFeed::~UsenetHelperFeed() = default;

std::uint64_t UsenetHelperFeed::unit() const
{
    return std::max<std::uint64_t>(m_part, 1);
}

void UsenetHelperFeed::allow(const std::vector<CandidateRange>& ranges)
{
    if (!m_note.isEmpty() || m_part == 0)
        return;
    std::set<int> parts;
    for (const auto& [from, to] : ranges) {
        if (from >= to)
            continue;
        // one more each side: the parts may be a little smaller than the first
        const int first = std::max(0, int(from / m_part) - 1);
        const int last = std::min(m_parts - 1, int((to - 1) / m_part) + 1);
        for (int p = first; p <= last; ++p)
            parts.insert(p);
    }
    m_grab->want(parts);
}

std::vector<CandidateRange> UsenetHelperFeed::ready()
{
    return m_grab->ranges();
}

QString UsenetHelperFeed::path() const
{
    return m_grab->path();
}

std::uint64_t UsenetHelperFeed::received() const
{
    return m_grab->bytes();
}

bool UsenetHelperFeed::alive() const
{
    // no server, or most articles gone from every server
    return m_note.isEmpty() && m_grab->missing() * 2 <= std::max(1, m_parts);
}

// ---------------------------------------------------------------------------
// hoster
// ---------------------------------------------------------------------------

namespace {

/// resolver tasks of helpers → their link's host
std::map<Ed3kResolver::TaskId, QString>& helperTasks()
{
    static std::map<Ed3kResolver::TaskId, QString> tasks;
    return tasks;
}

} // namespace

HosterHelperFeed::HosterHelperFeed(Ed3kResolver& resolver, const QStringList& links, Login login, std::uint64_t size,
                                   const QString& dir)
    : m_resolver(&resolver)
    , m_links(links)
    , m_login(std::move(login))
    , m_size(size)
    , m_dir(dir)
{
    connect(m_resolver, &Ed3kResolver::taskEvent, this, &HosterHelperFeed::onEvent);
    openNext();
}

HosterHelperFeed::~HosterHelperFeed()
{
    if (m_task != 0) {
        helperTasks().erase(m_task);
        if (m_resolver && !m_done)
            m_resolver->cancel(m_task);
    }
}

std::uint64_t HosterHelperFeed::unit() const
{
    return 256 * 1024;
}

void HosterHelperFeed::allow(const std::vector<CandidateRange>& ranges)
{
    Q_UNUSED(ranges)   // a link is read from its front
}

std::vector<CandidateRange> HosterHelperFeed::ready()
{
    if (m_path.isEmpty() || (m_muxed && !m_done))
        return {};
    const std::uint64_t to = std::min(m_done ? m_size : m_bytes, m_size);
    return to > 0 ? std::vector<CandidateRange>{{0, to}} : std::vector<CandidateRange>{};
}

QString HosterHelperFeed::path() const
{
    return m_path;
}

std::uint64_t HosterHelperFeed::received() const
{
    return m_bytes;
}

bool HosterHelperFeed::alive() const
{
    return !m_dead && m_resolver;
}

bool HosterHelperFeed::ownsTask(Ed3kResolver::TaskId task)
{
    return helperTasks().contains(task);
}

int HosterHelperFeed::opens(const std::function<bool(const QString& host)>& match)
{
    return int(std::ranges::count_if(helperTasks(), [&match](const auto& t) { return match(t.second); }));
}

void HosterHelperFeed::openNext()
{
    if (m_task != 0) {
        helperTasks().erase(m_task);
        m_task = 0;
    }
    m_path.clear();
    m_bytes = 0;
    m_muxed = false;
    if (!m_resolver || !m_resolver->available() || ++m_index >= m_links.size()) {
        m_dead = true;
        return;
    }
    const QString url = m_links.at(m_index);
    const QString host = QUrl(url).host().toLower();
    // one folder per open: what a failed one left is not read
    const QString dir = QDir(m_dir).filePath(QString::number(m_index));
    QDir().mkpath(dir);
    m_task = m_resolver->open(url, m_login ? m_login(host) : std::nullopt, dir, 0);
    if (m_task == 0) {
        openNext();
        return;
    }
    helperTasks()[m_task] = host;
}

void HosterHelperFeed::onEvent(Ed3kResolver::TaskId task, const ResolverEvent& ev)
{
    using K = ResolverEvent::Kind;
    if (task != m_task || m_task == 0)
        return;
    switch (ev.kind) {
    case K::Progress:
        if (!ev.path.isEmpty())
            m_path = ev.path;
        m_bytes = ev.bytes;
        m_muxed = ev.muxed;
        break;
    case K::Done:
        if (!ev.path.isEmpty())
            m_path = ev.path;
        if (ev.size != 0 && ev.size != m_size) {
            logEd3kDebug([&]() -> QString { return QStringLiteral("hoster helper: %1 is another file").arg(m_links.at(m_index)); });
            openNext();
            break;
        }
        m_bytes = m_size;
        m_done = true;
        helperTasks().erase(m_task);
        break;
    case K::Puzzle:
        // a helper never asks the user: no solver took it
        if (m_resolver)
            m_resolver->answerPuzzle(ev.puzzle, {});
        break;
    case K::Wait:
    case K::PuzzleEnd:
    case K::Status:
    case K::Login:
    case K::Code:
        break;
    default:
        // Failed, Gone, NeedsUser, Cancelled: the next link
        logEd3kDebug([&]() -> QString { return QStringLiteral("hoster helper: %1 failed (%2)").arg(m_links.at(m_index), ev.code); });
        openNext();
        break;
    }
}

// ---------------------------------------------------------------------------
// PackedHosterFeed
// ---------------------------------------------------------------------------

PackedHosterFeed::PackedHosterFeed(Ed3kResolver& resolver, std::vector<Volume> volumes, HosterHelperFeed::Login login,
                                   std::uint64_t size, const QString& entry, const QString& password, const QString& dir)
    : m_resolver(&resolver)
    , m_volumes(std::move(volumes))
    , m_login(std::move(login))
    , m_size(size)
    , m_entry(entry)
    , m_password(password)
    , m_dir(dir)
{
    m_timer = new QTimer(this);
    m_timer->setInterval(1000);
    connect(m_timer, &QTimer::timeout, this, &PackedHosterFeed::onTick);
    m_timer->start();
    next();
}

PackedHosterFeed::~PackedHosterFeed() = default;

std::uint64_t PackedHosterFeed::unit() const
{
    return std::max<std::uint64_t>(m_size, 1);   // only the whole file
}

void PackedHosterFeed::allow(const std::vector<CandidateRange>& ranges)
{
    Q_UNUSED(ranges)   // the volumes are read whole
}

std::vector<CandidateRange> PackedHosterFeed::ready()
{
    return m_ready ? std::vector<CandidateRange>{{0, m_size}} : std::vector<CandidateRange>{};
}

QString PackedHosterFeed::path() const
{
    return m_ready ? m_out : QString();
}

std::uint64_t PackedHosterFeed::received() const
{
    return m_doneBytes + (m_volume ? m_volume->received() : 0) + (m_ready ? 1 : 0);
}

bool PackedHosterFeed::alive() const
{
    return !m_dead && m_resolver;
}

QString PackedHosterFeed::unpack(const QStringList& volumes, const QString& entry, const QString& password, std::uint64_t size,
                                 const QString& out)
{
    QFile::remove(out);   // nothing of an earlier try is taken
    ArchiveReader reader;
    if (!password.isEmpty())
        reader.setPassphrase(password);
    if (!reader.open(volumes))
        return QStringLiteral("not an archive: %1").arg(reader.lastError());
    int pick = -1;
    int files = 0;
    int bySize = -1;
    for (int i = 0; i < reader.entryCount(); ++i) {
        if (reader.entryIsDir(i))
            continue;
        ++files;
        const QString name = reader.entryName(i);
        if (!entry.isEmpty() && (name == entry || name.section(QLatin1Char('/'), -1) == entry))
            pick = i;
        if (bySize < 0 && reader.entrySize(i) == size)
            bySize = i;
    }
    if (pick < 0)
        pick = bySize;
    if (pick < 0)
        return files == 0 ? QStringLiteral("the archive is empty") : QStringLiteral("no member of the file's size");
    if (!reader.extractEntry(pick, out))
        return QStringLiteral("unpacking failed: %1").arg(reader.lastError());
    if (std::uint64_t(QFileInfo(out).size()) != size) {
        QFile::remove(out);
        return QStringLiteral("the unpacked member has another size");
    }
    return {};
}

void PackedHosterFeed::next()
{
    if (m_volume) {
        m_doneBytes += m_volumes.at(std::size_t(m_paths.size())).size;
        m_paths << m_volume->path();
        // the helper is dropped, its file stays: its folder is below ours
        m_volume.reset();
    }
    if (std::size_t(m_paths.size()) >= m_volumes.size()) {
        startUnpack();
        return;
    }
    if (!m_resolver) {
        m_dead = true;
        return;
    }
    const Volume& v = m_volumes.at(std::size_t(m_paths.size()));
    const QString dir = QDir(m_dir).filePath(QStringLiteral("v%1").arg(m_paths.size()));
    m_volume = std::make_unique<HosterHelperFeed>(*m_resolver, v.links, m_login, v.size, dir);
    logEd3kDebug([&]() -> QString { return QStringLiteral("packed helper: volume %1 of %2 (%3)").arg(m_paths.size() + 1).arg(m_volumes.size()).arg(v.name); });
}

void PackedHosterFeed::onTick()
{
    if (m_dead || m_ready || m_unpacking)
        return;
    if (!m_volume)
        return;
    if (!m_volume->alive()) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("packed helper: no link of volume %1 delivered").arg(m_paths.size() + 1); });
        m_volume.reset();
        m_dead = true;
        return;
    }
    const auto r = m_volume->ready();
    const std::uint64_t want = m_volumes.at(std::size_t(m_paths.size())).size;
    if (!r.empty() && r.front().first == 0 && r.front().second >= want && !m_volume->path().isEmpty())
        next();
}

void PackedHosterFeed::startUnpack()
{
    m_unpacking = true;
    m_out = QDir(m_dir).filePath(QStringLiteral("file"));
    auto error = std::make_shared<QString>();
    QThread* t = QThread::create([volumes = m_paths, entry = m_entry, password = m_password, size = m_size, out = m_out, error] {
        *error = unpack(volumes, entry, password, size, out);
    });
    connect(t, &QThread::finished, t, &QObject::deleteLater);
    connect(t, &QThread::finished, this, [this, error] {
        m_unpacking = false;
        if (!error->isEmpty()) {
            logEd3kDebug([&]() -> QString { return QStringLiteral("packed helper: %1").arg(*error); });
            m_dead = true;
            return;
        }
        // the volumes are spent
        for (const QString& p : std::as_const(m_paths))
            QFile::remove(p);
        m_ready = true;
    });
    t->start();
}

} // namespace eMule::ed3k
