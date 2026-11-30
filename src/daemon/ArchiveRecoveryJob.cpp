#include "pch.h"

/// @file ArchiveRecoveryJob.cpp
/// @brief "Create preview file" for torrents and Usenet releases.

#include "ArchiveRecoveryJob.h"

#include "IpcMessage.h"
#include "archive/ArchiveRecovery.h"
#include "files/PartFile.h"
#include "prefs/Preferences.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QSet>
#include <QThread>

#include <vector>

namespace eMule::ArchiveRecoveryJob {

using Ipc::IpcMessage;

void start(const Source& source, int seq, const std::function<void(const IpcMessage&)>& reply)
{
    static QSet<QString> s_running;   // main thread
    if (s_running.contains(source.key)) {
        reply(IpcMessage::makeError(seq, 409, QCoreApplication::translate("BtBridge", "A preview file is already being created.")));
        return;
    }
    s_running.insert(source.key);
    std::vector<Gap> filled;
    qint64 at = 0;
    for (const auto& [from, to] : source.gaps) {
        if (from > at)
            filled.push_back({static_cast<uint64>(at), static_cast<uint64>(from - 1)});
        at = to + 1;
    }
    if (at < source.size)
        filled.push_back({static_cast<uint64>(at), static_cast<uint64>(source.size - 1)});
    auto* thread = QThread::create([source, filled = std::move(filled), outDir = thePrefs.tempDirs().value(0), seq, reply] {
        const QString out = ArchiveRecovery::recoverFile(source.path, filled, static_cast<uint64>(source.size), outDir,
                                                         QFileInfo(source.name).completeBaseName());
        QMetaObject::invokeMethod(qApp, [out, key = source.key, seq, reply] {
            s_running.remove(key);
            reply(out.isEmpty()
                      ? IpcMessage::makeError(seq, 422, QCoreApplication::translate("BtBridge", "No readable archive could be built from what has arrived so far."))
                      : IpcMessage::makeResult(seq, true, QCborValue(out)));
        }, Qt::QueuedConnection);
    });
    thread->setObjectName(QStringLiteral("ArchiveRecovery"));
    QObject::connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

} // namespace eMule::ArchiveRecoveryJob
