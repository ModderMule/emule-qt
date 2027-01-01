#include "pch.h"
/// @file CoreOps.cpp
/// @brief User actions on the running core — implementation.

#include "app/CoreOps.h"

#include "app/AppContext.h"
#include "app/ConfigBackup.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "enodemeta/MetaHash.h"
#include "files/KnownFile.h"
#include "files/KnownFileList.h"
#include "files/SimilarNames.h"
#include "friends/Friend.h"
#include "friends/FriendList.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "kademlia/KadRoutingZone.h"
#include "kademlia/Kademlia.h"
#include "net/BindAddress.h"
#include "net/HttpFileDownload.h"
#include "portmap/PortMapper.h"
#include "prefs/Preferences.h"
#include "protocol/ED2KLink.h"
#include "search/SearchFile.h"
#include "search/SearchList.h"
#include "server/Server.h"
#include "server/ServerConnect.h"
#include "server/ServerList.h"
#include "transfer/DownloadQueue.h"
#include "transfer/UploadQueue.h"
#include "utils/Log.h"
#include "utils/MassRename.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"
#include "utils/PathUtils.h"
#include "utils/ArgStr.h"
#include "utils/BackgroundFileWriter.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QThreadPool>
#include <QTemporaryFile>
#include <QUrl>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace eMule::ops {

namespace {

const QString kEd2kDisabled = QStringLiteral("eD2K is disabled (Options > Extended)");

[[nodiscard]] Status unavailable(const QString& what)
{
    return Status::fail(503, QStringLiteral("%1 unavailable").arg(what));
}

[[nodiscard]] bool hexToHash(const QString& hex, uint8* out)
{
    return hex.size() == 32 && decodeBase16(hex, out, 16) == 16;
}

[[nodiscard]] uint32 validCategory(qint64 category)
{
    return category > 0 && category < static_cast<qint64>(thePrefs.categoryCount())
        ? static_cast<uint32>(category) : 0;
}

[[nodiscard]] QUrl checkedUrl(const QString& text, Status& st)
{
    const QUrl url(text.trimmed());
    const QString scheme = url.scheme().toLower();
    if (!url.isValid() || url.host().isEmpty()
        || (scheme != QLatin1StringView("http") && scheme != QLatin1StringView("https")))
        st = Status::fail(400, QStringLiteral("Not an http(s) URL"));
    return url;
}

} // namespace

// ---------------------------------------------------------------------------
// Downloads
// ---------------------------------------------------------------------------

PartFile* findDownload(const QString& hashHex, Status& st)
{
    if (!theApp.downloadQueue) {
        st = unavailable(QStringLiteral("Download queue"));
        return nullptr;
    }
    uint8 hash[16]{};
    if (!hexToHash(hashHex, hash)) {
        st = Status::fail(400, QStringLiteral("Invalid hash"));
        return nullptr;
    }
    PartFile* file = theApp.downloadQueue->fileByID(hash);
    if (!file)
        st = Status::fail(404, QStringLiteral("Download not found"));
    return file;
}

Status pauseDownload(const QString& hashHex)
{
    Status st;
    if (PartFile* file = findDownload(hashHex, st))
        file->pauseFile();
    return st;
}

Status resumeDownload(const QString& hashHex)
{
    Status st;
    if (PartFile* file = findDownload(hashHex, st))
        file->resumeFile();
    return st;
}

Status stopDownload(const QString& hashHex)
{
    Status st;
    if (PartFile* file = findDownload(hashHex, st))
        file->stopFile(false);
    return st;
}

Status cancelDownload(const QString& hashHex)
{
    Status st;
    if (PartFile* file = findDownload(hashHex, st))
        cancelDownload(file);
    return st;
}

void cancelDownload(PartFile* file)
{
    if (file && theApp.downloadQueue)
        theApp.downloadQueue->cancelFile(file);
}

Status setDownloadPriority(const QString& hashHex, uint8 priority, bool isAuto)
{
    Status st;
    PartFile* file = findDownload(hashHex, st);
    if (!file)
        return st;
    file->setAutoDownPriority(isAuto);
    if (!isAuto)
        file->setDownPriority(priority);
    else
        file->updateAutoDownPriority();
    return st;
}

Status renameDownload(const QString& hashHex, const QString& newNameIn)
{
    Status st;
    PartFile* file = findDownload(hashHex, st);
    if (!file)
        return st;

    // MFC MPG_F2 (DownloadListCtrl.cpp:1405): not once completing/complete, and the
    // name must survive the ed2k link format (IsValidEd2kString: no '|').
    const QString newName = newNameIn.trimmed();
    if (newName.isEmpty() || newName.contains(u'|'))
        return Status::fail(400, QStringLiteral("Invalid file name"));
    const PartFileStatus state = file->status();
    if (state == PartFileStatus::Complete || state == PartFileStatus::Completing)
        return Status::fail(409, QStringLiteral("Download already completed"));

    // Also locks the name: a name the user picked is never renamed automatically
    const QString oldName = file->fileName();
    file->renameTo(newName);
    if (oldName != file->fileName())
        logInfo(QStringLiteral("Renamed download \"%1\" to \"%2\"").arg(oldName, file->fileName()));
    return st;
}

