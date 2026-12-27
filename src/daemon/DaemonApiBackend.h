#pragma once

/// @file DaemonApiBackend.h
/// @brief The daemon-side half of the REST API.

#include "webserver/ApiBackend.h"

namespace eMule {

class IpcServer;

class DaemonApiBackend final : public ApiBackend {
public:
    explicit DaemonApiBackend(IpcServer* ipcServer);

    [[nodiscard]] QList<LogRecord> logs(qint64 sinceId) const override;
    [[nodiscard]] QJsonArray categories() const override;
    ops::Status setCategories(const QJsonArray& categories) override;
    PrefApplyReport applyPreferences(const PrefChanges& changes) override;
    [[nodiscard]] QJsonArray serverMessages(qint64 sinceId) const override;
    void addToStats(QCborMap& stats) const override;
    void clearEd3kFriendSlot() override;
    QString moveDownload(const QString& network, const QString& id, const QString& folder) override;
    [[nodiscard]] QList<int> knownTypes(const QStringList& keys) const override;
    void sharedFileDeleted(const QString& path) override;
    void requestShutdown() override;
    void requestRestart() override;

private:
    IpcServer* m_ipcServer;   ///< not owned; tells the GUIs what changed
};

} // namespace eMule
