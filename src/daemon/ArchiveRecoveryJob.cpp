#include "pch.h"

/// @file ArchiveRecoveryJob.cpp
/// @brief "Create preview file" for torrents and Usenet releases.

#include "ArchiveRecoveryJob.h"

#include "archive/ArchiveRecovery.h"
#include "files/PartFile.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QSet>
#include <QThread>

#include <vector>

namespace eMule::ArchiveRecoveryJob {

void start(const Source& source, const std::function<void(const QString& path, bool running)>& done)
{
    static QSet<QString> s_running;   // main thread
    if (s_running.contains(source.key)) {
        done({}, true);
        return;
    }
    s_running.insert(source.key);
    std::vector<Gap> filled;
    qint64 at = 0;
    for (qsizetype i = 0; i + 1 < source.gapPairs.size(); i += 2) {
        if (source.gapPairs.at(i) > at)
            filled.push_back({static_cast<uint64>(at), static_cast<uint64>(source.gapPairs.at(i) - 1)});
        at = source.gapPairs.at(i + 1) + 1;
    }
    if (at < source.size)
        filled.push_back({static_cast<uint64>(at), static_cast<uint64>(source.size - 1)});
    auto* thread = QThread::create([source, filled = std::move(filled), done] {
        const QString out = ArchiveRecovery::recoverFile(source.path, filled, static_cast<uint64>(source.size),
                                                         source.outDir, QFileInfo(source.name).completeBaseName());
        QMetaObject::invokeMethod(qApp, [out, key = source.key, done] {
            s_running.remove(key);
            done(out, false);
        }, Qt::QueuedConnection);
    });
    thread->setObjectName(QStringLiteral("ArchiveRecovery"));
    QObject::connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

} // namespace eMule::ArchiveRecoveryJob
