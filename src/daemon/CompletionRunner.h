#pragma once

/// @file CompletionRunner.h
/// @brief Runs the completion command (Options > Advanced > Automation) for the finished
/// downloads of every network. Once per download: an ed3k folder per file, a hoster archive
/// set once it is unpacked, a joined download in the network it was added in.

#include "utils/CompletionCommand.h"

#include <QHash>
#include <QObject>

#include <functional>

namespace eMule {

class DownloadQueue;
class PartFile;

namespace bt {
class BtSession;
}
namespace ed3k {
class Ed3kDownloads;
class Ed3kHosterJoin;
}
namespace usenet {
class UsenetSession;
}

class CompletionRunner : public QObject {
    Q_OBJECT

public:
    explicit CompletionRunner(QObject* parent = nullptr);

    void watch(DownloadQueue* queue);
    void watch(usenet::UsenetSession* session);
    void watch(bt::BtSession* session);
    void watch(ed3k::Ed3kDownloads* downloads);
    void watch(ed3k::Ed3kHosterJoin* hoster);

    /// @p d is complete: runs the command if the preferences want it for its network.
    void completed(const CompletedDownload& d);

    /// Instead of CompletionCommand::start() (tests).
    std::function<void(const QString& command, const CompletedDownload& d)> starter;

private:
    /// Started lately, by network and id: eD2K may report one completion twice.
    QHash<QString, qint64> m_started;
};

} // namespace eMule
