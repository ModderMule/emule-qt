/// @file DaemonHosterWebBackend.cpp
/// @brief The web page's view of the hoster downloads — implementation.

#include "DaemonHosterWebBackend.h"

#include "BridgeAsk.h"

#include "Ed3kHosterBridge.h"
#include "Ed3kProxyBridge.h"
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

int DaemonHosterWebBackend::addLinks(const QString& text, const QString& package)
{
    const QCborValue r = ask(IpcMsgType::AddHosterLinks, {text, QCborArray{}, package}).value_or(QCborValue{});
    return static_cast<int>(r.toMap().value(QStringLiteral("ids")).toArray().size());
}

bool DaemonHosterWebBackend::action(quint32 id, const QString& op)
{
    return ask(IpcMsgType::HosterAction, {qint64(id), op}).has_value();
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

std::optional<QCborValue> DaemonHosterWebBackend::ask(IpcMsgType type, const QCborArray& fields)
{
    auto r = askBridge(Ed3kHosterBridge::handleRequest, type, fields);
    return r ? std::optional<QCborValue>(*r) : std::nullopt;
}

} // namespace eMule
