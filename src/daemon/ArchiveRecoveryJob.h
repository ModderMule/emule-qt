#pragma once

/// @file ArchiveRecoveryJob.h
/// @brief "Create preview file" for a torrent's or a Usenet release's archive: a readable
///        copy from the bytes on disk, built on a worker thread (as RecoverArchivePreview).

#include <QList>
#include <QString>

#include <functional>
#include <utility>

namespace eMule::Ipc { class IpcMessage; }

namespace eMule {

namespace ArchiveRecoveryJob {

struct Source {
    QString key;    ///< one job per key at a time
    QString path;   ///< only read
    QString name;
    qint64 size = 0;
    QList<std::pair<qint64, qint64>> gaps;   ///< missing, inclusive ends, ascending
};

/// Into the temp folder. @p reply: [ok, path] or an error; main thread, as the call.
void start(const Source& source, int seq, const std::function<void(const Ipc::IpcMessage&)>& reply);

} // namespace ArchiveRecoveryJob

} // namespace eMule
