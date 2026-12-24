#include "Ed3kHosterUnpack.h"

#include "archive/ArchiveContentsHook.h"
#include "archive/ArchiveReader.h"
#include "post/UsenetPostProcessor.h"
#include "post/UsenetUnpacker.h"
#include "prefs/Preferences.h"
#include "utils/SafeRemove.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QThread>

#include <algorithm>

namespace eMule::ed3k {

namespace {

/// Moves @p from to @p to through the share scan's staging suffix: a copy across
/// volumes is never visible under a shareable name.
bool publishFile(const QString& from, const QString& to, bool overwrite)
{
    const QString staged = to + QString(Preferences::kUsenetPartSuffix);
    QFile::remove(staged);
    if (!QFile::rename(from, staged)) {
        if (!QFile::copy(from, staged)) {
            QFile::remove(staged);
            return false;
        }
        QFile::remove(from);
    }
    // the new file is whole beside it before the old one goes
    if (overwrite && QFileInfo::exists(to) && !QFile::remove(to)) {
        QFile::remove(staged);   // in use (Windows)
        return false;
    }
    return QFile::rename(staged, to);
}

} // namespace

bool Ed3kHosterUnpack::isArchive(const QString& fileName)
{
    return usenet::UsenetUnpacker::isArchiveVolume(fileName);
}

QString Ed3kHosterUnpack::setKey(const QString& fileName)
{
    const auto pos = usenet::UsenetUnpacker::volumePositionOf(fileName);
    return pos.index >= 0 ? pos.baseName : QString();
}

QList<Ed3kHosterUnpack::Set> Ed3kHosterUnpack::setsIn(const QString& dir)
{
    QList<Set> out;
    for (const usenet::ArchiveSet& s : usenet::UsenetUnpacker::findArchiveSets(dir))
        out.append({s.firstVolume, s.volumes, s.headless});
    return out;
}

bool Ed3kHosterUnpack::isSplitVolume(const QString& fileName)
{
    const auto pos = usenet::UsenetUnpacker::volumePositionOf(fileName);
    return pos.index > 0 || (pos.index == 0 && pos.first > 0);
}

bool Ed3kHosterUnpack::gapless(const Set& set)
{
    if (set.headless || set.volumes.isEmpty())
        return false;
    int next = -1;
    for (const QString& v : set.volumes) {
        const int index = usenet::UsenetUnpacker::volumePositionOf(QFileInfo(v).fileName()).index;
        if (next >= 0 && index != next)
            return false;
        next = index + 1;
    }
    return true;
}

bool Ed3kHosterUnpack::extractedTo(const QString& dir, const QStringList& files, const QString& destDir,
                                   const QSet<QString>& only)
{
    const auto sets = setsIn(dir);
    const auto set = std::ranges::find_if(sets, [&files](const Set& s) {
        return std::ranges::all_of(files, [&s](const QString& f) { return s.volumes.contains(QFileInfo(f).absoluteFilePath()); });
    });
    if (files.isEmpty() || destDir.isEmpty() || set == sets.end() || !gapless(*set))
        return false;
    ArchiveReader reader;
    if (!reader.open(set->volumes) || !reader.lastError().isEmpty())
        return false;
    int found = 0;
    for (int i = 0; i < reader.entryCount(); ++i) {
        const QString name = reader.entryName(i);
        if (reader.entryIsDir(i) || (!only.isEmpty() && !only.contains(ArchiveReader::normalizedEntryPath(name))))
            continue;
        const QFileInfo there(ArchiveReader::safeEntryPath(destDir, name));
        if (!there.isFile() || std::uint64_t(there.size()) != reader.entrySize(i))
            return false;
        ++found;
    }
    return found > 0;
}

bool Ed3kHosterUnpack::start(const HosterUnpackJob& job)
{
    if (busy() || job.firstVolume.isEmpty())
        return false;
    m_running = job.firstVolume;
    QPointer<Ed3kHosterUnpack> self(this);
    // own thread: in the global pool it queued behind hash checks and moves (stuck "Unpacking")
    // was: QThreadPool::globalInstance()->start([self, job] {
    QThread* worker = QThread::create([self, job] {
        const auto report = [self, key = job.firstVolume](int percent) {
            QMetaObject::invokeMethod(QCoreApplication::instance(), [self, key, percent] {
                if (self)
                    emit self->progress(key, percent);
            }, Qt::QueuedConnection);
        };
        HosterUnpackResult r = run(job, report);
        // never to self: it may go while this posts
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, r = std::move(r)] {
            if (!self)
                return;
            self->m_running.clear();
            emit self->finished(r);
        }, Qt::QueuedConnection);
    });
    worker->setObjectName(QStringLiteral("hoster unpack"));
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
    return true;
}