Status renameSharedFile(const QString& hashHex, const QString& newNameIn)
{
    if (!theApp.sharedFileList)
        return unavailable(QStringLiteral("Shared files"));
    uint8 hash[16]{};
    if (!hexToHash(hashHex, hash))
        return Status::fail(400, QStringLiteral("Invalid hash"));
    KnownFile* file = theApp.sharedFileList->getFileByID(hash);
    if (!file)
        return Status::fail(404, QStringLiteral("Shared file not found"));
    if (file->isPartFile())
        return renameDownload(hashHex, newNameIn);

    // The name stays in its directory and must survive the ed2k link format
    const QString newName = newNameIn.trimmed();
    if (massrename::isInvalidFileName(newName))
        return Status::fail(400, QStringLiteral("Invalid file name"));
    const QString oldName = file->fileName();
    if (newName == oldName)
        return {};
    const QString oldPath = file->filePath();
    const QString dir = QFileInfo(oldPath).absolutePath();
    const QString newPath = QDir(dir).filePath(newName);
    const bool caseOnly = newName.compare(oldName, Qt::CaseInsensitive) == 0;
    if (!caseOnly && QFileInfo::exists(newPath))
        return Status::fail(409, QStringLiteral("A file named \"%1\" already exists").arg(newName));

    if (theApp.uploadQueue)
        theApp.uploadQueue->releaseUploadFile(oldPath);
    bool renamed = false;
    if (caseOnly) {
        // Case-insensitive file systems see the target as the source: go via a temp name
        const QString tmp = QDir(dir).filePath(newName + QStringLiteral(".emrename"));
        renamed = QFile::rename(oldPath, tmp) && QFile::rename(tmp, newPath);
        if (!renamed && QFileInfo::exists(tmp))
            QFile::rename(tmp, oldPath);
    } else {
        renamed = QFile::rename(oldPath, newPath);
    }
    if (!renamed) {
        logWarning(QStringLiteral("Failed to rename \"%1\" to \"%2\"").arg(oldPath, newPath));
        return Status::fail(500, QStringLiteral("Rename failed"));
    }

    // The Kad keywords are the words of the name (MFC SharedFilesCtrl rename)
    theApp.sharedFileList->removeKeywords(file);
    file->setFileName(newName);
    file->setFilePath(newPath);
    theApp.sharedFileList->addKeywords(file);
    file->noteChanged();
    theApp.sharedFileList->noteFileRelocated(file, oldPath);
    logInfo(QStringLiteral("Renamed \"%1\" to \"%2\"").arg(oldName, newName));
    return {};
}

Status renameFile(const QString& hashHex, const QString& newName)
{
    // Unfinished downloads keep their .part file; complete ones are renamed on disk
    Status st;
    if (theApp.downloadQueue) {
        if (PartFile* file = findDownload(hashHex, st); file && file->isPartFile())
            return renameDownload(hashHex, newName);
    }
    return renameSharedFile(hashHex, newName);
}

Status setDownloadCategory(const QString& hashHex, uint32 category)
{
    Status st;
    PartFile* file = findDownload(hashHex, st);
    if (!file)
        return st;
    // The category is an index, and it decides where the file lands when it
    // completes. An out-of-range one would silently resolve back to the global
    // incoming dir, which looks like the assignment worked.
    if (category >= static_cast<uint32>(thePrefs.categoryCount()))
        return Status::fail(400, QStringLiteral("Unknown category"));
    file->setCategory(category);
    return st;
}

Status checkTempDir(const QString& dir)
{
    const QString target = QDir::cleanPath(QDir::fromNativeSeparators(dir));
    if (target.isEmpty() || QDir::isRelativePath(target))
        return Status::fail(400, QStringLiteral("Not an absolute folder"));
    const auto same = [&target](const QString& other) {
        return samePath(other, target);
    };
    // a temp dir is kept out of the share: it must not take an incoming or shared folder with it
    if (same(thePrefs.incomingDir()))
        return Status::fail(400, QStringLiteral("The incoming folder cannot hold unfinished downloads"));
    for (int i = 1; i < thePrefs.categoryCount(); ++i)
        if (same(thePrefs.incomingDirForCategory(i)))
            return Status::fail(400, QStringLiteral("A category folder cannot hold unfinished downloads"));
    for (const QString& shared : thePrefs.sharedDirs())
        if (same(shared))
            return Status::fail(400, QStringLiteral("A shared folder cannot hold unfinished downloads"));
    if (!QDir().mkpath(target))
        return Status::fail(500, QStringLiteral("Cannot create %1").arg(target));
    return {};
}

namespace {
std::function<void()>& tempDirAdoptedHook()
{
    static std::function<void()> hook;
    return hook;
}
} // namespace

void setTempDirAdoptedHook(std::function<void()> hook)
{
    tempDirAdoptedHook() = std::move(hook);
}

void adoptTempDir(const QString& dir)
{
    const QString target = QDir::cleanPath(QDir::fromNativeSeparators(dir));
    QStringList dirs = thePrefs.tempDirs();
    if (std::ranges::any_of(dirs, [&](const QString& d) { return samePath(d, target); }))
        return;
    dirs.append(target);
    thePrefs.setTempDirs(dirs);
    logInfo(QStringLiteral("Added %1 to the temp folders").arg(target));
    if (const auto& hook = tempDirAdoptedHook())
        hook();
}

Status moveDownload(const QString& hashHex, const QString& dir)
{
    Status st;
    PartFile* file = findDownload(hashHex, st);
    if (!file)
        return st;
    // finished data that did not fit: any folder will do as its destination
    QString target = dir;
    if (!(file->completionError() && file->gapList().empty())) {
        target = moveTargetDir(dir);
        if (st = checkTempDir(target); !st.ok())
            return st;
    }
    if (const QString error = file->moveTo(target); !error.isEmpty())
        return Status::fail(409, error);
    if (file->isRelocating())
        adoptTempDir(target);
    return st;
}

