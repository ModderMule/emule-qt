#include "pch.h"
/// @file Log.cpp
/// @brief Logging system implementation.

#include "Log.h"

#include <QDateTime>
#include <QDir>
#include <QMutexLocker>
#include <QReadWriteLock>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace eMule {

// ---------------------------------------------------------------------------
// LogFile — public API
// ---------------------------------------------------------------------------

LogFile::LogFile() = default;

LogFile::~LogFile()
{
    close();
}

bool LogFile::create(const QString& filePath, std::size_t maxSize)
{
    QMutexLocker lock(&m_mutex);
    closeLocked();
    m_filePath = filePath;
    m_maxFileSize = maxSize;
    return openLocked();
}

bool LogFile::open()
{
    QMutexLocker lock(&m_mutex);
    return openLocked();
}

bool LogFile::close()
{
    QMutexLocker lock(&m_mutex);
    closeLocked();
    return true;
}

bool LogFile::isOpen() const
{
    QMutexLocker lock(&m_mutex);
    return m_file.isOpen();
}

const QString& LogFile::filePath() const
{
    return m_filePath;
}

void LogFile::setMaxFileSize(std::size_t maxSize)
{
    QMutexLocker lock(&m_mutex);
    if (maxSize < 0x10000)
        m_maxFileSize = (maxSize == 0) ? std::numeric_limits<std::size_t>::max() : 0x10000;
    else
        m_maxFileSize = maxSize;
}

bool LogFile::log(const QString& message)
{
    return log(QLatin1StringView{}, message);
}

bool LogFile::log(QLatin1StringView category, const QString& message)
{
    return append(format(category, message));   // built outside the lock
}

QByteArray LogFile::format(QLatin1StringView category, const QString& message)
{
    // Milliseconds, so a file line can be lined up against the console output
    // (see installConsoleMessagePattern).
    QByteArray line = QDateTime::currentDateTime()
                          .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"))
                          .toLatin1();
    line.reserve(line.size() + category.size() + message.size() + 8);
    line += ": ";
    if (!category.isEmpty()) {
        line += QByteArrayView(category.data(), category.size());
        line += ": ";
    }
    line += message.toUtf8();
    line += '\n';
    return line;
}

bool LogFile::append(const QByteArray& line, bool flush)
{
    QMutexLocker lock(&m_mutex);
    if (!m_file.isOpen())
        return false;

    m_file.write(line);
    if (flush)
        m_file.flush();
    m_bytesWritten += static_cast<std::size_t>(line.size());

    if (m_bytesWritten >= m_maxFileSize)
        rotateLocked();

    return true;
}

void LogFile::flush()
{
    QMutexLocker lock(&m_mutex);
    if (m_file.isOpen())
        m_file.flush();
}

void LogFile::startNewLogFile()
{
    QMutexLocker lock(&m_mutex);
    rotateLocked();
}

// ---------------------------------------------------------------------------
// LogFile — private (caller must hold m_mutex)
// ---------------------------------------------------------------------------

