#pragma once

/// @file StringUtils.h
/// @brief String conversion utilities replacing CString, LPCTSTR, _T().
///
/// Provides:
///   EMUSTR(s)       — mechanical replacement for _T("...") (8944 sites)
///   fromStdString / toStdString — std::string ↔ QString
///   toHexString / fromHexString — binary data ↔ hex display
///   formatByteSize / formatByteRate — replace CastItoXBytes
///   formatDuration   — replaces CastSecondsToHM

#include <QByteArrayView>
#include <QString>
#include <QStringView>

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "Types.h"

namespace eMule {

/// Mechanical porting aid: replaces _T("literal") with QStringLiteral("literal").
#define EMUSTR(s) QStringLiteral(s)

/// Convert a UTF-8 std::string_view to QString.
[[nodiscard]] QString fromStdString(std::string_view sv);

/// Convert a QStringView to a UTF-8 std::string.
[[nodiscard]] std::string toStdString(QStringView qsv);

/// Convert binary data to a lowercase hex string (e.g. hash display).
[[nodiscard]] QString toHexString(std::span<const uint8> data);

/// Parse a hex string back to binary data.  Returns empty on invalid input.
[[nodiscard]] QByteArray fromHexString(QStringView hex);

/// Byte count as MFC CastItoXBytes(count) shows it: "734.53 MB", "512 Bytes".
/// 1024-based, but each unit runs up to 1000 of itself (1,024,000 bytes is
/// "0.98 MB"). Unit labels translate under context "Units"; <= 0 is "0 Bytes".
/// The one size formatter for GUI and web UI — don't hand-roll another.
[[nodiscard]] QString formatByteSize(double bytes, int decimals = 2);

/// Transfer rate as MFC CastItoXBytes(count, false, true): "12.40 KB/s",
/// "1.50 MB/s", "500 B/s". A KB/s input is MFC's isK — multiply by 1024.
[[nodiscard]] QString formatByteRate(double bytesPerSec, int decimals = 2);

/// Integer counts land here, so -Wconversion needs no cast at each call site.
template <std::integral T>
[[nodiscard]] QString formatByteSize(T bytes, int decimals = 2)
{
    return formatByteSize(static_cast<double>(bytes), decimals);
}

template <std::integral T>
[[nodiscard]] QString formatByteRate(T bytesPerSec, int decimals = 2)
{
    return formatByteRate(static_cast<double>(bytesPerSec), decimals);
}

/// A count as MFC CastItoIShort shows it: "734", "1.23 k", "4.50 M". 1000-based,
/// "0" for <= 0. Suffixes translate under context "Units".
[[nodiscard]] QString formatShortNumber(double count, int decimals = 2);

template <std::integral T>
[[nodiscard]] QString formatShortNumber(T count, int decimals = 2)
{
    return formatShortNumber(static_cast<double>(count), decimals);
}

/// Uploaded bytes per file size: 1.0 = one full copy sent (eMuleAI's Ratio column).
/// 0 when the size is unknown.
[[nodiscard]] double shareRatio(qint64 uploaded, qint64 fileSize);

/// shareRatio() with one decimal, "2.3"; empty when the size is unknown.
[[nodiscard]] QString formatShareRatio(qint64 uploaded, qint64 fileSize);

/// A duration as MFC CastSecondsToHM shows it: "12 secs", "3:05 mins", "2:10 h",
/// "1 d 3 h"; "?" for a negative value. Unit words translate under context "Units".
[[nodiscard]] QString formatSecondsHM(qint64 seconds);

/// Seconds to fetch @p bytesLeft at @p speed B/s: 0 when nothing is left, -1 (unknown)
/// without speed.
[[nodiscard]] qint64 etaSeconds(qint64 bytesLeft, qint64 speed);

/// The Remaining cell of the download lists: "ETA (bytes)", e.g. "3:05 mins (1.20 GB)".
[[nodiscard]] QString formatRemaining(qint64 seconds, qint64 bytesLeft);

/// A duration as MFC CastSecondsToLngHM shows it: "12 Seconds", "3:05 Minutes",
/// "2:10 Hours", "1 Days 2:10 Hours", "1 Days 5 Minutes"; "?" for a negative value.
[[nodiscard]] QString formatSecondsLongHM(qint64 seconds);

/// A 0-100 percentage with one decimal, rounded down as MFC does (PartFile.cpp:1906):
/// 99.96 reads "99.9", never "100.0" while bytes are missing (#260). No "%" sign.
[[nodiscard]] QString formatPercent(double percent);

/// A provider allowance in decimal GB, "500.0 GB" — what the plan and the
/// invoice say. Deliberately not formatByteSize(), which is 1024-based: a 500 GB
/// plan would read 465.66 GB beside the spin box it was typed into.
[[nodiscard]] QString formatQuotaGb(qint64 bytes);

/// The end of @p text in at most @p maxBytes of UTF-8, starting at a line where it can.
[[nodiscard]] QString utf8Tail(const QString& text, qsizetype maxBytes);

/// The start of @p text in at most @p maxBytes of UTF-8, ending with a line where it can.
[[nodiscard]] QString utf8Head(const QString& text, qsizetype maxBytes);

/// Recover UTF-8 text mistakenly decoded as ISO-8859-1 or Windows-1252 and re-encoded as UTF-8.
/// Handles double and triple encoding; leaves clean Unicode and ambiguous strings unchanged.
[[nodiscard]] QString repairUtf8Mojibake(const QString& text);

/// Decode wire/file bytes: strip UTF-8 BOM, decode strict UTF-8 (with mojibake repair) when
/// optUTF8 or BOM is set, else fall back to Windows CP_ACP (when optACP) and Windows-1252.
[[nodiscard]] QString decodeWireString(QByteArrayView raw, bool optUTF8, bool optACP = true);

/// Count unrecoverable encoding corruption markers in a filename (U+FFFD, DEL/C1 controls,
/// unpaired surrogates, non-characters, and strong mojibake clusters).
[[nodiscard]] int fileNameEncodingCorruptionCount(QStringView name);

/// True when @p degraded has the same length as @p rich and only replaces non-ASCII characters
/// with '?', '-', or '_' placeholders.
[[nodiscard]] bool isLossyAsciiDegradationOf(QStringView degraded, QStringView rich);

/// True when @p candidate is a better display filename than @p current:
/// non-empty > clean > fewer corruption markers > Unicode over lossy ASCII > higher count.
[[nodiscard]] bool isBetterFileNameCandidate(QStringView candidate, uint32 candidateCount,
                                             QStringView current, uint32 currentCount);

/// One candidate filename and its source/popularity count.
struct FileNameCandidate {
    QStringView name;
    uint32 count = 0;
};

/// Order-independent selection of the best filename from a set of candidates:
/// non-empty > lowest corruption count > excludes clean candidates that are lossy ASCII
/// degradations of another clean candidate in the set > highest count (preferring
/// @p preferredIndex on an eligible tie).
[[nodiscard]] std::size_t selectBestFileNameCandidate(std::span<const FileNameCandidate> candidates,
                                                      std::size_t preferredIndex = 0);

/// Format a duration as "Xd Xh Xm Xs" or shorter forms.
/// Replaces MFC CastSecondsToHM.
[[nodiscard]] QString formatDuration(std::chrono::seconds duration);

} // namespace eMule
