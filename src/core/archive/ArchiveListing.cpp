#include "pch.h"
/// @file ArchiveListing.cpp
/// @brief What an archive on disk holds — see ArchiveListing.h.

#include "archive/ArchiveListing.h"

#include "archive/ArchiveReader.h"

#include <QCborArray>
#include <QDeadlineTimer>
#include <QFile>
#include <QIODevice>

#include <algorithm>

namespace eMule {

namespace {

[[nodiscard]] ArchiveGaps gapsOf(const QList<qint64>& pairs)
{
    ArchiveGaps gaps;
    for (qsizetype i = 0; i + 1 < pairs.size(); i += 2)
        gaps.append({pairs.at(i), pairs.at(i + 1)});
    return gaps;
}

[[nodiscard]] QCborArray cborPairs(const QList<qint64>& pairs)
{
    QCborArray out;
    for (const qint64 v : pairs)
        out.append(v);
    return out;
}

[[nodiscard]] QList<qint64> pairsOf(const QCborValue& value)
{
    QList<qint64> out;
    for (const QCborValue& v : value.toArray())
        out.append(v.toInteger());
    return out;
}

/// of a compressed stream: what to fetch next, and enough to tell there is no tar in it
constexpr qint64 kStreamStep = 1024 * 1024;

/// Reads until @p deadline
class TimedDevice : public QIODevice {
public:
    TimedDevice(QIODevice& device, const QDeadlineTimer& deadline)
        : m_device(device), m_deadline(deadline)
    {
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
    }
    [[nodiscard]] qint64 size() const override { return m_device.size(); }
    [[nodiscard]] bool stopped() const { return m_stopped; }

protected:
    qint64 readData(char* data, qint64 maxSize) override
    {
        m_stopped = m_stopped || m_deadline.hasExpired();
        if (m_stopped || !m_device.seek(pos()))
            return -1;
        return m_device.read(data, maxSize);
    }
    qint64 writeData(const char*, qint64) override { return -1; }

private:
    QIODevice& m_device;
    QDeadlineTimer m_deadline;
    bool m_stopped = false;
};

/// One file cut in pieces, read as a whole; what is not on disk reads as zeros.
class JoinedDevice : public QIODevice {
public:
    explicit JoinedDevice(const QList<ArchiveVolume>& volumes)
        : m_volumes(volumes)
    {
        for (const auto& v : m_volumes) {
            m_starts.append(m_size);
            m_size += v.size;
        }
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
    }
    [[nodiscard]] qint64 size() const override { return m_size; }

protected:
    qint64 readData(char* data, qint64 maxSize) override
    {
        qint64 done = 0;
        while (done < maxSize && pos() + done < m_size) {
            const qint64 at = pos() + done;
            const qsizetype v = std::upper_bound(m_starts.cbegin(), m_starts.cend(), at) - m_starts.cbegin() - 1;
            const qint64 offset = at - m_starts.at(v);
            const qint64 want = std::min(maxSize - done, m_volumes.at(v).size - offset);
            if (want <= 0)
                break;
            if (v != m_current) {
                m_file.close();
                m_file.setFileName(m_volumes.at(v).path);
                m_current = v;
                if (!m_volumes.at(v).path.isEmpty())
                    (void)m_file.open(QIODevice::ReadOnly);
            }
            qint64 got = 0;
            if (m_file.isOpen() && m_file.seek(offset))
                got = std::max<qint64>(0, m_file.read(data + done, want));
            std::fill(data + done + got, data + done + want, '\0');
            done += want;
        }
        return done;
    }
    qint64 writeData(const char*, qint64) override { return -1; }

private:
    QList<ArchiveVolume> m_volumes;
    QList<qint64> m_starts;
    qint64 m_size = 0;
    QFile m_file;
    qsizetype m_current = -1;
};

[[nodiscard]] ArchiveListing::Row rowOf(const ArchiveScanEntry& e)
{
    ArchiveListing::Row row;
    row.name = e.name;
    row.directory = e.directory;
    row.size = e.size;
    if (e.hasCrc && !e.directory)
        row.crc = QStringLiteral("%1").arg(e.crc, 8, 16, QLatin1Char('0')).toUpper();
    row.attributes = e.attributes();
    row.modified = e.modified;
    row.comment = e.comment;
    row.complete = e.complete;
    return row;
}

[[nodiscard]] QStringList marksOf(const ArchiveScanResult& scan)
{
    const QString line = scan.type == ArchiveScanType::Iso
        ? scan.imageInfoLine(ArchiveListing::kBootable)
        : scan.infoLine(ArchiveListing::kPassword, ArchiveListing::kComment);
    return line.split(u',', Qt::SkipEmptyParts);
}

/// Is a byte of [from, to] missing?
[[nodiscard]] bool missingIn(const ArchiveGaps& gaps, qint64 from, qint64 to)
{
    return from <= to && std::any_of(gaps.cbegin(), gaps.cend(), [&](const auto& gap) {
        return gap.first <= to && gap.second >= from;
    });
}

/// libarchive's formats: the start and the end
[[nodiscard]] ArchiveGaps wantedOfOther(qint64 size, const ArchiveGaps& gaps)
{
    constexpr qint64 kHead = 64 * 1024;
    constexpr qint64 kTail = 1024 * 1024;
    ArchiveGaps wanted;
    if (missingIn(gaps, 0, std::min(kHead, size) - 1))
        wanted.append({0, std::min(kHead, size) - 1});
    const qint64 from = std::max<qint64>(0, size - kTail);
    if (missingIn(gaps, from, size - 1))
        wanted.append({from, size - 1});
    return wanted;
}

[[nodiscard]] ArchiveListing listDevice(QIODevice& plain, qint64 size, const QString& name, const ArchiveGaps& gaps,
                                         int maxMs)
{
    using Status = ArchiveListing::Status;
    using Scan = ArchiveScanResult::Status;
    TimedDevice device(plain, maxMs > 0 ? QDeadlineTimer(maxMs) : QDeadlineTimer(QDeadlineTimer::Forever));
    ArchiveListing out;
    // ZIP, RAR, ACE, 7z, tar and ISO from their own headers: that is where the CRC, the comments
    // and the position of each entry's data are — and it works on a file with holes.
    const ArchiveScanResult scan = scanArchive(device, size, gaps);
    out.wanted = scan.wanted;
    if (scan.type != ArchiveScanType::Unknown) {
        const bool image = scan.type == ArchiveScanType::Iso;
        out.typeName = scan.type == ArchiveScanType::Zip ? QStringLiteral("ZIP")
                     : scan.type == ArchiveScanType::Ace ? QStringLiteral("ACE")
                     : scan.type == ArchiveScanType::SevenZip ? QStringLiteral("7-Zip")
                     : scan.type == ArchiveScanType::Tar ? QStringLiteral("TAR")
                     : image ? QStringLiteral("ISO") : QStringLiteral("RAR");
        out.hasCrcAndComment = !image && scan.type != ArchiveScanType::Tar;
        out.fileCount = scan.fileCount();
        out.marks = marksOf(scan);
        for (const ArchiveScanEntry& e : scan.entries)
            out.rows.append(rowOf(e));
        switch (scan.status) {
        case Scan::Ok:                out.status = Status::Scanned; break;
        case Scan::ListIncomplete:    out.status = Status::Incomplete; break;
        case Scan::HeadersEncrypted:  out.status = Status::HeadersEncrypted; break;
        case Scan::InsufficientData:  out.status = Status::InsufficientData; break;
        case Scan::NoTableOfContents: out.status = Status::NoContents; break;
        }
        out.needsData = !gaps.isEmpty()
            && (out.status == Status::NoContents || scan.status == Scan::InsufficientData
                || (out.rows.isEmpty() && scan.status == Scan::ListIncomplete));
        return out;
    }
    if (scan.status == Scan::InsufficientData) {
        out.status = Status::InsufficientData;
        out.needsData = !gaps.isEmpty();
        return out;
    }

    // Everything else (.tgz, CAB, UDF, ...) through libarchive, which knows neither CRC
    // nor comments. Of a compressed tar it gets what is here up to the first hole.
    const bool stream = isCompressedStream(device.seek(0) ? device.read(8) : QByteArray());
    qint64 limit = -1;
    if (stream && !gaps.isEmpty())
        limit = std::min_element(gaps.cbegin(), gaps.cend())->first;
    ArchiveGaps next;   // more of a stream
    if (limit >= 0 && limit < size)
        next.append({limit, std::min(limit + kStreamStep, size) - 1});
    ArchiveReader reader;
    const bool opened = reader.open(device, name, limit);
    if (!opened && reader.entryCount() == 0) {
        out.status = reader.encryptionBlocked() ? Status::HeadersEncrypted
                   : device.stopped() ? Status::Incomplete : Status::NoContents;
        if (reader.encryptionBlocked())
            out.marks << ArchiveListing::kPassword;
        out.needsData = out.status == Status::NoContents && !gaps.isEmpty();
        // enough of it unpacked and no tar in there: a lone .gz
        if (stream && limit >= kStreamStep)
            out.needsData = false;
        if (out.needsData)
            out.wanted = stream ? next : wantedOfOther(size, gaps);
        else
            out.wanted.clear();
        return out;
    }
    out.wanted = opened ? ArchiveGaps() : next;
    out.typeName = reader.formatName();
    for (int i = 0; i < reader.entryCount(); ++i) {
        if (reader.entryName(i) == QLatin1String(".") || reader.entryName(i) == QLatin1String("./"))
            continue;   // the root directory lists itself
        ArchiveListing::Row row;
        row.name = reader.entryName(i);
        row.directory = reader.entryIsDir(i);
        row.size = reader.entrySize(i);
        row.complete = reader.entryComplete(i);
        QStringList marks;
        if (row.directory)
            marks << QStringLiteral("D");
        if (!row.complete)
            marks << QStringLiteral("M");
        row.attributes = marks.join(u',');
        row.modified = reader.entryMtime(i);
        out.rows.append(row);
        out.fileCount += !row.directory;
    }
    if (reader.hasEncryptedEntries())
        out.marks << ArchiveListing::kPassword;
    out.status = opened && gaps.isEmpty() && !device.stopped() ? Status::Scanned : Status::Incomplete;
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// ArchiveSource
// ---------------------------------------------------------------------------

QCborMap ArchiveSource::toCbor() const
{
    QCborMap out{{QStringLiteral("index"), index},
                 {QStringLiteral("name"), name},
                 {QStringLiteral("size"), size},
                 {QStringLiteral("joined"), joined},
                 {QStringLiteral("complete"), complete},
                 {QStringLiteral("listed"), listed},
                 {QStringLiteral("waiting"), waiting},
                 {QStringLiteral("skipped"), skipped},
                 {QStringLiteral("canRecover"), canRecover}};
    if (single) {
        const ArchiveVolume file = volumes.value(0);
        out.insert(QStringLiteral("path"), file.path);
        out.insert(QStringLiteral("gaps"), cborPairs(file.gapPairs));
        return out;
    }
    QCborArray list;
    for (const ArchiveVolume& v : volumes)
        list.append(QCborMap{{QStringLiteral("path"), v.path},
                             {QStringLiteral("size"), v.size},
                             {QStringLiteral("gaps"), cborPairs(v.gapPairs)}});
    out.insert(QStringLiteral("volumes"), list);
    return out;
}

ArchiveSource ArchiveSource::fromCbor(const QCborMap& map)
{
    ArchiveSource s;
    s.index = int(map.value(QStringLiteral("index")).toInteger());
    s.name = map.value(QStringLiteral("name")).toString();
    s.size = map.value(QStringLiteral("size")).toInteger();
    s.joined = map.value(QStringLiteral("joined")).toBool();
    s.complete = map.value(QStringLiteral("complete")).toBool();
    s.listed = map.value(QStringLiteral("listed")).toBool();
    s.waiting = map.value(QStringLiteral("waiting")).toBool();
    s.skipped = map.value(QStringLiteral("skipped")).toBool();
    s.canRecover = map.value(QStringLiteral("canRecover")).toBool();
    const QCborArray list = map.value(QStringLiteral("volumes")).toArray();
    s.single = list.isEmpty();
    if (s.single)
        s.volumes = {ArchiveVolume{map.value(QStringLiteral("path")).toString(), s.size,
                                   pairsOf(map.value(QStringLiteral("gaps")))}};
    for (const QCborValue& v : list) {
        const QCborMap m = v.toMap();
        s.volumes.append(ArchiveVolume{m.value(QStringLiteral("path")).toString(), m.value(QStringLiteral("size")).toInteger(),
                                       pairsOf(m.value(QStringLiteral("gaps")))});
    }
    return s;
}

// ---------------------------------------------------------------------------
// ArchiveListing
// ---------------------------------------------------------------------------

QCborMap ArchiveListing::toCbor() const
{
    QCborArray list;
    qsizetype chars = 0;
    bool cut = false;
    for (const Row& r : rows) {
        chars += r.name.size() + r.comment.size();
        if (list.size() >= kMaxRows || chars > kMaxChars) {
            cut = true;
            break;
        }
        list.append(QCborArray{r.name, r.directory, qint64(r.size), r.crc, r.attributes,
                               r.modified.isValid() ? QCborValue(r.modified.toMSecsSinceEpoch()) : QCborValue(nullptr),
                               r.comment, r.complete});
    }
    QList<qint64> wantedPairs;
    for (const auto& [from, to] : wanted)
        wantedPairs << from << to;
    return QCborMap{{QStringLiteral("rows"), list},
                    {QStringLiteral("typeName"), typeName},
                    {QStringLiteral("status"), int(cut && status == Status::Scanned ? Status::Incomplete : status)},
                    {QStringLiteral("marks"), QCborArray::fromStringList(marks)},
                    {QStringLiteral("fileCount"), fileCount},
                    {QStringLiteral("hasCrcAndComment"), hasCrcAndComment},
                    {QStringLiteral("needsData"), needsData},
                    {QStringLiteral("gone"), gone},
                    {QStringLiteral("wanted"), cborPairs(wantedPairs)}};
}

ArchiveListing ArchiveListing::fromCbor(const QCborMap& map)
{
    ArchiveListing out;
    for (const QCborValue& v : map.value(QStringLiteral("rows")).toArray()) {
        const QCborArray a = v.toArray();
        Row r;
        r.name = a.at(0).toString();
        r.directory = a.at(1).toBool();
        r.size = quint64(a.at(2).toInteger());
        r.crc = a.at(3).toString();
        r.attributes = a.at(4).toString();
        if (a.at(5).isInteger())
            r.modified = QDateTime::fromMSecsSinceEpoch(a.at(5).toInteger());
        r.comment = a.at(6).toString();
        r.complete = a.at(7).toBool();
        out.rows.append(r);
    }
    out.typeName = map.value(QStringLiteral("typeName")).toString();
    const qint64 status = map.value(QStringLiteral("status")).toInteger();
    out.status = status >= 0 && status <= qint64(Status::NoContents) ? Status(status) : Status::Unknown;
    for (const QCborValue& v : map.value(QStringLiteral("marks")).toArray())
        out.marks << v.toString();
    out.fileCount = int(map.value(QStringLiteral("fileCount")).toInteger());
    out.hasCrcAndComment = map.value(QStringLiteral("hasCrcAndComment")).toBool();
    out.needsData = map.value(QStringLiteral("needsData")).toBool();
    out.gone = map.value(QStringLiteral("gone")).toBool();
    out.wanted = gapsOf(pairsOf(map.value(QStringLiteral("wanted"))));
    return out;
}

ArchiveListing listArchive(const ArchiveSource& source, int maxMs)
{
    if (source.single)
        return listArchiveFile(source.volumes.value(0), maxMs);
    return listArchiveVolumes(source.volumes, source.joined, source.listed, maxMs);
}

ArchiveListing listArchiveFile(const ArchiveVolume& volume, int maxMs)
{
    QFile file(volume.path);
    if (volume.path.isEmpty() || !file.open(QIODevice::ReadOnly)) {
        ArchiveListing out;
        out.status = ArchiveListing::Status::NoContents;
        out.needsData = !volume.gapPairs.isEmpty();
        return out;
    }
    // a .part is only as long as what was written
    const qint64 size = volume.gapPairs.isEmpty() ? file.size() : std::max(volume.size, file.size());
    return listDevice(file, size, volume.path, gapsOf(volume.gapPairs), maxMs);
}

ArchiveListing listArchiveVolumes(const QList<ArchiveVolume>& volumes, bool joined, bool listed, int maxMs)
{
    using Status = ArchiveListing::Status;
    if (volumes.isEmpty())
        return {};
    if (joined) {
        JoinedDevice device(volumes);
        ArchiveGaps gaps;
        qint64 start = 0;
        for (const ArchiveVolume& v : volumes) {
            if (v.path.isEmpty()) {
                if (v.size > 0)
                    gaps.append({start, start + v.size - 1});
            } else {
                for (const auto& [from, to] : gapsOf(v.gapPairs))
                    gaps.append({start + from, start + to});
            }
            start += v.size;
        }
        // an end of unknown size is missing too
        if (volumes.last().size <= 0)
            gaps.append({start, start});
        ArchiveListing out = listDevice(device, device.size(), volumes.first().path, gaps, maxMs);
        out.wanted.clear();
        return out;
    }

    // RAR volumes: each has its own headers; a file that goes on in the next one is one row
    const QDeadlineTimer deadline = maxMs > 0 ? QDeadlineTimer(maxMs) : QDeadlineTimer(QDeadlineTimer::Forever);
    ArchiveListing out;
    QList<ArchiveScanEntry> entries;
    ArchiveScanResult marks;
    qsizetype open = -1;   // the entry that goes on in the next volume
    bool partial = false;
    bool anyRar = false;
    bool encrypted = false;
    for (const ArchiveVolume& v : volumes) {
        QFile file(v.path);
        ArchiveScanResult scan;
        if (!deadline.hasExpired() && !v.path.isEmpty() && file.open(QIODevice::ReadOnly))
            scan = scanArchive(file, v.size > 0 ? v.size : file.size(), gapsOf(v.gapPairs));
        encrypted = encrypted || scan.status == ArchiveScanResult::Status::HeadersEncrypted;
        partial = partial || scan.status != ArchiveScanResult::Status::Ok;
        if (scan.type != ArchiveScanType::Rar) {
            if (open >= 0)
                entries[open].complete = false;
            continue;
        }
        anyRar = true;
        marks.passwordProtected = marks.passwordProtected || scan.passwordProtected;
        marks.solid = marks.solid || scan.solid;
        marks.locked = marks.locked || scan.locked;
        marks.recoveryRecord = marks.recoveryRecord || scan.recoveryRecord;
        marks.hasComment = marks.hasComment || scan.hasComment;
        if (open >= 0 && (scan.entries.isEmpty() || !scan.entries.first().fromPrevVolume))
            entries[open].complete = false;   // its rest is not here
        for (ArchiveScanEntry e : std::as_const(scan.entries)) {
            const bool toNext = e.toNextVolume;
            if (e.fromPrevVolume && open >= 0 && entries.at(open).name == e.name) {
                ArchiveScanEntry& first = entries[open];
                first.complete = first.complete && e.complete;
                if (!toNext) {   // the last part has the whole file's CRC
                    first.crc = e.crc;
                    first.hasCrc = e.hasCrc;
                }
            } else {
                if (e.fromPrevVolume)
                    e.complete = false;   // it started in a volume that is not here
                e.fromPrevVolume = e.toNextVolume = false;
                entries.append(e);
                open = entries.size() - 1;
            }
            if (!toNext)
                open = -1;
        }
    }
    if (open >= 0)
        entries[open].complete = false;

    marks.entries = entries;
    marks.type = ArchiveScanType::Rar;
    if (anyRar) {
        out.typeName = QStringLiteral("RAR");
        out.hasCrcAndComment = true;
        out.fileCount = marks.fileCount();
        out.marks = marksOf(marks);
        for (const ArchiveScanEntry& e : std::as_const(entries))
            out.rows.append(rowOf(e));
    }
    if (entries.isEmpty() && encrypted)
        out.status = Status::HeadersEncrypted;
    else if (entries.isEmpty() && !anyRar)
        out.status = Status::InsufficientData;
    else
        out.status = partial && !listed ? Status::Incomplete : Status::Scanned;
    out.needsData = entries.isEmpty() && !encrypted && partial;
    return out;
}

} // namespace eMule
