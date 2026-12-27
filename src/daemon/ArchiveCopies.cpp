#include "pch.h"

/// @file ArchiveCopies.cpp
/// @brief Preview copies for a GUI on another computer — see ArchiveCopies.h.

#include "ArchiveCopies.h"

#include "prefs/Preferences.h"
#include "utils/DiskPool.h"
#include "utils/Log.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QRandomGenerator>
#include <QSet>
#include <QThreadPool>
#include <QTimer>

#include <algorithm>
#include <array>

namespace eMule::ArchiveCopies {

namespace {

constexpr QLatin1StringView kIdPrefix{"copy-"};
constexpr QLatin1StringView kFolderPrefix{"emule-archive-preview-"};

struct Copy {
    QString path;
    QString folder;
    const QObject* owner = nullptr;
    QTimer* idle = nullptr;
};

QHash<QString, Copy>& copies()
{
    static QHash<QString, Copy> s_copies;
    return s_copies;
}

[[nodiscard]] QString randomHex()
{
    std::array<quint32, 4> words{};
    QRandomGenerator::system()->fillRange(words.data(), qsizetype(words.size()));
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(words.data()), sizeof(words)).toHex());
}

void remove(const QString& id)
{
    const Copy copy = copies().take(id);
    delete copy.idle;
    if (copy.folder.isEmpty())
        return;
    // extracted files share one
    if (std::ranges::none_of(copies(), [&](const Copy& other) { return other.folder == copy.folder; }))
        discard(copy.folder);
}

void removeOf(const QObject* owner)
{
    QStringList ids;
    for (const auto& [id, copy] : copies().asKeyValueRange())
        if (copy.owner == owner)
            ids << id;
    for (const QString& id : std::as_const(ids))
        remove(id);
}

} // namespace

QString makeFolder()
{
    const QString temp = thePrefs.tempDirs().value(0);
    if (temp.isEmpty())
        return {};
    QDir dir(temp);
    static QMutex s_mutex;   // a folder made meanwhile must not look like an old one
    QMutexLocker locker(&s_mutex);
    static bool s_swept = false;
    if (!s_swept) {
        s_swept = true;
        // a core that ended with copies left (one core per temp folder)
        const QStringList old = dir.entryList({QString(kFolderPrefix) + u'*'}, QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
        for (const QString& name : old)
            discard(dir.filePath(name));
    }
    const QString name = kFolderPrefix + randomHex();
    return dir.mkdir(name) ? dir.filePath(name) : QString();
}

void discard(const QString& folder)
{
    // only what makeFolder() made
    if (!QFileInfo(folder).fileName().startsWith(kFolderPrefix))
        return;
    // gigabytes: off the core thread. Cut short by the end: the next run's sweep
    diskPool().start([folder] {
        if (!QDir(folder).removeRecursively())
            logWarning(QStringLiteral("Archive preview copy not deleted: %1").arg(folder));
    });
}

QString add(const QString& path, QObject* owner, const QString& folder)
{
    const QString id = kIdPrefix + randomHex();
    auto* idle = new QTimer(qApp);
    idle->setSingleShot(true);
    idle->setInterval(kIdleMs);
    QObject::connect(idle, &QTimer::timeout, qApp, [id] {
        // not from within the timer's own signal: remove() deletes it
        QMetaObject::invokeMethod(qApp, [id] { remove(id); }, Qt::QueuedConnection);
    });
    idle->start();
    copies().insert(id, {path, folder.isEmpty() ? QFileInfo(path).path() : folder, owner, idle});
    static QSet<const QObject*> s_watched;
    if (!s_watched.contains(owner)) {
        s_watched.insert(owner);
        QObject::connect(owner, &QObject::destroyed, qApp, [owner] {
            s_watched.remove(owner);
            removeOf(owner);
        });
    }
    return id;
}

std::optional<QString> find(const QString& id, const QObject* owner)
{
    const auto it = copies().constFind(id);
    if (it == copies().constEnd() || it->owner != owner)
        return std::nullopt;
    it->idle->start();
    return it->path;
}

bool drop(const QString& id, const QObject* owner)
{
    const auto it = copies().constFind(id);
    if (it == copies().constEnd() || it->owner != owner)
        return false;
    remove(id);
    return true;
}

bool isId(const QString& id)
{
    return id.startsWith(kIdPrefix);
}

} // namespace eMule::ArchiveCopies
