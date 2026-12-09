#include "queue/UsenetQueueItem.h"

#include "prefs/Preferences.h"
#include "utils/OtherFunctions.h"

#include <QDir>
#include <QObject>
#include <QRegularExpression>

#include <algorithm>

namespace eMule::usenet {

QString sanitizeName(const QString& raw)
{
    QString out;
    out.reserve(raw.size());
    for (const QChar c : raw) {
        if (c == QLatin1Char('/') || c == QLatin1Char('\\') || c == QLatin1Char(':')
            || c == QLatin1Char('*') || c == QLatin1Char('?') || c == QLatin1Char('"')
            || c == QLatin1Char('<') || c == QLatin1Char('>') || c == QLatin1Char('|')
            || c.unicode() < 0x20) {
            out += QLatin1Char('_');
        } else {
            out += c;
        }
    }
    out = out.trimmed();

    // "." and ".." would resolve to the parent directory.
    while (out.startsWith(QLatin1Char('.')))
        out.remove(0, 1);

    if (out.isEmpty())
        out = QStringLiteral("file");

    constexpr qsizetype kMaxNameLen = 180;
    if (out.size() <= kMaxNameLen)
        return out;

    // Preserve compound archive/PAR2 suffixes and trailing extensions when
    // truncating overlong names so PAR2 matching, RAR multi-volume ordering,
    // and media type detection stay intact.
    constexpr qsizetype kMaxSimpleExtLen = 24;
    constexpr qsizetype kMaxCompoundSuffixLen = 32;
    static const QRegularExpression kCompoundSuffixRe(
        QStringLiteral(R"((\.vol\d+\+\d+\.par2|\.part\d+\.rar|\.tar\.(?:gz|xz|bz2|zst|lzma)|\.(?:7z|zip)\.\d+)$)"),
        QRegularExpression::CaseInsensitiveOption);

    QString suffix;
    if (const auto match = kCompoundSuffixRe.match(out); match.hasMatch()) {
        const QString candidate = match.captured(1);
        if (candidate.size() <= kMaxCompoundSuffixLen && candidate.size() < out.size())
            suffix = candidate;
    }
    if (suffix.isEmpty()) {
        const qsizetype dot = out.lastIndexOf(QLatin1Char('.'));
        if (dot > 0) {
            const QString candidate = out.mid(dot);
            const bool hasSpace = std::ranges::any_of(candidate, [](QChar c) { return c.isSpace(); });
            if (candidate.size() > 1 && candidate.size() <= kMaxSimpleExtLen && !hasSpace)
                suffix = candidate;
        }
    }

    if (!suffix.isEmpty() && suffix.size() < kMaxNameLen) {
        QString stem = out.left(kMaxNameLen - suffix.size());
        while (stem.size() > 1
               && (stem.endsWith(QLatin1Char(' ')) || stem.endsWith(QLatin1Char('.')))) {
            stem.chop(1);
        }
        return stem + suffix;
    }
    return out.left(kMaxNameLen);
}

QString describeUsenetItemStatus(UsenetItemStatus s)
{
    switch (s) {
    case UsenetItemStatus::Queued:      return QObject::tr("Queued");
    case UsenetItemStatus::Downloading: return QObject::tr("Downloading");
    case UsenetItemStatus::Paused:      return QObject::tr("Paused");
    case UsenetItemStatus::Complete:    return QObject::tr("Complete");
    case UsenetItemStatus::Failed:      return QObject::tr("Failed");
    case UsenetItemStatus::Verifying:   return QObject::tr("Verifying");
    case UsenetItemStatus::Repairing:   return QObject::tr("Repairing");
    case UsenetItemStatus::Unpacking:   return QObject::tr("Unpacking");
    case UsenetItemStatus::Checking:    return QObject::tr("Checking");
    }
    return QObject::tr("Unknown");
}

int clampUsenetPriority(int priority)
{
    return std::clamp(priority, kUsenetPriorityVeryLow, kUsenetPriorityVeryHigh);
}

bool UsenetFileState::allSegmentsDone() const
{
    for (qsizetype i = 0; i < done.size(); ++i) {
        if (!done.testBit(i))
            return false;
    }
    return done.size() > 0;
}

void UsenetFileState::addWritten(qint64 start, qint64 length)
{
    if (start < 0 || length <= 0)
        return;

    const qint64 end = start + length;

    // Insert in order, then coalesce with whatever it now touches. Consecutive
    // articles produce adjacent ranges, so the list collapses back to one entry
    // almost every time.
    int at = 0;
    while (at < written.size() && written.at(at).first < start)
        ++at;
    written.insert(at, {start, end});

    QList<QPair<qint64, qint64>> merged;
    for (const auto& r : std::as_const(written)) {
        if (!merged.isEmpty() && r.first <= merged.last().second)
            merged.last().second = qMax(merged.last().second, r.second);
        else
            merged.append(r);
    }
    written = std::move(merged);
}

void UsenetFileState::removeWritten(qint64 start, qint64 length)
{
    if (start < 0 || length <= 0)
        return;
    const qint64 end = start + length;
    QList<QPair<qint64, qint64>> kept;
    for (const auto& r : std::as_const(written)) {
        if (r.second <= start || r.first >= end) {
            kept.append(r);
            continue;
        }
        if (r.first < start)
            kept.append({r.first, start});
        if (r.second > end)
            kept.append({end, r.second});
    }
    written = std::move(kept);
}

qint64 UsenetFileState::doneEncodedBytes(const NzbFileInfo& info) const
{
    qint64 total = 0;
    const qsizetype n = std::min(done.size(), info.segments.size());
    for (qsizetype i = 0; i < n; ++i) {
        if (done.testBit(i))
            total += info.segments.at(i).bytes;
    }
    return total;
}

qint64 UsenetFileState::availableEnd() const
{
    return availableFrom(0);
}

qint64 UsenetFileState::availableFrom(qint64 offset) const
{
    if (offset < 0)
        return 0;
    for (const auto& r : written) {
        if (r.first > offset)
            break;                  // sorted: nothing further can contain it
        if (r.second > offset)
            return r.second;
    }
    return offset;
}

QByteArray buildSegmentMap(const UsenetFileState& st, const QSet<int>& inFlight)
{
    const int n = int(st.done.size());
    if (n <= 0)
        return {};

    const int buckets = std::min(n, kSegmentMapMaxBuckets);
    QByteArray map(buckets, char(kSegmentMapQueued));
    bool uniform = true;
    for (int b = 0; b < buckets; ++b) {
        const int from = int(qint64(b) * n / buckets);
        const int to = std::max(from + 1, int(qint64(b + 1) * n / buckets));

        bool anyMissing = false;
        bool anyInFlight = false;
        bool anyQueued = false;
        for (int s = from; s < to; ++s) {
            if (!st.done.testBit(s)) {
                (inFlight.contains(s) ? anyInFlight : anyQueued) = true;
            } else if (s < st.missing.size() && st.missing.testBit(s)) {
                anyMissing = true;
            }
        }

        const quint8 code = anyMissing    ? kSegmentMapMissing
                            : anyInFlight ? kSegmentMapInFlight
                            : anyQueued   ? kSegmentMapQueued
                                          : kSegmentMapDone;
        map[b] = char(code);
        if (b > 0 && code != quint8(map.at(0)))
            uniform = false;
    }

    if (!uniform)
        return map;
    const quint8 only = quint8(map.at(0));
    if (only == kSegmentMapQueued || only == kSegmentMapDone)
        return {};
    return QByteArray(1, char(only));
}

qint64 UsenetQueueItem::totalEncodedBytes() const
{
    qint64 total = 0;
    for (int i = 0; i < nzb.files.size(); ++i) {
        if (i < files.size() && files.at(i).isSkipped())
            continue;
        total += nzb.files.at(i).encodedBytes();
    }
    return total;
}

qint64 UsenetQueueItem::decodedBytes() const
{
    qint64 total = 0;
    for (const auto& f : files) {
        if (!f.isSkipped())
            total += f.decodedBytes;
    }
    return total;
}

bool UsenetQueueItem::fileHasHoles(int fileIndex) const
{
    if (fileIndex < 0 || fileIndex >= files.size())
        return false;
    const UsenetFileState& st = files.at(fileIndex);
    if (st.missingSegments > 0)
        return true;
    // Known before anything downloads: the subject says 1/106, the NZB lists 47.
    if (fileIndex < nzb.files.size() && !nzb.files.at(fileIndex).hasAllSegments())
        return true;
    // No counter in the subject: the bytes that arrived are the only witness.
    return st.finalized && (st.declaredSize <= 0 || st.decodedBytes < st.declaredSize);
}

qint64 UsenetQueueItem::doneEncodedBytes() const
{
    qint64 total = 0;
    for (int i = 0; i < files.size() && i < nzb.files.size(); ++i) {
        if (!files.at(i).isSkipped())
            total += files.at(i).doneEncodedBytes(nzb.files.at(i));
    }
    return total;
}

int UsenetQueueItem::segmentCount() const
{
    int n = 0;
    for (int i = 0; i < nzb.files.size(); ++i) {
        if (i < files.size() && files.at(i).isSkipped())
            continue;
        n += int(nzb.files.at(i).segments.size());
    }
    return n;
}

int UsenetQueueItem::doneSegmentCount() const
{
    int n = 0;
    for (const auto& f : files) {
        if (!f.isSkipped())
            n += int(f.done.count(true));
    }
    return n;
}

QString UsenetQueueItem::bestFileName(int fileIndex) const
{
    if (fileIndex < 0 || fileIndex >= files.size() || fileIndex >= nzb.files.size())
        return {};

    // Most evidence first. The PAR2 name had to hash-match the bytes on disk;
    // the other two are claims, and on a fully obfuscated post both are junk.
    const UsenetFileState& st = files.at(fileIndex);
    if (!st.par2FileName.isEmpty())
        return st.par2FileName;

    const NzbFileInfo& info = nzb.files.at(fileIndex);
    if (st.articleFileName.isEmpty())
        return info.fileName;

    // libpar2 opens only *.par2 and finds a set's volumes by name. A PAR2 file
    // whose yEnc name is a hex string would sit on disk invisible to it.
    const auto par2Named = [](const QString& n) {
        return n.endsWith(QLatin1String(".par2"), Qt::CaseInsensitive);
    };
    if (info.isPar2() && !par2Named(st.articleFileName))
        return par2Named(info.fileName) ? info.fileName : st.articleFileName + QLatin1String(".par2");
    return st.articleFileName;
}

bool UsenetQueueItem::isFilePreviewable(int fileIndex) const
{
    if (fileIndex < 0 || fileIndex >= nzb.files.size() || fileIndex >= files.size())
        return false;

    const NzbFileInfo& info = nzb.files.at(fileIndex);
    if (info.isPar2())
        return false;

    // The best name available: an obfuscated post's subject carries no usable
    // extension, and the extension is the whole of this test.
    const QString candidate = bestFileName(fileIndex);
    if (candidate.isEmpty())
        return false;

    // The same helper ED2K's PartFile::isPreviewPossible() uses, so the two
    // networks cannot disagree about what "previewable" means.
    const ED2KFileType type = getED2KFileTypeID(candidate);
    return type == ED2KFileType::Video || type == ED2KFileType::Audio;
}

int UsenetQueueItem::percentComplete() const
{
    const int total = segmentCount();
    if (total <= 0)
        return status == UsenetItemStatus::Complete ? 100 : 0;
    return int(qint64(doneSegmentCount()) * 100 / total);
}

QString UsenetQueueItem::workDir(const QString& defaultRoot) const
{
    return QDir(workRoot.isEmpty() ? defaultRoot : workRoot).filePath(id);
}

void UsenetQueueItem::initFileStates(const QString& tempRoot)
{
    files.resize(nzb.files.size());

    const QString itemDir = workDir(tempRoot);
    for (int i = 0; i < nzb.files.size(); ++i) {
        const NzbFileInfo& info = nzb.files.at(i);
        UsenetFileState& st = files[i];

        if (st.done.size() != info.segments.size())
            st.done.resize(int(info.segments.size()));

        if (st.tempPath.isEmpty()) {
            // Numbered, not named: the real filename is often unknown until the
            // first article's =ybegin arrives, and an obfuscated post never
            // reveals it in the subject at all. The scratch name only has to be
            // unique and unshareable; the real one is applied on completion.
            const QString base = info.fileName.isEmpty()
                                     ? QStringLiteral("part%1").arg(i, 4, 10, QLatin1Char('0'))
                                     : sanitizeName(info.fileName);
            st.tempPath = QDir(itemDir).filePath(
                base + QString(Preferences::kUsenetPartSuffix));
        }
    }
}

} // namespace eMule::usenet
