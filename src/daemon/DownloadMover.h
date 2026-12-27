#pragma once

/// @file DownloadMover.h
/// @brief "Move to folder" of downloads of any network, for the GUI (IPC) and the REST API.

#include <QList>
#include <QString>
#include <QStringList>

namespace eMule {

struct MovedDownload {
    QString id;
    QString error;   ///< empty: taken
};

/// @p network: 0 eD2K, 1 ed3k, 2 BitTorrent, 3 Usenet, 4 hoster (IPC MoveDownloads).
/// The copies run in the background; one result per id, in order.
[[nodiscard]] QList<MovedDownload> moveDownloads(int network, const QStringList& ids, const QString& dir);

} // namespace eMule
