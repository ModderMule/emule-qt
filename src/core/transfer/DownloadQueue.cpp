#include "pch.h"
/// @file DownloadQueue.cpp
/// @brief Download queue manager — port of MFC CDownloadQueue.
///
/// Manages in-progress downloads with IPFilter, dead source, and dedup checks.
/// Includes UDP source re-ask batching and server-based source queries.

#include "transfer/DownloadQueue.h"
#include "transfer/UploadQueue.h"
#include "app/AppContext.h"
#include "client/ClientList.h"
#include "prefs/CategoryView.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadLog.h"
#include "kademlia/KadPointerRoute.h"
#include "client/DeadSourceList.h"
#include "client/UpDownClient.h"
#include "client/URLClient.h"
#include "enodemeta/MetaHash.h"
#include "net/HostResolver.h"
#include "files/KnownFileList.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "ipfilter/IPFilter.h"
#include "net/Packet.h"
#include "net/PeerVetting.h"
#include "net/natt/NatRendezvous.h"
#include "prefs/Preferences.h"
#include "prefs/SpeedRules.h"
#include "protocol/ED2KLink.h"
#include "search/SearchFile.h"
#include "server/ServerConnect.h"
#include "server/ServerList.h"
#include "server/Server.h"
#include "stats/Statistics.h"
#include "utils/DiskPool.h"
#include "utils/Log.h"
#include "utils/Opcodes.h"
#include "utils/PathUtils.h"
#include "utils/StringUtils.h"
#include "utils/SafeFile.h"
#include "utils/TimeUtils.h"
#include "utils/ArgStr.h"

#include <algorithm>
#include <cstring>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QDirIterator>
#include <QCoreApplication>
#include <QPointer>
#include <QSet>
#include <QThreadPool>
#include <QTimer>

#include <ctime>