bool LogFile::openLocked()
{
    if (m_file.isOpen())
        return true;

    m_file.setFileName(m_filePath);
    if (!m_file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
        return false;

    m_bytesWritten = static_cast<std::size_t>(m_file.size());
    return true;
}

void LogFile::closeLocked()
{
    if (!m_file.isOpen())
        return;

    m_file.close();
    m_bytesWritten = 0;
}

void LogFile::rotateLocked()
{
    closeLocked();

    // Exactly one generation is kept. The reference names every backup after the
    // time the log was started (srchybrid/Log.cpp:396) and so never deletes any;
    // here the previous .bak is dropped so an unattended daemon cannot fill the
    // config directory.
    const QString bakPath = m_filePath + QStringLiteral(".bak");
    QFile::remove(bakPath);

    if (!QFile::rename(m_filePath, bakPath))
        QFile::remove(m_filePath);

    openLocked();
}

// ---------------------------------------------------------------------------
// Convenience logging functions
// ---------------------------------------------------------------------------

void logInfo(const QString& msg)
{
    qCInfo(lcEmuleGeneral).noquote() << msg;
}

void logWarning(const QString& msg)
{
    qCWarning(lcEmuleGeneral).noquote() << msg;
}

void logError(const QString& msg)
{
    qCCritical(lcEmuleGeneral).noquote() << msg;
}

void logDebug(const QString& msg)
{
    qCDebug(lcEmuleGeneral).noquote() << msg;
}

void logUsenet(const QString& msg)
{
    qCInfo(lcEmuleUsenet).noquote() << msg;
}

void logUsenetWarning(const QString& msg)
{
    qCWarning(lcEmuleUsenet).noquote() << msg;
}

void logUsenetError(const QString& msg)
{
    qCCritical(lcEmuleUsenet).noquote() << msg;
}

void logUsenetDebug(const QString& msg)
{
    qCDebug(lcEmuleUsenet).noquote() << msg;
}

void logEd3k(const QString& msg)
{
    qCInfo(lcEmuleEd3k).noquote() << msg;
}

void logEd3kWarning(const QString& msg)
{
    qCWarning(lcEmuleEd3k).noquote() << msg;
}

void logEd3kError(const QString& msg)
{
    qCCritical(lcEmuleEd3k).noquote() << msg;
}

void logEd3kDebug(const QString& msg)
{
    qCDebug(lcEmuleEd3k).noquote() << msg;
}

void logEd3kKad(const QString& msg)
{
    qCInfo(lcEmuleEd3kKad).noquote() << msg;
}

void logEd3kKadWarning(const QString& msg)
{
    qCWarning(lcEmuleEd3kKad).noquote() << msg;
}

void logEd3kKadDebug(const QString& msg)
{
    qCDebug(lcEmuleEd3kKad).noquote() << msg;
}

void logHoster(const QString& msg)
{
    qCInfo(lcEmuleHoster).noquote() << msg;
}

void logHosterWarning(const QString& msg)
{
    qCWarning(lcEmuleHoster).noquote() << msg;
}

void logHosterError(const QString& msg)
{
    qCCritical(lcEmuleHoster).noquote() << msg;
}

void logHosterDebug(const QString& msg)
{
    qCDebug(lcEmuleHoster).noquote() << msg;
}

void logHosterUpload(const QString& msg)
{
    qCInfo(lcEmuleHosterUpload).noquote() << msg;
}

void logHosterUploadWarning(const QString& msg)
{
    qCWarning(lcEmuleHosterUpload).noquote() << msg;
}

void logHosterUploadDebug(const QString& msg)
{
    qCDebug(lcEmuleHosterUpload).noquote() << msg;
}

void logTorrent(const QString& msg)
{
    qCInfo(lcEmuleTorrent).noquote() << msg;
}

void logTorrentWarning(const QString& msg)
{
    qCWarning(lcEmuleTorrent).noquote() << msg;
}

void logTorrentDebug(const QString& msg)
{
    qCDebug(lcEmuleTorrent).noquote() << msg;
}

void logLeecher(const QString& msg)
{
    qCInfo(lcEmuleLeecher).noquote() << msg;
}

void logStatusInfo(const QString& msg)
{
    qCInfo(lcEmuleStatus).noquote() << msg;
}

void logStatusWarning(const QString& msg)
{
    qCWarning(lcEmuleStatus).noquote() << msg;
}

void logStatusError(const QString& msg)
{
    qCCritical(lcEmuleStatus).noquote() << msg;
}

void logSharedVerbose(const QString& msg)
{
    qCDebug(lcEmuleSharedVerbose).noquote() << msg;
}

void logUssVerbose(const QString& msg)
{
    qCDebug(lcEmuleUssVerbose).noquote() << msg;
}

// ---------------------------------------------------------------------------
// Repeat gate
// ---------------------------------------------------------------------------

QString LogRepeatGate::filter(const QString& key, const QString& msg)
{
    QMutexLocker lock(&m_mutex);
    auto it = m_entries.find(key);
    if (it == m_entries.end()) {
        if (m_entries.size() >= kMaxKeys)
            m_entries.clear();
        it = m_entries.insert(key, {});
        it->since.start();
        return msg;
    }
    if (!it->since.hasExpired(m_windowMs)) {
        ++it->hidden;
        return {};
    }
    const int hidden = std::exchange(it->hidden, 0);
    it->since.start();
    return hidden ? QStringLiteral("%1 (%2 more hidden)").arg(msg).arg(hidden) : msg;
}

// ---------------------------------------------------------------------------
// Console message pattern
// ---------------------------------------------------------------------------

void installConsoleMessagePattern(const QString& processTag)
{
    // Built by concatenation rather than QString::arg: arg() rescans its result
    // for further placeholders, and the pattern is nothing but %{...} tokens.
    // Qt applies this in the default handler only — the message handlers the
    // daemon and the GUI install receive the raw text, so the log tabs and the
    // IPC push are unaffected. QT_MESSAGE_PATTERN still overrides it.
    qSetMessagePattern(QStringLiteral("%{time HH:mm:ss.zzz} [")
                       + processTag.leftJustified(4)
                       + QStringLiteral("] %{if-category}%{category}: %{endif}%{message}"));
}

// ---------------------------------------------------------------------------
// Console log level
// ---------------------------------------------------------------------------

namespace {

std::atomic_int s_consoleLevel{kConsoleLogLevelAll};
QtMessageHandler s_consolePrevious = nullptr;
bool s_consoleFilterInstalled = false;

void consoleFilterHandler(QtMsgType type, const QMessageLogContext& context, const QString& msg)
{
    if (s_consolePrevious && consoleLogAllows(s_consoleLevel, type, context.category))
        s_consolePrevious(type, context, msg);
}

/// "3" -> 3, anything else -1.
int parseLevel(QStringView text)
{
    bool ok = false;
    const int v = text.trimmed().toInt(&ok);
    return ok ? std::clamp(v, 0, kConsoleLogLevelAll) : -1;
}

} // namespace

int consoleLogLevelFromArgs(const QStringList& args)
{
    static constexpr QLatin1StringView kOpt("--log-level");
    for (qsizetype i = 0; i < args.size(); ++i) {
        const QString& a = args.at(i);
        int level = -1;
        if (a == kOpt && i + 1 < args.size())
            level = parseLevel(args.at(i + 1));
        else if (a.startsWith(kOpt + QLatin1Char('=')))
            level = parseLevel(QStringView(a).mid(kOpt.size() + 1));
        if (level >= 0)
            return level;
    }
    if (const int level = parseLevel(qEnvironmentVariable("EMULE_LOG_LEVEL")); level >= 0)
        return level;
    return kConsoleLogLevelAll;
}

bool consoleLogAllows(int level, QtMsgType type, const char* category)
{
    if (type == QtFatalMsg || level >= kConsoleLogLevelAll)
        return true;
    if (level <= 0)
        return false;
    if (type == QtCriticalMsg)
        return true;
    if (type == QtDebugMsg || !category)
        return false;
    const auto is = [category](const char* name) { return std::strcmp(category, name) == 0; };
    if (is("emule.status") || is("emule.server"))
        return true;
    return level >= 2 && is("emule.general");
}

void installConsoleLogFilter(int level)
{
    level = std::clamp(level, 0, kConsoleLogLevelAll);
    s_consoleLevel = level;
    if (level == kConsoleLogLevelAll || s_consoleFilterInstalled)
        return;
    s_consoleFilterInstalled = true;
    s_consolePrevious = qInstallMessageHandler(consoleFilterHandler);
}

int consoleLogLevel()
{
    return s_consoleLevel;
}

// ---------------------------------------------------------------------------
// Async console
// ---------------------------------------------------------------------------

namespace {

constexpr qsizetype kAsyncConsoleMaxBytes = 8 * 1024 * 1024;

/// Leaked on purpose: the worker is detached and may sit in a blocked write at exit.
struct AsyncConsole {
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable drained;
    std::deque<QByteArray> lines;
    qsizetype bytes = 0;
    qint64 dropped = 0;
    bool writing = false;
    QtMessageHandler previous = nullptr;
};
AsyncConsole* s_asyncConsole = nullptr;

void asyncConsoleRun(AsyncConsole* c)
{
    std::unique_lock lock(c->mutex);
    for (;;) {
        c->wake.wait(lock, [c] { return !c->lines.empty() || c->dropped > 0; });
        std::deque<QByteArray> batch;
        batch.swap(c->lines);
        c->bytes = 0;
        const qint64 dropped = std::exchange(c->dropped, 0);
        c->writing = true;
        lock.unlock();
        if (dropped > 0)
            std::fprintf(stderr, "[%lld console lines dropped: terminal not reading]\n", dropped);
        for (const QByteArray& line : batch)
            std::fwrite(line.constData(), 1, size_t(line.size()), stderr);
        std::fflush(stderr);
        lock.lock();
        c->writing = false;
        if (c->lines.empty())
            c->drained.notify_all();
    }
}

void asyncConsoleHandler(QtMsgType type, const QMessageLogContext& context, const QString& msg)
{
    AsyncConsole* c = s_asyncConsole;
    if (type == QtFatalMsg) {
        flushAsyncConsole(1000);
        c->previous(type, context, msg);
        return;
    }
    // Formatted here: the time and thread are the caller's
    QByteArray line = qFormatLogMessage(type, context, msg).toLocal8Bit();
    line.append('\n');
    std::lock_guard lock(c->mutex);
    if (c->bytes + line.size() > kAsyncConsoleMaxBytes) {
        ++c->dropped;
        c->wake.notify_one();
        return;
    }
    c->bytes += line.size();
    c->lines.push_back(std::move(line));
    c->wake.notify_one();
}

/// Mirrors Qt's own test: stderr output only with a terminal (or forced).
bool consoleWritesStderr()
{
    if (qEnvironmentVariableIntValue("QT_FORCE_STDERR_LOGGING"))
        return true;
#ifdef Q_OS_WIN
    return GetConsoleWindow() != nullptr;
#else
    const int tty = ::open("/dev/tty", O_RDONLY | O_NOCTTY | O_CLOEXEC);
    if (tty < 0)
        return false;
    ::close(tty);
    return true;
#endif
}

} // namespace

void installAsyncConsole()
{
    if (s_asyncConsole || !consoleWritesStderr())
        return;
    auto* c = new AsyncConsole;
    s_asyncConsole = c;
    std::thread(asyncConsoleRun, c).detach();
    c->previous = qInstallMessageHandler(asyncConsoleHandler);
    std::atexit([] { flushAsyncConsole(1000); });
}

void flushAsyncConsole(int timeoutMs)
{
    AsyncConsole* c = s_asyncConsole;
    if (!c)
        return;
    std::unique_lock lock(c->mutex);
    c->drained.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                        [c] { return c->lines.empty() && c->dropped == 0 && !c->writing; });
}

