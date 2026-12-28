#include "pch.h"
/// @file WinDirWatcher.cpp
/// @brief Windows directory watches that leave the watched folders renamable — implementation.

#include "files/WinDirWatcher.h"

#ifdef Q_OS_WIN

#include "utils/PathUtils.h"

#include <QWinEventNotifier>

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>

namespace eMule {

using SharedDirState::DirIndex;
using SharedDirState::cleanDir;
using SharedDirState::dirKey;
using SharedDirState::isBelowKey;
using SharedDirState::parentKey;

namespace {

constexpr DWORD kBufferBytes = 64 * 1024;   // the most a network drive takes
constexpr int kMaxDrain = 100;

DWORD attributesOf(const QString& path)
{
    const QString native = nativeLongPath(path);
    return ::GetFileAttributesW(reinterpret_cast<LPCWSTR>(native.utf16()));
}

bool isDirectory(const QString& path)
{
    const DWORD a = attributesOf(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

/// A link, junction or mount point at @p dir or between it and @p top (a dirKey)
bool isBehindLink(const QString& dir, const QString& top)
{
    for (QString p = cleanDir(dir); !p.isEmpty() && dirKey(p) != top; p = parentKey(p)) {
        const DWORD a = attributesOf(p);
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT))
            return true;
    }
    return false;
}

/// Where the directory behind @p handle is now; empty when deleted
QString currentPath(HANDLE handle)
{
    std::wstring buf(MAX_PATH, L'\0');
    DWORD n = ::GetFinalPathNameByHandleW(handle, buf.data(), DWORD(buf.size()), FILE_NAME_NORMALIZED);
    if (n >= buf.size()) {
        buf.resize(n + 1);
        n = ::GetFinalPathNameByHandleW(handle, buf.data(), DWORD(buf.size()), FILE_NAME_NORMALIZED);
    }
    return n < buf.size() ? QString::fromWCharArray(buf.data(), qsizetype(n)) : QString();
}

/// Events may name a folder by its 8.3 name
QString longPath(const QString& path)
{
    const QString native = nativeLongPath(path);
    std::wstring buf(32768, L'\0');
    const DWORD n = ::GetLongPathNameW(reinterpret_cast<LPCWSTR>(native.utf16()), buf.data(), DWORD(buf.size()));
    if (n == 0 || n >= buf.size())
        return path;
    QString out = QString::fromWCharArray(buf.data(), qsizetype(n));
    if (out.startsWith(QLatin1StringView("\\\\?\\UNC\\")))
        out.replace(0, 8, QStringLiteral("\\\\"));
    else if (out.startsWith(QLatin1StringView("\\\\?\\")))
        out.remove(0, 4);
    return out.replace(u'\\', u'/');
}

} // namespace

struct WinDirWatcher::Watch {
    QString top;
    QString topKey;
    QString openedAt;   // currentPath() when opened
    bool tree = false;
    DirIndex dirs;      // the directories it reports
    HANDLE handle = INVALID_HANDLE_VALUE;
    HANDLE event = nullptr;
    OVERLAPPED overlapped{};
    std::vector<DWORD> buffer = std::vector<DWORD>(kBufferBytes / sizeof(DWORD));
    std::unique_ptr<QWinEventNotifier> notifier;
    bool reading = false;

    Watch() = default;
    Watch(const Watch&) = delete;
    Watch& operator=(const Watch&) = delete;

    ~Watch()
    {
        // may be called from its own signal
        if (notifier) {
            notifier->setEnabled(false);
            notifier->disconnect();
            notifier.release()->deleteLater();
        }
        if (reading) {
            // the OS writes into the buffer until the read has ended
            ::CancelIoEx(handle, &overlapped);
            DWORD n = 0;
            ::GetOverlappedResult(handle, &overlapped, &n, TRUE);
        }
        if (handle != INVALID_HANDLE_VALUE)
            ::CloseHandle(handle);
        if (event)
            ::CloseHandle(event);
    }

    bool read()
    {
        overlapped = {};
        overlapped.hEvent = event;
        // names only: a download written in a shared folder is no change of it
        reading = ::ReadDirectoryChangesW(handle, buffer.data(), kBufferBytes, tree,
                                          FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME,
                                          nullptr, &overlapped, nullptr) != 0;
        return reading;
    }

