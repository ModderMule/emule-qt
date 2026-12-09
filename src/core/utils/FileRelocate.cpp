#include "pch.h"

#include "utils/FileRelocate.h"
#include "utils/Log.h"
#include "utils/PathUtils.h"
#include "utils/StringUtils.h"
#include "utils/SafeRemove.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <optional>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <qt_windows.h>
#else
#include <cstdio>
#endif

namespace eMule {

namespace {

/// Room for @p need bytes in @p dir's volume; empty, else why not.
QString checkRoom(const QString& dir, std::uint64_t need)
{
    if (const std::optional<std::uint64_t> free = tryFreeDiskSpace(dir); free && *free < need)
        return QStringLiteral("not enough disk space (%1 free, %2 needed)")
            .arg(formatByteSize(qint64(*free)), formatByteSize(qint64(need)));
    return {};
}

/// A sparse-keeping copy of @p src to @p dst through a staged name; @p permille: how far,
/// of @p total bytes with @p base already done (total 0: this file alone).
QString copyFile(const QString& src, const QString& dst, std::atomic<int>* permille = nullptr,
                 std::uint64_t base = 0, std::uint64_t total = 0)
{
    const QString staged = dst + QStringLiteral(".moving");
    QFile in(src);
    QFile out(staged);
    if (!in.open(QIODevice::ReadOnly))
        return in.errorString();
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return out.errorString();
    const qint64 size = in.size();
    if (total == 0)
        total = std::uint64_t(size);
    QString error;
    if (!out.resize(size))
        error = out.errorString();
    constexpr qint64 kChunk = 4 * 1024 * 1024;
    QByteArray buf;
    for (qint64 pos = 0; error.isEmpty() && pos < size; pos += kChunk) {
        if (permille)
            permille->store(int((base + std::uint64_t(pos)) * 1000 / total), std::memory_order_relaxed);
        if (QThread::currentThread()->isInterruptionRequested()) {
            error = QStringLiteral("interrupted");
            break;
        }
        buf = in.read(std::min(kChunk, size - pos));
        if (buf.isEmpty()) {
            error = in.errorString();
            break;
        }
        if (std::ranges::all_of(buf, [](char c) { return c == 0; }))
            continue;   // a hole stays a hole
        if (!out.seek(pos) || out.write(buf) != buf.size())
            error = out.errorString();
    }
    if (error.isEmpty() && !out.flush())
        error = out.errorString();
    out.close();
    if (error.isEmpty()) {
        QFile::remove(dst);
        if (!QFile::rename(staged, dst))
            error = QStringLiteral("cannot rename %1").arg(staged);
    }
    if (!error.isEmpty())
        QFile::remove(staged);
    return error;
}

/// One more try at removeWhenFree()'s @p path in kRemoveRetryMs; @p born tells it from
/// a new file that took the name meanwhile.
void retryRemove(const QString& path, const QDateTime& born, int left)
{
    QTimer::singleShot(kRemoveRetryMs, QCoreApplication::instance(), [path, born, left] {
        const QFileInfo fi(path);
        if (!fi.exists() || fi.birthTime() != born)
            return;
        if (QFile::remove(path)) {
            logInfo(QStringLiteral("Removed the leftover %1").arg(path));
            return;
        }
        if (left > 1)
            retryRemove(path, born, left - 1);
        else
            logWarning(QStringLiteral("Could not remove %1: still in use").arg(path));
    });
}

/// The same for removeDirTreeWhenFree().
void retryRemoveDir(const QString& path, int left)
{
    QTimer::singleShot(kRemoveRetryMs, QCoreApplication::instance(), [path, left] {
        if (!QFileInfo::exists(path) || removeDirTree(path))
            return;
        if (left > 1)
            retryRemoveDir(path, left - 1);
        else
            logWarning(QStringLiteral("Could not remove %1: still in use").arg(path));
    });
}

} // namespace

bool renameOnVolume(const QString& src, const QString& dst)
{
    if (QFile::exists(dst))
        return false;   // POSIX rename would replace it
#ifdef Q_OS_WIN
    // std::filesystem::rename copies across volumes here (MOVEFILE_COPY_ALLOWED), on the caller's thread
    const QString from = nativeLongPath(src);
    const QString to = nativeLongPath(dst);
    return MoveFileExW(reinterpret_cast<LPCWSTR>(from.utf16()), reinterpret_cast<LPCWSTR>(to.utf16()), 0) != 0;
#else
    // was: std::filesystem::path(u16string), which throws on a lone surrogate
    return std::rename(QFile::encodeName(src).constData(), QFile::encodeName(dst).constData()) == 0;
#endif
}

QString relocateFile(const QString& src, const QString& dst, std::uint64_t floor, bool removeSource, bool* renamed,
                     std::uint64_t dataSize, std::atomic<int>* permille)
{
    if (renamed)
        *renamed = false;
    if (!QFile::exists(src))
        return QStringLiteral("%1 is missing").arg(src);
    QDir().mkpath(QFileInfo(dst).absolutePath());
    QFile::remove(dst);
    // was: QFile::rename, which copies across volumes itself: no room check, holes filled
    if (renameOnVolume(src, dst)) {
        if (renamed)
            *renamed = true;
        if (permille)
            permille->store(1000, std::memory_order_relaxed);
        return {};
    }
    // another volume
    const std::uint64_t size = dataSize ? dataSize : std::uint64_t(QFileInfo(src).size());
    if (QString error = checkRoom(QFileInfo(dst).absolutePath(), size + floor);
        !error.isEmpty())
        return error;
    if (QString error = copyFile(src, dst, permille); !error.isEmpty())
        return error;
    if (permille)
        permille->store(1000, std::memory_order_relaxed);
    if (removeSource)
        (void)removeWhenFree(src);   // a reader may still hold it (Windows)
    return {};
}

QString relocateDir(const QString& from, const QString& to, std::uint64_t floor, std::atomic<int>* permille)
{
    if (QFileInfo::exists(to))
        return QStringLiteral("%1 already exists").arg(to);
    if (!QFileInfo::exists(from))
        return QDir().mkpath(to) ? QString() : QStringLiteral("cannot create %1").arg(to);
    QDir().mkpath(QFileInfo(to).absolutePath());
    if (QDir().rename(from, to)) {
        if (permille)
            permille->store(1000, std::memory_order_relaxed);
        return {};
    }

    std::uint64_t total = 0;
    for (QDirIterator it(from, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories); it.hasNext();)
        total += std::uint64_t(it.nextFileInfo().size());
    QString error = checkRoom(QFileInfo(to).absolutePath(), total + floor);
    std::uint64_t done = 0;
    for (QDirIterator it(from, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories); error.isEmpty() && it.hasNext();) {
        const QString src = it.next();
        const QString dst = to + src.mid(from.size());
        QDir().mkpath(QFileInfo(dst).absolutePath());
        error = copyFile(src, dst, total ? permille : nullptr, done, total);
        done += std::uint64_t(it.fileInfo().size());
    }
    if (!error.isEmpty()) {
        removeDirTree(to);
        return error;
    }
    removeDirTree(from);
    if (permille)
        permille->store(1000, std::memory_order_relaxed);
    return {};
}

bool removeWhenFree(const QString& path)
{
    if (QFile::remove(path) || !QFile::exists(path))
        return true;
    if (!QCoreApplication::instance())
        return false;
    logDebug(QStringLiteral("%1 is still in use, removing it later").arg(path));
    retryRemove(path, QFileInfo(path).birthTime(), kRemoveRetries);
    return false;
}

bool removeDirTreeWhenFree(const QString& path)
{
    if (!unsafeDirTreeReason(path).isEmpty())
        return removeDirTree(path);   // refused, logged
    if (!QFileInfo::exists(path) || removeDirTree(path))
        return true;
    if (QCoreApplication::instance())
        retryRemoveDir(path, kRemoveRetries);
    return false;
}

} // namespace eMule
