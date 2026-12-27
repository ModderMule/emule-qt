/// @file Ed3kProxyBridge.cpp
/// @brief The hoster proxy's blob store over IPC — implementation.

#include "Ed3kProxyBridge.h"
#include "Ed3kOffGate.h"

#include <QCborArray>
#include <QCoreApplication>

#include <algorithm>

#ifdef EMULE_HAVE_ED3K
#include "Ed3kProxy.h"

#include <QObject>
#include <QTimer>
#endif

namespace eMule::Ed3kProxyBridge {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

#ifdef EMULE_HAVE_ED3K
ed3k::Ed3kProxy* s_proxy = nullptr;
#endif

IpcMessage failure(int seqId, const QString& error)
{
    return IpcMessage::makeResult(seqId, false, QCborMap{{QStringLiteral("error"), error}});
}

QString tr(const char* text)
{
    return QCoreApplication::translate("eMule::Ed3kProxyBridge", text);
}

#ifdef EMULE_HAVE_ED3K
void answer(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    const int seq = msg.seqId();
    if (msg.type() == IpcMsgType::GetProxyCache) {
        reply(IpcMessage::makeResult(seq, true, proxyCacheToCbor()));
        return;
    }
    // ProxyCacheAction: [action, link hex, size, folder?]
    const auto link = ed3k::Ed3kProxyStore::keyFromHex(msg.fieldString(1));
    const auto size = std::uint64_t(msg.fieldInt(2));
    if (!link || size == 0) {
        reply(failure(seq, tr("No such blob.")));
        return;
    }
    bool ok = false;
    switch (msg.fieldInt(0)) {
    case 1:
        ok = s_proxy->removeBlob(*link, size);
        break;
    case 2:
    case 3:
        ok = s_proxy->setSeed(*link, size, msg.fieldInt(0) == 2);
        break;
    case 4:
        ok = s_proxy->exportCopy(*link, size, msg.fieldString(3));
        if (!ok) {
            reply(failure(seq, tr("Only a whole blob can be exported, into an existing folder.")));
            return;
        }
        break;
    default:
        reply(failure(seq, tr("Unknown action.")));
        return;
    }
    if (ok)
        reply(IpcMessage::makeResult(seq, true));
    else
        reply(failure(seq, tr("No such blob.")));
}
#endif

} // namespace

void setProxy(ed3k::Ed3kProxy* proxy)
{
#ifdef EMULE_HAVE_ED3K
    s_proxy = proxy;
#else
    (void)proxy;
#endif
}

bool isProxyRequest(IpcMsgType type)
{
    return type == IpcMsgType::GetProxyCache || type == IpcMsgType::ProxyCacheAction;
}

bool handleRequest(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    if (!isProxyRequest(msg.type()))
        return false;
    // ed3k off: nothing under config/ed3k is written
    if (Ed3kBridge::refuseWhileOff(msg, {IpcMsgType::GetProxyCache}, reply))
        return true;
#ifdef EMULE_HAVE_ED3K
    if (s_proxy) {
        answer(msg, reply);
        return true;
    }
#endif
    if (msg.type() == IpcMsgType::GetProxyCache)
        reply(IpcMessage::makeResult(msg.seqId(), true, proxyCacheToCbor()));
    else
        reply(failure(msg.seqId(), tr("The hoster proxy is not running.")));
    return true;
}

QCborMap proxyCacheToCbor()
{
    QCborArray rows;
    bool running = false;
    qint64 cap = 0;
    qint64 used = 0;
    bool seed = false;
#ifdef EMULE_HAVE_ED3K
    if (s_proxy) {
        running = s_proxy->isStarted();
        seed = s_proxy->seedDefault();
        if (const auto* store = s_proxy->store()) {
            cap = qint64(store->cap());
            used = qint64(store->used());
            for (const auto* b : store->blobs()) {
                // the blob key stays in the daemon
                rows.append(QCborMap{
                    {QStringLiteral("link"), ed3k::Ed3kProxyStore::hex(b->linkId)},
                    {QStringLiteral("size"), qint64(b->size)},
                    {QStringLiteral("name"), b->name},
                    {QStringLiteral("host"), b->host},
                    {QStringLiteral("have"), qint64(b->pieces.size())},
                    {QStringLiteral("total"), qint64(b->pieceCount())},
                    {QStringLiteral("lastUse"), b->lastUse},
                    {QStringLiteral("pinnedUntil"), b->pinnedUntil},
                    {QStringLiteral("seed"), b->seed},
                    {QStringLiteral("whole"), b->whole()},
                    {QStringLiteral("root"), b->root ? ed3k::Ed3kProxyStore::hex(*b->root) : QString()},
                    {QStringLiteral("sold"), qint64(b->sold)},
                    {QStringLiteral("uploaded"), qint64(b->uploaded)},
                    {QStringLiteral("users"), qint64(b->users.size())},
                    {QStringLiteral("onDisk"), qint64(b->onDisk())},
                    {QStringLiteral("held"), qint64(std::min(b->held(), b->size))},
                    {QStringLiteral("fetching"), s_proxy->isFetching(b->linkId, b->size)},
                    {QStringLiteral("served"), s_proxy->isServed(b->linkId, b->size)},
                    {QStringLiteral("error"), s_proxy->fetchError(b->linkId, b->size)},
                });
            }
        }
    }
#endif
    return QCborMap{{QStringLiteral("running"), running},
                    {QStringLiteral("cap"), cap},
                    {QStringLiteral("used"), used},
                    {QStringLiteral("seed"), seed},
                    {QStringLiteral("rows"), rows}};
}

void connectPushes(ed3k::Ed3kProxy& proxy, std::function<void(const IpcMessage&)> broadcast,
                   std::function<bool()> wanted)
{
#ifdef EMULE_HAVE_ED3K
    // a fetch commits pieces in bursts: one push per 500 ms
    auto* timer = new QTimer(&proxy);
    timer->setSingleShot(true);
    timer->setInterval(500);
    QObject::connect(timer, &QTimer::timeout, &proxy, [broadcast, wanted] {
        if (!wanted())
            return;
        IpcMessage m(IpcMsgType::PushProxyCache, 0);
        m.append(proxyCacheToCbor());
        broadcast(m);
    });
    QObject::connect(&proxy, &ed3k::Ed3kProxy::cacheChanged, timer, [timer] {
        if (!timer->isActive())
            timer->start();
    });
#else
    (void)proxy;
    (void)broadcast;
    (void)wanted;
#endif
}

} // namespace eMule::Ed3kProxyBridge