    [[nodiscard]] bool isInPlace() const { return currentPath(handle) == openedAt; }
};

WinDirWatcher::WinDirWatcher(std::function<void(const QString&)> changed)
    : m_changed(std::move(changed))
{
}

WinDirWatcher::~WinDirWatcher() = default;

bool WinDirWatcher::takes(const QString& dir)
{
    const QString path = cleanDir(dir);
    if (path.size() < 2 || path.at(1) != u':')
        return true;
    const std::array<wchar_t, 4> root{wchar_t(path.at(0).unicode()), L':', L'\\', L'\0'};
    return ::GetDriveTypeW(root.data()) != DRIVE_REMOVABLE;
}

bool WinDirWatcher::add(const QString& dir)
{
    if (contains(dir))
        return true;
    const QString key = dirKey(dir);
    // still open for directories below it
    if (const auto it = m_watches.constFind(key); it != m_watches.constEnd() && (*it)->isInPlace()) {
        (*it)->dirs.add(dir);
        m_dirs.insert(key, it->get());
        return true;
    }
    if (Watch* above = covering(dir)) {
        if (!above->tree) {
            // fixed when opened: a new one takes its place
            const QString top = above->top;
            Watch* wider = open(top, true);
            if (!wider)
                return false;
            above = wider;
        }
        above->dirs.add(dir);
        m_dirs.insert(key, above);
        // looked at once it is watched: it may have gone just before
        if (isDirectory(dir))
            return true;
        remove(dir);
        return false;
    }
    Watch* own = open(dir, m_tops.hasBelowKey(key));
    if (!own)
        return false;
    own->dirs.add(dir);
    m_dirs.insert(key, own);
    if (own->tree)
        takeOverBelow(own);
    return true;
}

void WinDirWatcher::remove(const QString& dir)
{
    Watch* watch = m_dirs.take(dirKey(dir));
    if (!watch)
        return;
    watch->dirs.remove(dir);
    if (watch->dirs.isEmpty())
        close(watch);
}

bool WinDirWatcher::contains(const QString& dir)
{
    Watch* watch = m_dirs.value(dirKey(dir));
    if (!watch)
        return false;
    // a renamed top takes its handle along
    if (watch->isInPlace())
        return true;
    lose(watch);
    return false;
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

WinDirWatcher::Watch* WinDirWatcher::covering(const QString& dir) const
{
    for (QString up = parentKey(dirKey(dir)); !up.isEmpty(); up = parentKey(up)) {
        Watch* watch = m_dirs.value(up);
        if (!watch)
            if (const auto it = m_watches.constFind(up); it != m_watches.constEnd())
                watch = it->get();
        if (watch)
            return isBehindLink(dir, up) || !watch->isInPlace() ? nullptr : watch;
    }
    return nullptr;
}

WinDirWatcher::Watch* WinDirWatcher::open(const QString& top, bool tree)
{
    auto watch = std::make_shared<Watch>();
    watch->top = top;
    watch->topKey = dirKey(top);
    watch->tree = tree;
    const QString native = nativeLongPath(top);
    watch->handle = ::CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), FILE_LIST_DIRECTORY,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
    if (watch->handle == INVALID_HANDLE_VALUE)
        return nullptr;
    watch->event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!watch->event)
        return nullptr;
    watch->openedAt = currentPath(watch->handle);
    if (!watch->read())
        return nullptr;   // a file, or a file system that can't
    Watch* raw = watch.get();
    watch->notifier = std::make_unique<QWinEventNotifier>(watch->event);
    QObject::connect(watch->notifier.get(), &QWinEventNotifier::activated, watch->notifier.get(),
                     [this, raw] { onReady(raw); });

    // one for the same top is replaced; both read meanwhile, so nothing is missed
    const std::shared_ptr<Watch> old = m_watches.take(raw->topKey);
    m_watches.insert(raw->topKey, std::move(watch));
    m_tops.add(top);
    if (old)
        moveInto(old.get(), raw);
    return raw;
}

void WinDirWatcher::takeOverBelow(Watch* to)
{
    QList<Watch*> below;
    for (const auto& w : std::as_const(m_watches))
        if (isBelowKey(w->topKey, to->topKey) && !isBehindLink(w->top, to->topKey))
            below.append(w.get());
    for (Watch* from : std::as_const(below)) {
        moveInto(from, to);
        close(from);
    }
}