QString moveTargetDir(const QString& dir)
{
    const QString onDisk = tempDirOnVolumeOf(thePrefs.tempDirs(), QDir::fromNativeSeparators(dir));
    return onDisk.isEmpty() ? dir : onDisk;
}

Status swapA4AFToDownload(const QString& hashHex, int* swapped)
{
    Status st;
    PartFile* file = findDownload(hashHex, st);
    if (!file)
        return st;
    const PartFileStatus state = file->status();
    if (file->isStopped() || (state != PartFileStatus::Ready && state != PartFileStatus::Empty))
        return Status::fail(409, QStringLiteral("Download is not active"));

    // A copy: each swap edits the list
    const std::vector<UpDownClient*> sources = file->a4afSrcList();
    int moved = 0;
    for (UpDownClient* client : sources) {
        if (client && client->swapToAnotherFile(QStringLiteral("Manual swap of all A4AF sources"),
                                                false, true, false, file, false, false)) {
            client->grantManualSwapGrace();
            ++moved;
        }
    }
    logInfo(QStringLiteral("Swapped %1 of %2 A4AF sources to \"%3\"")
                .arg(moved).arg(sources.size()).arg(file->fileName()));
    if (swapped)
        *swapped = moved;
    return st;
}

Status deleteSharedFile(const QString& hashHex, QString* deletedPath)
{
    if (!theApp.sharedFileList)
        return Status::fail(503, QStringLiteral("Shared files unavailable"));
    uint8 hash[16]{};
    if (!hexToHash(hashHex, hash))
        return Status::fail(400, QStringLiteral("Invalid hash"));
    auto* file = theApp.sharedFileList->getFileByID(hash);
    if (!file)
        return Status::fail(404, QStringLiteral("Shared file not found"));
    const QString path = file->filePath();
    if (theApp.uploadQueue)
        theApp.uploadQueue->releaseUploadFile(path);
    // MFC MPG_DELETE (srchybrid/SharedFilesCtrl.cpp:938-950): delete first, unshare only
    // if that worked; a file unshared but still on disk comes back with the next rescan
    if (!QFile::remove(path) && QFileInfo::exists(path)) {
        logWarning(QStringLiteral("Could not delete shared file: %1").arg(path));
        return Status::fail(500, QStringLiteral("Could not delete \"%1\"").arg(path));
    }
    theApp.sharedFileList->removeFile(file);
    // Its finished download leaves the transfer list too (MFC ClearCompleted)
    if (theApp.downloadQueue) {
        PartFile* pf = theApp.downloadQueue->fileByID(hash);
        if (pf && pf == file && pf->status() == PartFileStatus::Complete)
            theApp.downloadQueue->removeFile(pf);
    }
    if (deletedPath)
        *deletedPath = path;
    return {};
}

int clearCompletedDownloads(const QSet<QString>& onlyIn)
{
    if (!theApp.downloadQueue)
        return -1;

    QSet<QString> only;
    for (const QString& hash : onlyIn)
        only.insert(hash.toUpper());

    // Collect first, then remove (avoid modifying during iteration)
    std::vector<PartFile*> completed;
    for (auto* file : theApp.downloadQueue->files()) {
        if (file->status() != PartFileStatus::Complete)
            continue;
        if (!only.isEmpty() && !only.contains(md4str(file->fileHash()).toUpper()))
            continue;
        completed.push_back(file);
    }
    for (auto* file : completed)
        theApp.downloadQueue->removeFile(file);
    return static_cast<int>(completed.size());
}

AddOutcome addDownloadFromLink(const QString& linkIn, qint64 category, bool paused)
{
    AddOutcome out;
    if (!theApp.downloadQueue) {
        out.status = unavailable(QStringLiteral("Download queue"));
        return out;
    }

    const QString link = linkIn.trimmed();
    const auto parsed = parseED2KLink(link);
    const auto* fileLink = parsed ? std::get_if<ED2KFileLink>(&*parsed) : nullptr;
    if (!fileLink) {
        out.status = Status::fail(400, QStringLiteral("Not an ed2k file link"));
        return out;
    }
    // a meta hash is not an eD2K file — never queue it
    if (enodemeta::isMetaHash(fileLink->hash.data())) {
        out.status = Status::fail(400, QStringLiteral("Torrent, Usenet and web results are not eD2K downloads"));
        return out;
    }

    out.hash = md4str(fileLink->hash.data());
    const bool queuedBefore = theApp.downloadQueue->userFileByID(fileLink->hash.data()) != nullptr;
    out.added = theApp.downloadQueue->addDownloadFromED2KLink(
        link, DownloadQueue::defaultTempDir(validCategory(category)), validCategory(category), paused);
    if (!out.added && !queuedBefore) {
        // Already shared or known, or the part file could not be created.
        out.status = theApp.downloadQueue->isFileExisting(fileLink->hash.data())
            ? Status::fail(409, QStringLiteral("File is already shared or downloaded"))
            : Status::fail(500, QStringLiteral("Could not create the download"));
    }
    return out;
}

