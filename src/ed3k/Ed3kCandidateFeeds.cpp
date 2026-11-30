/// @file Ed3kCandidateFeeds.cpp
/// @brief Hidden downloads of other networks for Ed3kCandidates — implementation.

#include "Ed3kCandidateFeeds.h"

#include "Ed3kCandidates.h"

#include "files/PartFile.h"
#include "transfer/DownloadQueue.h"
#include "utils/Log.h"
#include "utils/Opcodes.h"

#ifdef EMULE_HAVE_BITTORRENT
#include "BtSession.h"
#endif

#include <QDir>
#include <QFileInfo>
#include <QPointer>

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

BtCandidateFeed::BtCandidateFeed(bt::BtSession& bt, const Fetch& fetch, std::uint64_t size, const QString& name, const QString& dir)
    : m_bt(&bt)
    , m_name(name)
    , m_dir(dir)
    , m_size(size)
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
                                                : m_bt->addCandidate(torrent, m_dir);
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
    for (const auto& f : layout->files)
        if (!f.pad && std::uint64_t(f.size) == m_size && candidateNameMatches(QFileInfo(f.path).fileName(), m_name)) {
            hit = &f;
            break;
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

} // namespace eMule::ed3k
