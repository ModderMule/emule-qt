#include "pch.h"
/// @file StringUtils.cpp
/// @brief String conversion utility implementations.

#include "StringUtils.h"

#include <QCoreApplication>
#include <QStringDecoder>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif


namespace eMule {

namespace {

using UnitLabels = std::array<const char*, 5>;

struct Cp1252Entry {
    uint8 byte;
    char16_t unicode;
};

constexpr std::array<Cp1252Entry, 27> kCp1252Extra = {{
    {0x80, 0x20AC}, {0x82, 0x201A}, {0x83, 0x0192}, {0x84, 0x201E},
    {0x85, 0x2026}, {0x86, 0x2020}, {0x87, 0x2021}, {0x88, 0x02C6},
    {0x89, 0x2030}, {0x8A, 0x0160}, {0x8B, 0x2039}, {0x8C, 0x0152},
    {0x8E, 0x017D}, {0x91, 0x2018}, {0x92, 0x2019}, {0x93, 0x201C},
    {0x94, 0x201D}, {0x95, 0x2022}, {0x96, 0x2013}, {0x97, 0x2014},
    {0x98, 0x02DC}, {0x99, 0x2122}, {0x9A, 0x0161}, {0x9B, 0x203A},
    {0x9C, 0x0153}, {0x9E, 0x017E}, {0x9F, 0x0178},
}};

char16_t cp1252ByteToUnicode(uint8 b)
{
    if (b >= 0x80 && b <= 0x9F) {
        for (const auto& entry : kCp1252Extra) {
            if (entry.byte == b)
                return entry.unicode;
        }
    }
    return static_cast<char16_t>(b);
}

std::optional<uint8> unicodeToSingleByte(char16_t u, bool& isControlOrCp1252)
{
    if (u <= 0xFF) {
        if (u >= 0x80 && u <= 0x9F)
            isControlOrCp1252 = true;
        return static_cast<uint8>(u);
    }
    for (const auto& entry : kCp1252Extra) {
        if (entry.unicode == u) {
            isControlOrCp1252 = true;
            return entry.byte;
        }
    }
    return std::nullopt;
}

bool isValidRepairedUnicode(const QString& str)
{
    const qsizetype n = str.size();
    for (qsizetype i = 0; i < n; ++i) {
        const QChar ch = str[i];
        char32_t cp = ch.unicode();
        if (ch.isHighSurrogate()) {
            if (i + 1 >= n || !str[i + 1].isLowSurrogate())
                return false;
            cp = QChar::surrogateToUcs4(ch, str[i + 1]);
            ++i;
        } else if (ch.isLowSurrogate()) {
            return false;
        }

        if (cp == 0 || cp == 0xFFFD || (cp >= 0x7F && cp <= 0x9F))
            return false;

        const QChar::Category cat = QChar::category(cp);
        if (cat == QChar::Other_PrivateUse
            || cat == QChar::Other_NotAssigned
            || cat == QChar::Other_Surrogate
            || (cp >= 0x7F && cat == QChar::Other_Control)) {
            return false;
        }
    }
    return true;
}

bool isInnocentLatin1Follower(char16_t u)
{
    switch (u) {
    case 0x00A0: // NBSP (common in French typography before : ; ? ! »)
    case 0x00A1: // ¡
    case 0x00A3: // £
    case 0x00A9: // ©
    case 0x00AA: // ª
    case 0x00AB: // «
    case 0x00AE: // ®
    case 0x00B0: // °
    case 0x00B1: // ±
    case 0x00B2: // ²
    case 0x00B3: // ³
    case 0x00B7: // ·
    case 0x00BA: // º
    case 0x00BB: // »
    case 0x00BC: // ¼
    case 0x00BD: // ½
    case 0x00BE: // ¾
    case 0x00BF: // ¿
        return true;
    default:
        return false;
    }
}

QString decodeCp1252(QByteArrayView raw)
{
    QString out;
    out.reserve(raw.size());
    for (const char c : raw)
        out.append(QChar(cp1252ByteToUnicode(static_cast<uint8>(c))));
    return out;
}

QString castItoXBytes(double count, int decimals, const UnitLabels& units);

} // namespace

QString fromStdString(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

std::string toStdString(QStringView qsv)
{
    const QByteArray utf8 = qsv.toUtf8();
    return std::string(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

QString utf8Tail(const QString& text, qsizetype maxBytes)
{
    const QByteArray utf8 = text.toUtf8();
    if (utf8.size() <= maxBytes)
        return text;
    qsizetype from = utf8.size() - std::max<qsizetype>(maxBytes, 0);
    const qsizetype nl = utf8.indexOf('\n', from);
    if (nl >= 0 && nl < utf8.size() - 1) {
        from = nl + 1;
    } else {
        while (from < utf8.size() && (utf8.at(from) & 0xC0) == 0x80)
            ++from;   // inside a character
    }
    return QString::fromUtf8(utf8.sliced(from));
}

QString utf8Head(const QString& text, qsizetype maxBytes)
{
    const QByteArray utf8 = text.toUtf8();
    if (utf8.size() <= maxBytes)
        return text;
    qsizetype end = std::max<qsizetype>(maxBytes, 0);
    if (const qsizetype nl = end > 0 ? utf8.lastIndexOf('\n', end - 1) : -1; nl > 0) {
        end = nl;
    } else {
        while (end > 0 && (utf8.at(end) & 0xC0) == 0x80)
            --end;   // inside a character
    }
    return QString::fromUtf8(utf8.first(end));
}

QString repairUtf8Mojibake(const QString& text)
{
    if (text.isEmpty())
        return text;

    bool hasNonAscii = false;
    for (const QChar ch : text) {
        if (ch.unicode() > 0x7F) {
            hasNonAscii = true;
            break;
        }
    }
    if (!hasNonAscii)
        return text;

    QString current = text;
    QString candidate;
    bool repaired = false;
    int passes = 0;
    bool any3Or4Byte = false;
    bool anyControlOrCp1252 = false;
    int lastSeqCount = 0;
    uint8 lastFirstLeadByte = 0;

    for (int pass = 0; pass < 2; ++pass) {
        QByteArray bytes;
        bytes.reserve(current.size());
        bool passHasHigh = false;
        bool passControlOrCp1252 = false;
        bool convertible = true;
        for (const QChar ch : std::as_const(current)) {
            const auto b = unicodeToSingleByte(ch.unicode(), passControlOrCp1252);
            if (!b) {
                convertible = false;
                break;
            }
            if (*b > 0x7F)
                passHasHigh = true;
            bytes.append(static_cast<char>(*b));
        }
        if (!convertible || !passHasHigh)
            break;

        int seqCount = 0;
        bool has3Or4Byte = false;
        uint8 firstLeadByte = 0;
        for (const char c : std::as_const(bytes)) {
            const auto b = static_cast<uint8>(c);
            if (b >= 0xC2 && b <= 0xF4) {
                if (seqCount == 0)
                    firstLeadByte = b;
                ++seqCount;
                if (b >= 0xE0)
                    has3Or4Byte = true;
            }
        }
        if (seqCount == 0)
            break;

        QStringDecoder decoder(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
        QString decoded = decoder(bytes);
        if (decoder.hasError())
            break;

        if (decoded.startsWith(QChar(0xFEFF)))
            decoded.remove(0, 1);

        if (decoded.isEmpty() || decoded == current)
            break;

        repaired = true;
        ++passes;
        any3Or4Byte = any3Or4Byte || has3Or4Byte;
        anyControlOrCp1252 = anyControlOrCp1252 || passControlOrCp1252;
        lastSeqCount = seqCount;
        lastFirstLeadByte = firstLeadByte;
        candidate = std::move(decoded);
        current = candidate;
    }

    if (!repaired || candidate.isEmpty())
        return text;

    if (!isValidRepairedUnicode(candidate))
        return text;

    // Single 2-byte UTF-8 sequence outside C2/C3 (Latin-1 mojibake) can collide with
    // legitimate European letter + symbol pairs such as "CAFÉ®", "ROSÉ©", "Ø²", "2×£", "ß²".
    if (passes == 1 && lastSeqCount == 1 && !any3Or4Byte && !anyControlOrCp1252
        && lastFirstLeadByte != 0xC2 && lastFirstLeadByte != 0xC3) {
        return text;
    }

    return candidate;
}

QString decodeWireString(QByteArrayView raw, bool optUTF8, bool optACP)
{
    if (raw.isEmpty())
        return {};

    QByteArrayView body = raw;
    const bool hasBom = raw.size() >= 3
        && static_cast<uint8>(raw[0]) == 0xEF
        && static_cast<uint8>(raw[1]) == 0xBB
        && static_cast<uint8>(raw[2]) == 0xBF;
    if (hasBom) {
        body = raw.sliced(3);
        if (body.isEmpty())
            return {};
        QStringDecoder decoder(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
        QString decoded = decoder(body);
        if (!decoder.hasError())
            return repairUtf8Mojibake(decoded);
    } else if (optUTF8) {
        QStringDecoder decoder(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
        QString decoded = decoder(body);
        if (!decoder.hasError())
            return repairUtf8Mojibake(decoded);
    }

    bool hasHigh = false;
    for (const char c : body) {
        if (static_cast<uint8>(c) >= 0x80) {
            hasHigh = true;
            break;
        }
    }
    if (!hasHigh)
        return QString::fromLatin1(body);

#ifdef Q_OS_WIN
    if (optACP) {
        const UINT acp = GetACP();
        if (acp != CP_UTF8 && body.size() <= static_cast<qsizetype>(std::numeric_limits<int>::max())) {
            const int srcLen = static_cast<int>(body.size());
            const int wlen = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS,
                                                 body.data(), srcLen, nullptr, 0);
            if (wlen > 0) {
                std::vector<wchar_t> buf(static_cast<size_t>(wlen));
                const int converted = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS,
                                                          body.data(), srcLen,
                                                          buf.data(), wlen);
                if (converted == wlen) {
                    const QString s = QString::fromWCharArray(buf.data(), wlen);
                    // Windows CJK codepages (e.g. CP950) map stray 0x80 bytes to C1 controls
                    // instead of failing MB_ERR_INVALID_CHARS; fall through to CP1252 then.
                    const bool hasC1 = std::ranges::any_of(s, [](QChar ch) {
                        return ch.unicode() >= 0x80 && ch.unicode() <= 0x9F;
                    });
                    if (!hasC1)
                        return optUTF8 ? repairUtf8Mojibake(s) : s;
                }
            }
        }
    }
#else
    Q_UNUSED(optACP);
#endif

    return decodeCp1252(body);
}

int fileNameEncodingCorruptionCount(QStringView name)
{
    int count = 0;
    int mojiPairs = 0;
    const qsizetype n = name.size();
    for (qsizetype i = 0; i < n; ++i) {
        const QChar ch = name[i];
        const char16_t u = ch.unicode();
        if (ch.isHighSurrogate()) {
            if (i + 1 < n && name[i + 1].isLowSurrogate()) {
                ++i;
            } else {
                ++count;
            }
            continue;
        }
        if (ch.isLowSurrogate()) {
            ++count;
            continue;
        }
        if (u == 0xFFFD || (u >= 0x7F && u <= 0x9F)
            || (u >= 0xFDD0 && u <= 0xFDEF) || u == 0xFFFE || u == 0xFFFF) {
            ++count;
            continue;
        }
        if (i + 1 < n) {
            const char16_t next = name[i + 1].unicode();
            if ((u >= 0x00C0 && u <= 0x00FF) || u == 0x0192) {
                if (next >= 0x00A0 && next <= 0x00BF && !isInnocentLatin1Follower(next))
                    ++mojiPairs;
            }
        }
    }
    if (mojiPairs >= 2)
        count += mojiPairs;
    return count;
}

bool isLossyAsciiDegradationOf(QStringView degraded, QStringView rich)
{
    if (degraded.isEmpty() || degraded.size() != rich.size())
        return false;

    int replaced = 0;
    bool hasQuestionMark = false;
    bool replacedLetterOrNumber = false;
    const qsizetype n = degraded.size();
    for (qsizetype i = 0; i < n; ++i) {
        const QChar d = degraded[i];
        const QChar r = rich[i];
        if (d == r)
            continue;
        const bool isPlaceholder = (d == u'?' || d == u'-' || d == u'_');
        if (!isPlaceholder || r.unicode() <= 0x7F)
            return false;
        if (!(r.isLetterOrNumber() || r.isPunct() || r.isSymbol()))
            return false;
        if (r.isLetterOrNumber())
            replacedLetterOrNumber = true;
        if (d == u'?')
            hasQuestionMark = true;
        ++replaced;
    }
    return replacedLetterOrNumber && (replaced >= 2 || (hasQuestionMark && replaced >= 1));
}

bool isBetterFileNameCandidate(QStringView candidate, uint32 candidateCount,
                               QStringView current, uint32 currentCount)
{
    if (candidate.isEmpty())
        return false;
    if (current.isEmpty())
        return true;

    const int candBad = fileNameEncodingCorruptionCount(candidate);
    const int currBad = fileNameEncodingCorruptionCount(current);
    if (candBad != currBad)
        return candBad < currBad;

    if (candBad == 0 && currBad == 0) {
        if (isLossyAsciiDegradationOf(current, candidate))
            return true;
        if (isLossyAsciiDegradationOf(candidate, current))
            return false;
    }

    return candidateCount > currentCount;
}

std::size_t selectBestFileNameCandidate(std::span<const FileNameCandidate> candidates,
                                        std::size_t preferredIndex)
{
    const std::size_t count = candidates.size();
    if (count == 0)
        return 0;

    std::vector<int> corruption(count, -1);
    int minBad = std::numeric_limits<int>::max();
    bool hasNonEmpty = false;
    for (std::size_t i = 0; i < count; ++i) {
        if (candidates[i].name.isEmpty())
            continue;
        hasNonEmpty = true;
        const int bad = fileNameEncodingCorruptionCount(candidates[i].name);
        corruption[i] = bad;
        minBad = std::min(minBad, bad);
    }
    if (!hasNonEmpty)
        return preferredIndex < count ? preferredIndex : 0;

    std::vector<bool> degraded(count, false);
    if (minBad == 0) {
        for (std::size_t i = 0; i < count; ++i) {
            if (corruption[i] != 0)
                continue;
            for (std::size_t j = 0; j < count; ++j) {
                if (i == j || corruption[j] != 0)
                    continue;
                if (isLossyAsciiDegradationOf(candidates[i].name, candidates[j].name)) {
                    degraded[i] = true;
                    break;
                }
            }
        }
    }

    bool found = false;
    std::size_t bestIndex = 0;
    for (std::size_t i = 0; i < count; ++i) {
        if (corruption[i] != minBad || degraded[i])
            continue;
        if (!found) {
            bestIndex = i;
            found = true;
            continue;
        }
        if (candidates[i].count > candidates[bestIndex].count) {
            bestIndex = i;
        } else if (candidates[i].count == candidates[bestIndex].count && i == preferredIndex) {
            bestIndex = i;
        }
    }

    return found ? bestIndex : (preferredIndex < count ? preferredIndex : 0);
}

QString toHexString(std::span<const uint8> data)
{
    QString result;
    result.reserve(static_cast<qsizetype>(data.size()) * 2);
    for (auto byte : data) {
        constexpr std::array<char16_t, 16> digits = {
            u'0', u'1', u'2', u'3', u'4', u'5', u'6', u'7',
            u'8', u'9', u'a', u'b', u'c', u'd', u'e', u'f'
        };
        result += QChar(digits[byte >> 4]);
        result += QChar(digits[byte & 0x0F]);
    }
    return result;
}

QByteArray fromHexString(QStringView hex)
{
    if (hex.size() % 2 != 0)
        return {};

    QByteArray result;
    result.reserve(static_cast<qsizetype>(hex.size() / 2));

    for (qsizetype i = 0; i < hex.size(); i += 2) {
        bool ok1 = false;
        bool ok2 = false;
        const int hi = QString(hex[i]).toInt(&ok1, 16);
        const int lo = QString(hex[i + 1]).toInt(&ok2, 16);
        if (!ok1 || !ok2)
            return {};
        result.append(static_cast<char>((hi << 4) | lo));
    }
    return result;
}

QString formatByteSize(double bytes, int decimals)
{
    // MFC IDS_BYTES..IDS_TBYTES (emule.rc:2498-2502)
    static constexpr UnitLabels kUnits = {
        QT_TRANSLATE_NOOP("Units", "Bytes"),
        QT_TRANSLATE_NOOP("Units", "KB"),
        QT_TRANSLATE_NOOP("Units", "MB"),
        QT_TRANSLATE_NOOP("Units", "GB"),
        QT_TRANSLATE_NOOP("Units", "TB"),
    };
    return castItoXBytes(bytes, decimals, kUnits);
}

QString formatByteRate(double bytesPerSec, int decimals)
{
    // MFC IDS_BYTESPERSEC..IDS_TBYTESPERSEC (emule.rc:3444-3448)
    static constexpr UnitLabels kUnits = {
        QT_TRANSLATE_NOOP("Units", "B/s"),
        QT_TRANSLATE_NOOP("Units", "KB/s"),
        QT_TRANSLATE_NOOP("Units", "MB/s"),
        QT_TRANSLATE_NOOP("Units", "GB/s"),
        QT_TRANSLATE_NOOP("Units", "TB/s"),
    };
    return castItoXBytes(bytesPerSec, decimals, kUnits);
}

QString formatShortNumber(double count, int decimals)
{
    // MFC CastItoIShort (OtherFunctions.cpp:194-227), IDS_KILO..IDS_TERA (emule.rc:2597-2600)
    static constexpr std::array<const char*, 4> kSuffix = {
        QT_TRANSLATE_NOOP("Units", "k"),
        QT_TRANSLATE_NOOP("Units", "M"),
        QT_TRANSLATE_NOOP("Units", "G"),
        QT_TRANSLATE_NOOP("Units", "T"),
    };
    if (count <= 0.0)
        return QStringLiteral("0");
    if (count < 1.0e3)
        return QString::number(count, 'f', 0);
    if (count >= 1.0e15)
        return {};

    std::size_t idx = 0;
    double div = 1.0e3;
    while (idx + 1 < kSuffix.size() && count >= div * 1000.0) {
        div *= 1000.0;
        ++idx;
    }
    return QStringLiteral("%1 %2").arg(QString::number(count / div, 'f', decimals),
                                        QCoreApplication::translate("Units", kSuffix[idx]));
}

QString formatSecondsHM(qint64 seconds)
{
    // MFC CastSecondsToHM (OtherFunctions.cpp:231-250), IDS_SECS..IDS_DAYS (emule.rc:2503-2506)
    static constexpr const char* kSecs  = QT_TRANSLATE_NOOP("Units", "secs");
    static constexpr const char* kMins  = QT_TRANSLATE_NOOP("Units", "mins");
    static constexpr const char* kHours = QT_TRANSLATE_NOOP("Units", "h");
    static constexpr const char* kDays  = QT_TRANSLATE_NOOP("Units", "d");
    if (seconds < 0)
        return QStringLiteral("?");
    if (seconds < 60)
        return QStringLiteral("%1 %2").arg(seconds).arg(QCoreApplication::translate("Units", kSecs));
    if (seconds < 3600) {
        return QStringLiteral("%1:%2 %3")
            .arg(seconds / 60)
            .arg(seconds % 60, 2, 10, QLatin1Char('0'))
            .arg(QCoreApplication::translate("Units", kMins));
    }
    if (seconds < 86400) {
        return QStringLiteral("%1:%2 %3")
            .arg(seconds / 3600)
            .arg((seconds % 3600) / 60, 2, 10, QLatin1Char('0'))
            .arg(QCoreApplication::translate("Units", kHours));
    }
    return QStringLiteral("%1 %2 %3 %4")
        .arg(seconds / 86400)
        .arg(QCoreApplication::translate("Units", kDays))
        .arg((seconds % 86400) / 3600)
        .arg(QCoreApplication::translate("Units", kHours));
}

qint64 etaSeconds(qint64 bytesLeft, qint64 speed)
{
    if (bytesLeft <= 0)
        return 0;
    return speed > 0 ? bytesLeft / speed : -1;
}

QString formatRemaining(qint64 seconds, qint64 bytesLeft)
{
    return QStringLiteral("%1 (%2)").arg(formatSecondsHM(seconds), formatByteSize(std::max<qint64>(bytesLeft, 0)));
}

QString formatSecondsLongHM(qint64 seconds)
{
    // MFC CastSecondsToLngHM (OtherFunctions.cpp:252-275), emule.rc:3038-3063, 2172
    static constexpr const char* kSecs  = QT_TRANSLATE_NOOP("Units", "Seconds");
    static constexpr const char* kMins  = QT_TRANSLATE_NOOP("Units", "Minutes");
    static constexpr const char* kHours = QT_TRANSLATE_NOOP("Units", "Hours");
    static constexpr const char* kDays  = QT_TRANSLATE_NOOP("Units", "Days");
    const auto unit = [](const char* u) { return QCoreApplication::translate("Units", u); };
    const auto clock = [](qint64 major, qint64 minor) {
        return QStringLiteral("%1:%2").arg(major).arg(minor, 2, 10, QLatin1Char('0'));
    };
    if (seconds < 0)
        return QStringLiteral("?");
    if (seconds < 60)
        return QStringLiteral("%1 %2").arg(seconds).arg(unit(kSecs));
    if (seconds < 3600)
        return QStringLiteral("%1 %2").arg(clock(seconds / 60, seconds % 60), unit(kMins));
    if (seconds < 86400)
        return QStringLiteral("%1 %2").arg(clock(seconds / 3600, (seconds % 3600) / 60), unit(kHours));
    const qint64 days = seconds / 86400;
    const qint64 hours = (seconds % 86400) / 3600;
    const qint64 mins = (seconds % 3600) / 60;
    if (hours != 0)
        return QStringLiteral("%1 %2 %3 %4").arg(days).arg(unit(kDays), clock(hours, mins), unit(kHours));
    return QStringLiteral("%1 %2 %3 %4").arg(days).arg(unit(kDays)).arg(mins).arg(unit(kMins));
}

double shareRatio(qint64 uploaded, qint64 fileSize)
{
    return fileSize > 0 ? static_cast<double>(uploaded) / static_cast<double>(fileSize) : 0.0;
}

QString formatShareRatio(qint64 uploaded, qint64 fileSize)
{
    if (fileSize <= 0)
        return {};
    return QString::number(shareRatio(uploaded, fileSize), 'f', 1);
}

QString formatPercent(double percent)
{
    if (!(percent > 0.0))
        return QStringLiteral("0.0");
    // epsilon: 57.3 stored as 57.2999.. must not drop a tenth; cap keeps an unfinished file off 100
    double tenths = std::floor(percent * 10.0 + 1e-6) / 10.0;
    if (percent < 100.0)
        tenths = std::min(tenths, 99.9);
    return QString::number(tenths, 'f', 1);
}

QString formatQuotaGb(qint64 bytes)
{
    return QStringLiteral("%1 GB").arg(double(bytes) / 1e9, 0, 'f', 1);
}

QString formatDuration(std::chrono::seconds duration)
{
    using namespace std::chrono;

    if (duration.count() < 0)
        return QStringLiteral("0s");

    const auto totalSecs = duration.count();
    const auto d = totalSecs / 86400;
    const auto h = (totalSecs % 86400) / 3600;
    const auto m = (totalSecs % 3600) / 60;
    const auto s = totalSecs % 60;

    QString result;
    if (d > 0) result += QStringLiteral("%1d ").arg(d);
    if (h > 0 || d > 0) result += QStringLiteral("%1h ").arg(h);
    if (m > 0 || h > 0 || d > 0) result += QStringLiteral("%1m ").arg(m);
    result += QStringLiteral("%1s").arg(s);

    return result;
}

namespace {

/// MFC CastItoXBytes (OtherFunctions.cpp:129-172). 1024-based, but a unit runs
/// up to 1000 of itself before the next takes over; Bytes never get decimals.
QString castItoXBytes(double count, int decimals, const UnitLabels& units)
{
    static constexpr std::array<double, 5> kDivisor = {
        1.0, 1024.0, 1048576.0, 1073741824.0, 1099511627776.0};

    std::size_t idx = 0;
    if (count >= 1024.0) {
        idx = 1;
        while (idx + 1 < kDivisor.size() && count >= kDivisor[idx] * 1000.0)
            ++idx;
    }
    const double value = count > 0.0 ? count / kDivisor[idx] : 0.0;
    return QStringLiteral("%1 %2").arg(
        QString::number(value, 'f', idx == 0 ? 0 : decimals),
        QCoreApplication::translate("Units", units[idx]));
}

} // namespace

} // namespace eMule
