#include "pch.h"
/// @file StringUtils.cpp
/// @brief String conversion utility implementations.

#include "StringUtils.h"

#include <QCoreApplication>

#include <algorithm>
#include <array>
#include <cmath>


namespace eMule {

namespace {

using UnitLabels = std::array<const char*, 5>;

QString castItoXBytes(double count, int decimals, const UnitLabels& units);

/// Windows-1252 0x80-0x9F; undefined bytes map to themselves
constexpr std::array<char16_t, 32> kCp1252High = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
};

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

QString decodeCp1252(QByteArrayView raw)
{
    QString text = QString::fromLatin1(raw);
    for (QChar& ch : text) {
        if (ch.unicode() >= 0x80 && ch.unicode() <= 0x9F)
            ch = QChar(kCp1252High[ch.unicode() - 0x80]);
    }
    return text;
}

QByteArray encodeCp1252(QStringView text)
{
    QByteArray raw(text.size(), '?');
    for (qsizetype i = 0; i < text.size(); ++i) {
        const char16_t unit = text[i].unicode();
        if (unit <= 0xFF) {
            raw[i] = static_cast<char>(unit);
        } else if (const auto it = std::ranges::find(kCp1252High, unit); it != kCp1252High.end()) {
            raw[i] = static_cast<char>(0x80 + (it - kCp1252High.begin()));
        }
    }
    return raw;
}

bool looksLikeUtf8(QByteArrayView raw)
{
    if (!raw.isValidUtf8())
        return false;
    bool afterPair = false;
    for (qsizetype i = 0; i < raw.size();) {
        const auto lead = static_cast<uint8>(raw[i]);
        if (lead < 0x80) {
            afterPair = false;
            ++i;
            continue;
        }
        // Three or more bytes, accented Latin (U+0080-U+017F), or two letters in a row
        if (lead >= 0xE0 || lead <= 0xC5 || afterPair)
            return true;
        afterPair = true;
        i += 2;
    }
    return false;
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