void WinDirWatcher::moveInto(Watch* from, Watch* to)
{
    from->notifier->setEnabled(false);
    // a moved one names its directories wrongly
    bool ended = !from->isInPlace();
    for (int i = 0; i < kMaxDrain && !ended; ++i) {
        ::CancelIoEx(from->handle, &from->overlapped);
        DWORD n = 0;
        const bool seen = ::GetOverlappedResult(from->handle, &from->overlapped, &n, TRUE) != 0;
        from->reading = false;
        if (!seen) {
            ended = ::GetLastError() == ERROR_OPERATION_ABORTED;
            break;
        }
        process(from, n);
        if (!from->read())
            break;
    }
    const QStringList dirs = from->dirs.dirs();
    for (const QString& dir : dirs) {
        to->dirs.add(dir);
        m_dirs.insert(dirKey(dir), to);
    }
    from->dirs = {};
    if (!ended || !to->isInPlace())
        for (const QString& dir : dirs)
            m_changed(dir);
}

void WinDirWatcher::onReady(Watch* watch)
{
    if (!watch->reading)
        return;
    DWORD n = 0;
    const bool ok = ::GetOverlappedResult(watch->handle, &watch->overlapped, &n, FALSE) != 0;
    const DWORD error = ok ? ERROR_SUCCESS : ::GetLastError();
    if (error == ERROR_IO_INCOMPLETE)
        return;
    watch->reading = false;
    if (!ok && error != ERROR_NOTIFY_ENUM_DIR) {
        lose(watch);   // the top was deleted, or the drive went
        return;
    }
    process(watch, ok ? n : 0);
    if (watch->dirs.isEmpty())
        close(watch);
    else if (!watch->read())
        lose(watch);
}

void WinDirWatcher::process(Watch* watch, quint32 bytes)
{
    if (bytes == 0) {   // more than the buffer holds: anything may have changed
        for (const QString& dir : watch->dirs.dirs())
            m_changed(dir);
        return;
    }
    QSet<QString> changed;   // keys
    QHash<QString, QString> longNames;
    QString lastKey;
    QString prefix = cleanDir(watch->top);
    if (!prefix.endsWith(u'/'))
        prefix += u'/';
    const auto* const data = reinterpret_cast<const std::byte*>(watch->buffer.data());
    for (quint32 at = 0;;) {
        const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(data + at);
        QString path = QString::fromWCharArray(info->FileName, qsizetype(info->FileNameLength / sizeof(WCHAR)));
        path.replace(u'\\', u'/');
        path.prepend(prefix);
        const qsizetype slash = path.lastIndexOf(u'/');
        if (const QString parent = path.left(slash); parent.contains(u'~')) {
            auto it = longNames.constFind(parent);
            if (it == longNames.constEnd())
                it = longNames.insert(parent, longPath(parent));
            path = *it + path.mid(slash);
        }
        const QString key = dirKey(path);
        if (key != lastKey) {
            if (const QString parent = parentKey(key); watch->dirs.containsKey(parent))
                changed.insert(parent);
        }
        lastKey = key;
        // a watched directory itself, or one above it
        if (watch->dirs.containsKey(key) || watch->dirs.hasBelowKey(key)) {
            const bool gone = info->Action == FILE_ACTION_REMOVED || info->Action == FILE_ACTION_RENAMED_OLD_NAME;
            for (const QString& dir : watch->dirs.dirs()) {
                const QString k = dirKey(dir);
                if (k != key && !isBelowKey(k, key))
                    continue;
                if (gone) {
                    watch->dirs.remove(dir);
                    m_dirs.remove(k);
                    changed.remove(k);
                    m_changed(dir);
                } else {
                    changed.insert(k);
                }
            }
        }
        if (info->NextEntryOffset == 0)
            break;
        at += info->NextEntryOffset;
    }
    for (const QString& key : std::as_const(changed))
        m_changed(watch->dirs.dirOfKey(key));
}

void WinDirWatcher::lose(Watch* watch)
{
    const QStringList dirs = watch->dirs.dirs();
    for (const QString& dir : dirs)
        m_dirs.remove(dirKey(dir));
    close(watch);
    for (const QString& dir : dirs)
        m_changed(dir);
}

void WinDirWatcher::close(Watch* watch)
{
    m_tops.remove(watch->top);
    m_watches.remove(QString(watch->topKey));   // the key goes with it
}

} // namespace eMule

#endif // Q_OS_WIN
