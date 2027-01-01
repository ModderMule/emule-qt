#pragma once

/// @file CoreOps.h
/// @brief User actions on the running core, behind one implementation.
///
/// What the GUI does over IPC and what a REST or MCP client does must be the same
/// thing: same checks, same error. Each function works on theApp and reports an
/// HTTP-style code, which both transports already speak.

#include "app/ConfigBackup.h"
#include "utils/Types.h"

#include <QSet>
#include <QString>
#include <QStringList>

#include <functional>
#include <vector>

class QObject;

namespace eMule {

class PartFile;
class Server;

namespace ops {

struct Status {
    int code = 200;
    QString message;

    [[nodiscard]] bool ok() const { return code >= 200 && code < 300; }
    [[nodiscard]] static Status fail(int c, const QString& m) { return {c, m}; }
};

// --- Downloads ---------------------------------------------------------------

/// The queued download named by a 32-digit hex hash; null and @p st set otherwise.
[[nodiscard]] PartFile* findDownload(const QString& hashHex, Status& st);

Status pauseDownload(const QString& hashHex);
Status resumeDownload(const QString& hashHex);
/// Stop: sources are dropped and the file is no longer asked for; data is kept.
Status stopDownload(const QString& hashHex);
/// Cancel: the download and its part files are deleted.
Status cancelDownload(const QString& hashHex);
void cancelDownload(PartFile* file);

/// @p priority: PR_VERYLOW..PR_HIGH; ignored when @p isAuto.
Status setDownloadPriority(const QString& hashHex, uint8 priority, bool isAuto);
Status renameDownload(const QString& hashHex, const QString& newName);
/// Renames a complete shared file on disk; a part file goes to renameDownload.
Status renameSharedFile(const QString& hashHex, const QString& newName);
/// Mass Rename: an unfinished download gets a new name (its .part stays), any
/// other file is renamed on disk (MorphXT MP_MASSRENAME).
Status renameFile(const QString& hashHex, const QString& newName);
Status setDownloadCategory(const QString& hashHex, uint32 category);
/// #187: the download's temp data to @p dir (moveTargetDir: a temp dir on its disk takes
/// it), which then joins the temp dirs (so it is found on the next start). A finished file
/// whose completion failed completes into @p dir itself.
Status moveDownload(const QString& hashHex, const QString& dir);
/// Where "Move to" puts temp data for the chosen @p dir: the temp dir on its disk, so no
/// new temp dir is made there; else @p dir.
[[nodiscard]] QString moveTargetDir(const QString& dir);
/// Whether @p dir can hold part files: absolute, creatable, not an incoming or shared
/// folder (temp dirs are kept out of the share). Message: why not.
[[nodiscard]] Status checkTempDir(const QString& dir);
/// Appends @p dir to the temp dirs unless listed: eD2K, ed3k and hoster part files there
/// are found on the next start.
void adoptTempDir(const QString& dir);
/// Called after adoptTempDir() added one (the daemon: engines with their own list). Empty: none.
void setTempDirAdoptedHook(std::function<void()> hook);
/// Moves every idle A4AF source of the download to it. Sources that are transferring
/// or connecting stay where they are. @p swapped receives how many moved.
Status swapA4AFToDownload(const QString& hashHex, int* swapped = nullptr);

/// Deletes a shared (or finished downloaded) file from disk, then unshares it; its
/// completed download leaves the list. @p deletedPath: the path, for the caller's own
/// cleanup (a torrent's file).
Status deleteSharedFile(const QString& hashHex, QString* deletedPath = nullptr);

/// Removes completed entries from the list (the files stay). Empty @p only = all.
/// @return how many were removed, or -1 without a queue.
int clearCompletedDownloads(const QSet<QString>& only);

struct AddOutcome {
    Status status;
    QString hash;           ///< of the file the link names
    bool added = false;     ///< false: it was already queued
};

/// Queues the file an ed2k:// file link names.
[[nodiscard]] AddOutcome addDownloadFromLink(const QString& link, qint64 category, bool paused);

/// Queues a search result, carrying over what the result knows (sources, AICH).
/// @p link wins over hash/name/size when it is an ed2k link. Without @p paused the
/// "add new files paused" option decides (MFC AddSearchToDownload).
[[nodiscard]] AddOutcome addDownloadFromSearch(const QString& hashHex, const QString& fileName,
                                               uint64 fileSize, const QString& link,
                                               qint64 category, uint32 searchID,
                                               std::optional<bool> paused = std::nullopt);

// --- Servers -----------------------------------------------------------------

struct AddServerOutcome {
    Status status;
    bool added = false;     ///< false with an ok status: it was already listed
    bool lanFiltered = false;
};

/// @p address is an IP literal or a host name. @p otherFamilyAddress: the second
/// address of a dual-stack server, may be empty.
[[nodiscard]] AddServerOutcome addServer(const QString& address, uint16 port, const QString& name,
                                         const QString& otherFamilyAddress = {});

/// The listed server at @p address : @p port, or null.
[[nodiscard]] Server* findServer(const QString& address, uint16 port);
Status removeServer(const QString& address, uint16 port);

/// Connects to @p server, or to any server when null.
Status connectToServer(Server* server);
Status disconnectFromServer();
/// The server list's Disconnect: the eD2K session when it is with @p server, and the ed3k
/// index node @p server names (ST_ED3K), dropped without an ed3k restart.
Status disconnectFromServer(Server* server);
/// Only the ed3k index node @p server names, as second connection: the eD2K session stays,
/// another index node's connection is dropped. The user's choice, so not gated by
/// ed3kAutoIndexNode.
Status connectToIndexNode(Server* server);

/// Merges a downloaded server.met into the list. @p done gets the number added.
void importServerMetFromUrl(const QString& url,
                            std::function<void(const Status&, int added)> done);

// --- Kad -----------------------------------------------------------------------

/// Starts Kad; with @p host and @p port it bootstraps from that node.
Status startKad(const QString& host = {}, uint16 port = 0);
Status stopKad();
/// Replaces nodes.dat with the downloaded file and (re)starts Kad from it.
void importKadNodesFromUrl(const QString& url, std::function<void(const Status&)> done);

/// Re-runs the port-mapping probe and the Kad firewall check.
Status recheckFirewall();

// --- Shared files ------------------------------------------------------------------

/// Rescans the shared directories, or only re-reads media tags.
Status reloadSharedFiles(bool metaDataOnly = false);
/// Stores the shared directory list and rescans. Every entry must be an existing directory,
/// not the config folder, anything inside it, or a temp folder.
Status setSharedDirectories(const QStringList& dirs);
/// Upload priority of a shared file (or a download's shared part): kPrVeryLow..kPrVeryHigh,
/// ignored when @p isAuto.
Status setSharedFilePriority(const QString& hashHex, uint8 priority, bool isAuto);
/// Files a shared file, or a part file, in a category; 0 takes it out.
Status setSharedFileCategory(const QString& hashHex, int category);

/// @p mode a PowerShareMode, or kPowerShareDefault: as in the options. Complete files only.
Status setPowerShareMode(const QString& hashHex, int mode);
/// The user's own comment and rating on shared files (MFC CCommentDialog::OnApply).
/// @p rating -1 and an empty @p comment with @p keepEmpty leave each file's own
/// value (files disagreed on a multi-selection, #123). Unshared files are skipped;
/// 404 only if every one is. @p applied receives how many were set.
Status setFileComments(const QStringList& hashHexes, const QString& comment, qint64 rating,
                       bool keepEmpty, int* applied = nullptr);

/// Is the file of @p hash here: downloading > shared > downloaded > cancelled (MFC order).
/// Value of SearchFile::KnownType. Main thread.
[[nodiscard]] int knownTypeOf(const uint8* hash);
/// Folder that holds the file on this host, empty if none; same order as knownTypeOf().
[[nodiscard]] QString localFolderOf(const uint8* hash);
/// Languages of our copy by @p tag (FT_AUDIOLANGUAGES, FT_SUBTITLELANGUAGES; no disk), empty if
/// none or not read yet.
[[nodiscard]] QStringList localLanguagesOf(const uint8* hash, uint8 tag);

/// A row of the Similar Files tab.
struct SimilarFile {
    QString name;
    QString hash;      ///< 32 hex
    uint64 size = 0;
    QString folder;    ///< localFolderOf()
    int knownType = 0; ///< knownTypeOf()
    int score = 0;     ///< 0-100
};
/// Downloads and known files named like @p name, best first. @p subjectHashHex: that file
/// counts 100 whatever its name, unless @p excludeSame. Names are scored on a worker;
/// @p done runs on the main thread, not at all once @p context is gone.
void findSimilarFiles(const QString& name, const QString& subjectHashHex, bool excludeSame,
                      QObject* context, std::function<void(std::vector<SimilarFile>)> done);

// --- Config ------------------------------------------------------------------

/// What backupConfig() made: the folder, files, bytes and failed copies; error set otherwise.
struct BackupOutcome {
    QString error;
    bool readable = false;   ///< refused only because others could read it: allowReadable
    QString folder;
    int files = 0;
    qint64 bytes = 0;
    int failed = 0;
};
/// Tools › Backup Config: saves the settings, then copies the config folder into a new dated
/// folder below @p destParent on a worker. @p done on the main thread, not once @p context went.
/// No destination in a shared, incoming, category or temp folder. @p allowReadable: also where
/// the copy cannot be closed to others (FAT).
void backupConfig(const QString& destParent, bool allowReadable, QObject* context,
                  std::function<void(const BackupOutcome&)> done);

/// What is in the backup @p folder (ConfigBackup::inspect), on a worker. @p done as above.
void inspectConfigBackup(const QString& folder, QObject* context,
                         std::function<void(const std::expected<ConfigBackupInfo, QString>&)> done);
/// Tools › Restore Config: copies the backup @p folder in beside the live files on a worker; the
/// next core start swaps it in. @p done with the error, empty: ready, the caller restarts the
/// core. Called even when the asker is gone. One at a time.
void stageConfigRestore(const QString& folder, std::function<void(const QString& error)> done);

// --- Chat --------------------------------------------------------------------

/// A chat message to the client with user hash @p hashHex (32 hex): sent when connected,
/// else parked and dialled for a friend or a known client (MFC CChatSelector::SendText).
/// 404 when nobody of that hash is known or reachable.
Status sendChatMessage(const QString& hashHex, const QString& message);

} // namespace ops
} // namespace eMule