namespace eMule {

// ===========================================================================
// Construction / Destruction
// ===========================================================================

DownloadQueue::DownloadQueue(QObject* parent)
    : EntityList<PartFile>(parent)
{
}

DownloadQueue::~DownloadQueue()
{
    deleteAll();
}

// ===========================================================================
// init — scan temp dirs for .part.met files
// ===========================================================================

void DownloadQueue::init(const QStringList& tempDirs)
{
    for (const QString& metPath : partMetFiles(tempDirs))
        loadPartMet(metPath);
    retireMissingDataMets();

    sortByPriority();
}

QStringList DownloadQueue::partMetFiles(const QStringList& tempDirs)
{
    QStringList files;
    for (const auto& tempDir : tempDirs) {
        QDir dir(tempDir);
        if (!dir.exists())
            continue;

        QDirIterator it(tempDir, {QStringLiteral("*.part.met")},
                        QDir::Files, QDirIterator::NoIteratorFlags);
        while (it.hasNext()) {
            const QString path = it.next();
            // ed3k and hoster joins keep their own JSON .met files in Temp
            if (path.endsWith(QStringLiteral(".ed3k.part.met"), Qt::CaseInsensitive)
                || path.endsWith(QStringLiteral(".hoster.part.met"), Qt::CaseInsensitive))
                continue;
            files.append(path);
        }
    }
    return files;
}

void DownloadQueue::loadPartMet(const QString& metFile, const PartMetPreload* preload)
{
    const QFileInfo info(metFile);
    const QString filename = info.fileName();
    const QString directory = info.absolutePath();

    auto* partFile = new PartFile;
    auto result = partFile->loadPartFile(directory, filename, nullptr, preload);

    // MFC CDownloadQueue::Init: if .met is corrupt, try .bak backup. A preload
    // carries the backup's bytes: parsed from memory, the save rewrites the .met.
    if (result != PartFileLoadResult::LoadSuccess && preload) {
        if (preload->bak) {
            logInfo(QStringLiteral("Trying backup for: %1").arg(filename));
            PartMetPreload fromBak = *preload;
            fromBak.met = preload->bak;
            delete partFile;
            partFile = new PartFile;
            result = partFile->loadPartFile(directory, filename, nullptr, &fromBak);
            if (result == PartFileLoadResult::LoadSuccess) {
                // else the save would rotate the corrupt .met over the good .bak
                QFile::remove(preload->metPath);
                partFile->savePartFile();
            }
        }
    } else if (result != PartFileLoadResult::LoadSuccess) {
        const QString metPath = directory + QDir::separator() + filename;
        const QString bakPath = metPath + QStringLiteral(".bak");
        if (QFile::exists(bakPath)) {
            logInfo(QStringLiteral("Trying backup for: %1").arg(filename));
            QFile::remove(metPath);
            QFile::copy(bakPath, metPath);
            delete partFile;
            partFile = new PartFile;
            result = partFile->loadPartFile(directory, filename);
            if (result == PartFileLoadResult::LoadSuccess)
                partFile->savePartFile();
        }
    }

    if (result != PartFileLoadResult::LoadSuccess) {
        const QString metPath = directory + QDir::separator() + filename;
        const bool partMissing = result == PartFileLoadResult::FailedNoAccess
            && (preload ? !preload->partExists : !QFile::exists(QStringView{metPath}.chopped(4).toString()));
        if (partMissing)
            m_missingDataMets.emplace_back(metPath, partFile->fileName());
        else
            logWarning(QStringLiteral("Failed to load part file: %1 (result=%2)")
                           .arg(argStr(filename),
                                argStr(static_cast<int>(result))));
        delete partFile;
        return;
    }

    connectPartFileSignals(partFile);
    m_items.push_back(partFile);
    indexFile(partFile);
    m_visibleDirty = true;
    // "part files are always shared files" — srchybrid/DownloadQueue.cpp:109,127.
    // loadPartFile() has already latched Ready if a part verified, so this
    // is MFC's own test: GetStatus(true) == PS_READY, ignoring pause, because
    // a paused download with a complete part stays shared.
    if (m_sharedFileList && partFile->status(/*ignorePause=*/true) == PartFileStatus::Ready)
        m_sharedFileList->safeAddKFile(partFile);
    // Nothing left to download: the last run stopped before the file was
    // delivered. MFC completes it here too (srchybrid/PartFile.cpp:1108-1110).
    partFile->finishLoadedDownload();
    // Record the state the file came back in — a download that silently
    // loads paused is skipped by process() and will never ask for sources.
    logDebug(QStringLiteral("Loaded part file: %1 — status=%2 paused=%3 gaps=%4 completed=%5/%6")
                 .arg(argStr(partFile->fileName()),
                      argStr(static_cast<int>(partFile->status())),
                      argStr(partFile->isPaused() ? 1 : 0),
                      argStr(partFile->gapList().size()),
                      argStr(static_cast<uint64>(partFile->completedSize())),
                      argStr(static_cast<uint64>(partFile->fileSize()))));
}

int DownloadQueue::takeUpPartMets(const std::vector<PartMetPreload>& mets)
{
    // same folding as eMule::samePath: a case or separator difference is not a new file
    const auto key = [](const QString& path) {
        const QString clean = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
        return clean.toCaseFolded();
#else
        return clean;
#endif
    };
    QSet<QString> loaded;
    for (const PartFile* f : m_items)
        if (f)
            loaded.insert(key(f->fullName() + QStringLiteral(".met")));
    const std::size_t before = m_items.size();
    for (const PartMetPreload& pre : mets)
        if (!loaded.contains(key(pre.metPath)))
            loadPartMet(pre.metPath, &pre);
    retireMissingDataMets();
    const int added = static_cast<int>(m_items.size() - before);
    if (added > 0)
        sortByPriority();
    return added;
}

// ===========================================================================
// addPartFilesToShare — MFC CDownloadQueue::AddPartFilesToShare
// ===========================================================================

void DownloadQueue::addPartFilesToShare()
{
    // srchybrid/DownloadQueue.cpp:68-75. Not addToSharedFiles(): that only promotes an
    // Empty file, and after a reload these are already latched Ready — they just need
    // putting back into the map the reload emptied.
    if (!m_sharedFileList)
        return;

    for (auto* file : m_items) {
        if (file && file->missingFolder().isEmpty() && file->status(/*ignorePause=*/true) == PartFileStatus::Ready)
            m_sharedFileList->safeAddKFile(file);
    }
}

// ===========================================================================
// File management
// ===========================================================================

void DownloadQueue::addDownload(PartFile* file, bool paused)
{
    if (!file)
        return;

    dropCandidate(file->fileHash());
    // Queue-only guard, as in MFC AddDownload. Already-shared files are refused at
    // the user entry points (isFileExisting), not here.
    if (fileByID(file->fileHash()))
        return;

    if (paused)
        file->pauseFile();

    // Before the file reaches the list: the sort in onEntityAdded() ranks by
    // category priority, so a file that lands in its category afterwards would
    // sit in the wrong place until the next sort. MFC calls it here too
    // (srchybrid/DownloadQueue.cpp:310).
    applyAutoCategory(file);

    connectPartFileSignals(file);

    // EntityList::addEntity appends + invokes onEntityAdded() (sort/log/emit).
    // Dup already checked above, so skip the base pointer check.
    addEntity(file, /*skipDupCheck=*/true);

    // A new file can be the one that does not fit (srchybrid/DownloadQueue.cpp:314).
    // On the next tick: a pass walks every file, thousands added at once took minutes.
    m_diskCheckPending = true;
}

void DownloadQueue::removeFile(PartFile* file)
{
    // EntityList::removeEntity: find -> erase -> onEntityRemoved()
    // (counter update + sort + emit).
    removeEntity(file);
}

void DownloadQueue::deleteAll()
{
    // Control flow: Phase 1 detaches all sources (swap or disconnect).
    // Phase 2 disconnects each PartFileNotifier to invalidate pending
    // QueuedConnection events (onDownloadCompleted), then deletes.
    // Without the disconnect, deferred onDownloadCompleted fires after
    // the PartFile is freed → use-after-free in safeAddKFile.
    //
    // Phase 1: For each file, try to swap its sources to another pending
    // file (A4AF).  Sources that can't swap are detached cleanly.
    // This mirrors onDownloadCompleted's cleanup pattern.
    for (auto* file : m_items) {
        auto sources = file->srcList();  // copy — doSwap mutates srcList
        for (auto* client : sources) {
            if (client->swapToAnotherFile(
                    QStringLiteral("file deleted"), true, true, true)) {
                client->setDownloadState(DownloadState::None);
            } else {
                client->setDownloadState(DownloadState::None);
                client->setReqFile(nullptr);
                file->removeSource(client);
            }
            client->removeFileFromOtherLists(file);
        }

        for (auto* client : std::vector(file->a4afSrcList()))  // copy — the call edits it
            client->removeFileFromOtherLists(file);
        file->a4afSrcList().clear();
    }

    // Phase 2: Delete the PartFiles we still own.  A *completed* download was
    // handed to KnownFileList (onDownloadCompleted → safeAddKFile); it now owns
    // that object — persisting it in known.met and deleting it on teardown.
    // Freeing it here would leave a dangling pointer in KnownFileList::m_filesMap,
    // crashing the shutdown save (KnownFile::writeToFile) and double-freeing it in
    // KnownFileList::clear().  Mirrors MFC, where a completed CPartFile is owned by
    // theApp.knownfiles, not the queue (KnownFileList.cpp SafeAddKFile asserts
    // !downloadqueue->IsPartFile()).  Each remaining PartFile's destructor destroys
    // its FileNotifier, which purges any pending QueuedConnection
    // onDownloadCompleted events from firing after the file is freed.
    for (auto* file : m_items) {
        if (m_knownFileList && m_knownFileList->isFilePtrInList(file))
            continue; // owned by KnownFileList now — it saves and deletes it
        // Same reason as onEntityRemoved(): this path frees the object without going
        // through removeEntity(), so it has to unhook the shared map itself.
        if (m_sharedFileList && file->isPartFile())
            m_sharedFileList->removeFile(file);
        delete file;
    }
    m_items.clear();
    m_byHash.clear();
    m_unindexed = 0;
    m_candidates = 0;
    m_visibleDirty = true;
    resyncRows();
    m_localServerReqQueue.clear();
}

void DownloadQueue::cancelFile(PartFile* file)
{
    if (!file)
        return;

    auto* known = m_knownFileList ? m_knownFileList : theApp.knownFileList;
    auto* shared = m_sharedFileList ? m_sharedFileList : theApp.sharedFileList;

    // MFC MP_CANCEL (srchybrid/DownloadListCtrl.cpp:1288-1304): a completing file is
    // left alone; a complete one deletes the file itself, unshares it only if that
    // worked, then leaves the list like Clear Completed (the known list keeps it).
    // stopFile() only removes .part files, so the finished file used to stay in
    // Incoming, unknown, and the next rescan hashed it back into the share.
    const PartFileStatus state = file->status();
    if (state == PartFileStatus::Completing)
        return;
    if (state == PartFileStatus::Complete) {
        const QString path = file->filePath();
        if (theApp.uploadQueue)
            theApp.uploadQueue->releaseUploadFile(path);
        if (QFile::remove(path) || !QFileInfo::exists(path)) {
            if (shared)
                shared->removeFile(file);
        } else {
            logWarning(QStringLiteral("Could not delete completed file: %1").arg(path));
        }
        removeFile(file);
        return;
    }

    // No preference check here: KnownFileList::addCancelledFileID() owns it.
    if (known)
        known->addCancelledFileID(file->fileHash());
    file->stopFile(true);
    removeFile(file);
    // A completed download was handed to the known and shared lists, which hold
    // non-owning references; unlink both before freeing or the next known.met
    // save walks a dead pointer.
    if (known)
        known->remove(file);
    if (shared)
        shared->removeFile(file);
    delete file;
}

// ===========================================================================
// Lookup
// ===========================================================================

PartFile* DownloadQueue::fileByID(const uint8* hash) const
{
    if (!hash)
        return nullptr;

    std::array<uint8, 16> key;
    std::memcpy(key.data(), hash, key.size());
    // checked against the file itself: a stale entry must not answer for another hash
    if (const auto it = m_byHash.find(key); it != m_byHash.end() && md4equ(it->second->fileHash(), hash))
        return it->second;
    if (m_unindexed == 0)
        return nullptr;
    for (auto* file : m_items) {
        if (md4equ(file->fileHash(), hash))
            return file;
    }
    return nullptr;
}

const std::vector<PartFile*>& DownloadQueue::files() const
{
    if (m_candidates == 0)
        return m_items;
    if (std::exchange(m_visibleDirty, false)) {
        m_visible.clear();
        std::ranges::copy_if(m_items, std::back_inserter(m_visible), [](const PartFile* f) { return !f->isCandidate(); });
    }
    return m_visible;
}

std::optional<std::vector<std::array<uint8, 16>>> DownloadQueue::removedSince(uint64 since) const
{
    if (since < m_removedFrom)
        return std::nullopt;
    std::vector<std::array<uint8, 16>> out;
    for (auto it = m_removed.rbegin(); it != m_removed.rend() && it->first > since; ++it)
        out.push_back(it->second);
    return out;
}

void DownloadQueue::resyncRows()
{
    m_removed.clear();
    m_removedFrom = RowSerial::next();
}

PartFile* DownloadQueue::userFileByID(const uint8* hash) const
{
    PartFile* file = fileByID(hash);
    return file && !file->isCandidate() ? file : nullptr;
}

bool DownloadQueue::addCandidate(PartFile* file)
{
    if (!file || !file->isCandidate() || fileByID(file->fileHash()))
        return false;
    // the user's downloads come first at a source both want
    file->setAutoDownPriority(false);
    file->setDownPriority(kPrVeryLow);
    connectPartFileSignals(file);
    addEntity(file, /*skipDupCheck=*/true);
    return true;
}

void DownloadQueue::removeCandidate(PartFile* file)
{
    if (!file || !file->isCandidate() || !contains(file))
        return;
    file->stopFile(true);
    removeEntity(file);
    delete file;
}

UpDownClient* DownloadQueue::downloadClientByIP_UDP(const Address& addr, uint16 udpPort,
                                                    bool ignorePortOnUniqueIP,
                                                    bool* multipleIPs) const
{
    UpDownClient* sameIP = nullptr;
    uint32 matches = 0;

    if (!addr.isNull()) {
        for (auto* file : m_items) {
            for (auto* client : file->srcList()) {
                // the reask goes to the dialled address, or the hello or advertised IPv6
                if (client->userAddress() != addr && client->connectAddress() != addr
                    && client->userIPv6() != addr && client->helloIPv6() != addr)
                    continue;
                if (client->udpPort() == udpPort)
                    return client;
                sameIP = client;
                ++matches;
            }
        }
    }

    if (multipleIPs)
        *multipleIPs = matches > 1;

    return (ignorePortOnUniqueIP && matches == 1) ? sameIP : nullptr;
}

PartFile* DownloadQueue::fileByIndex(int index) const
{
    if (index < 0 || index >= static_cast<int>(m_items.size()))
        return nullptr;
    return m_items[static_cast<size_t>(index)];
}

// A search ID of 0 means "no search"; never match on it, or the first file in the
// queue would be handed every expiring search. MFC DownloadQueue.cpp:439-448.
PartFile* DownloadQueue::fileByKadFileSearchID(uint32 id) const
{
    if (id == 0)
        return nullptr;

    for (auto* file : m_items) {
        if (file->kadFileSearchID() == id)
            return file;
    }
    return nullptr;
}

bool DownloadQueue::isFileExisting(const uint8* hash, bool logWarnings) const
{
    // MFC CDownloadQueue::IsFileExisting (srchybrid/DownloadQueue.cpp:324-342): the
    // shared list first, so a finished file that left the transfer list is not
    // fetched again as "name(1).ext" (issue #24)
    const auto* shared = m_sharedFileList ? m_sharedFileList : theApp.sharedFileList;
    if (const KnownFile* file = shared ? shared->getFileByID(hash) : nullptr) {
        if (logWarnings) {
            logWarning(file->isPartFile()
                ? QStringLiteral("You are already trying to download the file %1").arg(file->fileName())
                : QStringLiteral("You already have the file %1").arg(file->fileName()));
        }
        return true;
    }
    const PartFile* part = userFileByID(hash);
    if (part && logWarnings)
        logWarning(QStringLiteral("You are already trying to download the file %1").arg(part->fileName()));
    return part != nullptr;
}

// ===========================================================================
// Source management
// ===========================================================================

namespace {

/// A source for the log: its address, else (a LowID has none) its ID and server
QString sourceLogText(const UpDownClient& s)
{
    if (!s.userAddress().isNull())
        return Endpoint(s.userAddress(), s.userPort()).toString();
    if (s.userIDHybrid() != 0 && isLowID(s.userIDHybrid()))
        return QStringLiteral("LowID %1 via server %2").arg(argStr(s.userIDHybrid()),
                                                            Endpoint(s.serverAddress(), s.serverPort()).toString());
    return QStringLiteral("ID %1, port %2").arg(argStr(s.userIDHybrid()), argStr(s.userPort()));
}

/// Is @p port ours on our public IP? With a mapping that is the router's port. The local one
/// counts too while the source could be an old record of us; a different user hash rules that
/// out, and then it is another client behind the same IP (#383).
bool isOwnPublicPort(uint16 port, bool otherHash)
{
    return otherHash ? port == theApp.advertisedTcpPort() : theApp.isOwnTcpPort(port);
}

/// True when the candidate source describes this very client. Sources arrive from
/// three directions (source exchange, Kad, and server answers) and every one of them
/// can hand us back our own address, so this is checked for all of them.
///
/// Note the two ID representations in play: the server comparisons work on the ED2K
/// (network-order) id because that is what the server assigned us, while Kad reports
/// its address in hybrid (host) order. Mixing them silently never matches.
///
/// The companion "drop low-ID sources while firewalled" rule from the original's
/// CanAddSource deliberately lives in PartFile::addClientSources instead: the
/// original applies it only to source-exchange and search results, never to Kad
/// answers, which carry buddy details this check knows nothing about.
///
/// @p otherHash: the source has a user hash and it is not ours.
bool isSelf(uint32 hybridID, uint16 port,
            const Address& serverAddr, uint16 serverPort, bool otherHash)
{
    const uint32 ed2kID = isLowID(hybridID) ? hybridID : htonl(hybridID);

    if (theApp.serverConnect && theApp.serverConnect->isConnected()) {
        if (theApp.serverConnect->isLowID()) {
            // Under a LowID our "address" is only meaningful together with the server
            // that issued it.
            const Server* srv = theApp.serverConnect->currentServer();
            if (theApp.serverConnect->clientID() == ed2kID && srv &&
                srv->ipAddress() == serverAddr && srv->port() == serverPort)
                return true;
            if (theApp.serverConnect->localIP() == ed2kID)
                return true;
        } else if (theApp.serverConnect->clientID() == ed2kID &&
                   isOwnPublicPort(port, otherHash)) {
            return true;
        }
    }

    auto* kadInst = kad::Kademlia::instance();
    if (kadInst && kadInst->isConnected() && !kadInst->isFirewalled() &&
        kadInst->getIPAddress() == hybridID && isOwnPublicPort(port, otherHash))
        return true;

    return false;
}

/// A firewalled LowID source is kept only if a NAT rendezvous can reach it.
/// srvIP is in network byte order, userHash 16 bytes or null.
bool keepFirewalledLowId(uint32 userId, uint32 srvIP, uint16 srvPort, const uint8* userHash)
{
    natt::PeerInfo peer;
    peer.clientID = userId;
    peer.serverAddress = Address::fromNetworkOrder(srvIP);
    peer.serverPort = srvPort;
    if (userHash) {
        std::memcpy(peer.hash.data(), userHash, 16);
        peer.hashKnown = true;
    }
    return natt::NatRendezvous::keepLowIdSource(peer);
}

} // namespace

UpDownClient* DownloadQueue::checkAndAddSource(PartFile* file, UpDownClient* source)
{
    if (!file || !source)
        return nullptr;

    // Never add ourselves as a source for our own download.
    const bool otherHash = source->hasValidHash()
                           && !md4equ(source->userHash(), thePrefs.userHash().data());
    if (isSelf(source->userIDHybrid(), source->userPort(),
               source->serverAddress(), source->serverPort(), otherHash)) {
        logDebug([&]() -> QString { return QStringLiteral("Source rejected — that is us: %1").arg(sourceLogText(*source)); });
        return nullptr;
    }

    // The same test by identity rather than address: a source exchange can hand us our
    // own hash behind an address we don't recognise. MFC DownloadQueue.cpp:461-466.
    if (source->hasValidHash() && md4equ(source->userHash(), thePrefs.userHash().data())) {
        logDebug([&]() -> QString { return QStringLiteral("Source rejected — user hash matches our own: %1")
                     .arg(ipstr(source->userAddress())); });
        return nullptr;
    }

    if (!sourceFiltersPass(file, source, /*ignoreGlobalDeadList*/ false))
        return nullptr;

    // Already a source of some download? compare() matches a pre-hello source by
    // userIDHybrid + port, which is what keeps a server, SLS, SX and Kad copy of the same
    // peer from each getting in before any of them has said hello. A match on another
    // file becomes an A4AF request instead. MFC DownloadQueue.cpp:488-505.
    const auto scan = [&](PartFile* curFile) {
        UpDownClient* cur = curFile->findSourceLike(source);
        if (m_verifySourceIndex && (cur != nullptr) != (curFile->findSourceLikeByScan(source) != nullptr)) {
            qFatal("source index and full scan disagree for %s in %s",
                   qPrintable(ipstr(source->userAddress())), qPrintable(curFile->fileName()));
        }
        if (!cur)
            return false;
        if (cur == source)
            return true;
        if (curFile != file && cur->addRequestForAnotherFile(file)) {
            if (cur->downloadState() != DownloadState::Connected) {
                cur->swapToAnotherFile(
                    QStringLiteral("New A4AF source found. DownloadQueue::checkAndAddSource()"),
                    false, false, false, nullptr, true, false);
            }
        }
        logDebug([&]() -> QString { return QStringLiteral("Source rejected — already a source of %1: %2:%3")
                     .arg(argStr(curFile->fileName()), argStr(ipstr(cur->connectAddress())),
                          argStr(cur->userPort())); });
        return true;
    };
    // `file` first: it need not be in files() (tests), and a same-file hit is the common case.
    if (scan(file))
        return nullptr;
    for (auto* curFile : m_items) {
        if (curFile && curFile != file && scan(curFile))
            return nullptr;
    }

    // Check max sources per file
    if (file->sourceCount() >= static_cast<int>(file->maxSources())) {
        logDebug([&]() -> QString { return QStringLiteral("Source rejected — max sources reached (%1/%2) for %3")
                     .arg(argStr(file->sourceCount()), argStr(file->maxSources()), argStr(file->fileName())); });
        return nullptr;
    }

    // Really new as a source, but perhaps a client we already know — one on our upload
    // queue, say. Then that instance becomes the source and `source` is left to the caller
    // to delete. MFC DownloadQueue.cpp:508-526.
    UpDownClient* adopted = source;
    if (m_clientList) {
        if (auto* known = m_clientList->attachToAlreadyKnown(source, nullptr))
            adopted = known;
        else
            m_clientList->addClient(source, true);  // skipDupTest: attachToAlreadyKnown() just did it
    }

    adopted->setReqFile(file);  // MFC: SetRequestFile(sender)
    file->addSource(adopted);
    return adopted;
}

bool DownloadQueue::checkAndAddKnownSource(PartFile* file, UpDownClient* source,
                                          bool ignoreGlobalDeadList)
{
    if (!file || !source)
        return false;

    if (!sourceFiltersPass(file, source, ignoreGlobalDeadList))
        return false;

    // Unlike checkAndAddSource() the client is already ours — it is connected and asking
    // us for a file. So a match in another file's source list is not a duplicate to
    // reject but an A4AF relationship to record. MFC DownloadQueue.cpp:578-590.
    for (auto* cur : m_items) {
        if (!cur)
            continue;
        if (!cur->hasSource(source))
            continue;

        if (cur == file)
            return false; // already a source of this very file

        source->addRequestForAnotherFile(file);
        if (source->downloadState() != DownloadState::Connected) {
            source->swapToAnotherFile(
                QStringLiteral("New A4AF source found. DownloadQueue::checkAndAddKnownSource()"),
                false, false, false, nullptr, true, false);
        }
        return false;
    }

    source->setReqFile(file);
    file->addSource(source);
    // MFC SF_PASSIVE: we did not go looking for this one, it came to us.
    source->setSourceFrom(SourceFrom::Passive);
    // Deliberately no clientList->addClient(): the client is already in the list, and the
    // skipDupTest path checkAndAddSource() uses would insert it a second time.
    logDebug([&]() -> QString { return QStringLiteral("Passively added source %1:%2 to %3")
                 .arg(ipstr(source->userAddress())).arg(source->userPort()).arg(file->fileName()); });
    return true;
}

void DownloadQueue::removeSource(UpDownClient* source)
{
    if (!source)
        return;

    for (auto* file : m_items) {
        const bool hadSource = file->hasSource(source);
        file->removeSource(source);
        // Only the file that actually lost a source needs recounting — MFC
        // DownloadQueue.cpp:626-629.
        if (hadSource)
            file->updatePartsInfo();
    }
    // And every file that links it as A4AF — MFC DownloadQueue.cpp:636-657.
    source->removeFromAllOtherLists();

    // No longer a source of anything (MFC :664-666). A file link left behind would keep
    // the client out of the ClientList reaper for good.
    source->setDownloadState(DownloadState::None);
    source->setReqFile(nullptr);
}

void DownloadQueue::addKadSourceResult(const kad::Kademlia::KadSourceResult& result)
{
    // Unpacked into the names the body already used, so the struct conversion stayed a
    // signature change rather than a rewrite of a hundred lines of source handling.
    const uint32  searchID   = result.searchID;
    const uint8*  fileHash   = result.fileHash;
    const uint32  ip         = result.ip;
    const uint16  tcpPort    = result.tcpPort;
    const uint32  buddyIP    = result.buddyIP;
    const uint16  buddyPort  = result.buddyPort;
    const uint8   buddyCrypt = result.buddyCrypt;
    const uint8   sourceType = result.sourceType;
    const uint8*  buddyHash  = result.buddyHash;
    const uint8*  clientHash = result.clientHash;
    const uint16  udpPort    = result.udpPort;
    const uint8*  sourceIPv6 = result.sourceIPv6;
    const uint8*  buddyIPv6  = result.buddyIPv6;
    // QUIC NAT-T: connect options bit 0x40 (eMuleQt, eMuleAI, aMule) or our TAG_NATT
    const bool    nattQuic   = (buddyCrypt & CONNECT_OPT_NATT_QUIC) || (result.natt & KADNATT_QUIC);

    Q_UNUSED(searchID);

    // Safety: file must be in download queue (MFC DownloadQueue.cpp:1512-1513)
    PartFile* file = fileByID(fileHash);
    if (!file)
        return;

    // Don't add sources to stopped files or beyond max (MFC:1516)
    if (file->isStopped() || file->sourceCount() >= static_cast<int>(file->maxSources()))
        return;

    // IP filter on source IP (MFC:1519-1524)
    uint32 ed2kIP = htonl(ip);
    if (m_ipFilter && ip != 0 && m_ipFilter->isFiltered(ed2kIP)) {
        m_ipFilter->logLastHit(u"Kad source");
        return;
    }

    // Self-loop check (MFC:1525-1526). Not MFC: our own hash is us at any address, and a
    // firewalled source (3/5/6/7) with another hash is not: it is never dialled at this
    // IPv4 and port, so behind a shared IP the same port number means nothing (#383).
    const bool hashKnown = clientHash && !isnulmd4(clientHash);
    if (hashKnown && md4equ(clientHash, thePrefs.userHash().data()))
        return;
    const bool directType = sourceType == 1 || sourceType == 4;
    auto* kadInst = kad::Kademlia::instance();
    if ((directType || !hashKnown) && kadInst && ip == kadInst->getIPAddress()
        && isOwnPublicPort(tcpPort, hashKnown))
        return;

    // Common finalization: checkAndAddSource + tryToConnect or delete
    // One Kad-log line per added source; rejected ones (mostly known already) only counted
    auto finalizeSource = [&](UpDownClient* client, const auto& describe) {
        // Attach any IPv6 the Kad result carried so the connection logic can prefer it.
        if (sourceIPv6) {
            client->setUserIPv6(Address::fromIPv6Bytes(sourceIPv6));
            client->setOpenIPv6(true);
        }
        if (buddyIPv6)
            client->setBuddyIPv6(Address::fromIPv6Bytes(buddyIPv6));
        if (addSourceAndConnect(file, client)) {
            kad::logKad(QStringLiteral("Kad: source added for %1: %2, now %3 sources")
                            .arg(argStr(file->fileName()), describe(), argStr(file->sourceCount())));
        } else {
            kad::tallyKad("source result not added (known or filtered)");
        }
    };

    switch (sourceType) {
    case 4:
    case 1: {
        // Non-firewalled users (MFC DownloadQueue.cpp:1530-1548)
        if (tcpPort == 0) {
            kad::logKad(QStringLiteral("Kad: source result ignored type %1 — no TCP port, IP=%2")
                         .arg(argStr(sourceType), Address::fromHostOrder(ip).toString()));
            return;
        }
        auto* client = new UpDownClient(tcpPort, ip, 0, 0, file);
        client->setSourceFrom(SourceFrom::Kademlia);
        client->setKadPort(udpPort);
        if (clientHash)
            client->setUserHash(clientHash);
        client->setUserAddress(Address::fromHostOrder(ip));
        // callback=false unlike MFC, which uses one shared call with the default true:
        // a source that is reachable on TCP has no callback to offer, and a publisher
        // that is not firewalled never sets bit 3 in the first place.
        client->setConnectOptions(buddyCrypt, true, false);
        finalizeSource(client, [&] {
            return QStringLiteral("type %1 at %2:%3, crypt 0x%4")
                .arg(argStr(sourceType), Address::fromHostOrder(ip).toString(), argStr(tcpPort),
                     argFmt(buddyCrypt, 2, 16, QLatin1Char('0')));
        });
        break;
    }

    case 5:
    case 3: {
        // Firewalled with buddy callback (MFC DownloadQueue.cpp:1553-1582). Not MFC:
        // kept while we are firewalled if both ends have an IPv6 to dial directly.
        natt::PeerInfo natPeer;
        if (clientHash) {
            std::memcpy(natPeer.hash.data(), clientHash, 16);
            natPeer.hashKnown = true;
        }
        if (buddyHash && buddyIP != 0 && buddyPort != 0) {
            std::memcpy(natPeer.buddyID.data(), buddyHash, 16);
            natPeer.buddyEndpoint = Endpoint(Address::fromNetworkOrder(buddyIP), buddyPort);
            natPeer.buddyValid = true;
        }
        if (ip != 0 && udpPort != 0)
            natPeer.kadEndpoint = Endpoint(Address::fromHostOrder(ip), udpPort);
        if (theApp.isFirewalled() && !(sourceIPv6 && theApp.hasConfidentPublicIPv6())
            && !natt::NatRendezvous::keepLowIdSource(natPeer)) {
            kad::logKad(QStringLiteral("Kad: source result skipping FW source type %1 — we are firewalled")
                         .arg(sourceType));
            return;
        }
        // buddyIP is FT_SERVERIP, which travels in network order — unlike the source
        // IP above, which needs the htonl. Same split as MFC (srchybrid/DownloadQueue
        // .cpp:1519 swaps the source IP, :1560 passes the buddy IP straight through),
        // and isFiltered(uint32) wants network order (IPFilter.h).
        if (m_ipFilter && m_ipFilter->isFiltered(buddyIP)) {
            m_ipFilter->logLastHit(u"Kad source buddy");
            return;
        }
        // buddyIP 0: an IPv6-only record without a buddy
        if (buddyIP != 0 && m_clientList && m_clientList->isBannedClient(Address::fromNetworkOrder(buddyIP))) {
            kad::logKad(QStringLiteral("Kad: source result buddy IP %1 banned").arg(ipstr(buddyIP)));
            return;
        }
        // clientID=1: "We set the clientID to 1 as a Kad user only has 1 buddy" (MFC:1570)
        auto* client = new UpDownClient(tcpPort, 1, 0, 0, file);
        client->setSourceFrom(SourceFrom::Kademlia);
        client->setKadPort(udpPort);
        if (clientHash)
            client->setUserHash(clientHash);
        if (buddyHash)
            client->setBuddyID(buddyHash);
        client->setBuddyAddress(Address::fromNetworkOrder(buddyIP));
        client->setBuddyPort(buddyPort);
        // Not MFC (DownloadQueue.cpp:1571 sets no IP, its comment says it should): the NAT-T
        // paths need the source's own endpoint for the punch burst and to match its replies.
        // Connect address only, as for type 6: TCP still goes via the buddy callback,
        // unless an IPv6 dial reaches the source (tryToConnect).
        if (ip != 0)
            client->setConnectAddress(Address::fromHostOrder(ip));
        if (nattQuic)
            client->setSupportsNatTQuic(true);
        // bpv: a failed buddy callback asks the pointer for the current buddy (§5.6.1)
        if (result.pointerVersion == KAD_POINTER_VERSION && ip != 0)
            client->setKadPointerSource(ip);
        client->setConnectOptions(buddyCrypt, true, true);
        finalizeSource(client, [&] {
            return QStringLiteral("type %1, firewalled, buddy %2:%3")
                .arg(argStr(sourceType), Address::fromNetworkOrder(buddyIP).toString(), argStr(buddyPort));
        });
        break;
    }

    case 6: {
        // Direct UDP callback (MFC DownloadQueue.cpp:1584-1601)
        if ((buddyCrypt & 0x08) == 0) {
            kad::logKad(QStringLiteral("Kad: source result type 6 direct callback flag not set (crypt=0x%1)")
                         .arg(buddyCrypt, 2, 16, QLatin1Char('0')));
            return;
        }
        // Not MFC: kept while we are firewalled when the source speaks QUIC NAT-T (0x40 or TAG_NATT);
        // its UDP is open, so we dial it over QUIC (natt::DirectUdpNatPath).
        if (theApp.isFirewalled()) {
            natt::PeerInfo natPeer;
            if (clientHash) {
                std::memcpy(natPeer.hash.data(), clientHash, 16);
                natPeer.hashKnown = true;
            }
            if (ip != 0 && udpPort != 0)
                natPeer.kadEndpoint = Endpoint(Address::fromHostOrder(ip), udpPort);
            natPeer.directUdp = nattQuic;
            if (!natPeer.directUdp || !natt::NatRendezvous::keepLowIdSource(natPeer)) {
                kad::logKad(QStringLiteral("Kad: source result skipping type 6 — we are firewalled"));
                return;
            }
        }
        auto* client = new UpDownClient(tcpPort, 1, 0, 0, file);
        client->setSourceFrom(SourceFrom::Kademlia);
        client->setKadPort(udpPort);
        client->setConnectAddress(Address::fromHostOrder(ip));  // IP for UDP, not TCP (MFC:1596)
        if (clientHash)
            client->setUserHash(clientHash);
        if (nattQuic)
            client->setSupportsNatTQuic(true);
        // callback=true, or setConnectOptions ANDs bit 3 away again and this source is
        // left with no route at all — the check six lines up admitted it precisely
        // because that bit was set. MFC reaches the same place through the default
        // argument (srchybrid/DownloadQueue.cpp:1605). supportsDirectUDPCallback()
        // still needs the user hash and the Kad port set above, so all three are here.
        client->setConnectOptions(buddyCrypt, true, true);
        finalizeSource(client, [&] {
            return QStringLiteral("type 6, UDP callback via %1:%2").arg(Address::fromHostOrder(ip).toString(), argStr(udpPort));
        });
        break;
    }

    case 7: {
        // Not MFC: routes in tags (ipv6-spec §5.6). No usable route = drop, no I/O.
        // FT_SOURCEIP is identity only: no TCP dial; a buddy only via the bpv pointer.
        const Address v6 = sourceIPv6 ? Address::fromIPv6Bytes(sourceIPv6) : Address{};
        const bool ip6Usable = tcpPort != 0 && !v6.isNull() && isGoodIP(v6)
                            && theApp.hasConfidentPublicIPv6() && !isKadIPv6RouteFailed(v6);
        if (!ip6Usable) {
            // Local route first; bpv ends in a callback, useless while we are firewalled
            if (result.pointerVersion == KAD_POINTER_VERSION && tcpPort != 0 && ip != 0
                && clientHash && !theApp.isFirewalled()) {
                kad::PointerRoute::resolve(result);
                return;
            }
            kad::logKad(QStringLiteral("Kad: source result type 7 without a usable route, IP=%1")
                         .arg(ipstr(ed2kIP)));
            return;
        }
        if (m_clientList && m_clientList->isBannedClient(v6))
            return;
        auto* client = makeSourceClient(file, kNoIPv4SourceId, v6, tcpPort, SourceFrom::Kademlia);
        client->setKadPort(udpPort);
        if (clientHash) {
            client->setUserHash(clientHash);
            // Hello must present this hash (§5.6.2)
            client->setKadRouteHash(clientHash);
        }
        // callback=false: bit 3 must not turn this into a type-6 source
        client->setConnectOptions(buddyCrypt, true, false);
        finalizeSource(client, [&] {
            return QStringLiteral("type 7, IPv6 route [%1]:%2").arg(v6.toString(), argStr(tcpPort));
        });
        break;
    }

    default:
        kad::logKad(QStringLiteral("Kad: source result unknown source type %1").arg(sourceType));
        return;
    }
}

void DownloadQueue::noteKadIPv6RouteFailed(const Address& address)
{
    if (!address.isIPv6())
        return;
    const time_t now = std::time(nullptr);
    std::erase_if(m_failedKadIPv6, [now](const auto& kv) { return kv.second <= now; });
    m_failedKadIPv6[address.ipv6Bytes()] = now + kFailedKadIPv6Secs;
}

bool DownloadQueue::isKadIPv6RouteFailed(const Address& address)
{
    if (!address.isIPv6())
        return false;
    auto it = m_failedKadIPv6.find(address.ipv6Bytes());
    if (it == m_failedKadIPv6.end())
        return false;
    if (it->second <= std::time(nullptr)) {
        m_failedKadIPv6.erase(it);
        return false;
    }
    return true;
}

// ===========================================================================
// addKadNoteResult
// ===========================================================================

void DownloadQueue::addKadNoteResult(const uint8* fileHash, const uint8* publisherId,
                                     const QString& name, uint8 rating,
                                     const QString& comment)
{
    if (!fileHash || !publisherId || name.isEmpty())
        return;

    const QByteArray pub(reinterpret_cast<const char*>(publisherId), 16);
    const time_t now = time(nullptr);

    // A notes result may target an in-progress download or an already-completed file.
    if (PartFile* pf = fileByID(fileHash)) {
        pf->addKadNote(pub, name, comment, rating, now);
        pf->savePartFile();  // queued to the writer, notes in a burst share one write
        return;
    }

    if (m_knownFileList) {
        if (KnownFile* kf = m_knownFileList->findKnownFileByID(fileHash)) {
            kf->addKadNote(pub, name, comment, rating, now);
            m_knownFileList->markDirty();  // known.met with the next timed save, not per note
        }
    }
}

// ===========================================================================
// addDownloadFromED2KLink
// ===========================================================================

bool DownloadQueue::addDownloadFromED2KLink(const QString& link, const QString& tempDir,
                                             uint32 category, bool paused)
{
    auto parsed = parseED2KLink(link);
    if (!parsed) {
        logWarning(QStringLiteral("addDownloadFromED2KLink: failed to parse link"));
        return false;
    }

    auto* fileLink = std::get_if<ED2KFileLink>(&*parsed);
    if (!fileLink) {
        logWarning(QStringLiteral("addDownloadFromED2KLink: not a file link"));
        return false;
    }

    // meta hash = eNode torrent/Usenet row, never an eD2K download
    if (enodemeta::isMetaHash(fileLink->hash.data())) {
        logWarning(QStringLiteral("addDownloadFromED2KLink: refusing torrent/Usenet meta hash: %1")
                       .arg(fileLink->name));
        return false;
    }

    dropCandidate(fileLink->hash.data());
    // Check for duplicate
    if (isFileExisting(fileLink->hash.data(), /*logWarnings=*/true)) {
        // The download is already here, but the link may still carry sources and an
        // AICH hash we lack. MFC seeds an existing download the same way
        // (srchybrid/DownloadQueue.cpp:271-289).
        if (PartFile* existing = fileByID(fileLink->hash.data());
            existing && static_cast<uint64>(existing->fileSize()) == fileLink->size)
        {
            if (fileLink->hasValidAICHHash && !existing->fileIdentifier().hasAICHHash()) {
                existing->fileIdentifier().setAICHHash(fileLink->aichHash);
                existing->seedAICHRecoveryMasterHash();
            }
            addLinkSources(existing, fileLink->hostnameSources);
        }
        return false;
    }

    auto* partFile = new PartFile(category);
    partFile->setFileName(fileLink->name, true);
    partFile->setFileSize(fileLink->size);
    partFile->setFileHash(fileLink->hash.data());

    if (fileLink->hasValidAICHHash) {
        partFile->fileIdentifier().setAICHHash(fileLink->aichHash);
        partFile->seedAICHRecoveryMasterHash();
    }

    if (fileLink->hashset)
        partFile->fileIdentifier().loadMD4HashsetFromFile(*fileLink->hashset, true);

    if (!partFile->createPartFile(tempDir.isEmpty() ? defaultTempDir(category) : tempDir)) {
        logError(QStringLiteral("addDownloadFromED2KLink: failed to create part file for %1")
                     .arg(fileLink->name));
        delete partFile;
        return false;
    }

    addDownload(partFile, paused);
    // A p= hashset can prove the link's size wrong (part-aligned, hashset of a bigger file)
    partFile->checkSizeAgainstHashset();

    // After addDownload: the file must be queued before sources are attached.
    addLinkSources(partFile, fileLink->hostnameSources);
    return true;
}

// ===========================================================================
// seedFromSearchResult
// ===========================================================================

void DownloadQueue::seedFromSearchResult(PartFile* file, const SearchFile& result)
{
    if (!file)
        return;

    // The row and its children: a merged answer keeps its clients on the child
    std::vector<const SearchFile*> rows{&result};
    for (const SearchFile* child : result.listChildren())
        rows.push_back(child);

    // The names the file went by: what the fake-file check judges a download on
    QStringList names = result.seenNameList();
    for (const SearchFile* row : rows)
        names.push_back(row->fileName());
    file->addObservedNames(names);

    // AICH: one hash the answers agree on is as good as a link's (MFC PartFile.cpp:95-98).
    // Two different ones and none is taken: a wrong hash breaks recovery.
    if (!file->fileIdentifier().hasAICHHash()) {
        const AICHHash* agreed = nullptr;
        bool conflict = false;
        bool kadOnly = true;
        std::vector<Address> voters;
        for (const SearchFile* row : rows) {
            if (!row->fileIdentifier().hasAICHHash())
                continue;
            const AICHHash& hash = row->fileIdentifier().getAICHHash();
            if (!agreed)
                agreed = &hash;
            else if (*agreed != hash)
                conflict = true;
            if (!row->isKadResult() || row->isAICHVouchedDirectly())
                kadOnly = false;
            voters.insert(voters.end(), row->aichVoters().begin(), row->aichVoters().end());
        }
        if (agreed && !conflict) {
            if (kadOnly) {
                // Known only from Kad nodes: one lying node must not be able to plant a
                // root that then gets every honest source dropped. Its word counts as
                // a vote, and the sources' own votes decide.
                for (const Address& voter : voters)
                    file->voteAICHRoot(*agreed, voter);
            } else {
                file->fileIdentifier().setAICHHash(*agreed);
                file->seedAICHRecoveryMasterHash();
                file->savePartFile();  // the .part.met was written before the hash arrived
            }
        }
    }

    if (file->isStopped())
        return;

    // Sources: the client of an OP_GLOBSEARCHRES answer, and those of a peer's shared
    // list (MFC DownloadQueue.cpp:175-200). Vetted like any server source.
    std::vector<SearchFile::SClient> seen;
    for (const SearchFile* row : rows) {
        for (const SearchFile::SClient& client : row->clients()) {
            if (std::ranges::find(seen, client) != seen.end())
                continue;
            seen.push_back(client);
            addServerSourceClient(file, client.ip, client.port, /*obfuscated*/ false, 0,
                                  nullptr, false, client.serverIP, client.serverPort);
        }
    }
}

QString DownloadQueue::defaultTempDir(uint32 category)
{
    const QStringList tempDirs = thePrefs.tempDirs();
    return tempDirs.isEmpty()
        ? QDir(thePrefs.configDir()).filePath(QStringLiteral("Temp"))
        : tempDirForDest(tempDirs, thePrefs.incomingDirForCategory(int(category)));
}

// ===========================================================================
// addServerSourceResult
// ===========================================================================

void DownloadQueue::addServerSourceResult(const uint8* data, uint32 size, bool obfuscated)
{
    // TCP packet format: fileHash[16] + sourceCount[1] + per-source data.
    if (!data || size < 17)
        return;

    PartFile* file = fileByID(data);
    if (!file)
        return;

    // Sources from the connected server carry no server address of their own;
    // low-ID ones are reached via that server, so stamp its IP/port.
    uint32 srvIP = 0;
    uint16 srvPort = 0;
    if (m_serverConnect) {
        if (auto* srv = m_serverConnect->currentServer()) {
            srvIP = srv->ipAddress().toNetworkUint32();
            srvPort = srv->port();
        }
    }

    parseServerSourceBlock(file, data, size, /*offset=*/16, obfuscated, srvIP, srvPort);
}

void DownloadQueue::addUDPGlobalSources(const uint8* data, uint32 size, const Endpoint& from)
{
    // MFC: CUDPSocket::ProcessPacket() OP_GLOBFOUNDSOURCES — UDPSocket.cpp:268.
    // One datagram may pack several files' source blocks, each
    // [fileHash16][count][ source(6)... ], separated by the 2-byte marker
    // OP_EDONKEYPROT, OP_GLOBFOUNDSOURCES. UDP sources are never obfuscated.
    if (!data || size < 17)
        return;

    // Only an answer to a request of ours. The file hash is public, so without this
    // any host could hand us 255 sources per block for a file we download.
    const Server* asked = theApp.serverList
        ? theApp.serverList->findByIPUdp(from.address(), from.port(), true) : nullptr;
    if (!wasAskedForUdpSources(from.address())
        && !(asked && (wasAskedForUdpSources(asked->ipAddress())
                       || wasAskedForUdpSources(asked->ipv6Address())))) {
        logDebug([&]() -> QString { return QStringLiteral("DownloadQueue: unrequested OP_GlobFoundSources from %1 dropped")
                     .arg(from.toString()); });
        return;
    }

    // Attribute the sources to the server that actually answered. Fall back to
    // the sender's TCP port (UDP - 4) if it is not (yet) in our list.
    // The stamp is the ed2k (IPv4) form, used for LowID callbacks through the server;
    // an IPv6 sender yields 0 unless its list entry also knows the IPv4.
    uint32 srvIP = from.address().toNetworkUint32();
    uint16 srvPort = (from.port() >= 4) ? static_cast<uint16>(from.port() - 4) : from.port();
    if (theApp.serverList) {
        if (auto* srv = theApp.serverList->findByIPUdp(from.address(), from.port(), true)) {
            srvIP = srv->ipAddress().toNetworkUint32();
            srvPort = srv->port();
        }
    }

    uint32 offset = 0;
    while (offset + 17 <= size) {
        PartFile* file = fileByID(data + offset);  // null → sources skipped, offset still advances
        offset += 16;
        offset = parseServerSourceBlock(file, data, size, offset, /*obfuscated=*/false, srvIP, srvPort);

        // Continue only across the OP_EDONKEYPROT, OP_GLOBFOUNDSOURCES separator.
        if (offset + 2 > size)
            break;
        if (data[offset] != OP_EDONKEYPROT || data[offset + 1] != OP_GLOBFOUNDSOURCES)
            break;
        offset += 2;
    }
}

uint32 DownloadQueue::parseServerSourceBlock(PartFile* file, const uint8* data, uint32 size,
                                             uint32 offset, bool obfuscated,
                                             uint32 srvIP, uint16 srvPort)
{
    if (offset >= size)
        return size;

    const uint8 sourceCount = data[offset];
    ++offset;

    for (uint8 i = 0; i < sourceCount; ++i) {
        // Each source: userId[4] + port[2] = 6 bytes minimum.
        if (offset + 6 > size)
            return size;  // truncated — no further block is parseable

        uint32 userId = 0;
        uint16 port = 0;
        std::memcpy(&userId, data + offset, 4);
        std::memcpy(&port, data + offset + 4, 2);
        offset += 6;

        uint8 cryptFlags = 0;
        std::array<uint8, 16> userHash{};
        bool hasHash = false;

        if (obfuscated) {
            if (offset + 1 > size)
                return size;
            cryptFlags = data[offset];
            offset += 1;

            if ((cryptFlags & 0x80) != 0) {
                if (offset + 16 > size)
                    return size;
                std::memcpy(userHash.data(), data + offset, 16);
                offset += 16;
                hasHash = true;
            }
        }

        // IPv6 sentinel (S3a): ClientID 0xFFFFFFFF marks an inline IPv6 source; the 16
        // IPv6 bytes are the LAST field, after any obfuscation fields above. Consuming
        // them keeps the rest of the source list in sync — the mandatory counterpart to
        // advertising v6 capability at login.
        std::array<uint8, 16> ipv6{};
        bool hasIPv6 = false;
        if (userId == IPV6_SOURCE_SENTINEL) {
            if (offset + 16 > size)
                return size;  // truncated
            std::memcpy(ipv6.data(), data + offset, 16);
            offset += 16;
            hasIPv6 = true;
        }

        // file == null means the block is for a file we don't have — the offset
        // still advances (skipping the sources) so the next block is found.
        if (file) {
            if (hasIPv6)
                addServerSourceClientIPv6(file, ipv6.data(), port, obfuscated, cryptFlags,
                                          userHash.data(), hasHash);
            else
                addServerSourceClient(file, userId, port, obfuscated, cryptFlags,
                                      userHash.data(), hasHash, srvIP, srvPort);
        }
    }

    return offset;
}

void DownloadQueue::addServerSourceClient(PartFile* file, uint32 userId, uint16 port,
                                          bool obfuscated, uint8 cryptFlags,
                                          const uint8* userHash, bool hasHash,
                                          uint32 srvIP, uint16 srvPort)
{
    // Validate source. Mirror CPartFile::AddSources / CanAddSource
    // (MFC PartFile.cpp:2478-2503). Server sources are built without a
    // userAddress, so checkAndAddSource's ipfilter is skipped and it has no
    // ban check — do both here, plus the firewalled-LowID drop (kept out of
    // checkAndAddSource because Kad buddy sources use clientID=1 as a LowID
    // marker). userId is ED2K/network order, and a low ID stays low in either
    // byte order, so the raw value tests correctly.

    // Two firewalled clients cannot connect directly, so a low-ID source is dead weight
    // unless a NAT rendezvous on this server can introduce us (net/natt).
    if (isLowID(userId) && theApp.isFirewalled()
        && !keepFirewalledLowId(userId, srvIP, srvPort, hasHash ? userHash : nullptr))
        return;

    if (!isLowID(userId)) {
        if (!isGoodIP(userId))
            return;
        if (m_ipFilter && m_ipFilter->isFiltered(userId)) {
            m_ipFilter->logLastHit(u"server source");
            return;
        }
        if (m_clientList &&
            m_clientList->isBannedClient(Address::fromNetworkOrder(userId)))
            return;
    }

    if (file->sourceCount() >= static_cast<int>(file->maxSources()))
        return;

    auto* client = makeSourceClient(file, userId, Address(), port,
                                    SourceFrom::Server, srvIP, srvPort);

    if (obfuscated)
        client->setConnectOptions(cryptFlags, true, false);

    if (hasHash)
        client->setUserHash(userHash);

    addSourceAndConnect(file, client);
}

void DownloadQueue::addServerSourceClientIPv6(PartFile* file, const uint8* ipv6, uint16 port,
                                              bool obfuscated, uint8 cryptFlags,
                                              const uint8* userHash, bool hasHash)
{
    const Address v6 = Address::fromIPv6Bytes(ipv6);

    // Same vetting the IPv4 twin does above. The IP filter itself runs downstream in
    // checkAndAddSource — makeSourceClient points userAddress at the IPv6 for a source
    // with no usable IPv4 — but isGoodIP and the ban list have no such coverage.
    if (!isGoodIP(v6))
        return;
    if (m_clientList && m_clientList->isBannedClient(v6))
        return;

    // Unlike an IPv4 LowID source, an IPv6 source is NOT dropped when we are
    // IPv4-firewalled: it is directly reachable over IPv6 regardless of our ED2K ID.
    if (file->sourceCount() >= static_cast<int>(file->maxSources()))
        return;

    auto* client = makeSourceClient(file, kNoIPv4SourceId, v6, port, SourceFrom::Server);

    if (obfuscated)
        client->setConnectOptions(cryptFlags, true, false);
    if (hasHash)
        client->setUserHash(userHash);

    addSourceAndConnect(file, client);
}

UpDownClient* DownloadQueue::makeSourceClient(PartFile* file, uint32 ed2kUserId,
                                              const Address& v6, uint16 port,
                                              SourceFrom from, uint32 srvIP, uint16 srvPort)
{
    auto* client = new UpDownClient(port, ed2kUserId, srvIP, srvPort, file, true);
    client->setSourceFrom(from);

    if (!v6.isNull()) {
        client->setUserIPv6(v6);
        client->setOpenIPv6(true);

        // With no usable IPv4 the ID is only a LowID marker, so point userAddress and
        // connectAddress at the IPv6 — tryToConnect() then dials it directly.
        if (ed2kUserId == kNoIPv4SourceId)
            client->setUserAddress(v6);
    }

    return client;
}

// ===========================================================================
// eD2K link sources
// ===========================================================================

void DownloadQueue::addLinkSources(PartFile* file, const std::vector<ED2KLinkSource>& sources)
{
    if (!file || sources.empty())
        return;

    // Re-look the file up by hash after an async resolve: the download may be gone by
    // then. MFC does the same in its hostname-source callback (DownloadQueue.cpp:1477).
    std::array<uint8, 16> fileHash{};
    md4cpy(fileHash.data(), file->fileHash());

    int dnsBudget = kMaxLinkDnsSources;
    int skippedForDns = 0;

    for (const auto& src : sources) {
        // Before the cap: a web seed is remembered even when the file is full
        if (!src.url.isEmpty()) {
            addLinkUrlSource(file, src);
            continue;
        }
        if (file->sourceCount() >= static_cast<int>(file->maxSources()))
            break;
        if (src.port == 0)
            continue;

        if (!src.address.isNull()) {
            addLinkPeerSource(file,
                              src.address.isIPv4() ? src.address : Address(),
                              src.address.isIPv6() ? src.address : Address(),
                              src.port);
            continue;
        }

        if (dnsBudget <= 0) {
            ++skippedForDns;
            continue;
        }
        --dnsBudget;

        if (!m_hostResolver)
            m_hostResolver = new HostResolver(this);

        const uint16 port = src.port;
        const QString host = src.hostname;
        m_hostResolver->resolve(host, HostResolver::Preference::Any, this,
            [this, fileHash, host, port](const HostResolver::Result& result) {
                if (!result.ok()) {
                    logDebug([&]() -> QString { return QStringLiteral("Link source %1: %2").arg(host, result.errorString); });
                    return;
                }
                PartFile* target = fileByID(fileHash.data());
                if (!target)
                    return;
                // One client per host, carrying whichever families resolved.
                addLinkPeerSource(target, result.firstIPv4(), result.firstIPv6(), port);
            });
    }

    if (skippedForDns > 0) {
        logInfo(QStringLiteral("eD2K link: ignored %1 hostname source(s) beyond the "
                               "per-link lookup limit of %2")
                    .arg(skippedForDns).arg(kMaxLinkDnsSources));
    }
}

void DownloadQueue::addLinkPeerSource(PartFile* file, const Address& v4, const Address& v6,
                                      uint16 port)
{
    if (!file || port == 0)
        return;

    // A link is untrusted input, so vet each family independently and keep whichever
    // survives — same rule as ExtSX (PartFile::addClientSources).
    const Address usableV4 = vetPeerAddress(v4);
    const Address usableV6 = vetPeerAddress(v6);

    if (usableV4.isNull() && usableV6.isNull())
        return;

    const uint32 userId = usableV4.isNull() ? kNoIPv4SourceId : usableV4.toNetworkUint32();
    addVettedSource(file, userId, usableV6, port, SourceFrom::Link);
}

Address DownloadQueue::vetPeerAddress(const Address& addr) const
{
    // Body lives in net/PeerVetting.h so the upload queue store runs the same rules
    // against its own untrusted on-disk records. Our injected members are passed in
    // rather than the theApp globals so the unit tests keep their isolation.
    return eMule::vetPeerAddress(addr, m_ipFilter, m_clientList);
}

bool DownloadQueue::addVettedSource(PartFile* file, uint32 ed2kUserId, const Address& v6,
                                    uint16 port, SourceFrom from, const SourceHints& hints)
{
    if (!file || port == 0)
        return false;

    // Two firewalled IPv4 peers connect only through a NAT rendezvous, but an IPv6
    // peer is dialable whatever our ED2K ID is, so only drop when IPv4 is all we have.
    if (v6.isNull() && theApp.isFirewalled() && isLowID(ed2kUserId)
        && !keepFirewalledLowId(ed2kUserId, hints.serverIP, hints.serverPort, hints.userHash))
        return false;

    if (file->sourceCount() >= static_cast<int>(file->maxSources()))
        return false;

    auto* client = makeSourceClient(file, ed2kUserId, v6, port, from,
                                    hints.serverIP, hints.serverPort);

    if (hints.userHash)
        client->setUserHash(hints.userHash);
    if (hints.connectOptions != 0)
        client->setConnectOptions(hints.connectOptions, true, true);
    if (hints.kadPort != 0)
        client->setKadPort(hints.kadPort);
    if (hints.udpPort != 0)
        client->setUDPPort(hints.udpPort);

    return addSourceAndConnect(file, client);
}

void DownloadQueue::addLinkUrlSource(PartFile* file, const ED2KLinkSource& source)
{
    if (!file || source.url.isEmpty())
        return;

    // A literal host is vetted here; a hostname is resolved by URLClient itself.
    if (!source.address.isNull()) {
        if (!isGoodIP(source.address))
            return;
        if (m_ipFilter && m_ipFilter->isFiltered(source.address)) {
            m_ipFilter->logLastHit(u"URL source");
            return;
        }
        if (m_clientList && m_clientList->isBannedClient(source.address))
            return;
    }

    auto* client = new URLClient();
    if (!client->setUrl(source.url, source.address)) {
        delete client;
        return;
    }

    // Remembered even when the file takes no more sources: process() retries it later
    const QString& seed = client->originUrl();
    if (file->addWebSeed(seed))
        file->savePartFile();

    // One client per web seed: the link added twice, or the restore tick
    const bool known = std::ranges::any_of(file->srcList(), [&seed](const UpDownClient* src) {
        const auto* url = dynamic_cast<const URLClient*>(src);
        return url && url->originUrl() == seed;
    });
    if (known || file->sourceCount() >= static_cast<int>(file->maxSources())) {
        delete client;
        return;
    }
    client->setRequestFile(file);
    client->setSourceFrom(SourceFrom::Link);

    if (addSourceAndConnect(file, client))
        file->updatePartsInfo();   // MFC PartFile.cpp:2555
}

bool DownloadQueue::addUserSource(PartFile* file, const QString& host, uint16 port, QString* why)
{
    const auto refuse = [why](const QString& text) {
        if (why)
            *why = text;
        return false;
    };
    const QString typed = host.trimmed();
    const Address addr = Address::fromString(typed);
    if (!file)
        return refuse(QStringLiteral("The download is gone"));
    if (addr.isNull())
        return refuse(QStringLiteral("%1 is not an IP address").arg(typed));
    if (port == 0)
        return refuse(QStringLiteral("No port given for %1").arg(typed));
    // the vetting below in parts, so the user learns which rule it was
    if (!isGoodIP(addr, /*forceCheck*/ true))
        return refuse(QStringLiteral("%1 is not a usable peer address").arg(typed));
    if (!isGoodIP(addr))
        return refuse(QStringLiteral("%1 is a LAN address and \"Filter server and client LAN IPs\" "
                                     "is on (Options > Extended)").arg(typed));
    if (m_ipFilter && m_ipFilter->isFiltered(addr)) {
        const QString rule = m_ipFilter->lastHitDescription().trimmed();
        return refuse(rule.isEmpty() || rule == QStringLiteral("Not available")
                          ? QStringLiteral("%1 is blocked by the IP filter").arg(typed)
                          : QStringLiteral("%1 is blocked by the IP filter (%2)").arg(typed, rule));
    }
    if (m_clientList && m_clientList->isBannedClient(addr))
        return refuse(QStringLiteral("%1 is banned").arg(typed));
    if (vetPeerAddress(addr).isNull())
        return refuse(QStringLiteral("%1 is not a usable peer address").arg(typed));

    const int before = file->sourceCount();
    addLinkPeerSource(file, addr.isIPv4() ? addr : Address{}, addr.isIPv6() ? addr : Address{}, port);
    if (file->sourceCount() > before)
        return true;
    return refuse(QStringLiteral("%1 was not added: it is a source already, the download is at its "
                                 "source limit, or the peer was unreachable a short while ago")
                      .arg(addr.isIPv6() ? QStringLiteral("[%1]:%2").arg(typed).arg(port)
                                         : QStringLiteral("%1:%2").arg(typed).arg(port)));
}

bool DownloadQueue::addUserUrlSource(PartFile* file, const QString& urlText)
{
    const QUrl url(urlText.trimmed());
    const QString scheme = url.scheme().toLower();
    // URLClient only speaks HTTP
    if (!file || !url.isValid() || url.host().isEmpty()
        || (scheme != QStringLiteral("http") && scheme != QStringLiteral("https")))
        return false;

    ED2KLinkSource source;
    source.hostname = url.host();
    source.port = static_cast<uint16>(url.port(scheme == QStringLiteral("https") ? 443 : 80));
    source.address = Address::fromString(source.hostname);
    source.url = url.toString(QUrl::FullyEncoded);

    const int before = file->sourceCount();
    addLinkUrlSource(file, source);
    return file->sourceCount() > before;
}

// ===========================================================================
// Queue operations
// ===========================================================================

bool DownloadQueue::startNextFile(int category)
{
    PartFile* bestFile = nullptr;

    for (auto* file : m_items) {
        if (!file->isPaused() && !file->isStopped())
            continue;

        // Tab 0 with no view filter stands for every category (MFC StartNextFile,
        // srchybrid/DownloadQueue.cpp:228-262)
        const bool anyOnAllTab = category == 0 && thePrefs.category(0).filter == 0;
        if (category >= 0 && file->category() != static_cast<uint32>(category) && !anyOnAllTab)
            continue;

        if (!bestFile || PartFile::rightFileHasHigherPrio(bestFile, file))
            bestFile = file;
    }

    if (!bestFile)
        return false;

    bestFile->resumeFile();
    logInfo(QStringLiteral("Started next file: %1").arg(bestFile->fileName()));
    return true;
}

uint64 DownloadQueue::ratioLimitedDownload(uint64 maxDownBytes, uint64 maxUpBytes)
{
    // MFC srchybrid/Preferences.cpp:693-714 ("don't be a Lam3r"), tiers changed
    return SpeedRules::ratioLimitedDownloadBytes(maxDownBytes, maxUpBytes);
}

uint64 DownloadQueue::ratioUploadBytes()
{
    return ratioUploadBytes(thePrefs);
}

uint64 DownloadQueue::ratioUploadBytes(const Preferences& prefs)
{
    if (prefs.isDynUpEnabled() && theApp.uploadQueue
        && theApp.uploadQueue->waitingUserCount() > 0 && theApp.uploadQueue->datarate() > 0)
        return theApp.uploadQueue->datarate();
    // The limit, else the line capacity; the recent average when far off it
    const uint32 lineKB = prefs.uploadLineKB();
    const uint64 capBytes = lineKB == UNLIMITED ? 0 : uint64{lineKB} * 1024;
    const UploadQueue* uq = theApp.uploadQueue;
    const uint64 avgBytes = uq ? uq->recentAverageDatarate() : 0;
    const bool demand = uq && uq->waitingUserCount() > 0 && uq->hasActiveUploads();
    // BitTorrent/hoster hold the rest of the line: a low avg is judged by eMule's share.
    // thePrefs: the budget is runtime only
    const uint32 budgetKB = thePrefs.ed2kUploadBudget();
    const uint64 shareBytes = budgetKB == UNLIMITED ? capBytes : std::min(capBytes, uint64{budgetKB} * 1024);
    const uint64 base = ratioBase(capBytes, avgBytes, demand, shareBytes);
    // avg still above a limit just lowered: the limit counts
    return prefs.maxUploadLimit() != UNLIMITED ? std::min(base, capBytes) : base;
}

uint64 DownloadQueue::ratioBase(uint64 capBytes, uint64 avgBytes, bool demand, uint64 shareBytes)
{
    if (avgBytes == 0)
        return capBytes;   // no measurement yet
    // Low upload without anybody waiting is no lack of sharing
    if (capBytes == 0)
        return demand ? avgBytes : 0;   // capacity unknown
    if (avgBytes * 2 > capBytes * 3)
        return avgBytes;
    return avgBytes * 2 < shareBytes && demand ? avgBytes : capBytes;
}

void DownloadQueue::sortByPriority()
{
    std::ranges::sort(m_items, [](const PartFile* a, const PartFile* b) {
        // rightFileHasHigherPrio(a, b) returns true when b has higher prio.
        // We want higher-prio files first, so swap the arguments.
        return PartFile::rightFileHasHigherPrio(b, a);
    });
    m_visibleDirty = true;
}

/// How often the volume is re-measured. MFC uses DISKSPACERECHECKTIME (15 min,
/// srchybrid/Opcodes.h:126); here it is a minute, because the port has no
/// pre-write refusal to catch what happens in between — a failed write calls
/// checkDiskspace() directly rather than waiting for this.
static constexpr qint64 kDiskCheckIntervalMs = 60 * 1000;
/// The same after a download was added.
static constexpr qint64 kDiskCheckAddedMs = 1000;

void DownloadQueue::checkDiskspaceTimed()
{
    if (m_diskCheckClock.isValid()
        && m_diskCheckClock.elapsed() < (m_diskCheckPending ? kDiskCheckAddedMs : kDiskCheckIntervalMs))
        return;
    m_diskCheckClock.start();
    checkDiskspace();
}

void DownloadQueue::checkStorage()
{
    if (m_storage.isLooking())
        return;
    const QStringList dirs = finishedDirs();
    QSet<QString> entries;
    for (const auto* file : m_items)
        for (const QString& s : file->storageNeeds(dirs))
            entries.insert(s);
    m_storage.look(entries);
}

void DownloadQueue::checkDiskspace()
{
    m_diskCheckPending = false;
    // Switched off: nothing may stay parked for a floor that no longer applies.
    if (!thePrefs.checkDiskspace()) {
        int resumed = 0;
        for (auto* file : m_items) {
            if (file && file->isInsufficient()) {
                file->resumeFile(/*quiet*/ true);
                ++resumed;
            }
        }
        if (resumed > 0)
            logInfo(QStringLiteral("Downloads resumed: disk space check off, %1 file(s)").arg(resumed));
        m_diskStalled.clear();
        return;
    }

    // One measurement per volume and pass
    QHash<QString, QString> dirOf;   // volume → a temp dir on it
    QSet<QString> seenDirs;
    for (auto* file : m_items) {
        if (!file || !diskCheckApplies(file) || seenDirs.contains(file->tmpPath()))
            continue;
        seenDirs.insert(file->tmpPath());
        dirOf.tryInsert(volumeKey(file->tmpPath()), file->tmpPath());
    }
    if (!m_freeSpaceProbe) {
        // On a worker: a sleeping or hung disk took seconds here. Each volume is swept
        // when its own answer is in.
        for (auto it = dirOf.cbegin(); it != dirOf.cend(); ++it)
            measureVolume(it.key(), it.value(), /*sweep*/ true);
        return;
    }
    QSet<QString> measured;
    for (auto it = dirOf.cbegin(); it != dirOf.cend(); ++it) {
        static_cast<void>(probeFreeSpace(it.value(), /*fresh*/ true));
        measured.insert(it.key());
    }
    sweepDiskspace(measured);
}

void DownloadQueue::sweepDiskspace(const QSet<QString>& measured)
{
    if (!thePrefs.checkDiskspace())
        return;   // switched off while it was measured
    const uint64 floor = thePrefs.minFreeDiskSpace();

    // Free bytes of each volume, and what its parked files still need.
    struct Volume {
        std::optional<uint64> free;
        uint64 parkedNeed = 0;
    };
    QHash<QString, Volume> volumes;
    for (const QString& key : measured)
        volumes.insert(key, Volume{m_volumeFree.value(key).free, 0});
    // few temp dirs, many files
    QHash<QString, QString> keys;
    const auto keyOf = [&](const QString& dir) {
        auto it = keys.constFind(dir);
        if (it == keys.constEnd())
            it = keys.insert(dir, volumeKey(dir));
        return *it;
    };
    for (auto* file : m_items) {
        if (!file || !file->isInsufficient() || !diskCheckApplies(file))
            continue;
        if (const auto it = volumes.find(keyOf(file->tmpPath())); it != volumes.end())
            it->parkedNeed += file->neededSpace();
    }

    // One line per pass, not one per file: a big queue logged thousands (SomeSupport/eMule#11)
    QSet<QString> shortVolumes;
    int paused = 0;
    int resumed = 0;
    QString shortLine;
    for (auto* file : m_items) {
        if (!file || !diskCheckApplies(file))
            continue;
        const QString key = keyOf(file->tmpPath());
        const auto volIt = volumes.constFind(key);
        if (volIt == volumes.constEnd())
            continue;
        const Volume& vol = *volIt;

        // Unknown is not full. Unlike the Usenet queue, which waits and can afford
        // to be wrong in the safe direction, pausing eD2K downloads because a path
        // could not be read would strand a whole session over a transient answer.
        if (!vol.free.has_value())
            continue;
        const uint64 free = *vol.free;
        const uint64 need = file->neededSpace();

        if (!file->isInsufficient()) {
            // Without a floor only a file that cannot fit any more is stopped
            // (srchybrid/DownloadQueue.cpp:1001-1006).
            const bool isShort = need > 0 && (floor > 0 ? free < floor : free < need);
            if (isShort) {
                shortVolumes.insert(key);
                // Deliberated, not done: pause only files receiving data, since sourceless
                // ones use no space but each pause still rewrites their .part.met (eMule#11)
                // Idempotent: pauseFile() saves the .met, and a sweep that re-paused
                // would rewrite every one of them on each pass.
                if (!file->isPaused() && !file->isStopped()) {
                    file->pauseFile(/*insufficient*/ true, /*quiet*/ true);
                    ++paused;
                    if (shortLine.isEmpty())
                        shortLine = QStringLiteral("%1 has %2 free, %3 required")
                                        .arg(file->tmpPath(), formatByteSize(qint64(free)),
                                             formatByteSize(qint64(floor > 0 ? floor : need)));
                }
            }
            continue;
        }

        // Back only with room to work in: resumed at the floor itself, the next
        // block written would park it again.
        const uint64 wanted = floor > 0 ? floor + std::min(vol.parkedNeed, kDiskResumeHeadroom) : need;
        if (free >= wanted) {
            file->resumeFile(/*quiet*/ true);   // only files this paused: a user's pause has m_paused set
            ++resumed;
        } else {
            shortVolumes.insert(key);
        }
    }

    if (paused > 0 && !m_diskStalled.contains(shortVolumes))
        logWarning(QStringLiteral("Downloads paused for disk space: %1 file(s), %2")
                       .arg(paused).arg(shortLine));
    if (resumed > 0)
        logInfo(QStringLiteral("Downloads resumed: %1 file(s) have disk space again").arg(resumed));
    m_diskStalled.subtract(measured);
    m_diskStalled.unite(shortVolumes);
}

bool DownloadQueue::reserveForWrite(const PartFile* file, uint64 bytes)
{
    if (!file || !thePrefs.checkDiskspace())
        return true;
    const std::optional<uint64> free = probeFreeSpace(file->tmpPath(), /*fresh*/ false);
    if (!free.has_value())
        return true;
    if (*free < thePrefs.minFreeDiskSpace() + bytes)
        return false;
    // Charged at once: the next file to flush must not count the same bytes as free.
    m_volumeFree[volumeKey(file->tmpPath())].free = *free - bytes;
    return true;
}

void DownloadQueue::setFreeSpaceProbe(FreeSpaceProbe probe)
{
    m_freeSpaceProbe = std::move(probe);
    m_volumeFree.clear();
}

void DownloadQueue::sendLocalSrcRequest(PartFile* file)
{
    if (file && std::ranges::find(m_localServerReqQueue, file) == m_localServerReqQueue.end())
        m_localServerReqQueue.push_back(file);
}

void DownloadQueue::removeLocalServerRequest(PartFile* file)
{
    if (std::erase(m_localServerReqQueue, file) > 0)
        file->setLocalSrcReqQueued(false);
}

void DownloadQueue::resetLocalServerRequests()
{
    m_nextTcpSrcReq = 0;
    m_localServerReqQueue.clear();

    for (auto* file : m_items) {
        // MFC resumes the file here, which for a running one only zeroes the timer.
        const PartFileStatus status = file->status();
        if (status == PartFileStatus::Ready || status == PartFileStatus::Empty)
            file->setLastSearchTimeServer(0);
        file->setLocalSrcReqQueued(false);
    }
}

void DownloadQueue::process()
{
    if (m_prioritySortPending) {
        m_prioritySortPending = false;
        sortByPriority();
    }

    processLocalRequests();
    if (m_storage.due())
        checkStorage();

    // MFC CDownloadQueue::OnConnectionState: the active-time clock follows the network
    if (const bool connected = theApp.isConnected(); connected != m_wasConnected) {
        m_wasConnected = connected;
        for (auto* file : m_items) {
            if (file->status() == PartFileStatus::Ready || file->status() == PartFileStatus::Empty)
                file->setActive(connected);
        }
    }

    const uint64 curTick = getTickCount();

    // Prune samples older than 10 seconds
    while (!m_averageDRList.empty() &&
           (curTick - m_averageDRList.front().timestamp) > 10000) {
        m_averageDRList.pop_front();
    }

    // Shown rate over the last 2 s only: per-file rates are already averaged (3 s per
    // source), so the 10 s list (kept for datarateOver) would add 10 s of lag on top.
    m_datarate = m_averageDRList.size() > 1 ? datarateOver(2000) : 0;

    m_udCounter = (m_udCounter + 1) % 10;
    uint32 curTickRate = 0;

    // MFC CDownloadQueue::Process() lines 348-357: compute proportional
    // download speed percentage (50-200) based on how close we are to the limit.
    uint32 downspeed = 0;
    // maxDownloadForEd2k(), not maxDownload(): when the Usenet engine is also
    // downloading it holds a share of the same line, and aiming both engines at
    // the full ceiling lands the combined rate at roughly double the cap. With no
    // split active this returns the raw ceiling, so nothing changes for a user
    // who never enables Usenet.
    //
    // On top of that the upload decides how much may come down (MFC
    // CPreferences::GetMaxDownloadInBytesPerSec(true)): the measured rate while USS is
    // steering it and somebody is waiting, else the configured limit.
    const uint64 maxUpBytes = ratioUploadBytes();
    const uint64 maxDownBytes = ratioLimitedDownload(
        static_cast<uint64>(thePrefs.maxDownloadForEd2k()) * 1024, maxUpBytes);
    if (maxDownBytes > 0 && m_datarate > 1500) {
        downspeed = static_cast<uint32>(maxDownBytes * 100 / (m_datarate + 1));
        if (downspeed < 50)
            downspeed = 50;
        else if (downspeed > 200)
            downspeed = 200;
    }

    // The one search a second goes to the file that needs sources most, not to
    // whichever comes first in the list.
    m_kadSearchTurn = doKademliaFileRequest() ? pickKadSearchFile(curTick) : nullptr;

    // Every 8 minutes each idle multi-file source is offered its best file
    // (MFC DownloadQueue.cpp:415-418).
    if (theApp.clientList && (m_lastA4AFTime == 0 || curTick >= m_lastA4AFTime + MIN2MS(8))) {
        theApp.clientList->processA4AFClients();
        m_lastA4AFTime = curTick;
    }

    for (auto* file : m_items) {
        if (file->status() != PartFileStatus::Ready &&
            file->status() != PartFileStatus::Empty) {
            file->stopPausedFile();
            continue;
        }

        const uint32 rate = file->process(downspeed, m_udCounter);
        curTickRate += rate;

        // Check for completion
        if (file->status() == PartFileStatus::Complete)
            emit fileCompleted(file);
    }

    // Add this tick's rate to the averaging window
    m_averageDRList.push_back({curTickRate, curTick});

    // UDP file re-asks. MFC has no queue-wide re-ask window here: CDownloadQueue::Process()
    // stamps only the two *server* UDP timers (DownloadQueue.cpp:397-410). The file re-ask
    // clock is per (client, file) — SetLastAskedTime() writes m_fileReaskTimes[m_reqfile]
    // (UpdownClient.h:285) and GetTimeUntilReask() measures FILEREASKTIME from it
    // (DownloadClient.cpp:1882). One shared stamp measured process uptime instead: starting
    // from 0 against a boot-relative getTickCount() it never fired below 29 minutes of
    // uptime, fired on the very first tick above it, and then re-asked every source of every
    // file in one synchronized burst.
    //
    // Once per second, matching MFC's Process() cadence — this runs at 10 Hz.
    if (m_udCounter == 0) {
        for (auto* file : m_items) {
            if (file->status() != PartFileStatus::Ready &&
                file->status() != PartFileStatus::Empty)
                continue;
            for (auto* src : file->srcList()) {
                // The download-side natural send point for a queued OP_CHANGE_CLIENT_IP.
                src->flushPendingIPChange();

                // No isSourceRequestAllowed() gate here: udpReaskForDownload() owns that
                // decision and *returns* when a source request is allowed, because then a
                // TCP connection is preferable — MFC DownloadClient.cpp:1352. Requiring it
                // to be true before calling inverted the test, so direct-reachable sources
                // hit that early return every time and never got an OP_REASKFILEPING.
                if (!src->supportsUDP())
                    continue;

                // MFC PartFile.cpp:2337-2339. A UDP re-ask only for a source sitting on the
                // peer's queue, only inside the last two minutes before its TCP re-ask falls
                // due (and not in the final second), and only when we have not just tried to
                // dial it. "Allow up to 1 min for UDP to respond. If we are within one min
                // of TCP re-ask, do not try."
                //
                // The window is deliberately disjoint from the TCP branch in
                // PartFile::process(), which fires at timeUntilReask() == 0. Sharing that
                // one instant — which this used to do — means the same second sends a
                // re-ask datagram and then charges it as failed at the head of
                // askForDownload(). That drives m_failedUDPPackets past the 30 % abort and
                // silently disables UDP re-asks for the peer for good.
                // Offline: no re-ask at all (MFC's theApp.IsConnected() on the same line).
                if (src->downloadState() != DownloadState::OnQueue || !theApp.isConnected())
                    continue;
                const uint32 untilReask = src->timeUntilReask(file);
                if (untilReask < MIN2MS(2) && untilReask > SEC2MS(1)
                    && curTick >= src->lastTriedToConnect() + MIN2MS(20))
                {
                    src->udpReaskForDownload();
                }
            }
        }
    }

    // Server-based source queries via UDP — port of the SendNextUDPPacket
    // trigger in CDownloadQueue::Process(). m_lastUdpSearchTime is stamped only
    // by stopUDPRequests(), so once a pass starts this fires every tick until the
    // whole server list has been walked once, then idles for UDPSERVERREASKTIME.
    if (m_serverConnect && m_serverConnect->isConnected() && theApp.serverList &&
        (m_lastUdpSearchTime == 0 || curTick >= m_lastUdpSearchTime + UDPSERVERREASKTIME))
    {
        sendNextUDPPacket();
    }
}

// ===========================================================================
// Global UDP source acquisition — port of CDownloadQueue::SendNextUDPPacket()
// ===========================================================================

namespace {
constexpr uint32 kMaxRequestsPerServer        = 35;   // MAX_REQUESTS_PER_SERVER
constexpr uint64 kUdpSourceAnswerWindowMs    = 2 * 60 * 1000;   // answers to a request count this long
constexpr uint32 kMaxUdpPacketData            = 510;  // MAX_UDP_PACKET_DATA
constexpr uint32 kBytesPerFileG1              = 16;   // BYTES_PER_FILE_G1
constexpr uint32 kBytesPerFileG2              = 20;   // BYTES_PER_FILE_G2
constexpr uint32 kAdditionalBytesPerLargeFile = 8;    // ADDITIONAL_BYTES_PER_LARGEFILE
} // namespace

// Walk the server list ONCE per pass, batching several files' hashes into one
// OP_GLOBGETSOURCES(2) datagram per server. Sends at most one datagram per call;
// called every tick from process() until the whole list has been covered, then
// stopUDPRequests() stamps m_lastUdpSearchTime and the pass idles. Non-wrapping
// getSuccServer() is what makes a pass terminate (unlike the old nextStatServer()).
bool DownloadQueue::sendNextUDPPacket()
{
    // Sources returned by global getsources carry no user hash, so they are
    // unusable when the crypt layer is required — don't bother asking (MFC).
    if (m_items.empty() || !m_serverConnect || !m_serverConnect->isConnected()
        || thePrefs.cryptLayerRequired())
        return false;

    ServerList* sl = theApp.serverList;
    if (!sl)
        return false;

    // The connected server is already queried over TCP — skip it over UDP.
    const Server* copy = m_serverConnect->currentServer();
    const Server* connected = copy ? sl->findById(copy->serverId()) : nullptr;

    // True while `s` is still a live entry (a server may be reaped between ticks).
    auto stillListed = [&](const Server* s) -> bool {
        if (!s)
            return false;
        for (const auto& up : sl->servers())
            if (up.get() == s)
                return true;
        return false;
    };

    // Advance to the next queryable server, skipping the connected + dead ones;
    // returns false (and ends the pass) once getSuccServer() runs off the tail.
    auto nextServer = [&]() -> bool {
        m_requestsSentToServer = 0;
        do {
            m_curUdpServer = sl->getSuccServer(m_curUdpServer);
            if (!m_curUdpServer) {
                stopUDPRequests();
                return false;
            }
        } while (m_curUdpServer == connected
                 || m_curUdpServer->isDeadFor(thePrefs.deadServerRetries()));
        return true;
    };

    // The next download after the m_lastUdpFile cursor (or the head when the
    // cursor is null / no longer present). Sets outTail when the cursor was the
    // last item, signalling "this server's files are exhausted, switch server".
    auto stepFile = [&](bool& outTail) -> PartFile* {
        outTail = false;
        if (m_items.empty())
            return nullptr;
        if (m_lastUdpFile == nullptr)
            return m_items.front();
        auto it = std::find(m_items.begin(), m_items.end(), m_lastUdpFile);
        if (it == m_items.end())
            return m_items.front();
        if (++it == m_items.end()) {
            outTail = true;
            return nullptr;
        }
        return *it;
    };

    if (m_curUdpServer && !stillListed(m_curUdpServer))
        m_curUdpServer = nullptr;
    if (!m_curUdpServer && !nextServer())
        return false;

    bool ext2 = (m_curUdpServer->udpFlags() & SrvUdpFlag::ExtGetSources2) != 0;
    bool serverLarge = m_curUdpServer->supportsLargeFilesUDP();

    bool sent = false;
    SafeMemFile data;
    uint32 nFiles = 0;
    uint32 nLarge = 0;

    while (!isMaxFilesPerUDPServerPacketReached(nFiles, nLarge) && !sent) {
        PartFile* nextfile = nullptr;
        while (!sent &&
               !(nextfile && (nextfile->status() == PartFileStatus::Ready ||
                              nextfile->status() == PartFileStatus::Empty)))
        {
            bool tail = false;
            PartFile* cand = stepFile(tail);
            if (tail) {
                // Finished this server's files — flush any pending batch to it,
                // then move on to the next server (from its head).
                if (data.length() > 0) {
                    // Packet(SafeMemFile&) consumes the buffer via takeBuffer(),
                    // leaving `data` empty; on success `sent` is set and we break
                    // out below, so `data` is never written again this call.
                    if (sendGlobGetSourcesUDPPacket(data, ext2, nFiles, nLarge))
                        sent = true;
                    nFiles = 0;
                    nLarge = 0;
                }
                if (!nextServer())
                    return false;
                ++m_searchedServers;
                if (sent) {
                    m_lastUdpFile = nullptr;
                    break;
                }
                ext2 = (m_curUdpServer->udpFlags() & SrvUdpFlag::ExtGetSources2) != 0;
                serverLarge = m_curUdpServer->supportsLargeFilesUDP();
                nextfile = m_items.empty() ? nullptr : m_items.front();
            } else {
                nextfile = cand;
            }
            m_lastUdpFile = nextfile;
        }

        if (!sent && nextfile) {
            const uint64 fsize = nextfile->fileSize();
            const bool isLarge = fsize > UINT32_MAX;
            const uint32 udpCap = nextfile->maxSourcePerFileUDP();
            if (static_cast<uint32>(nextfile->sourceCount()) < udpCap
                && (serverLarge || !isLarge))
            {
                data.writeHash16(nextfile->fileHash());
                // GETSOURCES2 carries the size; GETSOURCES1 is hash-only. The
                // format is chosen by SERVER capability, never by file size.
                if (ext2) {
                    if (isLarge) {
                        ++nLarge;
                        data.writeUInt32(0);
                        data.writeUInt64(fsize);
                    } else {
                        data.writeUInt32(static_cast<uint32>(fsize));
                    }
                }
                ++nFiles;
            }
        }
    }

    if (!sent && data.length() > 0)
        sendGlobGetSourcesUDPPacket(data, ext2, nFiles, nLarge);

    // Max 35 requests to one server per pass; when the queue is longer, rotate
    // the tail window to the head so the next server gets fresh files, then
    // advance the server (port of the MAX_REQUESTS_PER_SERVER block).
    if (m_requestsSentToServer >= kMaxRequestsPerServer) {
        if (m_items.size() > kMaxRequestsPerServer)
            std::rotate(m_items.begin(),
                        m_items.end() - kMaxRequestsPerServer, m_items.end());
        if (!nextServer())
            return false;
        ++m_searchedServers;
        m_lastUdpFile = nullptr;
    }

    return true;
}

bool DownloadQueue::isMaxFilesPerUDPServerPacketReached(uint32 nFiles,
                                                        uint32 nIncludedLargeFiles) const
{
    if (m_curUdpServer && (m_curUdpServer->udpFlags() & SrvUdpFlag::ExtGetSources)) {
        const uint32 bytesPerFile =
            (m_curUdpServer->udpFlags() & SrvUdpFlag::ExtGetSources2) ? kBytesPerFileG2
                                                                      : kBytesPerFileG1;
        const uint32 usedBytes =
            nFiles * bytesPerFile + nIncludedLargeFiles * kAdditionalBytesPerLargeFile;
        return (m_requestsSentToServer >= kMaxRequestsPerServer)
            || (usedBytes >= kMaxUdpPacketData);
    }
    // Old servers without extended getsources take one hash per packet.
    return nFiles != 0;
}

bool DownloadQueue::sendGlobGetSourcesUDPPacket(SafeMemFile& data, bool ext2Packet,
                                                uint32 nFiles, uint32 nIncludedLargeFiles)
{
    if (!m_curUdpServer || !m_serverConnect)
        return false;

    auto pkt = std::make_unique<Packet>(
        data, OP_EDONKEYPROT, ext2Packet ? OP_GLOBGETSOURCES2 : OP_GLOBGETSOURCES);
    const uint32 pktSize = pkt->size;

    if (theApp.statistics)
        theApp.statistics->addUpDataOverheadServer(pktSize);

    logDebug([&]() -> QString { return QStringLiteral("DownloadQueue: sending %1 to server %2 (%3 files, %4 large)")
                 .arg(argStr(ext2Packet ? QStringLiteral("OP_GlobGetSources2")
                                 : QStringLiteral("OP_GlobGetSources")),
                      argStr(m_curUdpServer->addressWithPort()),
                      argStr(nFiles),
                      argStr(nIncludedLargeFiles)); });

    m_serverConnect->sendUDPPacket(std::move(pkt), *m_curUdpServer,
                                   static_cast<uint16>(m_curUdpServer->port() + 4));
    const uint64 now = getTickCount();
    noteUdpSourceRequest(m_curUdpServer->ipAddress(), now);
    noteUdpSourceRequest(m_curUdpServer->ipv6Address(), now);
    m_requestsSentToServer += nFiles;
    return true;
}

void DownloadQueue::noteUdpSourceRequest(const Address& server, uint64 tick)
{
    if (server.isNull())
        return;
    const uint64 now = getTickCount();
    std::erase_if(m_udpSourceRequests, [&](const UdpSourceRequest& r) {
        return r.server == server || now - r.tick > kUdpSourceAnswerWindowMs;
    });
    m_udpSourceRequests.push_back({server, tick});
}

bool DownloadQueue::wasAskedForUdpSources(const Address& server) const
{
    if (server.isNull())
        return false;
    const uint64 now = getTickCount();
    return std::ranges::any_of(m_udpSourceRequests, [&](const UdpSourceRequest& r) {
        return r.server == server && now - r.tick <= kUdpSourceAnswerWindowMs;
    });
}

void DownloadQueue::stopUDPRequests()
{
    m_curUdpServer = nullptr;
    m_lastUdpFile = nullptr;
    m_searchedServers = 0;
    m_requestsSentToServer = 0;
    m_lastUdpSearchTime = getTickCount();
}

// ===========================================================================
// File completion integration
// ===========================================================================

void DownloadQueue::connectPartFileSignals(PartFile* file)
{
    if (!file)
        return;

    connect(file->partNotifier(), &PartFileNotifier::downloadCompleted,
            this, [this, file]() { onDownloadCompleted(file); },
            Qt::QueuedConnection);
}

// EntityList hooks — invoked from addEntity()/removeEntity() after the list
// mutation. They carry the queue-specific side-effects that used to live inline
// in addDownload()/removeFile().

void DownloadQueue::onEntityAdded(PartFile* file)
{
    indexFile(file);
    if (file->isCandidate())
        ++m_candidates;
    // To its place in the sorted list. The others may have changed since the last sort, so by
    // hand: upper_bound is undefined then. process() sorts once for everything added by then.
    auto place = m_items.begin();
    for (auto end = std::prev(m_items.end()); place != end;) {
        const auto mid = place + (end - place) / 2;
        if (PartFile::rightFileHasHigherPrio(*mid, file))
            end = mid;
        else
            place = std::next(mid);
    }
    std::rotate(place, std::prev(m_items.end()), m_items.end());
    m_visibleDirty = true;
    file->noteRowChanged();
    requestPrioritySort();
    if (file->isCandidate())
        return;
    logInfo(QStringLiteral("Download started: %1").arg(file->fileName()));
    emit fileAdded(file);
}

namespace {
constexpr int kMaxFilesPerTcpFrame = 15;   // iMaxFilesPerTcpFrame
} // namespace

void DownloadQueue::processLocalRequests()
{
    if (m_localServerReqQueue.empty() || !m_serverConnect || !m_serverConnect->isConnected())
        return;

    const uint64 curTick = getTickCount();
    if (curTick < m_nextTcpSrcReq)
        return;

    const QByteArray frame = buildLocalRequestFrame(curTick, m_serverConnect->currentServer());
    if (!frame.isEmpty()) {
        // One TCP frame for all of them; ServerSocket counts the overhead.
        m_serverConnect->sendPacket(std::make_unique<RawPacket>(
            frame.constData(), static_cast<uint32>(frame.size())));
    }

    // Server credits: 16 per request plus 4 spare, for a full frame.
    m_nextTcpSrcReq = curTick + SEC2MS(kMaxFilesPerTcpFrame * (16 + 4));
}

QByteArray DownloadQueue::buildLocalRequestFrame(uint64 curTick, const Server* server)
{
    const bool obfuscated = thePrefs.cryptLayerSupported() && server
                            && server->supportsGetSourcesObfuscation();

    QByteArray frame;
    int files = 0;
    while (!m_localServerReqQueue.empty() && files < kMaxFilesPerTcpFrame) {
        // Longest wait first; among equals the higher download priority.
        uint64 bestWaitTime = UINT64_MAX;
        PartFile* next = nullptr;
        for (auto it = m_localServerReqQueue.begin(); it != m_localServerReqQueue.end();) {
            PartFile* cur = *it;
            const PartFileStatus status = cur->status();
            if (status != PartFileStatus::Ready && status != PartFileStatus::Empty) {
                cur->setLocalSrcReqQueued(false);
                it = m_localServerReqQueue.erase(it);
                continue;
            }
            const int priority = realPriority(cur->downPriority());
            const uint64 waitTime = cur->lastSearchTimeServer()
                                    + static_cast<uint64>(realPriority(kPrVeryHigh) - priority);
            if (waitTime < bestWaitTime) {
                bestWaitTime = waitTime;
                next = cur;
            }
            ++it;
        }
        if (!next)
            break;

        next->setLocalSrcReqQueued(false);
        next->setLastSearchTimeServer(curTick);
        std::erase(m_localServerReqQueue, next);

        if (next->isLargeFile() && (!server || !server->supportsLargeFilesTCP())) {
            logDebug(QStringLiteral("Large file %1 queued for a server without large file support")
                         .arg(next->fileName()));
            continue;
        }

        ++files;
        const auto packet = next->createServerSourceRequestPacket(obfuscated);
        frame.append(packet->getPacket(), static_cast<qsizetype>(packet->getRealPacketSize()));
    }
    return frame;
}

// MFC CDownloadQueue::GetDownloadSourcesStats over CPartFile::Process's per-state
// counts (srchybrid/PartFile.cpp:2243-2266), without the per-file cache.
DownloadQueue::SourceStats DownloadQueue::sourceStats() const
{
    SourceStats st;
    for (const PartFile* file : m_items) {
        st.total += static_cast<uint32>(file->sourceCount());
        st.transferring += static_cast<uint32>(file->transferringSrcCount());
        st.a4af += static_cast<uint32>(file->a4afSourceCount());
        st.deadPerFile += static_cast<uint32>(file->deadSourceList().count());

        for (const UpDownClient* src : file->srcList()) {
            DownloadState state = src->downloadState();
            // Not download states of their own; recoded for the statistics only
            if (state == DownloadState::OnQueue && src->remoteQueueFull())
                state = DownloadState::RemoteQueueFull;
            if (src->uploadState() == UploadState::Banned && src->isFullyBanned())
                state = DownloadState::Banned;

            switch (state) {
            case DownloadState::OnQueue:         ++st.onQueue; break;
            case DownloadState::RemoteQueueFull: ++st.queueFull; break;
            case DownloadState::NoNeededParts:   ++st.noNeededParts; break;
            case DownloadState::Connected:       ++st.asking; break;
            case DownloadState::ReqHashSet:      ++st.recvHashset; break;
            case DownloadState::Connecting:      ++st.connecting; break;
            case DownloadState::WaitCallback:
            case DownloadState::WaitCallbackKad: ++st.viaServerCallback; break;
            case DownloadState::TooManyConns:
            case DownloadState::TooManyConnsKad: ++st.tooManyConns; break;
            case DownloadState::LowToLowIP:      ++st.lowToLow; break;
            case DownloadState::None:            ++st.unknown; break;
            case DownloadState::Error:           ++st.problematic; break;
            case DownloadState::Banned:          ++st.banned; break;
            case DownloadState::Downloading:     break;   // counted as transferring
            }

            switch (src->sourceFrom()) {
            case SourceFrom::Server:         ++st.fromServer; break;
            case SourceFrom::Kademlia:       ++st.fromKad; break;
            case SourceFrom::SourceExchange: ++st.fromSourceExchange; break;
            case SourceFrom::Passive:        ++st.fromPassive; break;
            default: break;
            }

            const bool onServer = !src->serverAddress().isNull() && src->serverPort() != 0;
            if (onServer) {
                ++st.netEd2k;
                if (src->kadPort() != 0)
                    ++st.netBoth;
            }
            if (src->kadPort() != 0)
                ++st.netKad;
        }
    }
    return st;
}

void DownloadQueue::onEntityRemoved(PartFile* file)
{
    unindexFile(file);
    removeLocalServerRequest(file);

    // Keep the global-UDP-source file cursor from dangling on the freed file.
    // (getSuccServer() already tolerates a removed server cursor.)
    if (file == m_lastUdpFile)
        m_lastUdpFile = nullptr;

    // Not MFC: stale per-file stamps would pass to a new file at the same address
    if (m_clientList)
        m_clientList->forEachClient([file](UpDownClient* c) { c->forgetPartFile(file); });

    // Part files are shared files now, so a file leaving the queue has to leave the
    // shared map with it — the caller deletes the object next, and a stale pointer in
    // SharedFileList::m_map would be read by the next server offer or Kad publish.
    // Only while it is still a part file: a finished download is a legitimate shared
    // file owned by KnownFileList, and "Clear Completed" routes through here too.
    // MFC removes at srchybrid/PartFile.cpp:3083. Marking the hash unshared is
    // harmless — it is not a re-add gate, and safeAddKFile() clears it.
    if (m_sharedFileList && file->isPartFile() && !file->isCandidate())
        m_sharedFileList->removeFile(file);

    if (file->isCandidate())
        --m_candidates;
    m_visibleDirty = true;   // no sort: the rest stays in order
    if (file->isCandidate()) {
        emit candidateRemoved(QByteArray(reinterpret_cast<const char*>(file->fileHash()), 16));
        return;
    }
    std::array<uint8, 16> hash;
    std::memcpy(hash.data(), file->fileHash(), hash.size());
    m_removed.emplace_back(RowSerial::next(), hash);
    if (m_removed.size() > kMaxRemoved) {
        m_removedFrom = m_removed.front().first;
        m_removed.pop_front();
    }
    emit fileRemoved(file);
}

void DownloadQueue::removeAutoPrioInCat(uint32 category, uint8 newPrio)
{
    for (auto* file : m_items) {
        if (file->isAutoDownPriority() && (category == 0 || file->category() == category)) {
            file->setAutoDownPriority(false);
            file->setDownPriority(newPrio);
        }
    }
    sortByPriority();
}

std::vector<PartFile*> DownloadQueue::filesInCategoryScope(int category) const
{
    const QList<DownloadCategory> categories = thePrefs.categories();
    std::vector<PartFile*> scope;
    for (PartFile* file : m_items) {
        const int fileCat = static_cast<int>(file->category());
        bool in = false;
        if (category == -1) {
            in = true;
        } else if (category == -2) {
            in = fileCat == 0;
        } else if (category == 0) {
            // What the "All" tab shows (MFC CheckShowItemInGivenCat)
            CategoryRowFacts facts;
            facts.category = fileCat;
            facts.fileName = file->fileName();
            const PartFileStatus status = file->status();
            facts.unfinished = status != PartFileStatus::Complete;
            facts.seenComplete = file->lastSeenComplete() != 0;
            if (status == PartFileStatus::Error)
                facts.state = CategoryRowFacts::Erroneous;
            else if (status == PartFileStatus::Paused || file->isStopped())
                facts.state = CategoryRowFacts::Paused;
            else if (status == PartFileStatus::Ready || status == PartFileStatus::Empty)
                facts.state = file->transferringSrcCount() > 0 ? CategoryRowFacts::Transferring
                                                               : CategoryRowFacts::Waiting;
            in = categoryShowsRow(categories, 0, facts);
        } else {
            in = fileCat == category;
        }
        if (in)
            scope.push_back(file);
    }
    return scope;
}

void DownloadQueue::setCatStatus(int category, bool paused)
{
    for (PartFile* file : filesInCategoryScope(category)) {
        if (paused)
            file->pauseFile();
        else
            file->resumeFile();
    }
}

void DownloadQueue::stopCategory(int category)
{
    for (PartFile* file : filesInCategoryScope(category))
        file->stopFile();
}

void DownloadQueue::remapCategories(const QHash<uint32, uint32>& oldToNew)
{
    for (auto* file : m_items) {
        // remapCategoryIndex() is the one definition of this rule, shared with
        // the Usenet queue, its sidecars and the feeds — they are renumbered in
        // one transaction and have to agree.
        file->setCategory(
            static_cast<uint32>(remapCategoryIndex(int(file->category()), oldToNew)));
    }

    // Category priority is the first key rightFileHasHigherPrio() compares, so
    // a remap can change the order the queue runs in.
    sortByPriority();
}

void DownloadQueue::startNextFileIfPrefs(int category)
{
    if (!thePrefs.startNextPausedFile())
        return;

    // MFC stores one tri-state; this port stores it as three booleans that mean
    // the same three things (srchybrid/DownloadQueue.cpp:221-226):
    //   any category           -> look everywhere
    //   prefer the same        -> try the category, then fall back to any
    //   only the same category -> try the category and stop
    if (!thePrefs.startNextPausedFileSameCat()) {
        startNextFile(-1);
        return;
    }

    if (startNextFile(category))
        return;

    if (!thePrefs.startNextPausedFileOnlySameCat())
        startNextFile(-1);
}

void DownloadQueue::applyAutoCategory(PartFile* file) const
{
    // Never override a category the caller already picked.
    if (!file || file->category() > 0)
        return;

    const auto categories = thePrefs.categories();
    const int match = matchAutoCategory(categories, file->fileName());
    if (match <= 0)
        return;

    file->setCategory(static_cast<uint32>(match));
    logInfo(QStringLiteral("Auto-categorised %1 into \"%2\"")
                .arg(file->fileName(), categories.at(match).displayName()));
}

uint32 DownloadQueue::datarateOver(uint32 windowMs) const
{
    const uint64 now = getTickCount();
    uint64 sum = 0;
    uint32 count = 0;
    for (auto it = m_averageDRList.crbegin(); it != m_averageDRList.crend(); ++it) {
        if (now - it->timestamp > windowMs)
            break;
        sum += it->dataLen;
        ++count;
    }
    return count > 0 ? static_cast<uint32>(sum / count) : 0;
}

bool DownloadQueue::hasActiveTransfers() const
{
    for (const auto* file : m_items) {
        if (file->transferringSrcCount() > 0)
            return true;
    }
    return false;
}

uint32 DownloadQueue::averageDownTime() const
{
    return m_downSessionsOk > 0 ? static_cast<uint32>(m_downSessionSeconds / m_downSessionsOk) : 0;
}

void DownloadQueue::noteDownloadSession(bool successful, uint32 seconds)
{
    if (successful) {
        ++m_downSessionsOk;
        m_downSessionSeconds += seconds;
    } else {
        ++m_downSessionsFailed;
    }
}

void DownloadQueue::onDownloadCompleted(PartFile* file)
{
    if (!file)
        return;

    ++m_successfulDownCount;

    logInfo(QStringLiteral("Download completed: %1").arg(file->fileName()));

    // Phase 1: Active sources — try to swap each to another pending file.
    // Send OP_CANCELTRANSFER first so the server stops uploading the
    // completed file's data, freeing the TCP buffer for control packets.
    // swapToAnotherFile() requires m_reqFile != nullptr, so call before cleanup.
    // doSwap() mutates srcList, so iterate a copy.
    auto sources = file->srcList();
    for (auto* client : sources) {
        client->sendCancelTransfer();

        if (client->swapToAnotherFile(
                QStringLiteral("download completed"),
                /*ignoreNoNeeded=*/true,
                /*ignoreSuspensions=*/true,
                /*removeCompletely=*/true))
        {
            // Swap succeeded — set state to None so PartFile::process()
            // picks up this source and re-initiates the download via
            // tryToConnect().  (MFC DoSwap: SetDownloadState(DS_NONE))
            client->setDownloadState(DownloadState::None);
        } else {
            // No other file available — just disconnect
            client->setDownloadState(DownloadState::None);
            client->setReqFile(nullptr);
            file->removeSource(client);
        }
        // Purge completed file from client's other-requests lists
        client->removeFileFromOtherLists(file);
    }

    // Phase 2: A4AF sources — already serving another file, just clean stale refs.
    auto a4afSources = file->a4afSrcList();
    for (auto* client : a4afSources) {
        client->removeFileFromOtherLists(file);
    }
    file->a4afSrcList().clear();

    // Add to KnownFileList
    if (m_knownFileList)
        m_knownFileList->safeAddKFile(file);

    // Add to SharedFileList
    if (m_sharedFileList) {
        m_sharedFileList->safeAddKFile(file);
        m_sharedFileList->attachCollection(file);
        // already shared as a part file: update the server's complete-sources count
        m_sharedFileList->republishFile(file);
    }

    // Keep completed file in the queue so it remains visible in the UI.
    // It will be skipped by process() loops (status != Ready/Empty).
    // Removal happens via "Clear Completed" → removeFile(), or below when the
    // user enabled auto clear.

    // A finished download frees a slot, so the user's "start next paused file"
    // preferences get their turn — preferring the category the finished file
    // was in. MFC does this at the end of the same event
    // (srchybrid/PartFile.cpp:3037).
    startNextFileIfPrefs(static_cast<int>(file->category()));

    emit fileCompleted(file);

    // "Auto clear completed downloads" (MFC PartFile.cpp:3000). Deferred so the
    // completion listeners see the file in the list first. KnownFileList owns it
    // from here, so leaving the queue frees nothing.
    if (thePrefs.autoRemoveFinishedDownloads()) {
        QTimer::singleShot(0, this, [this, file] {
            if (std::ranges::find(files(), file) != files().end()
                && file->status() == PartFileStatus::Complete)
                removeFile(file);
        });
    }
}

// ===========================================================================
// Kad file request rate-limiter
// ===========================================================================

bool DownloadQueue::doKademliaFileRequest() const
{
    return getTickCount() >= m_lastKademliaFileRequest + KADEMLIAASKTIME;
}

void DownloadQueue::setLastKademliaFileRequest()
{
    m_lastKademliaFileRequest = getTickCount();
}

PartFile* DownloadQueue::pickKadSearchFile(uint64 curTick) const
{
    PartFile* best = nullptr;
    int bestSources = 0;
    for (auto* file : m_items) {
        if (!file || !file->wantsKadSourceSearch(curTick))
            continue;
        const int sources = file->validSourcesCount();
        if (!best || sources < bestSources) {
            best = file;
            bestSources = sources;
        }
    }
    return best;
}

// ===========================================================================
// Disk-space helpers (private)
// ===========================================================================

QStringList DownloadQueue::finishedDirs()
{
    QStringList dirs{thePrefs.incomingDir()};
    for (const DownloadCategory& cat : thePrefs.categories())
        if (!cat.incomingPath.isEmpty() && !dirs.contains(cat.incomingPath))
            dirs << cat.incomingPath;
    return dirs;
}

void DownloadQueue::storageChecked(const StorageAnswer& answer)
{
    const QStringList dirs = finishedDirs();
    QStringList lost;   // folders, for the log
    QStringList back;
    const auto files = m_items;   // a file going on may change the list
    for (auto* file : files) {
        const QStringList needs = file->storageNeeds(dirs);
        if (needs.isEmpty())
            continue;
        const auto missing = answer.missingOf(needs);
        const QString was = file->missingFolder();
        if (!missing || *missing == was)
            continue;
        if (missing->isEmpty()) {
            if (!back.contains(was))
                back << was;
        } else if (!lost.contains(*missing)) {
            lost << *missing;
        }
        file->setMissingFolder(*missing);
    }
    for (const QString& d : std::as_const(lost))
        logWarning(QStringLiteral("Downloads: files missing, folder not available: %1").arg(d));
    for (const QString& d : std::as_const(back))
        logInfo(QStringLiteral("Downloads: folder available again: %1").arg(d));
}

bool DownloadQueue::diskCheckApplies(const PartFile* file)
{
    // ignorePause: the stored status, not the Paused / Insufficient overlay.
    const PartFileStatus st = file->status(/*ignorePause*/ true);
    return st != PartFileStatus::Complete && st != PartFileStatus::Completing
        && st != PartFileStatus::Error;
}

QString DownloadQueue::volumeKey(const QString& dir) const
{
    // With a probe injected the directories are the volumes: tests name their own.
    if (m_freeSpaceProbe)
        return QDir::cleanPath(dir);
    // cached: runs per flush on the main thread, QStorageInfo stalled it 8 s (report 39)
    const QString root = cachedVolumeRoot(dir);
    // A share is not one volume: what is mounted below it has its own room.
    if (root.isEmpty() || root.startsWith(QLatin1String("//")))
        return QDir::cleanPath(dir);
    return root;
}

std::optional<uint64> DownloadQueue::probeFreeSpace(const QString& dir, bool fresh)
{
    static constexpr qint64 kVolumeCacheMs = 1000;
    if (!m_volumeClock.isValid())
        m_volumeClock.start();
    const qint64 now = m_volumeClock.elapsed();

    const QString key = volumeKey(dir);
    VolumeFree& entry = m_volumeFree[key];
    if (!fresh && entry.stamp >= 0 && now - entry.stamp <= kVolumeCacheMs)
        return entry.free;
    if (m_freeSpaceProbe) {
        entry.free = m_freeSpaceProbe(dir);
        entry.stamp = now;
        return entry.free;
    }
    // The last answer, less what was charged since; unknown until the first is in.
    const std::optional<uint64> last = entry.free;
    measureVolume(key, dir, /*sweep*/ false);
    return last;
}

void DownloadQueue::measureVolume(const QString& key, const QString& dir, bool sweep)
{
    VolumeFree& entry = m_volumeFree[key];
    entry.sweep = entry.sweep || sweep;
    if (entry.measuring)
        return;   // one at a time: a hung disk holds one thread, not one per flush
    entry.measuring = true;
    // Leaked, threads of its own: a hung disk must hold up neither other jobs nor the exit
    static QThreadPool* const pool = [] {
        auto* p = new QThreadPool;
        p->setMaxThreadCount(8);
        return p;
    }();
    pool->start([self = QPointer<DownloadQueue>(this), key, dir] {
        const std::optional<uint64> free = eMule::tryFreeDiskSpace(dir);
        // by the app, not self: that may be gone by now
        postToMainThread([self, key, free] {
            if (self)
                self->onVolumeMeasured(key, free);
        });
    });
}

void DownloadQueue::onVolumeMeasured(const QString& key, std::optional<uint64> free)
{
    const auto it = m_volumeFree.find(key);
    if (it == m_volumeFree.end())
        return;
    if (!m_volumeClock.isValid())
        m_volumeClock.start();
    it->free = free;
    it->stamp = m_volumeClock.elapsed();
    it->measuring = false;
    if (std::exchange(it->sweep, false))
        sweepDiskspace({key});
}

// ===========================================================================
// sourceFiltersPass — private; the filters checkAndAddSource() and
// checkAndAddKnownSource() share (MFC DownloadQueue.cpp:454-485 / :542-575)
// ===========================================================================

bool DownloadQueue::sourceFiltersPass(PartFile* file, UpDownClient* source,
                                      bool ignoreGlobalDeadList) const
{
    if (file->isStopped()) {
        logDebug([&]() -> QString { return QStringLiteral("Source rejected — download is stopped: %1").arg(file->fileName()); });
        return false;
    }

    // A peer whose obfuscation settings can never meet ours is not a source, it is a
    // wasted slot and a connect attempt that always fails. The hash matters because it
    // seeds the RC4 key. MFC DownloadQueue.cpp:478-485.
    if (source->isCryptLayerIncompatible(/*requireHash*/ true)) {
        logDebug([&]() -> QString { return QStringLiteral("Source rejected — obfuscation settings incompatible: %1")
                     .arg(ipstr(source->userAddress())); });
        return false;
    }

    // A High ID *is* the peer's IPv4, so it has to be a usable one — 0.x, loopback,
    // multicast, reserved and (unless the lab-mode pref says otherwise) LAN are all
    // unreachable or bogus. A Low ID is an ID and not an address, so testing it would
    // reject every firewalled source; the IPv6-only marker kNoIPv4SourceId is
    // deliberately a Low ID for the same reason. MFC DownloadQueue.cpp:568-575.
    // m_userIDHybrid is host order for a High ID, isGoodIP() takes network order.
    if (!source->hasLowID() && !isGoodIP(htonl(source->userIDHybrid()))) {
        logDebug([&]() -> QString { return QStringLiteral("Source rejected — unusable high ID: %1")
                     .arg(ipstr(htonl(source->userIDHybrid()))); });
        return false;
    }

    // IPFilter check — reject filtered IPs. The Address overload covers both families
    // and keeps IPv6 sources out of the uint32 path, where they would collapse to 0.
    if (m_ipFilter && !source->userAddress().isNull()
        && m_ipFilter->isFiltered(source->userAddress()))
    {
        m_ipFilter->logLastHit(u"source");
        return false;
    }

    // A source that asks us for a file bypasses the global dead list: it is demonstrably
    // alive, whatever we concluded earlier. MFC's bIgnoreGlobDeadList.
    const DeadSourceKey deadKey = source->deadSourceKey();
    if (m_clientList && !ignoreGlobalDeadList
        && m_clientList->globalDeadSourceList.isDeadSource(deadKey))
    {
        logDebug([&]() -> QString { return QStringLiteral("Source rejected — dead source: %1").arg(sourceLogText(*source)); });
        return false;
    }
    // It told us it does not have this file; asking us for it changes nothing about that.
    if (file && file->deadSourceList().isDeadSource(deadKey)) {
        logDebug([&]() -> QString { return QStringLiteral("Source rejected — dead for this file: %1").arg(ipstr(source->userAddress())); });
        return false;
    }

    return true;
}

// ===========================================================================
// addSourceAndConnect — private; checkAndAddSource() plus the caller's half of it
// ===========================================================================

bool DownloadQueue::addSourceAndConnect(PartFile* file, UpDownClient* client)
{
    auto* added = checkAndAddSource(file, client);
    if (added != client)
        delete client;
    // Dial only a fresh source. A known client it was folded into is asked by
    // PartFile::process() like any other DownloadState::None source.
    // A web seed waits for eD2K, ed3k or Kad; process() dials it once one is up.
    if (added == client && (!client->isUrlClient() || theApp.isConnectedAnyNetwork()))
        client->tryToConnect();
    return added != nullptr;
}

void DownloadQueue::indexFile(PartFile* file)
{
    std::array<uint8, 16> key;
    std::memcpy(key.data(), file->fileHash(), key.size());
    if (!m_byHash.try_emplace(key, file).second)
        ++m_unindexed;   // a second file of one hash: fileByID() walks the list meanwhile
}

void DownloadQueue::unindexFile(const PartFile* file)
{
    std::array<uint8, 16> key;
    std::memcpy(key.data(), file->fileHash(), key.size());
    if (const auto it = m_byHash.find(key); it != m_byHash.end() && it->second == file) {
        m_byHash.erase(it);   // indexed once
        return;
    }
    // by pointer: the hash may have changed, and the file is deleted next
    if (std::erase_if(m_byHash, [file](const auto& e) { return e.second == file; }) == 0 && m_unindexed > 0)
        --m_unindexed;
}

void DownloadQueue::dropCandidate(const uint8* hash)
{
    if (PartFile* file = m_candidates > 0 ? fileByID(hash) : nullptr; file && file->isCandidate())
        removeCandidate(file);
}

void DownloadQueue::retireMissingDataMets()
{
    const auto missing = std::exchange(m_missingDataMets, {});
    for (const auto& [metPath, name] : missing) {
        const QString dir = QFileInfo(metPath).absolutePath();
        const bool folderLoaded = std::ranges::any_of(m_items, [&](const PartFile* f) {
            return f && QFileInfo(f->fullName()).absolutePath() == dir;
        });
        const QString partName = QFileInfo(metPath).completeBaseName();   // "123.part"
        if (!folderLoaded) {
            logWarning(QStringLiteral("Download \"%1\" not loaded: its data file %2 is missing from %3 "
                                      "(drive not mounted?)").arg(name, partName, dir));
            continue;
        }
        const QString orphan = metPath + QStringLiteral(".orphan");
        QFile::remove(orphan);
        if (!QFile::rename(metPath, orphan)) {
            logWarning(QStringLiteral("Download \"%1\" not loaded: its data file %2 is missing from %3")
                           .arg(name, partName, dir));
            continue;
        }
        logWarning(QStringLiteral("Download \"%1\" removed: its data file %2 is gone from %3 (deleted outside "
                                  "eMule Qt?). Its .met is kept as %4")
                       .arg(name, partName, dir, QFileInfo(orphan).fileName()));
    }
}

} // namespace eMule
