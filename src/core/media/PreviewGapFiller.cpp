#include "pch.h"
/// @file PreviewGapFiller.cpp
/// @brief Reads an unfinished media file with its holes made passable for a player.

#include "media/PreviewGapFiller.h"
#include "utils/PathUtils.h"

#include <QScopeGuard>

#include <algorithm>
#include <cstring>

namespace eMule {

namespace {

constexpr quint32 kEbml = 0x1A45DFA3;
constexpr quint32 kSegment = 0x18538067;
constexpr quint32 kSeekHead = 0x114D9B74;
constexpr quint32 kSeek = 0x4DBB;
constexpr quint32 kSeekId = 0x53AB;
constexpr quint32 kSeekPosition = 0x53AC;
constexpr quint32 kCues = 0x1C53BB6B;
constexpr quint32 kCuePoint = 0xBB;
constexpr quint32 kCueTime = 0xB3;
constexpr quint32 kCueTrackPositions = 0xB7;
constexpr quint32 kCueTrack = 0xF7;
constexpr quint32 kCueClusterPosition = 0xF1;
constexpr quint32 kCluster = 0x1F43B675;
constexpr quint32 kTimestamp = 0xE7;
constexpr quint32 kSimpleBlock = 0xA3;
constexpr quint32 kVoid = 0xEC;

constexpr qint64 kCacheBytes = 64 * 1024;
constexpr qint64 kScanBytes = 16 * 1024 * 1024;   ///< looked through for a cluster without cues
constexpr qint64 kLongVoid = 9;                   ///< id + 8 byte size

QByteArray bigEndian(quint64 v, int bytes)
{
    QByteArray out(bytes, '\0');
    for (int i = bytes - 1; i >= 0; --i, v >>= 8)
        out[i] = static_cast<char>(v & 0xFF);
    return out;
}

QByteArray longSize(qint64 v)
{
    return bigEndian(static_cast<quint64>(v) | (quint64(1) << 56), 8);
}

} // namespace

PreviewGapFiller::PreviewGapFiller(QString path, qint64 size, QList<qint64> gaps)
    : m_path(std::move(path)), m_size(size), m_gaps(std::move(gaps))
{
}

QByteArray PreviewGapFiller::read(qint64 at, qint64 want)
{
    m_file.setFileName(m_path);
    if (!openReadShared(m_file))
        return {};
    const auto close = qScopeGuard([this] { m_file.close(); });   // a moved .part can still go

    QByteArray out = raw(at, want);
    // a part file not grown to its full size yet: the rest is a hole
    const qint64 full = std::min(want, m_size - at);
    if (out.size() < full && !held(at + out.size(), at + full))
        out.append(QByteArray(full - out.size(), '\0'));
    const qint64 end = at + out.size();
    for (qsizetype i = 0; i + 1 < m_gaps.size(); i += 2) {
        const qint64 from = m_gaps[i];
        const qint64 to = std::min(m_gaps[i + 1] + 1, m_size);
        if (to <= at)
            continue;
        if (from >= end)
            break;
        const qint64 a = std::max(from, at);
        const qint64 b = std::min(to, end);
        std::memset(out.data() + (a - at), 0, static_cast<size_t>(b - a));
        if (!m_mapped)
            mapMatroska();
        if (m_segment >= 0 && m_patched.insert(from).second)
            patchGap(from, to);
    }
    // from the last patch that starts before; they do not overlap
    auto it = m_patches.lower_bound(at);
    if (it != m_patches.begin())
        --it;
    for (; it != m_patches.end() && it->first < end; ++it) {
        const qint64 a = std::max(it->first, at);
        const qint64 b = std::min(it->first + it->second.size(), end);
        if (a < b)
            std::memcpy(out.data() + (a - at), it->second.constData() + (a - it->first), static_cast<size_t>(b - a));
    }
    return out;
}

// --- private ---------------------------------------------------------------

QByteArray PreviewGapFiller::raw(qint64 at, qint64 want)
{
    if (at < 0 || want <= 0 || at >= m_size || !m_file.seek(at))
        return {};
    return m_file.read(std::min(want, m_size - at));
}

QByteArray PreviewGapFiller::cached(qint64 at, qint64 want)
{
    if (m_cacheAt < 0 || at < m_cacheAt || at + want > m_cacheAt + m_cache.size()) {
        m_cache = raw(at, std::max(want, kCacheBytes));
        m_cacheAt = at;
    }
    return m_cache.mid(at - m_cacheAt, want);
}

bool PreviewGapFiller::held(qint64 from, qint64 to) const
{
    for (qsizetype i = 0; i + 1 < m_gaps.size(); i += 2)
        if (m_gaps[i] < to && m_gaps[i + 1] >= from)
            return false;
    return true;
}

bool PreviewGapFiller::element(qint64 at, Element& out)
{
    const QByteArray head = cached(at, 12);
    if (head.size() < 2)
        return false;
    const auto byte = [&](int i) { return static_cast<quint8>(head[i]); };
    int idLen = 1;
    while (idLen <= 4 && !(byte(0) & (0x80 >> (idLen - 1))))
        ++idLen;
    if (idLen > 4 || head.size() <= idLen)
        return false;
    out.id = 0;
    for (int i = 0; i < idLen; ++i)
        out.id = (out.id << 8) | byte(i);
    int sizeLen = 1;
    while (sizeLen <= 8 && !(byte(idLen) & (0x80 >> (sizeLen - 1))))
        ++sizeLen;
    if (sizeLen > 8 || head.size() < idLen + sizeLen || !held(at, at + idLen + sizeLen))
        return false;
    quint64 size = byte(idLen) & (0xFF >> sizeLen);
    for (int i = 1; i < sizeLen; ++i)
        size = (size << 8) | byte(idLen + i);
    out.data = at + idLen + sizeLen;
    if (size == (quint64(1) << (7 * sizeLen)) - 1) {
        out.end = -1;
        return true;
    }
    if (size > static_cast<quint64>(m_size - std::min(out.data, m_size)))
        return false;
    out.end = out.data + static_cast<qint64>(size);
    return true;
}

quint64 PreviewGapFiller::number(const Element& e)
{
    if (e.end - e.data > 8)
        return 0;
    quint64 v = 0;
    for (const char c : cached(e.data, e.end - e.data))
        v = (v << 8) | static_cast<quint8>(c);
    return v;
}

void PreviewGapFiller::mapMatroska()
{
    m_mapped = true;
    Element e;
    if (!element(0, e) || e.id != kEbml || e.end < 0)
        return;
    if (!element(e.end, e) || e.id != kSegment)
        return;
    m_segment = e.data;

    Element cues;
    // what stands before the first cluster
    for (qint64 at = m_segment; element(at, e) && e.id != kCluster && e.end > at; at = e.end) {
        if (e.id == kSeekHead)
            readSeekHead(e);
        else if (e.id == kCues)
            cues = e;
    }
    // a second seek head, named by the first
    const auto named = m_others;
    for (const auto& [at, id] : named) {
        if (id == kSeekHead && element(at, e) && e.id == kSeekHead)
            readSeekHead(e);
        else if (id == kCues && !cues.id && element(at, e) && e.id == kCues)
            cues = e;
    }
    if (cues.id && cues.end > 0)
        readCues(cues);
}

void PreviewGapFiller::readSeekHead(const Element& head)
{
    if (head.end < 0 || !held(head.data, head.end))
        return;
    Element seek;
    for (qint64 at = head.data; at < head.end && element(at, seek) && seek.end > at; at = seek.end) {
        if (seek.id != kSeek)
            continue;
        quint32 id = 0;
        qint64 pos = -1;
        Element e;
        for (qint64 in = seek.data; in < seek.end && element(in, e) && e.end > in; in = e.end) {
            if (e.id == kSeekId)
                id = static_cast<quint32>(number(e));
            else if (e.id == kSeekPosition)
                pos = m_segment + static_cast<qint64>(number(e));
        }
        if (id && id != kCluster && pos >= m_segment && pos < m_size)
            m_others.emplace(pos, id);
    }
}

void PreviewGapFiller::readCues(const Element& cues)
{
    if (!held(cues.data, cues.end))
        return;
    Element point;
    for (qint64 at = cues.data; at < cues.end && element(at, point) && point.end > at; at = point.end) {
        if (point.id != kCuePoint)
            continue;
        quint64 time = 0;
        Element e;
        for (qint64 in = point.data; in < point.end && element(in, e) && e.end > in; in = e.end) {
            if (e.id == kCueTime)
                time = number(e);
            if (e.id != kCueTrackPositions)
                continue;
            Element c;
            qint64 pos = -1;
            quint64 track = 0;
            for (qint64 deep = e.data; deep < e.end && element(deep, c) && c.end > deep; deep = c.end) {
                if (c.id == kCueTrack)
                    track = number(c);
                else if (c.id == kCueClusterPosition)
                    pos = m_segment + static_cast<qint64>(number(c));
            }
            if (pos >= m_segment && pos < m_size)
                m_clusters.emplace(pos, Cue{time, static_cast<quint8>(track < 127 ? track : 0)});
        }
    }
}

/// First cluster in the held bytes [from, to); -1: none
qint64 PreviewGapFiller::findCluster(qint64 from, qint64 to)
{
    static const QByteArray id = bigEndian(kCluster, 4);
    to = std::min({to, from + kScanBytes, m_size});
    for (qsizetype i = 0; i + 1 < m_gaps.size(); i += 2)
        if (m_gaps[i + 1] >= from)
            to = std::min(to, m_gaps[i]);
    if (to <= from)
        return -1;
    const QByteArray data = raw(from, to - from);
    for (qsizetype i = data.indexOf(id); i >= 0; i = data.indexOf(id, i + 1)) {
        Element cluster;
        Element first;
        if (element(from + i, cluster) && element(cluster.data, first)
            && (first.id == kTimestamp || first.id == 0xBF || first.id == kVoid))   // 0xBF: CRC-32
            return from + i;
    }
    return -1;
}

/// The next place after @p after where an element is known to start and its bytes are held;
/// the end of the file without one
qint64 PreviewGapFiller::nextHeld(qint64 after)
{
    const auto firstHeld = [&](const auto& places) {
        for (auto p = places.upper_bound(after); p != places.end(); ++p)
            if (held(p->first, p->first + 12))
                return p->first;
        return m_size;
    };
    const qint64 next = std::min(firstHeld(m_clusters), firstHeld(m_others));
    if (!m_clusters.empty())
        return next;
    // no cues: the first cluster of a held run behind
    for (qsizetype i = 0; i + 1 < m_gaps.size(); i += 2) {
        const qint64 run = m_gaps[i + 1] + 1;
        if (run <= after)
            continue;
        if (run >= next)
            break;
        if (const qint64 c = findCluster(run, next); c >= 0)
            return c;
    }
    return next;
}

void PreviewGapFiller::patchGap(qint64 from, qint64 to)
{
    for (auto c = m_clusters.lower_bound(from); c != m_clusters.end() && c->first < to; ++c)
        putCluster(c->first, c->second, to);
    for (auto o = m_others.lower_bound(from); o != m_others.end() && o->first < to; ++o)
        putVoid(o->first, nextHeld(o->first), to);
    if (!m_clusters.contains(from) && !m_others.contains(from))
        patchCutOff(from, to);
}

/// The block and cluster the hole cuts off: their rest stays, then on to the next known place
void PreviewGapFiller::patchCutOff(qint64 from, qint64 to)
{
    qint64 runStart = 0;
    for (qsizetype i = 0; i + 1 < m_gaps.size() && m_gaps[i] < from; i += 2)
        runStart = m_gaps[i + 1] + 1;
    qint64 at = -1;
    if (auto c = m_clusters.upper_bound(from); c != m_clusters.begin() && (--c)->first >= runStart)
        at = c->first;
    else
        at = findCluster(runStart, from);

    Element e;
    quint64 time = 0;
    while (at >= 0 && at < from) {
        if (!element(at, e))
            return;
        if (e.end >= 0 && e.end < from) {
            at = e.end;
            continue;
        }
        if (e.id != kCluster)
            return;
        const qint64 clusterEnd = e.end;
        qint64 in = e.data;
        bool nextCluster = false;
        while (in < from) {
            Element child;
            if (!element(in, child))
                return;
            if (clusterEnd < 0 && child.id == kCluster) {
                nextCluster = true;
                break;
            }
            if (child.end < 0)
                return;
            if (child.id == kTimestamp)
                time = number(child);
            in = child.end;
        }
        if (nextCluster) {
            at = in;
            continue;
        }
        if (clusterEnd < 0) {
            putVoid(in, nextHeld(in), to);
            return;
        }
        putVoid(in, clusterEnd, to);
        at = clusterEnd;
    }
    // between two clusters
    if (at >= from && !m_clusters.contains(at) && !m_others.contains(at))
        putCluster(at, Cue{time + 1}, to);
}

/// A cluster up to the next held one: its time, for a cue an empty key frame (VLC walks back
/// cue by cue, a request each, until it meets one), and nothing else
void PreviewGapFiller::putCluster(qint64 at, Cue cue, qint64 gapEnd)
{
    QByteArray in = bigEndian(kTimestamp, 1) + char(0x88) + bigEndian(cue.time, 8);
    if (cue.track > 0) {
        in += bigEndian(kSimpleBlock, 1) + char(0x88) + bigEndian(0x80 | cue.track, 1)
            + bigEndian(0, 2) + char(0x80) + QByteArray(4, '\0');   // time offset 0, key frame
    }
    const qint64 end = nextHeld(at);
    const qint64 head = 12 + in.size() + kLongVoid;
    if (at + head > std::min(end, gapEnd))
        return;
    m_patches.emplace(at, bigEndian(kCluster, 4) + longSize(end - at - 12) + in
                              + bigEndian(kVoid, 1) + longSize(end - at - head));
}

void PreviewGapFiller::putVoid(qint64 at, qint64 end, qint64 gapEnd)
{
    const qint64 length = end - at;
    const bool isLong = length >= kLongVoid;
    if (length < 2 || at + (isLong ? kLongVoid : 2) > gapEnd)
        return;
    m_patches.emplace(at, bigEndian(kVoid, 1)
                              + (isLong ? longSize(length - kLongVoid) : bigEndian(0x80 | quint64(length - 2), 1)));
}

} // namespace eMule
