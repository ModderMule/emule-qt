#include "pch.h"
/// @file UsenetWatchFolder.cpp
/// @brief A folder dropped .nzb files are picked up from — implementation.

#include "queue/UsenetWatchFolder.h"

#include "queue/UsenetQueue.h"
#include "nzb/NzbFile.h"

#include "prefs/Preferences.h"
#include "utils/Log.h"

#include <QFile>
#include <QFileInfo>

namespace eMule::usenet {

namespace {

constexpr qint64 kMaxNzbFileBytes = NzbFile::kMaxFileBytes;

} // namespace

UsenetWatchFolder::UsenetWatchFolder(UsenetQueue* queue, QObject* parent)
    : WatchFolder(parent)
    , m_queue(queue)
{
}

QString UsenetWatchFolder::wantedDir() const
{
    return thePrefs.usenetWatchDir();
}

void UsenetWatchFolder::log(const QString& line, bool warning) const
{
    const QString msg = QStringLiteral("Usenet: ") + line;
    if (warning)
        logUsenetWarning(msg);
    else
        logUsenet(msg);
}

WatchFolder::Take UsenetWatchFolder::take(const QString& path, QString& error)
{
    const QString name = QFileInfo(path).fileName();
    QFile file(path);
    // very likely still locked by its writer: the next scan is 30 s away
    if (!file.open(QIODevice::ReadOnly))
        return Take::Later;
    // the size first, then what was read: it may have grown since
    const QByteArray data = file.size() > kMaxNzbFileBytes ? QByteArray() : file.read(kMaxNzbFileBytes + 1);
    const bool tooBig = file.size() > kMaxNzbFileBytes || data.size() > kMaxNzbFileBytes;
    file.close();
    if (tooBig) {
        log(QStringLiteral("\"%1\" exceeds maximum NZB size (%2 MiB)").arg(name).arg(kMaxNzbFileBytes / (1024 * 1024)),
            true);
        m_queue->stats().noteAdd(UsenetAddOrigin::WatchFolder, UsenetAddOutcome::Invalid);
        return Take::Rejected;
    }

    UsenetAddOutcome outcome = UsenetAddOutcome::Failed;
    m_queue->addNzb(data, QFileInfo(path).completeBaseName(), error, {.source = UsenetAddSource::Automatic}, &outcome);
    m_queue->stats().noteAdd(UsenetAddOrigin::WatchFolder, outcome);

    switch (outcome) {
    case UsenetAddOutcome::Added:
        log(QStringLiteral("queued \"%1\" from the watch folder").arg(name), false);
        return Take::Done;
    case UsenetAddOutcome::Duplicate:
    case UsenetAddOutcome::AlreadyDownloaded:
    case UsenetAddOutcome::EpisodeDuplicate:
        // the answer, not a failure. The reason leads: it says which kind of "already"
        log(QStringLiteral("%1 (\"%2\" was not queued)").arg(error, name), false);
        return Take::Done;
    case UsenetAddOutcome::Invalid:
        log(QStringLiteral("\"%1\" is not a usable NZB — %2").arg(name, error), true);
        return Take::Rejected;
    case UsenetAddOutcome::Failed:
        break;
    }
    return Take::Retry;
}

} // namespace eMule::usenet