// ---------------------------------------------------------------------------
// Rotating log file sink
// ---------------------------------------------------------------------------
//
// Ten files per process, mirroring the reference's theLog / theVerboseLog
// (srchybrid/Emule.cpp:528-533) plus dedicated Kad, Usenet, ed3k, ed3k Kad, hoster, hoster upload, torrent and leecher logs.
// Disabled until a process opts in.

namespace {

/// One file per channel; kSinkSuffix names it after the base name.
enum Sink { SinkLog, SinkVerbose, SinkKad, SinkUsenet, SinkEd3k, SinkEd3kKad, SinkHoster, SinkHosterUpload, SinkTorrent, SinkLeecher, SinkCount };
constexpr const char* kSinkSuffix[SinkCount] = {".log", "_Verbose.log", "_Kad.log", "_Usenet.log",
                                                "_Ed3k.log", "_Ed3kKad.log", "_Hoster.log", "_HosterUpload.log", "_Torrent.log",
                                                "_Leecher.log"};

// Write lock to open/close, read lock to write a line: each LogFile has its own
// mutex, so threads logging to different files never wait on each other.
// Both leaked: the detached worker may still sit in a write when the statics go.
QReadWriteLock& s_sinkLock = *new QReadWriteLock;
/// SinkLog: non-debug lines; SinkVerbose: debug lines of the rest
std::array<LogFile, SinkCount>& s_sinks = *new std::array<LogFile, SinkCount>;
std::atomic_bool s_sinkEnabled = false;

void closeSinksLocked()
{
    for (auto& f : s_sinks)
        f.close();
}

/// Lines on their way to the files: a slow config disk held up the core thread per line.
/// Leaked like AsyncConsole, for the same reason.
struct SinkQueue {
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable drained;
    std::deque<std::pair<Sink, QByteArray>> lines;
    qsizetype bytes = 0;
    qint64 dropped = 0;
    bool writing = false;
};
constexpr qsizetype kSinkQueueMaxBytes = 8 * 1024 * 1024;
constexpr int kSinkCloseWaitMs = 5000;

void sinkQueueRun(SinkQueue* q)
{
    std::unique_lock lock(q->mutex);
    for (;;) {
        q->wake.wait(lock, [q] { return !q->lines.empty() || q->dropped > 0; });
        std::deque<std::pair<Sink, QByteArray>> batch;
        batch.swap(q->lines);
        q->bytes = 0;
        const qint64 dropped = std::exchange(q->dropped, 0);
        q->writing = true;
        lock.unlock();
        {
            QReadLocker files(&s_sinkLock);   // open ones only: closed, append() does nothing
            std::array<bool, SinkCount> touched{};
            for (const auto& [sink, line] : batch) {
                s_sinks[sink].append(line, /*flush*/ false);
                touched[sink] = true;
            }
            if (dropped > 0)
                s_sinks[SinkLog].append(LogFile::format({}, QStringLiteral("%1 log lines dropped: disk too slow").arg(dropped)));
            for (int i = 0; i < SinkCount; ++i)
                if (touched[std::size_t(i)])
                    s_sinks[std::size_t(i)].flush();
        }
        batch.clear();
        lock.lock();
        q->writing = false;
        if (q->lines.empty())
            q->drained.notify_all();
    }
}

SinkQueue& sinkQueue()
{
    static SinkQueue* const queue = [] {
        auto* q = new SinkQueue;
        std::thread(sinkQueueRun, q).detach();
        std::atexit([] {
            s_sinkEnabled = false;   // what is queued still goes out
            flushLogFileSink(1000);
        });
        return q;
    }();
    return *queue;
}

} // namespace