HosterUnpackResult Ed3kHosterUnpack::run(const HosterUnpackJob& job, const std::function<void(int)>& progress)
{
    HosterUnpackResult r;
    r.firstVolume = job.firstVolume;
    removeDirTree(job.scratchDir);
    if (!QDir().mkpath(job.scratchDir)) {
        r.error = QStringLiteral("cannot create %1").arg(job.scratchDir);
        return r;
    }

    usenet::UsenetUnpacker unpacker;
    if (progress)
        unpacker.setProgressCallback([&progress](int percent, const QString&) { progress(percent); });
    // the unpacker tries every password in turn, per set
    usenet::UsenetUnpacker::Options options;
    options.passwords = QStringList{job.password} + job.passwords;
    options.skipFirstVolumes = job.skip;
    options.externalTool = job.externalTool;
    options.nestedDepth = job.nestedDepth;
    options.onlyEntries = job.onlyEntries;
    const auto u = unpacker.unpackAll(job.archiveDir, job.scratchDir, options);
    if (!u.ok || u.nothingToDo) {
        r.passwordRequired = u.passwordRequired;
        r.error = u.nothingToDo ? QStringLiteral("the first volume is missing") : u.error;
        removeDirTree(job.scratchDir);
        return r;
    }
    // the contents records (hoster.md §6.1), hashed in the unpack's own read
    u.commitContents();

    // inner archives that were opened live in scratch: drop them, or keep them
    // beside their contents when the user keeps archives
    const QString scratchRoot = QDir(job.scratchDir).absolutePath() + QLatin1Char('/');
    QStringList consumedOutside;
    for (const QString& v : u.consumedArchives) {
        if (!QFileInfo(v).absoluteFilePath().startsWith(scratchRoot))
            consumedOutside << v;
        else if (job.deleteNestedArchives)
            QFile::remove(v);
    }

    // what came out, moved into incoming with its folders; a taken name gets " (n)"
    const QDir scratch(job.scratchDir);
    QDirIterator it(job.scratchDir, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    QStringList found;
    while (it.hasNext())
        found << it.next();
    found.sort();
    for (const QString& f : std::as_const(found)) {
        const QString rel = scratch.relativeFilePath(f);
        const QString dir = QFileInfo(QDir(job.destDir).filePath(rel)).absolutePath();
        QDir().mkpath(dir);
        QString to = QDir(dir).filePath(QFileInfo(f).fileName());
        // never a folder, nor the archive itself (extracted beside it)
        const bool replace = job.overwrite && !QFileInfo(to).isDir() && !consumedOutside.contains(QFileInfo(to).absoluteFilePath());
        if (!replace)
            to = usenet::uniqueDestination(dir, QFileInfo(f).fileName());
        if (!publishFile(f, to, replace)) {
            r.error = QStringLiteral("cannot move %1 to %2").arg(rel, dir);
            continue;
        }
        r.files << to;
    }
    removeDirTree(job.scratchDir);
    if (const QString parent = QFileInfo(job.scratchDir).absolutePath(); parent != QFileInfo(job.archiveDir).absoluteFilePath())
        QDir().rmdir(parent);   // made for the scratch only
    r.volumes = consumedOutside;
    r.ok = r.error.isEmpty();
    if (progress)
        progress(100);
    return r;
}

} // namespace eMule::ed3k