AddOutcome addDownloadFromSearch(const QString& hashHex, const QString& fileName,
                                 uint64 fileSize, const QString& rawLink, qint64 category,
                                 uint32 searchID, std::optional<bool> paused)
{
    AddOutcome out;
    if (!theApp.downloadQueue) {
        out.status = unavailable(QStringLiteral("Download queue"));
        return out;
    }

    uint8 hash[16]{};
    const bool hashOk = hexToHash(hashHex, hash);
    if (hashOk && enodemeta::isMetaHash(hash)) {
        out.status = Status::fail(400, QStringLiteral("Torrent, Usenet and web results are not eD2K downloads"));
        return out;
    }
    out.hash = hashHex;

    // Prefer the original link text when there is one: it carries the AICH hash,
    // part hashes and source hints, none of which survive a hash/name/size round-trip.
    // Rebuilding is only for search results, which never had a link — and it has to
    // re-encode the name, since a '%' or '|' in it would otherwise corrupt the link.
    const QString link = rawLink.startsWith(QStringLiteral("ed2k://"), Qt::CaseInsensitive)
        ? rawLink
        : ed2kFileLink(fileName, fileSize, hashHex);

    out.added = theApp.downloadQueue->addDownloadFromED2KLink(
        link, DownloadQueue::defaultTempDir(validCategory(category)), validCategory(category),
        paused.value_or(thePrefs.addNewFilesPaused()));

    // A rebuilt link carries nothing but hash, name and size: hand over what the search
    // result knows (MFC DownloadQueue.cpp:175-200). An already queued download gains from
    // it too, hence not gated on added.
    if (hashOk && searchID != 0 && theApp.searchList) {
        const SearchFile* result = theApp.searchList->searchFileByHash(hash, searchID);
        PartFile* file = theApp.downloadQueue->fileByID(hash);
        if (result && file)
            theApp.downloadQueue->seedFromSearchResult(file, *result);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Servers
// ---------------------------------------------------------------------------

AddServerOutcome addServer(const QString& address, uint16 port, const QString& name,
                           const QString& otherFamilyAddress)
{
    AddServerOutcome out;
    if (!theApp.serverList) {
        out.status = unavailable(QStringLiteral("ServerList"));
        return out;
    }
    if (port == 0 || address.trimmed().isEmpty() || address.contains(u'|')) {
        out.status = Status::fail(400, QStringLiteral("Invalid address or port"));
        return out;
    }

    // No DNS here. fromAddressString() keeps a hostname as a dynIP, which ServerSocket
    // re-resolves on every connect (A then AAAA).
    auto server = Server::fromAddressString(address, port);
    if (!server) {
        out.status = Status::fail(400, QStringLiteral("Invalid address or port"));
        return out;
    }
    if (!name.isEmpty())
        server->setName(name);
    if (thePrefs.manualServerHighPriority())
        server->setPreference(ServerPriority::High);

    // The other-family address of a dual-stack server (server.met entry with an IPv4
    // header plus ST_IPV6).
    if (const Address addr6 = Address::fromString(otherFamilyAddress);
        !addr6.isNull() && !server->hasDynIP() && addr6.isIPv4() != server->ipAddress().isIPv4()
        && ServerList::isGoodServerIP(addr6))
        server->addAddress(addr6);

    // addServer() drops a LAN/loopback literal under filterLANIPs with the same null a
    // duplicate gets, so a pasted 127.0.0.1 link vanished without a word. Say why, once,
    // here on the user path — not inside addServer, which server.met loads hit in bulk.
    if (!server->hasDynIP() && !ServerList::isGoodServerIP(*server)) {
        const QString text = QCoreApplication::translate("eMule::IpcClientHandler",
                                 "Server %1:%2 not added — LAN address filtered "
                                 "(\"Filter server and client LAN IPs\" is on)")
                                 .arg(argStr(server->bracketedAddress()),
                                      argStr(port));
        logWarning(text);
        out.lanFiltered = true;
        out.status = Status::fail(422, text);
        return out;
    }

    const QString key = server->address();
    out.added = theApp.serverList->addServer(std::move(server), ServerOrigin::Manual) != nullptr;
    if (!out.added) {
        // MFC parity: update name on existing duplicate if name is meaningful
        if (!name.isEmpty() && !name.startsWith(QStringLiteral("Server"))) {
            if (auto* existing = theApp.serverList->findByAddress(key, port))
                existing->setName(name);
        }
    }
    return out;
}

Server* findServer(const QString& address, uint16 port)
{
    if (!theApp.serverList)
        return nullptr;
    QString host = address.trimmed();
    if (host.startsWith(u'[') && host.endsWith(u']'))
        host = host.mid(1, host.size() - 2);
    if (const Address addr = Address::fromString(host); !addr.isNull())
        return theApp.serverList->findByIPTcp(addr, port);
    return theApp.serverList->findByAddress(host, port);
}

Status removeServer(const QString& address, uint16 port)
{
    if (!theApp.serverList)
        return unavailable(QStringLiteral("ServerList"));
    Server* server = findServer(address, port);
    if (!server)
        return Status::fail(404, QStringLiteral("Server not found"));
    theApp.serverList->removeServer(server);
    return {};
}

Status connectToServer(Server* server)
{
    if (!theApp.serverConnect)
        return unavailable(QStringLiteral("ServerConnect"));
    if (thePrefs.disableEd2k())
        return Status::fail(409, kEd2kDisabled);
    if (!BindAddress::outboundAllowed())
        return Status::fail(409, BindAddress::current().reason);

    // An explicit user action: it proceeds regardless of the "eD2K network" pref,
    // which gates auto-connect at startup only.
    if (!server) {
        theApp.serverConnect->connectToAnyServer();
        return {};
    }

    // Same server: keep the session or the attempt. Any other: connectToServer()
    // aborts the running attempt / drops the session first.
    if (theApp.serverConnect->isConnectedOrConnectingTo(server))
        return {};
    theApp.serverConnect->connectToServer(server);
    return {};
}

Status disconnectFromServer()
{
    if (!theApp.serverConnect)
        return unavailable(QStringLiteral("ServerConnect"));
    if (theApp.serverConnect->isConnecting())
        theApp.serverConnect->stopConnectionTry();
    theApp.serverConnect->disconnect();
    return {};
}

Status disconnectFromServer(Server* server)
{
    if (!server)
        return disconnectFromServer();
    if (!theApp.serverConnect)
        return unavailable(QStringLiteral("ServerConnect"));
    if (theApp.serverConnect->isConnectedOrConnectingTo(server))
        if (Status st = disconnectFromServer(); !st.ok())
            return st;
    if (!server->ed3kLink().isEmpty() && theApp.ed3kIndexDrop)
        theApp.ed3kIndexDrop(server->ed3kLink());
    return {};
}

Status connectToIndexNode(Server* server)
{
    if (!server)
        return Status::fail(404, QStringLiteral("Server not found"));
    if (server->ed3kLink().isEmpty())
        return Status::fail(409, QStringLiteral("The server names no ed3k index node"));
    if (!BindAddress::outboundAllowed())
        return Status::fail(409, BindAddress::current().reason);
    if (!theApp.ed3kIndexConnect || !theApp.ed3kIndexConnect(server->ed3kLink()))
        return Status::fail(409, QStringLiteral("ed3k is not running, or the index node link is not usable"));
    return {};
}

void importServerMetFromUrl(const QString& urlText, std::function<void(const Status&, int)> done)
{
    Status st;
    const QUrl url = checkedUrl(urlText, st);
    if (st.ok() && !theApp.serverList)
        st = unavailable(QStringLiteral("ServerList"));
    if (!st.ok()) {
        done(st, 0);
        return;
    }

    HttpFileDownload::Options opts;
    opts.preferredNames = {QStringLiteral("server.met")};
    HttpFileDownload::fetch(QCoreApplication::instance(), url, opts,
        [done = std::move(done)](const HttpFileDownload::Result& r) {
            const QByteArray& data = r.data;
            if (!r.ok || data.isEmpty()) {
                done(Status::fail(502, r.ok ? QStringLiteral("Downloaded server.met is empty")
                                            : r.error), 0);
                return;
            }
            if (!theApp.serverList) {
                done(unavailable(QStringLiteral("ServerList")), 0);
                return;
            }
            QTemporaryFile file;
            if (!file.open() || file.write(data) != data.size()) {
                done(Status::fail(500, QStringLiteral("Could not store the download")), 0);
                return;
            }
            file.flush();
            const auto before = theApp.serverList->servers().size();
            if (!theApp.serverList->addServerMetToList(file.fileName(), /*merge*/ true)) {
                done(Status::fail(422, QStringLiteral("Not a server.met file")), 0);
                return;
            }
            done({}, static_cast<int>(theApp.serverList->servers().size() - before));
        });
}

// ---------------------------------------------------------------------------
// Kad
// ---------------------------------------------------------------------------

Status startKad(const QString& host, uint16 port)
{
    auto* kad = kad::Kademlia::instance();
    if (!kad)
        return unavailable(QStringLiteral("Kademlia"));
    if (thePrefs.disableEd2k())
        return Status::fail(409, kEd2kDisabled);
    if (!BindAddress::outboundAllowed())
        return Status::fail(409, BindAddress::current().reason);
    if (thePrefs.udpPort() == 0)
        return Status::fail(409, QStringLiteral("Kad needs UDP, which is disabled (UDP port 0)"));

    // MFC starts Kad before bootstrapping from an address (KademliaWnd.cpp:282-286)
    if (!kad->isRunning())
        kad->start();
    if (!host.isEmpty() && port > 0)
        kad->bootstrap(host, port);
    return {};
}

Status stopKad()
{
    auto* kad = kad::Kademlia::instance();
    if (kad && kad->isRunning())
        kad->stop();
    return {};
}

void importKadNodesFromUrl(const QString& urlText, std::function<void(const Status&)> done)
{
    Status st;
    const QUrl url = checkedUrl(urlText, st);
    if (st.ok() && !kad::Kademlia::instance())
        st = unavailable(QStringLiteral("Kademlia"));
    if (st.ok() && !BindAddress::outboundAllowed())
        st = Status::fail(409, BindAddress::current().reason);
    if (!st.ok()) {
        done(st);
        return;
    }

    // nodes.dat mirrors are commonly gzipped; unwrapping is transparent for a plain one.
    HttpFileDownload::Options opts;
    opts.preferredNames = {QStringLiteral("nodes.dat")};
    HttpFileDownload::fetch(QCoreApplication::instance(), url, opts,
        [done = std::move(done)](const HttpFileDownload::Result& r) {
            const QByteArray& data = r.data;
            if (!r.ok || data.isEmpty()) {
                done(Status::fail(502, r.ok ? QStringLiteral("Downloaded nodes.dat is empty") : r.error));
                return;
            }
            auto* kad = kad::Kademlia::instance();
            if (!kad) {
                done(unavailable(QStringLiteral("Kademlia")));
                return;
            }
            const QString path = QDir(thePrefs.configDir()).filePath(QStringLiteral("nodes.dat"));
            if (kad->isRunning()) {
                // Running: the file on disk is rewritten on stop; read the new nodes in.
                QTemporaryFile file;
                if (!file.open() || file.write(data) != data.size()) {
                    done(Status::fail(500, QStringLiteral("Could not store the download")));
                    return;
                }
                file.flush();
                if (auto* zone = kad->getRoutingZone())
                    zone->readFile(file.fileName());
                done({});
                return;
            }
            QFile file(path);
            if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size()) {
                done(Status::fail(500, QStringLiteral("Failed to save nodes.dat: %1")
                                           .arg(file.errorString())));
                return;
            }
            file.close();
            kad->start();
            done({});
        });
}

Status recheckFirewall()
{
    // "Am I reachable" and "is my port forwarded" are the same question to a user,
    // and a stale mapping is a common reason a re-check keeps coming back negative.
    if (theApp.portMapper)
        theApp.portMapper->reprobe();

    auto* kad = kad::Kademlia::instance();
    if (!kad || !kad->isRunning())
        return Status::fail(409, QStringLiteral("Kad is not running"));

    switch (kad->recheckFirewalled()) {
    case kad::RecheckFirewallResult::Started:
        return {};
    case kad::RecheckFirewallResult::AlreadyRunning:
        return Status::fail(409, QStringLiteral("A firewall re-check is already in progress"));
    case kad::RecheckFirewallResult::LanMode:
        return Status::fail(409, QStringLiteral("Kad is running in LAN mode — firewall checks are disabled"));
    case kad::RecheckFirewallResult::NotRunning:
        break;
    }
    return Status::fail(409, QStringLiteral("Kad is not running"));
}

// ---------------------------------------------------------------------------
// Shared files
// ---------------------------------------------------------------------------

Status reloadSharedFiles(bool metaDataOnly)
{
    if (!theApp.sharedFileList)
        return unavailable(QStringLiteral("Shared file list"));
    if (metaDataOnly)
        theApp.sharedFileList->rebuildMetaData();
    else
        theApp.sharedFileList->reload();
    return {};
}

Status setSharedDirectories(const QStringList& dirsIn)
{
    QStringList dirs;
    for (const QString& entry : dirsIn) {
        const QFileInfo info(entry.trimmed());
        if (!info.isAbsolute() || !info.isDir())
            return Status::fail(400, QStringLiteral("Not an existing directory: %1").arg(entry));
        const QString path = QDir::cleanPath(info.absoluteFilePath());
        // keys, tokens and passwords; a parent is fine, shared folders are flat
        if (atOrBelowOnDisk(thePrefs.configDir(), path))
            return Status::fail(400, QStringLiteral("The config folder cannot be shared: %1").arg(entry));
        if (std::ranges::any_of(thePrefs.tempDirs(), [&path](const QString& t) { return sameOnDisk(t, path); }))
            return Status::fail(400, QStringLiteral("A temp folder cannot be shared: %1").arg(entry));
        if (!dirs.contains(path))
            dirs.append(path);
    }
    thePrefs.editSharedDirs({.dirs = dirs, .base = {}, .recursive = {}, .unshared = {}});
    if (!thePrefs.save())
        return Status::fail(500, QStringLiteral("Could not write preferences.yml"));
    if (theApp.sharedFileList)
        theApp.sharedFileList->reload();
    return {};
}

Status setSharedFilePriority(const QString& hashHex, uint8 priority, bool isAuto)
{
    uint8 hash[16]{};
    if (!hexToHash(hashHex, hash))
        return Status::fail(400, QStringLiteral("Invalid hash"));
    if (!isAuto && priority > kPrVeryLow)
        return Status::fail(400, QStringLiteral("Invalid priority"));
    // shared list first, then the download queue (a part file shares its parts)
    KnownFile* file = theApp.sharedFileList ? theApp.sharedFileList->getFileByID(hash) : nullptr;
    if (!file && theApp.downloadQueue)
        file = theApp.downloadQueue->fileByID(hash);
    if (!file)
        return Status::fail(404, QStringLiteral("File not found"));
    file->setAutoUpPriority(isAuto);
    if (isAuto)
        file->updateAutoUpPriority();
    else
        file->setUpPriority(priority);
    return {};
}

Status setSharedFileCategory(const QString& hashHex, int category)
{
    uint8 hash[16]{};
    if (!hexToHash(hashHex, hash))
        return Status::fail(400, QStringLiteral("Invalid hash"));
    if (category < 0 || category >= thePrefs.categoryCount())
        return Status::fail(400, QStringLiteral("Unknown category"));
    // shared list first, then the download queue (a part file shares its parts)
    KnownFile* file = theApp.sharedFileList ? theApp.sharedFileList->getFileByID(hash) : nullptr;
    if (!file && theApp.downloadQueue)
        file = theApp.downloadQueue->fileByID(hash);
    if (!file)
        return Status::fail(404, QStringLiteral("File not found"));
    file->setCategory(static_cast<uint32>(category));
    if (!file->isPartFile() && theApp.knownFileList)
        theApp.knownFileList->markDirty();
    return {};
}

Status setPowerShareMode(const QString& hashHex, int mode)
{
    uint8 hash[16]{};
    if (!hexToHash(hashHex, hash))
        return Status::fail(400, QStringLiteral("Invalid hash"));
    if (mode < kPowerShareDefault || mode > static_cast<int>(PowerShareMode::Auto))
        return Status::fail(400, QStringLiteral("Invalid mode"));
    KnownFile* file = theApp.sharedFileList ? theApp.sharedFileList->getFileByID(hash) : nullptr;
    if (!file)
        return Status::fail(404, QStringLiteral("File not found"));
    if (file->isPartFile())
        return Status::fail(400, QStringLiteral("PowerShare is for complete files"));
    file->setPowerShareOverride(mode);
    if (theApp.knownFileList)
        theApp.knownFileList->markDirty();
    return {};
}

Status setFileComments(const QStringList& hashHexes, const QString& commentIn, qint64 rating,
                       bool keepEmpty, int* applied)
{
    if (applied)
        *applied = 0;
    if (!theApp.sharedFileList)
        return unavailable(QStringLiteral("Shared file list"));
    if (hashHexes.isEmpty())
        return Status::fail(400, QStringLiteral("No file"));
    if (rating < -1 || rating > 5)
        return Status::fail(400, QStringLiteral("Rating out of range"));

    // All hashes first: a typo must not leave half the batch written
    std::vector<std::array<uint8, 16>> ids(static_cast<size_t>(hashHexes.size()));
    for (size_t i = 0; i < ids.size(); ++i)
        if (!hexToHash(hashHexes[static_cast<qsizetype>(i)], ids[i].data()))
            return Status::fail(400, QStringLiteral("Invalid hash"));

    // MFC's gate: an unshared file's comment is published nowhere, so OnApply skips
    // it (CommentDialog.cpp:117-121, 172-179). Its merge guards too: an empty text
    // over differing comments, and rating -1, leave that field as each file has it.
    const QString comment = commentIn.left(MAXFILECOMMENTLEN);
    int count = 0;
    for (const auto& id : ids) {
        auto* file = theApp.sharedFileList->getFileByID(id.data());
        if (!file)
            continue;
        if (!comment.isEmpty() || !keepEmpty)
            file->setFileComment(comment);
        if (rating >= 0)
            file->setFileRating(static_cast<uint32>(rating));
        ++count;
        logDebug([&]() -> QString { return QStringLiteral("Comment set for \"%1\": rating %2, \"%3\"")
                    .arg(file->fileName(), QString::number(file->getFileRating()),
                         file->getFileComment()); });
    }
    if (applied)
        *applied = count;
    if (count == 0)
        return Status::fail(404, QStringLiteral("File is not shared"));
    return {};
}

int knownTypeOf(const uint8* hash)
{
    using KT = SearchFile::KnownType;
    if (theApp.downloadQueue && theApp.downloadQueue->userFileByID(hash))
        return static_cast<int>(KT::Downloading);
    if (theApp.sharedFileList && theApp.sharedFileList->getFileByID(hash))
        return static_cast<int>(KT::Shared);
    if (theApp.knownFileList && theApp.knownFileList->findKnownFileByID(hash))
        return static_cast<int>(KT::Downloaded);
    if (theApp.knownFileList && theApp.knownFileList->isCancelledFileByID(hash))
        return static_cast<int>(KT::Cancelled);
    return static_cast<int>(KT::Unknown);
}

QString localFolderOf(const uint8* hash)
{
    // known.met keeps no path: a file no longer shared has one only while this session knows it
    if (theApp.downloadQueue) {
        if (const PartFile* pf = theApp.downloadQueue->userFileByID(hash))
            return pf->tmpPath();
    }
    if (theApp.sharedFileList) {
        if (const KnownFile* kf = theApp.sharedFileList->getFileByID(hash))
            return kf->path();
    }
    if (theApp.knownFileList) {
        if (const KnownFile* kf = theApp.knownFileList->findKnownFileByID(hash))
            return kf->path();
    }
    return {};
}

QStringList localLanguagesOf(const uint8* hash, uint8 tag)
{
    const KnownFile* kf = theApp.sharedFileList ? theApp.sharedFileList->getFileByID(hash) : nullptr;
    if (!kf && theApp.knownFileList)
        kf = theApp.knownFileList->findKnownFileByID(hash);
    return kf ? kf->getStrTagValue(tag).split(u',', Qt::SkipEmptyParts) : QStringList();
}

void findSimilarFiles(const QString& name, const QString& subjectHashHex, bool excludeSame,
                      QObject* context, std::function<void(std::vector<SimilarFile>)> done)
{
    // Nothing is indexed: names copied here (shared QStrings), scored on the pool, dropped after
    constexpr int kMinScore = 50;
    constexpr std::size_t kMaxResults = 100;
    using Key = std::array<uint8, 16>;
    struct Snapshot {
        std::vector<QString> names;
        std::vector<Key> hashes;
    };
    auto snap = std::make_shared<Snapshot>();
    Key subject{};
    const bool hasSubject = hexToHash(subjectHashHex, subject.data());
    bool sameFound = false;

    const auto take = [&](const KnownFile* f) {
        if (hasSubject && std::memcmp(f->fileHash(), subject.data(), 16) == 0) {
            sameFound = !excludeSame;   // the same file: 100 %, whatever its name
            return;
        }
        Key k{};
        std::memcpy(k.data(), f->fileHash(), 16);
        snap->names.push_back(f->fileName());
        snap->hashes.push_back(k);
    };
    // known.met holds every hashed file; unfinished downloads only the queue. Both: the download.
    if (theApp.downloadQueue) {
        for (const PartFile* pf : theApp.downloadQueue->files())
            take(pf);
    }
    if (theApp.knownFileList) {
        theApp.knownFileList->forEachFile([&](const KnownFile* f) {
            if (!theApp.downloadQueue || !theApp.downloadQueue->userFileByID(f->fileHash()))
                take(f);
        });
    }

    QThreadPool::globalInstance()->start([snap, query = name, sameFound, subject, guard = QPointer(context),
                                          done = std::move(done)] {
        auto matches = std::make_shared<std::vector<SimilarNames::Match>>(
            SimilarNames::rank(query, snap->names, kMinScore, kMaxResults));
        QMetaObject::invokeMethod(qApp, [snap, matches, sameFound, subject, guard, done] {
            if (!guard)
                return;
            std::vector<SimilarFile> rows;
            const auto add = [&rows](const uint8* hash, int score) {
                const KnownFile* f = theApp.downloadQueue ? theApp.downloadQueue->userFileByID(hash) : nullptr;
                if (!f && theApp.knownFileList)
                    f = theApp.knownFileList->findKnownFileByID(hash);
                if (!f)
                    return;   // gone while scoring
                rows.push_back({f->fileName(), encodeBase16(std::span<const uint8>(hash, 16)),
                                static_cast<uint64>(f->fileSize()), localFolderOf(hash), knownTypeOf(hash), score});
            };
            if (sameFound)
                add(subject.data(), 100);
            for (const SimilarNames::Match& m : *matches)
                add(snap->hashes[m.index].data(), m.score);
            done(std::move(rows));
        }, Qt::QueuedConnection);
    });
}

void backupConfig(const QString& destParent, bool allowReadable, QObject* context,
                  std::function<void(const BackupOutcome&)> done)
{
    // never where others could fetch it
    const QStringList refusedRoots = thePrefs.sharedDirs() + thePrefs.allIncomingDirs() + thePrefs.tempDirs()
                                     + QStringList{thePrefs.btDownloadDir(), thePrefs.usenetTempDir(),
                                                   thePrefs.hosterProxyTempDir()};
    // the latest settings first; queued saves are flushed on the worker
    thePrefs.save();
    QThreadPool::globalInstance()->start([dest = QDir::fromNativeSeparators(destParent.trimmed()),
                                          configDir = thePrefs.configDir(), refusedRoots, allowReadable,
                                          guard = QPointer(context), done = std::move(done)] {
        BackgroundFileWriter::instance().flush();
        const auto result = ConfigBackup::run(configDir, dest, refusedRoots, allowReadable);
        BackupOutcome out;
        if (result)
            out = {{}, false, result->folder, result->files, static_cast<qint64>(result->bytes), result->failed};
        else
            out = {result.error().text, result.error().readable, {}, 0, 0, 0};
        QMetaObject::invokeMethod(qApp, [guard, done, out] {
            if (guard)
                done(out);
        }, Qt::QueuedConnection);
    });
}

void inspectConfigBackup(const QString& folder, QObject* context,
                         std::function<void(const std::expected<ConfigBackupInfo, QString>&)> done)
{
    QThreadPool::globalInstance()->start([dir = QDir::fromNativeSeparators(folder.trimmed()),
                                          configDir = thePrefs.configDir(), guard = QPointer(context),
                                          done = std::move(done)] {
        QMetaObject::invokeMethod(qApp, [guard, done, info = ConfigBackup::inspect(dir, configDir)] {
            if (guard)
                done(info);
        }, Qt::QueuedConnection);
    });
}

void stageConfigRestore(const QString& folder, std::function<void(const QString& error)> done)
{
    static bool busy = false;   // core main thread
    if (busy) {
        done(QStringLiteral("a restore is being prepared already"));
        return;
    }
    busy = true;
    QThreadPool::globalInstance()->start([dir = QDir::fromNativeSeparators(folder.trimmed()),
                                          configDir = thePrefs.configDir(), done = std::move(done)] {
        const auto staged = ConfigBackup::stage(dir, configDir);
        QMetaObject::invokeMethod(qApp, [done, error = staged ? QString() : staged.error()] {
            busy = false;
            done(error);
        }, Qt::QueuedConnection);
    });
}

Status sendChatMessage(const QString& hashHex, const QString& message)
{
    if (!theApp.clientList)
        return Status::fail(503, QStringLiteral("ClientList unavailable"));
    std::array<uint8, 16> hash{};
    if (hashHex.size() != 32 || decodeBase16(hashHex, hash.data(), 16) != 16)
        return Status::fail(400, QStringLiteral("Invalid hash"));

    auto* client = theApp.clientList->findByUserHash(hash.data(), 0, 0);
    if (client && client->socket() && client->socket()->isConnected()) {
        client->sendChatMessage(message);
        return {};
    }
    // Offline friend with an address or Kad ID: park the text and dial (Friend decides)
    if (theApp.friendList) {
        if (Friend* f = theApp.friendList->searchFriend(hash.data()); f && f->sendOrQueueChatMessage(message))
            return {};
    }
    // A known client that is not connected: park and dial (MFC ChatSelector.cpp:314-322)
    if (client) {
        client->setPendingChatMessage(message);
        if (client->tryToConnect(true))
            return {};
        (void)client->takePendingChatMessage();
    }
    return Status::fail(404, QStringLiteral("Client not found or not connected"));
}

} // namespace eMule::ops