void flushLogFileSink(int timeoutMs)
{
    SinkQueue& q = sinkQueue();
    std::unique_lock lock(q.mutex);
    q.drained.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                       [&q] { return q.lines.empty() && q.dropped == 0 && !q.writing; });
}

void applyLogFileSink(const QString& dir, const QString& baseName,
                      bool enabled, uint32 maxSize)
{
    flushLogFileSink(kSinkCloseWaitMs);   // the lines so far, to the files so far
    QString failedPath;
    {
        QWriteLocker lock(&s_sinkLock);
        s_sinkEnabled = false;
        closeSinksLocked();

        if (!enabled)
            return;

        const QString base = QDir(dir).filePath(baseName);
        for (int i = 0; i < SinkCount && failedPath.isEmpty(); ++i) {
            const QString path = base + QLatin1StringView(kSinkSuffix[i]);
            if (!s_sinks[std::size_t(i)].create(path, maxSize))
                failedPath = path;
        }
        s_sinkEnabled = failedPath.isEmpty();
        if (!s_sinkEnabled)
            closeSinksLocked();
    }

    // Reported outside the lock, and never from writeToLogFileSink(): that runs
    // inside the Qt message handler, where logging again would recurse.
    if (!failedPath.isEmpty())
        logError(QStringLiteral("Cannot open log file %1 — disk logging is off").arg(failedPath));
}

