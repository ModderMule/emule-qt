#pragma once

/// @file Ed3kFriendsBridge.h
/// @brief ed3k friends and chat over IPC (1001-1009 and 1270 requests, 1051-1056 and 1058 pushes)
/// and browsing an ed3k node's shared files (1276, push 520), for
/// Ed3kBridge. Free of the ed3k module like Ed3kBridge.h: without it every request answers
/// [false, {error}] and GetEd3kFriends an empty list.

#include "IpcMessage.h"

#include <functional>

namespace eMule {

namespace ed3k {
class Ed3kBrowse;
class Ed3kFriends;
} // namespace ed3k

namespace Ed3kFriendsBridge {

/// Set by DaemonApp, null when absent.
void setFriends(ed3k::Ed3kFriends* friends);
void setBrowse(ed3k::Ed3kBrowse* browse);

/// Whether an opcode is one of 1001-1009, 1270 or 1276.
[[nodiscard]] bool isFriendsRequest(Ipc::IpcMsgType type);

/// Answers a friends/chat request through `reply`. False: not one of them.
bool handleRequest(const Ipc::IpcMessage& msg, const std::function<void(const Ipc::IpcMessage&)>& reply);

/// Ends the ed3k friend slot: the eD2K one was set (one slot for both networks).
void clearFriendSlot();
/// Broadcasts the pushes of @p friends through @p broadcast for as long as it lives.
void connectPushes(ed3k::Ed3kFriends& friends, std::function<void(const Ipc::IpcMessage&)> broadcast);
/// The same for the lists @p browse found (PushClientSharedFiles).
void connectPushes(ed3k::Ed3kBrowse& browse, std::function<void(const Ipc::IpcMessage&)> broadcast);

} // namespace Ed3kFriendsBridge
} // namespace eMule
