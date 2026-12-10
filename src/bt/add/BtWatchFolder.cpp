/// @file BtWatchFolder.cpp
/// @brief A folder dropped .torrent files are added from — implementation.

#include "add/BtWatchFolder.h"

#include "BtSession.h"
#include "utils/Log.h"

#include <QFile>
#include <QFileInfo>

namespace eMule::bt {

BtWatchFolder::BtWatchFolder(BtSession* session, QObject* parent)
    : WatchFolder(parent)
    , m_session(session)
{
}

bool BtWatchFolder::ready() const
{
    return m_session != nullptr && m_session->isRunning();
}

void BtWatchFolder::log(const QString& line, bool warning) const
{
    const QString msg = QStringLiteral("BitTorrent: ") + line;
    if (warning)
        logWarning(msg);
    else
        logInfo(msg);
}

WatchFolder::Take BtWatchFolder::take(const QString& path, QString& error)
{
    const QString name = QFileInfo(path).fileName();
    QFile file(path);
    // still locked by its writer: the next scan is 30 s away
    if (!file.open(QIODevice::ReadOnly))
        return Take::Later;
    const QByteArray data = file.size() > kMaxTorrentBytes ? QByteArray() : file.read(kMaxTorrentBytes + 1);
    const bool tooBig = file.size() > kMaxTorrentBytes || data.size() > kMaxTorrentBytes;
    file.close();
    if (tooBig) {
        log(QStringLiteral("\"%1\" is larger than %2 MiB, not added").arg(name).arg(kMaxTorrentBytes / (1024 * 1024)), true);
        return Take::Rejected;
    }

    const BtAddResult r = m_session->addTorrentFile(data);
    error = r.message;
    switch (r.outcome) {
    case BtAddOutcome::Added:
        log(QStringLiteral("added \"%1\" from the watch folder").arg(name), false);
        return Take::Done;
    case BtAddOutcome::Duplicate:
        log(QStringLiteral("\"%1\" is already in the list").arg(name), false);
        return Take::Done;
    case BtAddOutcome::Invalid:
        log(QStringLiteral("\"%1\" is not a usable torrent — %2").arg(name, r.message), true);
        return Take::Rejected;
    case BtAddOutcome::NotRunning:
        return Take::Later;
    case BtAddOutcome::Failed:
        break;
    }
    return Take::Retry;
}

} // namespace eMule::bt
