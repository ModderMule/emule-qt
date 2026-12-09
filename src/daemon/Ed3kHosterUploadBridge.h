#pragma once

/// @file Ed3kHosterUploadBridge.h
/// @brief Hoster uploads over IPC (requests 1260-1264, push 1171), for Ed3kBridge and the REST/MCP
/// backend. Builds without EMULE_HAVE_HOSTER_UPLOAD answer every request [false, {error}].

#include "IpcMessage.h"

#include <QCborMap>

#include <functional>

namespace eMule {

namespace ed3k {
class Ed3kHosterUpload;
} // namespace ed3k

class IpcServer;

namespace Ed3kHosterUploadBridge {

/// Set by DaemonApp, null when absent.
void setUpload(ed3k::Ed3kHosterUpload* upload);

/// Whether an opcode is one of 1260-1264.
[[nodiscard]] bool isUploadRequest(Ipc::IpcMsgType type);

/// Answers an upload request through @p reply. False: not one of them.
bool handleRequest(const Ipc::IpcMessage& msg, const std::function<void(const Ipc::IpcMessage&)>& reply);

/// GetHosterUploads, also what PushHosterUploads carries.
[[nodiscard]] QCborMap uploadsToCbor();

/// Broadcasts PushHosterUploads, at most every 500 ms.
void pushChanged(IpcServer& server);

} // namespace Ed3kHosterUploadBridge
} // namespace eMule
