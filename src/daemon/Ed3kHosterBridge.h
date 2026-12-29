#pragma once

/// @file Ed3kHosterBridge.h
/// @brief Hoster links over IPC (1100-1109, pushes 1150-1159, hoster.md), the Link Grabber
/// (1210-1218, push 1190), the account dialogs' lists (1219-1220, push 1191) and the "hoster"
/// map of GetEd3kStatus, for Ed3kBridge. Free of the ed3k module like Ed3kBridge.h: without
/// it every request answers [false, {error}] and the status has no "hoster".

#include "IpcMessage.h"
#include "SingleTransfer.h"
#include "utils/Types.h"

#include "utils/HeapEstimate.h"

#include <QCborArray>
#include <QCborMap>
#include <QHash>

#include <QStringList>

#include <functional>
#include <optional>

namespace eMule {

struct UsenetStreamSource;

namespace ed3k {
class Ed3kHosterJoin;
class Ed3kResolver;
class Ed3kJavaRuntime;
class Ed3kLinkGrabber;
class Ed3kHosterCatalog;
class Ed3kProxy;
} // namespace ed3k

namespace Ed3kHosterBridge {

/// Set by DaemonApp, null when absent. @p java is null without EMULE_HAVE_HOSTER_JD.
void setHoster(ed3k::Ed3kHosterJoin* join, ed3k::Ed3kResolver* resolver, ed3k::Ed3kJavaRuntime* java);
/// Statistics > Memory: `memHosterRows`, bytes; no key without hoster downloads.
void insertMemory(QCborMap& stats);
/// The rows by part (memory log).
[[nodiscard]] HeapEstimate::Parts memoryParts();

/// Account plugins and favicons (GetHosterAccountHosts, GetHosterFavicons), null when absent;
/// its changes go out as PushHosterCatalog through @p broadcast.
void setCatalog(ed3k::Ed3kHosterCatalog* catalog, const std::function<void(const Ipc::IpcMessage&)>& broadcast);

/// The Link Grabber, null when absent. With it on, folder links go there; with takesAll(),
/// Click'n'Load and container links too (connectPushes routes them).
void setGrabber(ed3k::Ed3kLinkGrabber* grabber);

/// Opens a container for an in-daemon caller (the web page) and adds all its links, as
/// the GUI's Open DLC with every link ticked. No push, so no GUI asks. @p done runs once,
/// mostly later: links added, else 0 and why.
void openContainerAndAdd(const QByteArray& data, const QString& fileName,
                         std::function<void(int added, const QString& error)> done);

/// Web links of enodemeta release @p release (20 hex) were fetched: items added from them
/// mark that release's search rows (#308). Ed3kHosterJoin::noteMetaRelease.
void noteMetaRelease(const QStringList& urls, const QString& release);
/// Releases in the hoster list, SearchFile::KnownType numbering (Ed3kHosterJoin).
[[nodiscard]] QHash<QString, int> metaReleaseKnownTypes();
/// A release that left the list: 3 downloaded, 4 cancelled, 0 not remembered.
[[nodiscard]] int removedMetaReleaseKnownType(const QString& release);

/// "Move to" (#187) of hoster item @p id (decimal): its part file to temp dir @p dir, its done
/// file to @p dest, where the rest completes too. @p folder: the temp dir it went to (a
/// package's subfolder of @p dir), empty for a done file. Empty: started; else why not.
[[nodiscard]] QString moveTo(const QString& id, const QString& dir, const QString& dest, QString* folder = nullptr);

/// Hoster preview (WebServer::setHosterStreamResolver): item @p id (decimal) read from
/// @p offset. @p fetch (every preview read, seeking on or off): availableEnd = bytes held
/// from there, peers' blocks there first, a tail fetch near the end (Ed3kHosterJoin::playFrom);
/// false: a lookup, the file as it is on disk. An archive or a
/// file no player takes: notSeekableReason. found = false: no such item, or it failed.
[[nodiscard]] UsenetStreamSource streamFrom(const QString& id, qint64 offset, bool fetch);

[[nodiscard]] bool isHosterRequest(Ipc::IpcMsgType type);
/// Whether it carries a password: local IPC clients only.
[[nodiscard]] bool carriesSecret(Ipc::IpcMsgType type);

/// Answers a hoster request through `reply`. False: not one of them.
bool handleRequest(const Ipc::IpcMessage& msg, const std::function<void(const Ipc::IpcMessage&)>& reply);

/// The join's signals as pushes; item changes coalesced per item.
void connectPushes(ed3k::Ed3kHosterJoin& join, const std::function<void(const Ipc::IpcMessage&)>& broadcast);

/// Links fetched for ed3k nodes (Ed3kProxy::served) as read-only items (`served`, ids from
/// 2^40 on, a node's links in one package), polled each second as PushHosterItem /
/// PushHosterItemRemoved. Null: none, its rows go.
void setProxy(ed3k::Ed3kProxy* proxy, const std::function<void(const Ipc::IpcMessage&)>& broadcast);

/// The grabber's changes as PushLinkGrabber, its ask results as PushHosterLinks.
void connectGrabberPushes(ed3k::Ed3kLinkGrabber& grabber, const std::function<void(const Ipc::IpcMessage&)>& broadcast);

/// Hoster item of join owner @p owner ("h<id>") as another name of an ed3k root (Transfers
/// tooltip, Details): {network: "hoster", name, id: its link, host}; empty: none.
[[nodiscard]] QCborMap aliasOf(const QString& owner);

/// The hoster item of @p owner downloading now, as a GetDownloadClients row (network "hoster").
void appendDownloading(QCborArray& out, const QString& owner);

/// Hoster item of join owner @p owner as a Transfers row in single transfer mode; nullopt: none.
[[nodiscard]] std::optional<SingleTransfer::Job> transferJob(const QString& owner);
/// SingleTransfer::control on the item of @p owner. False: not done.
bool transferControl(const QString& owner, int action, qint64 value);
/// The category list was reordered or trimmed (remapCategoryIndex).
void remapCategories(const QHash<uint32, uint32>& oldToNew);
/// Join owners ("h<id>") of every hoster item: all of them are ed3k joins.
[[nodiscard]] QStringList owners();
/// Jobs of every hoster item for the taskbar / Dock progress (DownloadProgress): Gone left out,
/// a dead link is no error the user can fix
[[nodiscard]] QList<SingleTransfer::Job> progressJobs();

/// The "hoster" map of GetEd3kStatus: {compiled, enabled, java: {state, path, version, error,
/// progress}, resolver: {available, reason, description}, clipboard, linkGrabber, findOnEd3k, grabAll,
/// deepCrawl}; empty without a join.
[[nodiscard]] QCborMap statusToCbor();

} // namespace Ed3kHosterBridge
} // namespace eMule
