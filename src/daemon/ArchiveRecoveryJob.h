#pragma once

/// @file ArchiveRecoveryJob.h
/// @brief "Create preview file" for a torrent's or a Usenet release's archive: a readable
///        copy from the bytes on disk, built on a worker thread.

#include <QList>
#include <QString>

#include <functional>

namespace eMule {

namespace ArchiveRecoveryJob {

struct Source {
    QString key;    ///< one job per key at a time
    QString path;   ///< only read
    QString name;
    qint64 size = 0;
    QList<qint64> gapPairs;   ///< missing, flat [start, end, ...], inclusive ends, ascending
    QString outDir;
};

/// @p done: the copy's path, or empty (@p running: a job of this key is under way); main
/// thread, as the call.
void start(const Source& source, const std::function<void(const QString& path, bool running)>& done);

} // namespace ArchiveRecoveryJob

} // namespace eMule
