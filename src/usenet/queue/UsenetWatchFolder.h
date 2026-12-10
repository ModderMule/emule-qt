#pragma once

/// @file UsenetWatchFolder.h
/// @brief A folder dropped .nzb files are picked up from.
///
/// Lives in the Usenet module rather than the daemon because it calls
/// UsenetQueue::addNzb() directly, and is therefore testable against a real
/// queue with no IPC in the way. Settle, rescan and filing: WatchFolder.

#include "files/WatchFolder.h"

namespace eMule::usenet {

class UsenetQueue;

class UsenetWatchFolder : public WatchFolder {
    Q_OBJECT

public:
    explicit UsenetWatchFolder(UsenetQueue* queue, QObject* parent = nullptr);

protected:
    /// Preferences::usenetWatchDir()
    [[nodiscard]] QString wantedDir() const override;
    [[nodiscard]] QString pattern() const override { return QStringLiteral("*.nzb"); }
    [[nodiscard]] bool ready() const override { return m_queue != nullptr; }
    Take take(const QString& path, QString& error) override;
    void log(const QString& line, bool warning) const override;

private:
    UsenetQueue* m_queue = nullptr;
};

} // namespace eMule::usenet