void writeToLogFileSink(QtMsgType type, const char* category, const QString& msg)
{
    // Kad is its own channel everywhere else — its own GUI tab, its own filter
    // rule — so it gets its own file rather than drowning the verbose log, which
    // it would otherwise dominate. Tested before the severity split so a future
    // qCWarning(lcEmuleKad) lands here too, exactly as it would in the Kad tab.
    // Usenet, ed3k, ed3k Kad, hoster, torrent and leecher likewise (ed3k: its debug lines too).
    const auto is = [category](const char* name) { return category && std::strcmp(category, name) == 0; };
    Sink sink = SinkLog;
    if (is("emule.kad"))
        sink = SinkKad;
    else if (is("emule.usenet"))
        sink = SinkUsenet;
    else if (is("emule.ed3k"))
        sink = SinkEd3k;
    else if (is("emule.ed3k.kad"))
        sink = SinkEd3kKad;
    else if (is("emule.hoster"))
        sink = SinkHoster;
    else if (is("emule.hoster.upload"))
        sink = SinkHosterUpload;
    else if (is("emule.torrent"))
        sink = SinkTorrent;
    else if (is("emule.leecher"))
        sink = SinkLeecher;
    // Debug is the reference's LOG_DEBUG: it goes to the verbose log only.
    else if (type == QtDebugMsg)
        sink = SinkVerbose;

    if (!s_sinkEnabled.load(std::memory_order_acquire))
        return;
    QByteArray line = LogFile::format(category ? QLatin1StringView(category) : QLatin1StringView{}, msg);
    SinkQueue& q = sinkQueue();
    {
        std::lock_guard lock(q.mutex);
        if (q.bytes + line.size() > kSinkQueueMaxBytes) {
            ++q.dropped;
        } else {
            q.bytes += line.size();
            q.lines.emplace_back(sink, std::move(line));
        }
    }
    q.wake.notify_one();
    if (type == QtFatalMsg)
        flushLogFileSink(1000);   // the process ends next
}

