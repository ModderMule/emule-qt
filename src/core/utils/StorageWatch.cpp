#include "pch.h"
/// @file StorageWatch.cpp

#include "utils/StorageWatch.h"
#include "utils/DiskPool.h"
#include "utils/PathUtils.h"

#include <QDir>
#include <QFileInfo>

#include <utility>

namespace eMule {

namespace {
const QString kVolumePrefix = QStringLiteral("v:");
} // namespace

QString storageVolume(const QString& dir)
{
    return kVolumePrefix + dir;
}

QString storageFolder(const QString& entry)
{
    return entry.startsWith(kVolumePrefix) ? entry.mid(kVolumePrefix.size()) : entry;
}

bool storageEntryGone(const QString& entry)
{
    if (entry.startsWith(kVolumePrefix))
        return volumeMissing(storageFolder(entry));
    return !QFileInfo(entry).isDir();
}

QString storageOfFile(const QString& path, const QStringList& baseDirs)
{
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    constexpr auto kCase = Qt::CaseInsensitive;
#else
    constexpr auto kCase = Qt::CaseSensitive;
#endif
    const QString file = QDir::cleanPath(path);
    QString best;
    for (const QString& dir : baseDirs) {
        const QString base = dir.isEmpty() ? QString() : QDir::cleanPath(dir);
        if (base.size() > best.size() && file.startsWith(base.endsWith(u'/') ? base : base + u'/', kCase))
            best = base;
    }
    return best.isEmpty() ? storageVolume(QFileInfo(file).path()) : best;
}

std::optional<QString> StorageAnswer::missingOf(const QStringList& needs) const
{
    for (const QString& s : needs)
        if (!asked.contains(s))
            return std::nullopt;
    for (const QString& s : needs)
        if (gone.contains(s))
            return storageFolder(s);
    return QString();
}

StorageWatch::StorageWatch(QObject* owner, std::function<void(const StorageAnswer&)> done)
    : m_owner(owner)
    , m_done(std::move(done))
{
}

bool StorageWatch::due() const
{
    return !m_looking && (!m_last.isValid() || m_last.elapsed() >= m_intervalMs);
}

void StorageWatch::look(const QSet<QString>& entries)
{
    if (m_looking)
        return;
    m_last.start();
    if (entries.isEmpty())
        return;
    m_looking = true;
    // an offline share may hold the stat
    diskPool().start([this, owner = m_owner, entries] {
        StorageAnswer answer{entries, {}};
        for (const QString& s : entries)
            if (storageEntryGone(s))
                answer.gone.insert(s);
        postToMainThread([this, owner, answer = std::move(answer)] {
            if (!owner)
                return;   // this went with it
            m_looking = false;
            m_done(answer);
        });
    });
}

} // namespace eMule
