#pragma once

/// @file Ed3kBridge.h
/// @brief The daemon's one implementation of each ed3k request (IPC 1000-1049, 1100-1149).
///
/// Like BtBridge.h the header stays free of the ed3k module: the daemon builds without
/// it (EMULE_ED3K=OFF), and then GetEd3kStatus answers {available: false}.

#include "IpcMessage.h"

#include "utils/HeapEstimate.h"

#include <QByteArray>
#include <QCborArray>
#include <QCborMap>
#include <QHash>
#include <QHostAddress>
#include <QList>

#include <functional>

namespace eMule {

namespace ed3k {
class Ed3kSession;
class Ed3kBootstrap;
class Ed3kEd2kJoin;
class Ed3kShared;
class Ed3kCandidates;
} // namespace ed3k

namespace Ed3kBridge {

/// The node the requests go to; set by DaemonApp, null when absent.
void setSession(ed3k::Ed3kSession* session);
[[nodiscard]] ed3k::Ed3kSession* session();

/// Node list sources and their asks (OpenEd3kNodesLink, AnswerEd3kBootstrapAsk); set by
/// DaemonApp, null when absent.
void setBootstrap(ed3k::Ed3kBootstrap* bootstrap);

/// eD2K downloads joined from ed3k and files shared on ed3k, for File Details; set by
/// DaemonApp, null when absent.
void setEd2kJoin(ed3k::Ed3kEd2kJoin* join);
void setShared(ed3k::Ed3kShared* shared);
/// Statistics > Memory: `memEd3kShares`, bytes; no key without ed3k.
void insertMemory(QCborMap& stats);
/// For the memory log: the shares, and what the engine tells of itself; empty without ed3k.
[[nodiscard]] HeapEstimate::Parts memoryParts();
[[nodiscard]] HeapEstimate::Parts engineMemoryParts();

/// File Details of an eD2K download (16 B MD4): `ed3kEnabled` (join on); while the file is
/// tracked also `ed3kTracked`, `ed3kSearching`, `ed3kRoot` (hex), `ed3kPair` (0 unknown,
/// 1 trusted, 2 false), `ed3kBytes`, `ed3kSources`, `ed3kTransferring`, `ed3kJoins`
/// (Ed3kUploadsBridge::joinsOf) once its root is known. Nothing without ed3k.
void appendDownloadInfo(QCborMap& details, const QByteArray& md4);

/// The ed3k root (32 B) of a root (32 B) or an MD4 (16 B, shared or a joint eD2K download); empty: none.
[[nodiscard]] QByteArray rootOfFile(const QByteArray& raw);
/// The ed3k root (32 B) a joint eD2K download of @p md4 fetches from; empty: none.
[[nodiscard]] QByteArray jointRoot(const QByteArray& md4);
/// Download row of @p md4: `ed3kSources`, `ed3kTransferring`, `ed3kA4af` of its joint root, when above 0.
void appendJointCounts(QCborMap& row, const QByteArray& md4);
/// ed3k or a candidate feeds this eD2K download: its row changes without the PartFile.
[[nodiscard]] bool feedsDownload(const QByteArray& md4);
/// The same for a shared file: `ed3kEnabled` (sharing on), `ed3kRoot` once hashed,
/// `ed3kAliasPublished`, `ed3kKeywordsPublished`, `ed3kKey` ("Node"/"Anonymous"),
/// `ed3kJoins` (joinsOf; its eD2K row is the file's `ed2k` ALIAS here).
void appendSharedInfo(QCborMap& details, const QByteArray& md4);
/// Root (32 B) → MD4 of every file shared on ed3k; one pass, for a batch of lookups.
[[nodiscard]] QHash<QByteArray, QByteArray> sharedRootIndex();
/// Network Info: `ed3kTotal`, `ed3kHashing`, `ed3kPublished` while sharing is on.
void appendSharedCounts(QCborMap& shared);
/// Shared Files › Hashing: ed3k's own hash queue (files eD2K knows already), up to @p limit
/// GetHashingFiles rows with `net` 1; @p total gets its file count.
void appendHashQueue(QCborArray& rows, qsizetype limit, qint64& total);
/// The same for the Hashing count: files waiting or read, and their bytes (done, left).
struct HashingBytes {
    qint64 files = 0;
    quint64 done = 0;
    quint64 left = 0;
};
[[nodiscard]] HashingBytes hashingBytes();

/// Candidate files (#320); set by DaemonApp, null when absent.
void setCandidates(ed3k::Ed3kCandidates* candidates);
/// Download row of @p target (16 B MD4, 32 B root): `candidates`, one map per candidate in
/// use: `net` ("ed2k", "ed3k", "torrent"), `proven`, `name`, `bytes`, `rate`. Nothing: none.
void appendCandidates(QCborMap& row, const QByteArray& target);
/// The same for a torrent row: its files' candidates.
void appendTorrentCandidates(QCborMap& row, const QString& id);
/// Source rows of a download's candidates (`network` "candidate", `candNet`, `candProven`,
/// `candSources`, the usual source keys): eD2K/ed3k download, torrent, every download.
[[nodiscard]] QCborArray candidateSources(const QByteArray& target);
[[nodiscard]] QCborArray torrentCandidateSources(const QString& id);
/// Rows about a download's candidates that are no source (`info`): "lookup" (`searching`, `enough`,
/// `lookups`, `found`, `searchedAt` s, `nextSecs`) and "dropped" (`candNet`, `userName`, `why`:
/// CandidateDrop, `at` s). @p torrentId not empty: of a torrent's files, @p target ignored.
[[nodiscard]] QCborArray candidateInfoRows(const QByteArray& target, const QString& torrentId);
void appendCandidateDownloading(QCborArray& out);

/// Whether the daemon was built with the ed3k module.
[[nodiscard]] bool available();

/// Node connected for this run (toolbar Connect, SetEd3kConnected); starts as autoConnect.
[[nodiscard]] bool connectWanted();
void setConnectWanted(bool on);

/// Wanted, but waits for the core to load (shared eD2K UDP socket): `starting` in the replies.
/// Inline: the bridges built alone in tests read it too.
inline bool nodeStarting = false;

/// Whether an opcode is one of the ed3k blocks (1000-1049, 1100-1149).
[[nodiscard]] bool isEd3kRequest(Ipc::IpcMsgType type);

/// Answers an ed3k request through `reply`. False: not an ed3k opcode.
bool handleRequest(const Ipc::IpcMessage& msg, const std::function<void(const Ipc::IpcMessage&)>& reply);

/// The node's UDP port; 0 when it is not running.
[[nodiscard]] quint16 udpPort();
/// The addresses that port is bound on.
[[nodiscard]] QList<QHostAddress> boundAddresses();
/// A PROBE to the node itself for the port test (PortTestRunner); empty when not running.
[[nodiscard]] QByteArray portTestProbe(quint64 nonce);
/// Families a PROBE of that nonce arrived over: bit 0 IPv4, bit 1 IPv6.
[[nodiscard]] int portTestSeen(quint64 nonce);

/// GetEd3kStatus, also what PushEd3kStatus carries (keys in IpcProtocol.h). Rates come
/// from the running BandwidthCoordinator (0 without one).
[[nodiscard]] QCborMap statusToCbor();
/// Connected, but no port of the node is reachable from outside.
[[nodiscard]] bool firewalled();
/// GetEd3kStatus "hide" (batch 15, hops.md §1): {on, running, nodeId (8 hex), hops, paths,
/// built, waitingForHops, anonFiles}; empty without a session.
[[nodiscard]] QCborMap hideToCbor();

/// Add what the node did since the last call to Statistics::ed3kSession (cumulative stats).
/// Called once a second by the daemon, and once more before the node stops.
void sampleCounters();

} // namespace Ed3kBridge
} // namespace eMule
