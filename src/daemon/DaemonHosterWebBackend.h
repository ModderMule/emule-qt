#pragma once

/// @file DaemonHosterWebBackend.h
/// @brief The web page's view of the hoster downloads, as the daemon provides it.
///
/// Every call goes through Ed3kHosterBridge / Ed3kProxyBridge::handleRequest, the IPC's
/// one implementation, so the GUI and the web page cannot drift apart.

#include "IpcProtocol.h"

#include "webserver/HosterWebBackend.h"

#include <QCborValue>

#include <optional>

namespace eMule {

class DaemonHosterWebBackend final : public HosterWebBackend {
public:
    DaemonHosterWebBackend() = default;

    [[nodiscard]] bool available() const override;
    [[nodiscard]] QCborArray items() const override;
    int addLinks(const QString& text, const QString& package, int category) override;
    int setCategory(const QList<quint32>& ids, int category) override;
    bool action(quint32 id, const QString& op) override;
    int actionMany(const QList<quint32>& ids, const QString& op) override;
    int setPriority(const QList<quint32>& packageIds, const QList<quint32>& ids, int priority) override;
    void openContainer(const QByteArray& data, const QString& fileName,
                       std::function<void(int added, const QString& error)> done) override;
    QString setViaProxy(quint32 id, bool on) override;
    [[nodiscard]] std::optional<QCborMap> proxyBuy(quint32 id) const override;
    [[nodiscard]] QCborMap proxyCache() const override;
    QString proxyCacheAction(CacheAction action, const QString& link, qint64 size, const QString& folder) override;
    [[nodiscard]] std::optional<QCborMap> uploads() const override;
    [[nodiscard]] std::optional<QCborMap> uploadHosts() const override;
    std::expected<QStringList, QString> startUpload(const QStringList& md4s, const QStringList& hosts, int mode) override;
    QString uploadAction(const QString& id, const QString& op) override;
    QString uploadKeep(const QStringList& md4s, bool keep) override;

private:
    /// The data of a successful Result (null when it has none), else nullopt.
    [[nodiscard]] static std::optional<QCborValue> ask(Ipc::IpcMsgType type, const QCborArray& fields);
};

} // namespace eMule
