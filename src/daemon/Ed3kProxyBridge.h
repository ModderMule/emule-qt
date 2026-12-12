#pragma once

/// @file Ed3kProxyBridge.h
/// @brief The hoster proxy's blob store over IPC (requests 1242-1243, push 1167), for
/// Ed3kBridge. Free of the ed3k module like Ed3kBridge.h: without it the list is empty and
/// every action answers [false, {error}]. Blob keys never leave the daemon.

#include "IpcMessage.h"

#include <QCborMap>

#include <functional>

namespace eMule {

namespace ed3k {
class Ed3kProxy;
} // namespace ed3k

namespace Ed3kProxyBridge {

/// Set by DaemonApp, null when absent.
void setProxy(ed3k::Ed3kProxy* proxy);

/// Whether an opcode is GetProxyCache or ProxyCacheAction.
[[nodiscard]] bool isProxyRequest(Ipc::IpcMsgType type);

/// Answers a proxy store request through `reply`. False: not one of them.
bool handleRequest(const Ipc::IpcMessage& msg, const std::function<void(const Ipc::IpcMessage&)>& reply);

/// GetProxyCache, also what PushProxyCache carries.
[[nodiscard]] QCborMap proxyCacheToCbor();

/// Broadcasts PushProxyCache (coalesced, at most every 500 ms) for as long as @p proxy lives.
/// @p wanted: a client shows the list; else nothing is built (a row per object, it adds up).
void connectPushes(ed3k::Ed3kProxy& proxy, std::function<void(const Ipc::IpcMessage&)> broadcast,
                   std::function<bool()> wanted);

} // namespace Ed3kProxyBridge
} // namespace eMule
