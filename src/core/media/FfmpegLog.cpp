#include "pch.h"
/// @file FfmpegLog.cpp
/// @brief Takes over the log of the FFmpeg that Qt Multimedia loads — implementation.

#include "media/FfmpegLog.h"

#include "utils/Log.h"

#include <QElapsedTimer>
#include <QFileInfo>
#include <QLibrary>

#include <algorithm>
#include <cstdarg>
#include <mutex>

#if defined(Q_OS_WIN)
#include <qt_windows.h>
#elif defined(Q_OS_MACOS)
#include <mach-o/dyld.h>
#elif defined(Q_OS_LINUX)
#include <link.h>
#endif

namespace eMule {

namespace {

// libavutil/log.h; stable API, resolved at run time as we do not link FFmpeg
constexpr int kAvLogError = 16;
using AvLogCallback = void (*)(void*, int, const char*, va_list);
using AvLogSetCallback = void (*)(AvLogCallback);
using AvLogFormatLine = void (*)(void*, int, const char*, va_list, char*, int, int*);

/// A player that never stops (room video) still reports its repeats.
constexpr qint64 kReportMs = 60'000;

struct State {
    std::mutex mutex;
    FfmpegLogCollapser lines;
    QElapsedTimer since;
    AvLogFormatLine format = nullptr;
};

// leaked on purpose: decoder threads may log during exit
State& state()
{
    static auto* s = new State;
    return *s;
}

void logLine(const QString& line)
{
    logWarning(QStringLiteral("FFmpeg: ") + line);
}

void logCallback(void* ptr, int level, const char* fmt, va_list args)
{
    // negative is AV_LOG_QUIET; the high bits carry a colour
    if (level < 0 || (level & 0xff) > kAvLogError)
        return;
    char buffer[1024] = {};
    thread_local int printPrefix = 1;
    state().format(ptr, level, fmt, args, buffer, int(sizeof buffer), &printPrefix);
    const QString line = cleanFfmpegLine(QString::fromUtf8(buffer));
    if (line.isEmpty())
        return;

    std::vector<QString> repeats;
    bool show = false;
    {
        State& s = state();
        const std::lock_guard lock(s.mutex);
        if (s.since.isValid() && s.since.hasExpired(kReportMs))
            repeats = s.lines.takeRepeats();
        if (!s.since.isValid() || s.since.hasExpired(kReportMs))
            s.since.start();
        show = s.lines.add(line);
    }
    for (const QString& r : repeats)
        logLine(r);
    if (show)
        logLine(line);
}

/// Path of the libavutil already in this process, empty if none. Never loads one.
QString loadedAvutil()
{
#if defined(Q_OS_WIN)
    for (int version = 56; version < 80; ++version) {
        const QString name = QStringLiteral("avutil-%1.dll").arg(version);
        const HMODULE module = GetModuleHandleW(reinterpret_cast<const wchar_t*>(name.utf16()));
        if (!module)
            continue;
        wchar_t path[MAX_PATH * 4] = {};
        const DWORD length = GetModuleFileNameW(module, path, DWORD(std::size(path)));
        if (length > 0 && length < std::size(path))
            return QString::fromWCharArray(path, int(length));
    }
#elif defined(Q_OS_MACOS)
    for (uint32_t i = 0, n = _dyld_image_count(); i < n; ++i) {
        const QString path = QString::fromUtf8(_dyld_get_image_name(i));
        if (QFileInfo(path).fileName().startsWith(u"libavutil."))
            return path;
    }
#elif defined(Q_OS_LINUX)
    QString found;
    dl_iterate_phdr([](dl_phdr_info* info, size_t, void* data) {
        const QString path = QString::fromLocal8Bit(info->dlpi_name);
        if (!QFileInfo(path).fileName().startsWith(u"libavutil"))
            return 0;
        *static_cast<QString*>(data) = path;
        return 1;
    }, &found);
    return found;
#endif
    return {};
}

} // namespace

void captureFfmpegLog()
{
    if (qEnvironmentVariableIsSet("QT_FFMPEG_DEBUG"))
        return;
    static std::mutex installMutex;
    static bool installed = false;
    const std::lock_guard lock(installMutex);
    if (installed)
        return;
    const QString path = loadedAvutil();
    if (path.isEmpty())
        return;
    QLibrary lib(path);
    const auto setCallback = reinterpret_cast<AvLogSetCallback>(lib.resolve("av_log_set_callback"));
    const auto format = reinterpret_cast<AvLogFormatLine>(lib.resolve("av_log_format_line"));
    if (!setCallback || !format)
        return;
    state().format = format;
    setCallback(&logCallback);
    installed = true;
}

void flushFfmpegLog()
{
    std::vector<QString> repeats;
    {
        State& s = state();
        const std::lock_guard lock(s.mutex);
        repeats = s.lines.takeRepeats();
        s.since.invalidate();
    }
    for (const QString& r : repeats)
        logLine(r);
}

bool FfmpegLogCollapser::add(const QString& line)
{
    QString key;
    key.reserve(line.size());
    for (const QChar c : line) {
        if (!c.isDigit())
            key += c;
        else if (!key.endsWith(u'#'))
            key += u'#';
    }
    const auto it = std::ranges::find(m_kinds, key, &Kind::key);
    if (it != m_kinds.end()) {
        ++it->repeats;
        return false;
    }
    if (m_kinds.size() >= kMaxKinds) {
        ++m_other;
        return false;
    }
    m_kinds.push_back({key, line, 0});
    return true;
}

std::vector<QString> FfmpegLogCollapser::takeRepeats()
{
    std::vector<QString> out;
    // not arg(): a line may hold a %N
    for (const Kind& k : m_kinds)
        if (k.repeats > 0)
            out.push_back(k.first + QStringLiteral(" (") + QString::number(k.repeats) + QStringLiteral(" more)"));
    if (m_other > 0)
        out.push_back(QString::number(m_other) + QStringLiteral(" other errors"));
    m_kinds.clear();
    m_other = 0;
    return out;
}

QString cleanFfmpegLine(QString line)
{
    line = line.trimmed();
    if (line.startsWith(u'[')) {
        const qsizetype close = line.indexOf(u']');
        const qsizetype at = line.indexOf(u" @ ");
        if (at > 0 && at < close)
            line.remove(at, close - at);
    }
    return line;
}

} // namespace eMule