void closeLogFileSink()
{
    flushLogFileSink(kSinkCloseWaitMs);
    QWriteLocker lock(&s_sinkLock);
    s_sinkEnabled = false;
    closeSinksLocked();
}

namespace {

QtMessageHandler s_sinkPreviousHandler = nullptr;
bool s_sinkHandlerInstalled = false;

void sinkMessageHandler(QtMsgType type, const QMessageLogContext& context, const QString& msg)
{
    // Same filter as the GUI log tabs, so the file is a faithful record of them
    // and Qt's own qt.* noise stays out.
    const char* cat = context.category ? context.category : "";
    if (std::strncmp(cat, "emule.", 6) == 0)
        writeToLogFileSink(type, cat, msg);

    if (s_sinkPreviousHandler)
        s_sinkPreviousHandler(type, context, msg);
}

} // namespace

void installLogFileMessageHandler()
{
    // Installing twice would make the handler chain to itself and recurse.
    if (s_sinkHandlerInstalled)
        return;
    s_sinkHandlerInstalled = true;
    s_sinkPreviousHandler = qInstallMessageHandler(sinkMessageHandler);
}

// ---------------------------------------------------------------------------
// Gated server-verbose logging
// ---------------------------------------------------------------------------

static bool s_serverVerboseEnabled = false;

void logServerVerbose(const QString& msg)
{
    if (s_serverVerboseEnabled)
        qCDebug(lcEmuleServerVerbose).noquote() << msg;
}

void setServerVerboseLogging(bool enabled)
{
    s_serverVerboseEnabled = enabled;
}

bool isServerVerboseLoggingEnabled()
{
    return s_serverVerboseEnabled;
}

} // namespace eMule
