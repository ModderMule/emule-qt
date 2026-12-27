/// @file DaemonHosterWebBackend.cpp
/// @brief The web page's view of the hoster downloads — implementation.

#include "DaemonHosterWebBackend.h"

#include "BridgeAsk.h"

#include "Ed3kHosterBridge.h"
#include "Ed3kProxyBridge.h"
#include "Ed3kHosterUploadBridge.h"
#include "IpcMessage.h"

#include <QCborMap>

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

bool DaemonHosterWebBackend::available() const
{
    return ask(IpcMsgType::GetHosterItems, {}).has_value();
}

QCborArray DaemonHosterWebBackend::items() const
{
    return ask(IpcMsgType::GetHosterItems, {}).value_or(QCborValue{}).toMap().value(QStringLiteral("items")).toArray();
}

int DaemonHosterWebBackend::addLinks(const QString& text, const QString& package, int category)
{
    const QCborValue r = ask(IpcMsgType::AddHosterLinks, {text, QCborArray{}, package}).value_or(QCborValue{});
    QList<quint32> ids;
    for (const QCborValue& v : r.toMap().value(QStringLiteral("ids")).toArray())
        ids << quint32(v.toInteger());
    if (category > 0 && !ids.isEmpty())
        (void)setCategory(ids, category);
    return static_cast<int>(ids.size());
}

int DaemonHosterWebBackend::setCategory(const QList<quint32>& ids, int category)
{
    QCborArray list;
    for (const quint32 id : ids)
        list.append(qint64(id));
    const auto r = ask(IpcMsgType::HosterAction, {list, QStringLiteral("category"), category});
    return r ? int(r->toMap().value(QStringLiteral("done")).toInteger()) : 0;
}

bool DaemonHosterWebBackend::action(quint32 id, const QString& op)
{
    return ask(IpcMsgType::HosterAction, {qint64(id), op}).has_value();
}

int DaemonHosterWebBackend::actionMany(const QList<quint32>& ids, const QString& op)
{
    QCborArray list;
    for (const quint32 id : ids)
        list.append(qint64(id));
    const auto r = ask(IpcMsgType::HosterAction, {list, op});
    return r ? int(r->toMap().value(QStringLiteral("done")).toInteger()) : 0;
}

int DaemonHosterWebBackend::setPriority(const QList<quint32>& packageIds, const QList<quint32>& ids, int priority)
{
    const auto send = [priority](const QList<quint32>& list, const QString& op) {
        QCborArray a;
        for (const quint32 id : list)
            a.append(qint64(id));
        const auto r = list.isEmpty() ? std::nullopt : ask(IpcMsgType::HosterAction, {a, op, qint64(priority)});
        return r ? int(r->toMap().value(QStringLiteral("done")).toInteger()) : 0;
    };
    return send(packageIds, QStringLiteral("packagePriority")) + send(ids, QStringLiteral("priority"));
}

void DaemonHosterWebBackend::openContainer(const QByteArray& data, const QString& fileName,
                                           std::function<void(int added, const QString& error)> done)
{
    Ed3kHosterBridge::openContainerAndAdd(data, fileName, std::move(done));
}

QString DaemonHosterWebBackend::setViaProxy(quint32 id, bool on)
{
    const auto r = askBridge(Ed3kHosterBridge::handleRequest, IpcMsgType::HosterAction,
                             {qint64(id), on ? QStringLiteral("proxy") : QStringLiteral("proxyStop")});
    return r ? QString() : r.error();
}

std::optional<QCborMap> DaemonHosterWebBackend::proxyBuy(quint32 id) const
{
    const auto r = ask(IpcMsgType::GetHosterProxyBuy, {qint64(id)});
    // ed3k off: an empty answer
    return r && r->isMap() && !r->toMap().isEmpty() ? std::optional(r->toMap()) : std::nullopt;
}

QCborMap DaemonHosterWebBackend::proxyCache() const
{
    const auto r = askBridge(Ed3kProxyBridge::handleRequest, IpcMsgType::GetProxyCache, {});
    return r ? r->toMap() : QCborMap{};
}

QString DaemonHosterWebBackend::proxyCacheAction(CacheAction action, const QString& link, qint64 size, const QString& folder)
{
    const auto r = askBridge(Ed3kProxyBridge::handleRequest, IpcMsgType::ProxyCacheAction,
                             {qint64(action), link, size, folder});
    return r ? QString() : r.error();
}

std::optional<QCborMap> DaemonHosterWebBackend::uploads() const
{
    const auto r = askBridge(Ed3kHosterUploadBridge::handleRequest, IpcMsgType::GetHosterUploads, {});
    return r ? std::optional(r->toMap()) : std::nullopt;
}

std::optional<QCborMap> DaemonHosterWebBackend::uploadHosts() const
{
    const auto r = askBridge(Ed3kHosterUploadBridge::handleRequest, IpcMsgType::GetHosterUploadHosts, {});
    return r ? std::optional(r->toMap()) : std::nullopt;
}

std::expected<QStringList, QString> DaemonHosterWebBackend::startUpload(const QStringList& md4s, const QStringList& hosts, int mode)
{
    const auto r = askBridge(Ed3kHosterUploadBridge::handleRequest, IpcMsgType::StartHosterUpload,
                             {QCborArray::fromStringList(md4s), QCborArray::fromStringList(hosts), qint64(mode)});
    if (!r)
        return std::unexpected(r.error());
    QStringList ids;
    for (const QCborValue& v : r->toMap().value(QStringLiteral("ids")).toArray())
        ids.append(v.toString());
    return ids;
}

QString DaemonHosterWebBackend::uploadAction(const QString& id, const QString& op)
{
    const auto r = askBridge(Ed3kHosterUploadBridge::handleRequest, IpcMsgType::HosterUploadAction, {id, op});
    return r ? QString() : r.error();
}

QString DaemonHosterWebBackend::uploadKeep(const QStringList& md4s, bool keep)
{
    const auto r = askBridge(Ed3kHosterUploadBridge::handleRequest, IpcMsgType::SetHosterUploadKeep,
                             {QCborArray::fromStringList(md4s), keep});
    return r ? QString() : r.error();
}

std::optional<QCborValue> DaemonHosterWebBackend::ask(IpcMsgType type, const QCborArray& fields)
{
    auto r = askBridge(Ed3kHosterBridge::handleRequest, type, fields);
    return r ? std::optional<QCborValue>(*r) : std::nullopt;
}

} // namespace eMule
