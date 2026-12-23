#include "pch.h"
/// @file DownloadClient.cpp
/// @brief UpDownClient download methods — file requests, block transfer, source swapping.
///
/// Ported from MFC srchybrid/DownloadClient.cpp.
/// Methods of UpDownClient related to download functionality.

#include "client/UpDownClient.h"
#include "client/ClientList.h"
#include "client/ClientCredits.h"
#include "client/DeadSourceList.h"
#include "app/AppContext.h"
#include "crypto/AICHHashSet.h"
#include "crypto/FileIdentifier.h"
#include "files/KnownFile.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "net/EMSocket.h"
#include "net/ClientUDPSocket.h"
#include "net/IPv6SourcePin.h"
#include "net/ListenSocket.h"
#include "net/Packet.h"
#include "net/natt/NatRendezvous.h"
#include "prefs/Preferences.h"
#include "stats/Statistics.h"
#include "transfer/DownloadQueue.h"
#include "utils/DiskPool.h"
#include "utils/Log.h"
#include "utils/TimeUtils.h"
#include "utils/ArgStr.h"


#include <QCoreApplication>
#include <QPointer>
#include <QThreadPool>

#include <zlib.h>
#include <algorithm>

namespace eMule {

namespace {
// a hard ed3k failure is tried again on an eD2K contact this long after it (not a dial)
constexpr uint64 ED3K_RETRY_AFTER = MIN2MS(20);
} // namespace

// ===========================================================================
// askForDownload
// ===========================================================================

bool UpDownClient::askForDownload()
{
    // MFC srchybrid/DownloadClient.cpp:177-214.

    // We are about to re-ask over TCP while a UDP re-ask is still outstanding, so that
    // datagram is never going to be answered — charge it. This is what feeds
    // udpReaskForDownload()'s own 30%-failure abort and the statistics reading.
    // MFC srchybrid/DownloadClient.cpp:179-183.
    if (m_udpPending) {
        ++m_failedUDPPackets;
        if (theApp.downloadQueue)
            theApp.downloadQueue->addFailedUDPFileReasks();
        m_udpPending = false;
    }

    if (!m_reqFile) {
        logDebug([&]() -> QString { return QStringLiteral("askForDownload: no reqFile for %1").arg(userName()); });
        return false;
    }

    if (m_downloadState == DownloadState::Downloading) {
        logDebug([&]() -> QString { return QStringLiteral("askForDownload: already downloading from %1").arg(userName()); });
        return false;
    }

    // Check if already waiting on queue
    if (m_downloadState == DownloadState::OnQueue)
        return false;

    if (m_socket && m_socket->isConnected()) {
        // Already connected — none of the special cases below can apply, so just stamp the
        // clock and go. MFC srchybrid/DownloadClient.cpp:185-186.
        m_lastTriedToConnect = getTickCount();
    } else {
        if (theApp.listenSocket && theApp.listenSocket->tooManySockets()) {
            // A real state rather than a bare false, so the source shows why it is idle and
            // is retried when connections free up. MFC srchybrid/DownloadClient.cpp:188-192.
            if (m_downloadState != DownloadState::TooManyConns)
                setDownloadState(DownloadState::TooManyConns);
            return false;
        }

        // Stamp only. MFC has no time gate in either AskForDownload or TryToConnect
        // (srchybrid/DownloadClient.cpp:193); the throttle is the caller's — the re-ask
        // window plus 20 minutes per source, both in PartFile::process(). The one-minute
        // gate that used to live here was ours, and only needed because process() had
        // neither of those.
        m_lastTriedToConnect = getTickCount();

        // An IPv6-reachable LowID source is dialled directly, like a HighID one
        if (hasLowID() && lastAskedTime() > 0 && !canDialIPv6()) {
            // It is already on *our* upload queue, so it will re-ask us of its own accord
            // when its rank comes up. Waiting up to 20 minutes for that costs nothing and
            // saves a callback — MFC srchybrid/DownloadClient.cpp:195-201.
            if (m_uploadState == UploadState::OnUploadQueue && !m_reaskPending) {
                setDownloadState(DownloadState::OnQueue);
                m_reaskPending = true;
                return false;
            }

            // Low-ID to Low-ID: keep the source rather than dropping it, in the hope that
            // one of the two IDs changes. PartFile::process() revives it from this state.
            // MFC srchybrid/DownloadClient.cpp:202-208.
            if (!theApp.canDoCallback(this)
                && !(theApp.natRendezvous && theApp.natRendezvous->canStart(*this))) {
                if (m_downloadState != DownloadState::LowToLowIP)
                    setDownloadState(DownloadState::LowToLowIP);
                m_reaskPending = true;
                return false;
            }
        }
    }

    // MFC srchybrid/DownloadClient.cpp:211-213: give a better file a chance before we spend
    // the connection, then commit to the state the connection will complete into.
    swapToAnotherFile(QStringLiteral("A4AF check before TCP file re-ask. askForDownload()"),
                      true, false, false, nullptr, true, true);

    // ed3k Protocol.md §14.2/§14.4: a derived user hash is tried over ed3k first; a peer
    // reached there is used over ed3k only. Not MFC.
    if (theApp.ed3kHint && m_reqFile && m_ed3kRoute != Ed3kRoute::Failed) {
        const bool connected = m_socket && m_socket->isConnected();
        if (m_ed3kRoute == Ed3kRoute::Preferred) {
            if (!connected) {
                if (m_downloadState != DownloadState::None)
                    setDownloadState(DownloadState::None);
                return false;
            }
        } else if (offerEd3kHint(!connected) && !connected) {
            // connected: eD2K goes on alongside; else it waits for the answer
            setDownloadState(DownloadState::Connecting);
            m_connectingState = ConnectingState::Ed3kHint;
            logDebug([&]() -> QString { return QStringLiteral("askForDownload: ed3k first for %1").arg(userName()); });
            return true;
        }
    }

    setDownloadState(DownloadState::Connecting);
    return tryToConnect();
}

// ===========================================================================
// setEd3kRoute
// ===========================================================================

void UpDownClient::setEd3kRoute(Ed3kRoute route)
{
    m_ed3kRoute = route;
    // unreachable / not found / WRONG_PEER: retried after a later eD2K contact
    m_ed3kFailedAt = route == Ed3kRoute::Failed ? getTickCount() : 0;
    if (m_connectingState != ConnectingState::Ed3kHint) {
        // answered while queued or downloading on eD2K (hint from hello / UDP re-ask): ed3k
        // only (§14.4 MUST), so a running eD2K transfer ends too
        if (route == Ed3kRoute::Preferred && m_downloadState == DownloadState::Downloading)
            sendCancelTransfer();
        if (route == Ed3kRoute::Preferred
            && (m_downloadState == DownloadState::OnQueue || m_downloadState == DownloadState::Downloading))
            setDownloadState(DownloadState::None);
        return;
    }
    if (route == Ed3kRoute::Pending)
        return;
    m_connectingState = ConnectingState::None;
    if (route == Ed3kRoute::Preferred) {
        // downloaded over ed3k: idle here, kept as a source
        if (m_downloadState == DownloadState::Connecting)
            setDownloadState(DownloadState::None);
        return;
    }
    // MUST fall back to eD2K and keep the source (§14.2)
    if (m_reqFile)
        setDownloadState(DownloadState::Connecting);
    (void)tryToConnect();
}

// ===========================================================================
// isSourceRequestAllowed
// ===========================================================================

bool UpDownClient::isSourceRequestAllowed() const
{
    return isSourceRequestAllowed(m_reqFile);
}

bool UpDownClient::isSourceRequestAllowed(PartFile* partFile, bool sourceExchangeCheck) const
{
    // MFC DownloadClient.cpp:217-260, which weighs how rare the file is against how long
    // ago we asked. The port used to apply one flat 40-minute gate per client and per
    // file, with no soft cap at all, so it kept asking for sources well past it.
    if (!partFile || !m_reqFile)
        return false;
    if (!extProtocolAvailable() || !(supportsSourceExchange2() || m_sourceExchange1Ver > 1))
        return false;

    const uint64 curTick = getTickCount() + CONNECTION_LATENCY;
    const uint64 timePassedClient = curTick - m_lastAskedForSources;
    const uint64 timePassedFile = curTick - partFile->lastAnsweredTime();
    const bool neverAskedBefore = (m_lastAskedForSources == 0);

    // A file we are not currently asking this peer about would gain one source if it
    // said yes, so count that in before comparing (MFC DownloadClient.cpp:226-227).
    uint32 sources = static_cast<uint32>(partFile->sourceCount());
    uint32 validSources = static_cast<uint32>(partFile->validSourcesCount());
    if (partFile != m_reqFile) {
        ++sources;
        ++validSources;
    }
    const uint32 reqValidSources = static_cast<uint32>(m_reqFile->validSourcesCount());

    if (m_reqFile->maxSourcePerFileSoft() <= sources)
        return false;

    // The A4AF terms only bite when the caller is weighing a swap; asking about the file
    // we already requested skips them.
    const bool thisFile = (!sourceExchangeCheck || partFile == m_reqFile);
    const bool clientGateOpen = neverAskedBefore || timePassedClient > SOURCECLIENTREASKS;
    const bool commonGateOpen = neverAskedBefore
        || timePassedClient > SOURCECLIENTREASKS * MINCOMMONPENALTY;
    // MFC's ratio of the two re-ask intervals (40 min / 5 min).
    const uint32 reaskRatio = SOURCECLIENTREASKS / SOURCECLIENTREASKF;
    const bool worseThanReqFile = validSources < reaskRatio && validSources < reqValidSources;

    // Very rare file: ask as soon as the per-client gate opens.
    if (!m_completeSource && clientGateOpen && sources <= RARE_FILE / 5
        && (thisFile || (validSources < reqValidSources && reqValidSources > 3))) {
        return true;
    }

    // Rare file: also needs the short per-file gate.
    if (!m_completeSource && clientGateOpen
        && (sources <= RARE_FILE || (thisFile && sources <= RARE_FILE / 2 + validSources))
        && timePassedFile > SOURCECLIENTREASKF
        && (thisFile || worseThanReqFile)) {
        return true;
    }

    // Common file: both gates stretched by the penalty factor.
    return commonGateOpen
        && timePassedFile > SOURCECLIENTREASKF * MINCOMMONPENALTY
        && (thisFile || worseThanReqFile);
}

// ===========================================================================
// sendFileRequest — MFC DownloadClient.cpp
// ===========================================================================

void UpDownClient::sendFileRequest()
{
    if (!m_socket || !m_reqFile)
        return;

    // MFC: swap to another file first, in case a better A4AF is available.
    // doSwap() leaves the source stateless, but the connection it is asking over is
    // as live for the new file as for the old one — and unlike MFC's, the answer
    // handlers here act only on a Connected source.
    const DownloadState stateBeforeSwap = m_downloadState;
    if (swapToAnotherFile(QStringLiteral("A4AF check before TCP file re-ask. sendFileRequest()"),
                          true, false, false, nullptr, true, true))
        setDownloadState(stateBeforeSwap);
    if (!m_reqFile)
        return;
    ++m_askedCountDown;   // MFC DownloadClient.cpp:271

    logDebug([&]() -> QString { return QStringLiteral("sendFileRequest: reqFile=%1")
                 .arg(m_reqFile ? m_reqFile->fileName() : QStringLiteral("null")); });

    const bool useMultiPacket = supportMultiPacket() || supportsFileIdentifiers();
    if (thePrefs.logRawSocketPackets())
        logDebug([&]() -> QString { return QStringLiteral("sendFileRequest: %1 path for file=%2 multiPacket=%3 extMultiPacket=%4 fileIdent=%5")
                     .arg(argStr(useMultiPacket ? QStringLiteral("multipacket") : QStringLiteral("individual")),
                          argStr(m_reqFile->fileName()),
                          argStr(supportMultiPacket()),
                          argStr(supportExtMultiPacket()),
                          argStr(supportsFileIdentifiers())); });

    if (useMultiPacket) {
        // --- Multipacket path (MFC DownloadClient.cpp SendFileRequest) ---
        SafeMemFile data;
        uint8 opcode;

        if (supportsFileIdentifiers()) {
            m_reqFile->fileIdentifier().writeIdentifier(data);
            opcode = OP_MULTIPACKET_EXT2;
        } else {
            data.writeHash16(m_reqFile->fileHash());
            if (supportExtMultiPacket()) {
                data.writeUInt64(static_cast<uint64>(m_reqFile->fileSize()));
                opcode = OP_MULTIPACKET_EXT;
            } else {
                opcode = OP_MULTIPACKET;
            }
        }

        // Sub-request: OP_REQUESTFILENAME + extended info
        data.writeUInt8(OP_REQUESTFILENAME);
        if (extendedRequestsVer() > 0) {
            m_reqFile->writePartStatus(data);
            if (extendedRequestsVer() > 1)
                m_reqFile->writeCompleteSourcesCount(data);
        }

        // Sub-request: OP_SETREQFILEID, for the part status. Not for a single-part
        // file: whoever shares that has all of it — processFileInfo() fills the
        // status in (MFC DownloadClient.cpp:303-304).
        if (m_reqFile->partCount() > 1)
            data.writeUInt8(OP_SETREQFILEID);

        if (isEmuleClient()) {
            setRemoteQueueFull(true);
            setRemoteQueueRank(0);
        }

        // Sub-request: OP_REQUESTSOURCES / OP_REQUESTSOURCES2
        if (isSourceRequestAllowed()) {
            if (supportsSourceExchange2()) {
                data.writeUInt8(OP_REQUESTSOURCES2);
                // Ask for the Extended-SX version (1) when the peer supports it, so it
                // answers with the tag-block format that can carry IPv6 sources.
                data.writeUInt8(supportsExtendedXS() ? SOURCEEXCHANGEEXT_VERSION
                                                     : SOURCEEXCHANGE2_VERSION);
                const uint16 sxOptions = 0;
                data.writeUInt16(sxOptions);
            } else {
                data.writeUInt8(OP_REQUESTSOURCES);
            }
            m_reqFile->setLastAnsweredTimeTimeout();
            setLastAskedForSourcesTime();
        }

        // Sub-request: OP_AICHFILEHASHREQ (deprecated with file identifiers)
        if (isSupportingAICH() && !supportsFileIdentifiers())
            data.writeUInt8(OP_AICHFILEHASHREQ);

        auto packet = std::make_unique<Packet>(data, OP_EMULEPROT, opcode);
        sendPacket(std::move(packet));
    } else {
        // --- Old separate-packets path (non-multipacket clients) ---

        // OP_REQUESTFILENAME with extended info
        {
            SafeMemFile fnData;
            fnData.writeHash16(m_reqFile->fileHash());
            if (extendedRequestsVer() > 0) {
                m_reqFile->writePartStatus(fnData);
                if (extendedRequestsVer() > 1)
                    m_reqFile->writeCompleteSourcesCount(fnData);
            }
            auto fnPacket = std::make_unique<Packet>(fnData, OP_EDONKEYPROT, OP_REQUESTFILENAME);
            sendPacket(std::move(fnPacket));
        }

        // OP_SETREQFILEID, for multi-part files only (MFC DownloadClient.cpp:370).
        if (m_reqFile->partCount() > 1) {
            SafeMemFile idData;
            idData.writeHash16(m_reqFile->fileHash());
            auto idPacket = std::make_unique<Packet>(idData, OP_EDONKEYPROT, OP_SETREQFILEID);
            sendPacket(std::move(idPacket));
        }

        if (isEmuleClient()) {
            setRemoteQueueFull(true);
            setRemoteQueueRank(0);
        }

        // Source exchange
        if (isSourceRequestAllowed()) {
            if (supportsSourceExchange2()) {
                auto sxPacket = std::make_unique<Packet>(OP_REQUESTSOURCES2, 19, OP_EMULEPROT);
                sxPacket->pBuffer[0] = static_cast<char>(
                    supportsExtendedXS() ? SOURCEEXCHANGEEXT_VERSION : SOURCEEXCHANGE2_VERSION);
                pokeUInt16(reinterpret_cast<uint8*>(sxPacket->pBuffer + 1), 0);
                std::memcpy(sxPacket->pBuffer + 3, m_reqFile->fileHash(), 16);
                sendPacket(std::move(sxPacket));
            } else {
                auto sxPacket = std::make_unique<Packet>(OP_REQUESTSOURCES, 16, OP_EMULEPROT);
                std::memcpy(sxPacket->pBuffer, m_reqFile->fileHash(), 16);
                sendPacket(std::move(sxPacket));
            }
            m_reqFile->setLastAnsweredTimeTimeout();
            setLastAskedForSourcesTime();
        }

        // AICH file hash request
        if (isSupportingAICH()) {
            auto aichPacket = std::make_unique<Packet>(OP_AICHFILEHASHREQ, 16, OP_EMULEPROT);
            std::memcpy(aichPacket->pBuffer, m_reqFile->fileHash(), 16);
            sendPacket(std::move(aichPacket));
        }
    }

    // MFC DownloadClient.cpp:424 — the re-ask baseline is stamped at the *end*, after the
    // source request has had its chance to read the pre-request timings.
    setLastAskedTime();
}

// ===========================================================================
// sendStartupLoadReq
// ===========================================================================

void UpDownClient::sendStartupLoadReq()
{
    if (!m_socket || !m_reqFile)
        return;

    // We are asking for a queue slot, so a rank answer is now expected (MFC
    // DownloadClient.cpp:433). Anything that arrives without this flag set is
    // unsolicited and feeds the flood detector.
    m_queueRankPending = true;
    m_unaskQueueRankRecv = 0;

    auto packet = std::make_unique<Packet>(OP_STARTUPLOADREQ, 16);
    std::memcpy(packet->pBuffer, m_reqFile->fileHash(), 16);
    packet->prot = OP_EDONKEYPROT;
    sendPacket(std::move(packet));
    setDownloadState(DownloadState::OnQueue);
}

// ===========================================================================
// processFileInfo
// ===========================================================================

void UpDownClient::processFileInfo(SafeMemFile& data, PartFile* file)
{
    // Read filename from peer response
    const QString filename = data.readString(m_unicodeSupport);
    m_clientFilename = filename;

    if (file && file->fileName().isEmpty())
        file->setFileName(filename, true);

    // A single-part file is not asked for its status: whoever answers the name
    // request shares it, so has it all (MFC DownloadClient.cpp:467-496).
    if (!file || file->partCount() != 1)
        return;
    m_partCount = 1;
    m_partStatus.assign(1, 1);
    m_completeSource = true;
    requestHashSetOrUploadSlot(file);
    file->updatePartsInfo();
}

void UpDownClient::requestHashSetOrUploadSlot(PartFile* file)
{
    // only while this connection is the one asking
    if (m_downloadState != DownloadState::Connected && m_downloadState != DownloadState::Connecting)
        return;
    if (file->isMD4HashsetNeeded()
        || (file->isAICHPartHashsetNeeded() && supportsFileIdentifiers()
            && reqFileAICHHash() != nullptr
            && *reqFileAICHHash() == file->fileIdentifier().getAICHHash())) {
        sendHashSetRequest();
    } else {
        sendStartupLoadReq();
    }
}

// ===========================================================================
// processFileStatus
// ===========================================================================

void UpDownClient::processFileStatus(bool udpPacket, SafeMemFile& data, PartFile* file)
{
    // The count on the wire is the ED2K one (size/PARTSIZE + 1). Our own part count is
    // one lower for a size that is an exact multiple of PARTSIZE, so the two must not be
    // conflated — MFC DownloadClient.cpp:515-540 checks the ED2K count and then sizes
    // the status array with GetPartCount().
    const uint16 wirePartCount = data.readUInt16();

    if (wirePartCount == 0) {
        // Complete file — all parts available
        m_completeSource = true;
        m_partStatus.clear();
        m_partCount = file ? file->partCount() : 0;
    } else {
        if (file && file->ed2kPartCount() != wirePartCount) {
            logDebug([&]() -> QString { return QStringLiteral("processFileStatus: wrong part count recv=%1 expected=%2")
                           .arg(wirePartCount).arg(file->ed2kPartCount()); });
            m_partCount = 0;
            // MFC DownloadClient.cpp:527-536 throws: the bitmap stays unread, so whatever
            // follows (REASKACK rank, next multipacket sub-answer) cannot be parsed
            throw FileException("processFileStatus: wrong part number");
        }

        m_completeSource = false;
        m_partCount = file ? file->partCount() : wirePartCount;

        // Framed by the ED2K count, which is what the sender wrote. MFC reads only
        // ceil(partCount/8) bytes here and so loses the stream alignment for whatever
        // follows when the extra ED2K part starts a new byte.
        const uint16 byteCount = (wirePartCount + 7) / 8;
        if (data.length() - data.position() < byteCount) {
            // Truncated bitmap — MFC's ReadUInt8 throws here
            m_partStatus.clear();
            m_partCount = 0;
            throw FileException("processFileStatus: truncated part bitmap");
        }
        std::vector<uint8> bitmap(byteCount);
        data.read(bitmap.data(), byteCount);

        m_partStatus.assign(m_partCount, 0);
        bool allAvailable = true;
        for (uint16 i = 0; i < m_partCount; ++i) {
            m_partStatus[i] = (bitmap[i / 8] & (1 << (i % 8))) ? 1 : 0;
            if (!m_partStatus[i])
                allAvailable = false;
        }

        if (allAvailable)
            m_completeSource = true;
    }

    if (!file)
        return;

    // MFC: Check if this source has any parts we still need
    bool partsNeeded = m_completeSource;
    if (!partsNeeded) {
        for (uint16 i = 0; i < m_partCount; ++i) {
            if (m_partStatus[i] && !file->isComplete(i)) {
                partsNeeded = true;
                break;
            }
        }
    }

    if (udpPacket) {
        // A UDP answer changes the state and nothing else: no swap (the caller
        // goes on with this file), no TCP request. MFC DownloadClient.cpp:565-568.
        setDownloadState(partsNeeded ? DownloadState::OnQueue : DownloadState::NoNeededParts);
    } else if (!partsNeeded) {
        setDownloadState(DownloadState::NoNeededParts);
        swapToAnotherFile(
            QStringLiteral("A4AF for NNP file. processFileStatus() TCP"),
            true, false, false, nullptr, true, true);
    } else {
        requestHashSetOrUploadSlot(file);
    }

    // Availability and the complete-source estimate are rebuilt from every source, which
    // is also what keeps the frequencies from drifting when a source re-reports its
    // status. MFC DownloadClient.cpp:580.
    file->updatePartsInfo();
}

// ===========================================================================
// processHashSet
// ===========================================================================

void UpDownClient::processHashSet(const uint8* data, uint32 size, bool fileIdentifiers)
{
    // MFC DownloadClient.cpp:712-768. OP_HASHSETANSWER2 is FileIdentifier + options +
    // hashsets; OP_HASHSETANSWER is hash(16) + count(2) + N×hash(16).
    // Every refusal below throws, as MFC: the socket's handler disconnects the peer.
    if (!m_hashsetRequestingMD4 && (!fileIdentifiers || !m_hashsetRequestingAICH))
        throw FileException("unrequested hashset");
    if (!data || size < 16)
        throw FileException("hashset answer too short");
    if (!m_reqFile) {
        m_hashsetRequestingMD4 = false;
        m_hashsetRequestingAICH = false;
        checkFailedFileIdReqs(data);
        throw FileException("hashset answer without a requested file");
    }

    SafeMemFile file(data, size);
    auto& ident = m_reqFile->fileIdentifier();

    if (fileIdentifiers) {
        FileIdentifierSA headerIdent;
        if (!headerIdent.readIdentifier(file) || !ident.compareRelaxed(headerIdent)) {
            m_hashsetRequestingMD4 = false;
            m_hashsetRequestingAICH = false;
            checkFailedFileIdReqs(data);   // MFC DownloadClient.cpp:727
            throw FileException("hashset answer for another file (ProcessHashSet2)");
        }

        // In/out: what we asked for goes in, what was actually delivered comes out.
        // Passing false here made the reader skip every hashset as unrequested.
        bool md4 = m_hashsetRequestingMD4;
        bool aich = m_hashsetRequestingAICH;
        if (!ident.readHashSetsFromPacket(file, md4, aich)) {
            if (m_hashsetRequestingMD4)
                m_reqFile->setMD4HashsetNeeded(true);
            if (m_hashsetRequestingAICH)
                m_reqFile->setAICHPartHashsetNeeded(true);
            m_hashsetRequestingMD4 = false;
            m_hashsetRequestingAICH = false;
            throw FileException("corrupt hashset");   // MFC :739
        }

        if (m_hashsetRequestingMD4 && !md4) {
            logDebug([&]() -> QString { return QStringLiteral("processHashSet: %1 did not deliver the MD4 hashset for %2")
                         .arg(userName(), m_reqFile->fileName()); });
            m_reqFile->setMD4HashsetNeeded(true);
        }
        if (m_hashsetRequestingAICH && !aich) {
            logDebug([&]() -> QString { return QStringLiteral("processHashSet: %1 did not deliver the AICH part hashset for %2")
                         .arg(userName(), m_reqFile->fileName()); });
            m_reqFile->setAICHPartHashsetNeeded(true);
        }
        if (md4 || aich)
            m_reqFile->hashsetReceived();
    } else if (!md4equ(data, m_reqFile->fileHash())) {
        m_hashsetRequestingMD4 = false;
        checkFailedFileIdReqs(data);   // MFC DownloadClient.cpp:758
        throw FileException("hashset answer for another file (ProcessHashSet)");
    } else if (!ident.loadMD4HashsetFromFile(file, true)) {
        // Verifies count and root hash against ours
        m_reqFile->setMD4HashsetNeeded(true);
        m_hashsetRequestingMD4 = false;
        throw FileException("bad MD4 hashset");   // MFC :763
    } else {
        m_reqFile->hashsetReceived();
    }

    m_hashsetRequestingMD4 = false;
    m_hashsetRequestingAICH = false;

    if (thePrefs.logRawSocketPackets())
        logDebug([&]() -> QString { return QStringLiteral("processHashSet: state=%1 reqFile=%2")
                     .arg(static_cast<int>(m_downloadState))
                     .arg(m_reqFile ? m_reqFile->fileName() : QStringLiteral("null")); });

    // If hashset obtained, proceed with download — MFC: transition to
    // OnQueue before sending OP_STARTUPLOADREQ so that the subsequent
    // OP_ACCEPTUPLOADREQ will be processed correctly by processAcceptUpload().
    if (m_downloadState == DownloadState::ReqHashSet) {
        setDownloadState(DownloadState::OnQueue);
        sendStartupLoadReq();
    }
}

// ===========================================================================
// processAcceptUpload
// ===========================================================================

void UpDownClient::processAcceptUpload()
{
    // An accept is normally followed by a rank update — expect one (MFC
    // DownloadClient.cpp:1964).
    m_queueRankPending = true;
    logDebug([&]() -> QString { return QStringLiteral("processAcceptUpload: downloadState=%1 from %2")
                 .arg(static_cast<int>(m_downloadState)).arg(userName()); });

    // MFC: Check file is valid and ready for download
    if (m_reqFile && !m_reqFile->isStopped() &&
        (m_reqFile->status() == PartFileStatus::Ready ||
         m_reqFile->status() == PartFileStatus::Empty))
    {
        m_sentCancelTransfer = false;  // MFC: SetSentCancelTransfer(0)

        if (m_downloadState == DownloadState::OnQueue) {
            // Its last sessions gave us nothing; not again just yet. It keeps its
            // place as a source and is asked again after the pause.
            if (isDownloadCoolingDown()) {
                logDebug([&]() -> QString { return QStringLiteral("processAcceptUpload: %1 is cooling down, declining").arg(userName()); });
                if (auto* ledger = fruitlessLedger())
                    ledger->noteDeclinedAccept(userHash(), getTickCount());
                sendCancelTransfer();
                return;
            }
            logDebug(QStringLiteral("processAcceptUpload: state → Downloading, sending block requests"));
            // also forgets the last part asked: a part left nearly done goes first (#337)
            startDownload();
        }
    } else {
        // File is stopped or invalid — cancel the transfer
        logDebug(QStringLiteral("processAcceptUpload: file not ready, sending cancel"));
        sendCancelTransfer();
        setDownloadState(m_reqFile == nullptr || m_reqFile->isStopped()
                             ? DownloadState::None : DownloadState::OnQueue);
    }
}

// ===========================================================================
// addRequestForAnotherFile
// ===========================================================================

bool UpDownClient::addRequestForAnotherFile(PartFile* file)
{
    if (!file)
        return false;

    // A file this source has already told us it has no needed parts of is not a
    // candidate. MFC srchybrid/DownloadClient.cpp:585.
    if (isInNoNeededList(file))
        return false;

    // Check if already in other requests list
    for (const auto* f : m_otherRequests) {
        if (f == file)
            return false;
    }

    m_otherRequests.push_back(file);

    // Both sides of the relation, as MFC does (DownloadClient.cpp:589). The file's list
    // is what the GUI shows and what swapToAnotherFile() and removeSource() walk, so a
    // one-sided add left the A4AF invisible to everything but this client.
    auto& a4afList = file->a4afSrcList();
    if (std::ranges::find(a4afList, this) == a4afList.end())
        a4afList.push_back(this);

    return true;
}

// ===========================================================================
// setReqFile
// ===========================================================================

void UpDownClient::setReqFile(PartFile* f)
{
    // A reservation names its holder; one left behind in the old file would outlive
    // this client there and keep the block from everyone else meanwhile.
    if (m_reqFile && m_reqFile != f && !m_pendingBlocks.empty())
        clearDownloadBlockRequests();
    m_reqFile = f;
}

// ===========================================================================
// clearDownloadBlockRequests
// ===========================================================================

void UpDownClient::clearDownloadBlockRequests()
{
    for (auto* pending : m_pendingBlocks) {
        // MFC: CPartFile::RemoveBlockFromList — return block range to the
        // PartFile so getNextRequestedBlock() can re-issue it to another source.
        if (m_reqFile && pending->block) {
            m_reqFile->removeBlockFromList(pending->block);
        }
        clearPendingBlockRequest(pending);
        delete pending;
    }
    m_pendingBlocks.clear();
}

// ===========================================================================
// createBlockRequests
// ===========================================================================

void UpDownClient::createBlockRequests(int blockCount, int maxPending)
{
    if (!m_reqFile || blockCount <= 0)
        return;

    // eMule 2026 bandwidth: 3x headroom for deep pipelines on fast links. MFC default: 2 * blockCount
    const int pendingCount = static_cast<int>(m_pendingBlocks.size());
    if (maxPending < 0 && pendingCount > 3 * blockCount)
        return;

    // Subtract unqueued (not-yet-sent) blocks from request count
    for (const auto* p : m_pendingBlocks)
        blockCount -= static_cast<int>(p->queued == 0);
    if (maxPending >= 0)
        blockCount = std::min(blockCount, maxPending - pendingCount);

    if (blockCount <= 0)
        return;

    std::vector<Requested_Block_Struct*> blocks(static_cast<size_t>(blockCount), nullptr);
    int count = blockCount;

    if (m_reqFile->getNextRequestedBlock(this, blocks.data(), count)) {
        for (int i = 0; i < count; ++i) {
            auto* pending = new Pending_Block_Struct;
            pending->block = blocks[static_cast<size_t>(i)];
            pending->queued = 0; // not yet sent, sendBlockRequests will mark as sent
            m_pendingBlocks.push_back(pending);
        }
    }
}

// ===========================================================================
// sendBlockRequests
// ===========================================================================

void UpDownClient::sendBlockRequests()
{
    if (!m_socket) {
        logDebug(QStringLiteral("sendBlockRequests: no socket"));
        return;
    }

    if (m_downloadState != DownloadState::Downloading) {
        logDebug([&]() -> QString { return QStringLiteral("sendBlockRequests: wrong state %1").arg(static_cast<int>(m_downloadState)); });
        return;
    }

    if (!m_reqFile)
        return;

    // MFC resets the block-receive timer here to prevent download timeout
    // before the first block arrives (especially on slow connections)
    m_lastBlockReceived = getTickCount();

    // Dynamic block count based on download speed (MFC SendBlockRequests logic).
    // Fast sources pipeline more blocks to avoid round-trip stalls; slow sources
    // request fewer to prevent timeout disconnects from fast uploaders.
    // eMule 2026 bandwidth: extended tiers for broadband (>1 MB/s). MFC max: 9 at >150 KB/s.
    // Wire-compatible: each OP_REQUESTPARTS packet still carries exactly 3 blocks.
    int blockCount;
    if (isEmuleClient() && compatibleClient() == 0 && downDatarate() < 9 * 1024)
        blockCount = (downDatarate() < 4 * 1024) ? 1 : 2;
    else if (downDatarate() > 10 * 1024 * 1024)
        blockCount = 40;
    else if (downDatarate() > 5 * 1024 * 1024)
        blockCount = 25;
    else if (downDatarate() > 1 * 1024 * 1024)
        blockCount = 15;
    else if (downDatarate() > 150 * 1024)
        blockCount = 9;
    else if (downDatarate() > 75 * 1024)
        blockCount = 6;
    else
        blockCount = 3;

    // A player waits for bytes (PartFile::playerWindow): ask ~1.5 s of this source
    // ahead, not 3 × blockCount. eD2K cannot take a request back, so whatever was
    // asked before a seek arrives before the seek's bytes do.
    int maxPending = -1;
    if (const std::optional<Gap> play = m_reqFile->playerWindow()) {
        const int playBlocks = static_cast<int>(downDatarate() * 3 / 2 / EMBLOCKSIZE) + 1;
        blockCount = std::min(blockCount, std::max(2, playBlocks));
        maxPending = blockCount;
        dropUnsentBlocksOutside(*play);
    }
    createBlockRequests(blockCount, maxPending);

    // Gated: this runs once per completed block, straight out of the socket read
    // path, and every line costs a write(2) plus an IPC broadcast frame to each
    // connected GUI. MFC gates the same output behind GetDebugClientTCPLevel() > 0
    // (srchybrid/DownloadClient.cpp:1126). logDebug() is a plain function, so the
    // gate also skips the eager QString formatting.
    if (thePrefs.logRawSocketPackets())
        logDebug([&]() -> QString { return QStringLiteral("sendBlockRequests: pendingBlocks=%1 from %2")
                     .arg(m_pendingBlocks.size()).arg(userName()); });

    if (m_pendingBlocks.empty()) {
        // Every gap is filled, but the last parts are still being written and
        // hashed: one of them may come back bad, and this source is the one to
        // ask again. The file calls back when the verdict is in.
        if (m_reqFile && m_reqFile->awaitsFinalVerdict())
            return;
        logDebug(QStringLiteral("sendBlockRequests: no blocks available — NoNeededParts"));
        sendCancelTransfer();
        setDownloadState(DownloadState::NoNeededParts);
        return;
    }

    // Collect unsent blocks (up to 3) — MFC collects pointers first, then
    // marks as queued before writing offsets so that a subsequent call never
    // re-requests the same blocks.
    Pending_Block_Struct* pblock[3] = {};
    int nr = 0;
    for (auto* pending : m_pendingBlocks) {
        if (nr >= 3)
            break;
        if (!pending->block || pending->queued)
            continue;
        // 32-bit wire offsets cannot carry it: MFC DownloadClient.cpp:831-836 gives up
        if (pending->block->endOffset >= 0xFFFFFFFFull && !m_supportsLargeFiles) {
            logDebug([&]() -> QString { return QStringLiteral("sendBlockRequests: >4 GiB block for %1, no large file support")
                         .arg(userName()); });
            sendCancelTransfer();
            setDownloadState(DownloadState::Error);
            return;
        }
        pblock[nr++] = pending;
        pending->queued = 1;
        pending->block->requested = true;
    }

    if (nr == 0) {
        // The common case for eMule peers once the pending list is at its ceiling —
        // gated for the same reason as the line above.
        if (thePrefs.logRawSocketPackets())
            logDebug(QStringLiteral("sendBlockRequests: all blocks already queued"));
        return;
    }

    // Build request packet: hash + 3 start offsets + 3 end offsets
    SafeMemFile data;
    data.writeHash16(m_reqFile->fileHash());

    for (int i = 0; i < 3; ++i) {
        const uint64 start = (i < nr) ? pblock[i]->block->startOffset : 0;
        if (m_supportsLargeFiles)
            data.writeUInt64(start);
        else
            data.writeUInt32(static_cast<uint32>(start));
    }

    for (int i = 0; i < 3; ++i) {
        // MFC sends exclusive end offset on the wire: endOffset + 1
        const uint64 end = (i < nr) ? pblock[i]->block->endOffset + 1 : 0;
        if (m_supportsLargeFiles)
            data.writeUInt64(end);
        else
            data.writeUInt32(static_cast<uint32>(end));
    }

    // OP_REQUESTPARTS uses OP_EDONKEYPROT, OP_REQUESTPARTS_I64 uses OP_EMULEPROT
    const uint8 opcode = m_supportsLargeFiles ? OP_REQUESTPARTS_I64 : OP_REQUESTPARTS;
    const uint8 proto  = m_supportsLargeFiles ? OP_EMULEPROT : OP_EDONKEYPROT;
    auto packet = std::make_unique<Packet>(data, proto, opcode);

    if (thePrefs.logRawSocketPackets()) {
        for (int i = 0; i < nr; ++i) {
            logDebug([&]() -> QString { return QStringLiteral("sendBlockRequests: block[%1] start=%2 end=%3 to %4")
                         .arg(i).arg(pblock[i]->block->startOffset)
                         .arg(pblock[i]->block->endOffset).arg(userName()); });
        }
    }

    sendPacket(std::move(packet));
}

// ===========================================================================
// processBlockPacketWithValidation — MFC ListenSocket.cpp OP_SENDINGPART wrapper
// Validates file status before/after processing block data.
// ===========================================================================

void UpDownClient::processBlockPacketWithValidation(const uint8* data, uint32 size,
                                                     bool packed, bool i64Offsets)
{
    (void)checkHandshakeFinished();
    const PartFile* creqfile = m_reqFile;
    if (creqfile && !creqfile->isStopped()
        && (creqfile->status() == PartFileStatus::Ready
            || creqfile->status() == PartFileStatus::Empty)) {
        processBlockPacket(data, size, packed, i64Offsets);
        // MFC: if file went to paused/error during processing, stop download
        if (creqfile->isStopped()
            || creqfile->status() == PartFileStatus::Paused
            || creqfile->status() == PartFileStatus::Error) {
            sendCancelTransfer();
            setDownloadState(DownloadState::OnQueue);
        }
    } else {
        sendCancelTransfer();
        setDownloadState(creqfile == nullptr || creqfile->isStopped()
                             ? DownloadState::None : DownloadState::OnQueue);
    }
}

// ===========================================================================
// processBlockPacket — MFC DownloadClient.cpp ProcessBlockPacket
// ===========================================================================

void UpDownClient::processBlockPacket(const uint8* data, uint32 size,
                                       bool packed, bool i64Offsets)
{
    if (!data || size == 0)
        return;

    // Ignore if not in a downloading state
    if (m_downloadState != DownloadState::Downloading &&
        m_downloadState != DownloadState::NoNeededParts) {
        return;
    }

    // Parse the packet header using SafeMemFile, matching MFC approach.
    // Header layout depends on packed vs. unpacked and 32-bit vs. 64-bit offsets:
    //   hash(16) + startOffset(4|8) + [compressedSize(4) | endOffset(4|8)]
    SafeMemFile packet(data, size);

    uint8 fileHash[16];
    packet.readHash16(fileHash);
    uint32 nHeaderSize = 16;

    // Verify this data is for the correct file
    if (!m_reqFile || !md4equ(data, m_reqFile->fileHash())) {
        logDebug([&]() -> QString { return QStringLiteral("processBlockPacket: wrong file ID from %1").arg(userName()); });
        return;
    }

    // Read start position
    uint64 nStartPos;
    if (i64Offsets) {
        nStartPos = packet.readUInt64();
        nHeaderSize += 8;
    } else {
        nStartPos = packet.readUInt32();
        nHeaderSize += 4;
    }

    // Read end position — differs for packed vs. unpacked
    uint64 nEndPos;
    if (packed) {
        // For compressed packets: next 4 bytes are compressed size, skip them.
        // The actual end position is calculated from remaining packet data.
        packet.seek(sizeof(uint32), SEEK_CUR);
        nHeaderSize += 4;
        nEndPos = nStartPos + (size - nHeaderSize);
    } else if (i64Offsets) {
        nEndPos = packet.readUInt64();
        nHeaderSize += 8;
    } else {
        nEndPos = packet.readUInt32();
        nHeaderSize += 4;
    }

    const uint32 uTransferredFileDataSize = size - nHeaderSize;

    // MFC DownloadClient.cpp:989-991. The packed branch derives nEndPos from size, so only this
    // form catches a block shorter than its own header — size - nHeaderSize underflows and
    // would hand unzip() ~4 GB of avail_in past the buffer. The throw disconnects the peer.
    if (nEndPos <= nStartPos || size != (nEndPos - nStartPos) + nHeaderSize)
        throw FileException("bad data block (processBlockPacket)");

    // Per-client/port breakdown tracking
    if (uTransferredFileDataSize > 0)
        countFileData(uTransferredFileDataSize, false);
    if (uTransferredFileDataSize > 0 && theApp.statistics)
        theApp.statistics->addTransferData(clientSoft(), userPort(),
                                           false, false, uTransferredFileDataSize, isEmuleQt());

    // Move end back by one (MFC uses inclusive end offset)
    --nEndPos;

    // Find the matching pending block for this data range
    Pending_Block_Struct* curBlock = nullptr;
    auto itPos = m_pendingBlocks.end();
    for (auto it = m_pendingBlocks.begin(); it != m_pendingBlocks.end(); ++it) {
        if ((*it)->block &&
            (*it)->block->startOffset <= nStartPos &&
            (*it)->block->endOffset >= nStartPos)
        {
            curBlock = *it;
            itPos = it;
            break;
        }
    }

    if (!curBlock) {
        // Data nobody asked for. MFC drops it, but only after it has counted as
        // progress, speed and credit — so a peer sending nothing else held the slot
        // for ever. Here it counts as none of those, and too much of it ends the
        // transfer. Packets still under way for a block we gave up are not held
        // against the peer.
        if (m_downloadState != DownloadState::Downloading || isInAbandonedBlock(nStartPos))
            return;
        const uint64 now = getTickCount();
        if (m_unmatchedPackets == 0 || now - m_unmatchedWindowStart > kUnmatchedWindowMs) {
            m_unmatchedPackets = 0;
            m_unmatchedWindowStart = now;
        }
        if (++m_unmatchedPackets >= kMaxUnmatchedPackets) {
            logDebug([&]() -> QString { return QStringLiteral("processBlockPacket: %1 keeps sending data we did not ask for")
                         .arg(userName()); });
            noteDownloadSessionEndedByPeer();
            sendCancelTransfer();
            setDownloadState(DownloadState::OnQueue);
        }
        return;
    }

    // The peer sent something we asked for: that is progress, speed and credit.
    m_lastBlockReceived = getTickCount();

    // Accumulate for rate averaging (drained in calculateDownloadRate)
    m_downDataRateMS += uTransferredFileDataSize;

    // Reward the peer for what it just sent us — MFC srchybrid/DownloadClient.cpp:1000-1002.
    // Keyed on m_userAddress, which is MFC's GetIP(): the address we have actually seen this
    // peer at, and the same key the ident gate in score() uses. Without this call the whole
    // credit system is inert — scoreRatio() stays at 1.0 and clients.met never fills.
    if (m_credits)
        m_credits->addDownloaded(uTransferredFileDataSize, m_userAddress);
    if (AnalyzerRecord* r = m_reqFile ? analyzerRecord() : nullptr)
        r->addDownloaded(uTransferredFileDataSize, !m_completeSource, static_cast<uint32>(m_reqFile->sourceCount()));

    if (curBlock->zStreamError) {
        // Previous decompression error — discard and remove block
        m_reqFile->removeBlockFromList(curBlock->block);
        return;
    }

    m_lastBlockOffset = nStartPos;

    uint32 lenWritten = 0;

    if (!packed) {
        // --- Uncompressed data ---
        // Security check: received end must not exceed requested end
        if (nEndPos > curBlock->block->endOffset) {
            logDebug([&]() -> QString { return QStringLiteral("processBlockPacket: block exceeds requested boundary from %1").arg(userName()); });
            m_reqFile->removeBlockFromList(curBlock->block);
            return;
        }

        lenWritten = m_reqFile->writeToBuffer(uTransferredFileDataSize,
                                               data + nHeaderSize,
                                               nStartPos, nEndPos,
                                               curBlock->block, connectAddress());
    } else {
        // --- Compressed data ---
        // Allocate initial decompression buffer
        uint32 lenUnzipped = std::min(size * 2, static_cast<uint32>(EMBLOCKSIZE + 300));
        uint8* unzipped = new uint8[lenUnzipped];

        int result = unzip(curBlock, data + nHeaderSize, uTransferredFileDataSize,
                           &unzipped, &lenUnzipped);

        if (result == Z_OK && static_cast<int>(lenUnzipped) >= 0) {
            if (lenUnzipped > 0) {
                // Calculate write positions from cumulative decompression progress
                // (MFC: nStartPos = block->StartOffset + totalUnzipped - lenUnzipped)
                uint64 writeStart = curBlock->block->startOffset
                                  + curBlock->totalUnzipped - lenUnzipped;
                uint64 writeEnd = curBlock->block->startOffset
                                + curBlock->totalUnzipped - 1;

                if (writeStart > curBlock->block->endOffset ||
                    writeEnd > curBlock->block->endOffset)
                {
                    logDebug([&]() -> QString { return QStringLiteral("processBlockPacket: decompressed data exceeds block boundary from %1").arg(userName()); });
                    m_reqFile->removeBlockFromList(curBlock->block);
                } else {
                    lenWritten = m_reqFile->writeToBuffer(uTransferredFileDataSize,
                                                           unzipped,
                                                           writeStart, writeEnd,
                                                           curBlock->block, connectAddress());
                }
            }
        } else {
            logDebug([&]() -> QString { return QStringLiteral("processBlockPacket: decompression error %1 from %2").arg(result).arg(userName()); });
            m_reqFile->removeBlockFromList(curBlock->block);

            // Clean up the failed zstream
            if (curBlock->zStream) {
                inflateEnd(curBlock->zStream);
                delete curBlock->zStream;
                curBlock->zStream = nullptr;
            }
            curBlock->zStreamError = true;
            curBlock->totalUnzipped = 0;
        }
        delete[] unzipped;
    }

    // Refused, and someone else already filled the whole block (endgame race): this
    // source has nothing left to add to it, so let it move on. No transfer credit.
    if (lenWritten == 0 && !curBlock->zStreamError && curBlock->block
        && m_reqFile->isComplete(curBlock->block->startOffset, curBlock->block->endOffset))
    {
        // the rest of this block is still on its way from the peer
        m_abandonedBlocks.push_back({curBlock->block->startOffset, curBlock->block->endOffset,
                                     getTickCount()});
        m_pendingBlocks.erase(itPos);
        m_reqFile->removeBlockFromList(curBlock->block);
        clearPendingBlockRequest(curBlock);
        delete curBlock;
        sendBlockRequests();
        return;
    }

    // If data was written, check for block completion and request more
    if (lenWritten > 0 && !m_pendingBlocks.empty() && curBlock->block) {
        // Counted here rather than on arrival: MFC books only the data that actually reached
        // the part file (srchybrid/DownloadClient.cpp:1116-1117), so a block discarded on a
        // decompression error or a boundary violation does not inflate the totals.
        // uTransferredFileDataSize is the wire payload, lenWritten the decompressed bytes.
        m_transferredDown += uTransferredFileDataSize;
        addFileDown(uTransferredFileDataSize);
        m_curSessionPayloadDown += lenWritten;
        m_transferredDownMini = true;
        curBlock->block->transferredByClient += lenWritten;
        curBlock->block->lastProgressTick = getTickCount();

        // Check if block is complete (end of decompressed/uncompressed data matches block end)
        bool complete = false;
        if (packed) {
            // For compressed: complete when zStream ended (set to null by unzip on Z_STREAM_END)
            complete = (curBlock->zStream == nullptr && !curBlock->zStreamError);
        } else {
            complete = (nEndPos == curBlock->block->endOffset);
        }

        if (complete) {
            m_pendingBlocks.erase(itPos);

            // Remove from PartFile's requested-blocks list so the range
            // is no longer considered "already requested" by other sources.
            if (m_reqFile && curBlock->block) {
                m_reqFile->removeBlockFromList(curBlock->block);
            }

            clearPendingBlockRequest(curBlock);
            delete curBlock;

            // Request next blocks
            sendBlockRequests();
        }
    }
}

// ===========================================================================
// HTTP sources (protected) — MFC URLClient.cpp:49-59, :138-160, :377-411
// ===========================================================================

void UpDownClient::markAsCompleteHttpSource(const PartFile* file)
{
    if (!file)
        return;
    m_partCount = file->partCount();
    m_partStatus.assign(m_partCount, 1);
    m_completeSource = true;
}

bool UpDownClient::reserveHttpRange(uint64& start, uint64& end)
{
    m_lastBlockReceived = getTickCount();
    if (!m_reqFile)
        return false;

    // A server with the whole file: the largest free gap in long ranges (BEP 19),
    // about a minute's worth at the current rate. Near the end the eD2K picker
    // takes over, it knows how to share the last blocks with other sources.
    if (m_pendingBlocks.empty() && m_completeSource
        && m_reqFile->endPhase() == PartFile::EndPhase::Normal) {
        const uint64 target = std::clamp<uint64>(uint64{downDatarate()} * kHttpRangeSecs,
                                                 PARTSIZE, kHttpRangeMaxParts * uint64{PARTSIZE});
        std::vector<Requested_Block_Struct*> blocks;
        m_reqFile->getNextHttpRange(this, target, blocks);
        for (auto* block : blocks) {
            auto* pending = new Pending_Block_Struct;
            pending->block = block;
            m_pendingBlocks.push_back(pending);
        }
    }
    if (m_pendingBlocks.empty())
        createBlockRequests(static_cast<int>(PARTSIZE / EMBLOCKSIZE));
    if (m_pendingBlocks.empty())
        return false;

    auto it = m_pendingBlocks.begin();
    start = (*it)->block->startOffset;
    end = (*it)->block->endOffset;
    bool merge = true;
    for (++it; it != m_pendingBlocks.end();) {
        Pending_Block_Struct* pending = *it;
        if (merge && pending->block->startOffset == end + 1) {
            end = pending->block->endOffset;
            ++it;
        } else {
            // one request, one range: give the rest back
            merge = false;
            it = m_pendingBlocks.erase(it);
            m_reqFile->removeBlockFromList(pending->block);
            clearPendingBlockRequest(pending);
            delete pending;
        }
    }
    return true;
}

uint32 UpDownClient::writeHttpData(uint64 pos, const uint8* data, uint32 size)
{
    m_lastBlockReceived = getTickCount();

    uint32 done = 0;
    while (done < size && m_reqFile) {
        const uint64 at = pos + done;
        const auto it = std::ranges::find_if(m_pendingBlocks, [at](const Pending_Block_Struct* p) {
            return p->block && p->block->startOffset <= at && at <= p->block->endOffset;
        });
        if (it == m_pendingBlocks.end())
            break;

        Pending_Block_Struct* pending = *it;
        // a read may run over a block boundary of the merged range
        const auto chunk = static_cast<uint32>(
            std::min<uint64>(size - done, pending->block->endOffset - at + 1));
        m_lastBlockOffset = at;

        // No sender: a web server is not a peer, there is nobody to blame or ban.
        const uint32 written = m_reqFile->writeToBuffer(chunk, data + done, at, at + chunk - 1,
                                                        pending->block);
        if (written > 0) {
            addPayloadDown(chunk);
            pending->block->transferredByClient += written;
            pending->block->lastProgressTick = getTickCount();
        }

        if (at + chunk - 1 >= pending->block->endOffset) {
            m_pendingBlocks.erase(it);
            m_reqFile->removeBlockFromList(pending->block);
            clearPendingBlockRequest(pending);
            delete pending;
        }
        done += chunk;
    }
    return done;
}

// ===========================================================================
// fileDown
// ===========================================================================

uint64 UpDownClient::fileDown(const uint8* fileHash) const
{
    if (!fileHash)
        return 0;
    std::array<uint8, 16> key{};
    std::memcpy(key.data(), fileHash, key.size());
    const auto it = m_fileDown.find(key);
    return it == m_fileDown.end() ? 0 : it->second;
}

// ===========================================================================
// addPayloadDown (protected)
// ===========================================================================

void UpDownClient::addPayloadDown(uint64 bytes)
{
    // The HTTP paths write into the part file themselves, so processBlockPacket's own
    // accounting never runs for them. MFC's equivalent is srchybrid/URLClient.cpp:374,389-390,
    // which books the same three things: the running total, the session payload, and credit.
    m_transferredDown += bytes;
    addFileDown(bytes);
    m_curSessionPayloadDown += bytes;
    if (bytes > 0)
        m_transferredDownMini = true;

    if (m_credits)
        m_credits->addDownloaded(static_cast<uint32>(bytes), m_userAddress);
    if (bytes > 0 && m_reqFile) {
        if (AnalyzerRecord* r = analyzerRecord())
            r->addDownloaded(bytes, !m_completeSource, static_cast<uint32>(m_reqFile->sourceCount()));
    }
}

// ===========================================================================
// dropUnsentBlocksOutside (private)
// ===========================================================================

void UpDownClient::dropUnsentBlocksOutside(const Gap& window)
{
    // only if this source can serve the window; else its blocks would just come back
    const uint32 part = static_cast<uint32>(window.start / PARTSIZE);
    if (!m_reqFile || !(m_completeSource || isPartAvailable(part)))
        return;
    for (auto it = m_pendingBlocks.begin(); it != m_pendingBlocks.end();) {
        Pending_Block_Struct* p = *it;
        const bool outside = p->block
            && (p->block->endOffset < window.start || p->block->startOffset > window.end);
        if (p->queued || !outside) {
            ++it;
            continue;
        }
        it = m_pendingBlocks.erase(it);
        m_reqFile->removeBlockFromList(p->block);
        clearPendingBlockRequest(p);
        delete p;
    }
}

// ===========================================================================
// clearPendingBlockRequest (private)
// ===========================================================================

void UpDownClient::clearPendingBlockRequest(const Pending_Block_Struct* pending)
{
    if (!pending)
        return;

    if (pending->zStream) {
        inflateEnd(pending->zStream);
        delete pending->zStream;
    }

    delete pending->block;
}

// ===========================================================================
// sendCancelTransfer
// ===========================================================================

void UpDownClient::sendCancelTransfer()
{
    if (!m_sentCancelTransfer) {
        auto packet = std::make_unique<Packet>(OP_CANCELTRANSFER, 0);
        packet->prot = OP_EDONKEYPROT;
        sendPacket(std::move(packet));
        m_sentCancelTransfer = true;
    }
}

// ===========================================================================
// startDownload
// ===========================================================================

void UpDownClient::startDownload()
{
    setDownloadState(DownloadState::Downloading);
    m_downStartTime = getTickCount();
    m_sentCancelTransfer = false;
    m_lastPartAsked = UINT16_MAX;   // fresh chunk pick, MFC StartDownload
    sendBlockRequests();
}

// ===========================================================================
// sendHashSetRequest
// ===========================================================================

void UpDownClient::sendHashSetRequest()
{
    if (!m_socket || !m_reqFile)
        return;

    if (m_hashsetRequestingMD4 || m_hashsetRequestingAICH)
        return;

    if (thePrefs.logRawSocketPackets())
        logDebug([&]() -> QString { return QStringLiteral("sendHashSetRequest: file=%1 md4needed=%2 aichNeeded=%3 state=%4 fileIdent=%5")
                     .arg(argStr(m_reqFile->fileName()),
                          argStr(m_reqFile->isMD4HashsetNeeded()),
                          argStr(m_reqFile->isAICHPartHashsetNeeded()),
                          argStr(static_cast<int>(m_downloadState)),
                          argStr(supportsFileIdentifiers())); });

    if (supportsFileIdentifiers()) {
        // MFC: v2 path — OP_HASHSETREQUEST2 with FileIdentifier + options byte
        SafeMemFile data;
        m_reqFile->fileIdentifier().writeIdentifier(data);

        uint8 options = 0;
        if (m_reqFile->isMD4HashsetNeeded()) {
            m_hashsetRequestingMD4 = true;
            options |= 0x01;
            m_reqFile->setMD4HashsetNeeded(false);
        }
        if (m_reqFile->isAICHPartHashsetNeeded()
            && reqFileAICHHash() != nullptr
            && *reqFileAICHHash() == m_reqFile->fileIdentifier().getAICHHash()) {
            m_hashsetRequestingAICH = true;
            options |= 0x02;
            m_reqFile->setAICHPartHashsetNeeded(false);
        }
        if (options == 0)
            return;

        data.writeUInt8(options);
        auto packet = std::make_unique<Packet>(data, OP_EMULEPROT, OP_HASHSETREQUEST2);
        sendPacket(std::move(packet));
    } else {
        // v1 path — OP_HASHSETREQUEST with MD4 hash only
        m_hashsetRequestingMD4 = true;
        m_reqFile->setMD4HashsetNeeded(false);

        SafeMemFile data;
        data.writeHash16(m_reqFile->fileHash());
        auto packet = std::make_unique<Packet>(data, OP_EDONKEYPROT, OP_HASHSETREQUEST);
        sendPacket(std::move(packet));
    }

    setDownloadState(DownloadState::ReqHashSet);
}

// ===========================================================================
// calculateDownloadRate
// ===========================================================================

uint32 UpDownClient::calculateDownloadRate()
{
    const uint64 curTick = getTickCount();

    // Drain accumulator into one sample per tick (MFC pattern)
    m_averageDDR.push_back({m_downDataRateMS, curTick});
    m_sumForAvgDownDataRate += m_downDataRateMS;
    m_downDataRateMS = 0;

    // 3 s window (MFC: 500 ticks = 50 s) so a new source shows its real speed within ~5 s.
    // Front sample stays as window start; its bytes predate the window and don't count.
    constexpr uint64 kWindowMs = 3000;
    while (m_averageDDR.size() > 2 && curTick - m_averageDDR[1].timestamp >= kWindowMs) {
        m_sumForAvgDownDataRate -= m_averageDDR.front().dataLen;
        m_averageDDR.pop_front();
    }

    m_downDatarate = 0;
    if (m_averageDDR.size() > 1) {
        const uint64 elapsed = curTick - m_averageDDR.front().timestamp;
        if (elapsed > 0)
            m_downDatarate = static_cast<uint32>(std::min<uint64>(
                (m_sumForAvgDownDataRate - m_averageDDR.front().dataLen) * 1000 / elapsed,
                UINT32_MAX));
    }

    return m_downDatarate;
}

// ===========================================================================
// checkDownloadTimeout
// ===========================================================================

void UpDownClient::checkDownloadTimeout()
{
    if (m_downloadState != DownloadState::Downloading)
        return;

    const uint64 curTick = getTickCount();

    if (m_lastBlockReceived == 0)
        m_lastBlockReceived = curTick;

    if ((curTick - m_lastBlockReceived) > DOWNLOADTIMEOUT) {
        logDebug([&]() -> QString { return QStringLiteral("Download timeout for %1").arg(userName()); });
        noteDownloadSessionEndedByPeer();
        // HTTP sources have no cancel opcode and resume through disconnected().
        if (!m_socket || m_socket->isRawDataMode()) {
            disconnected(QStringLiteral("Download timeout"));
            return;
        }
        // MFC DownloadClient.cpp:1280-1289: cancel and fall back to the queue. The connection
        // stays up — a stalled uploader is not a dead source.
        sendCancelTransfer();
        setDownloadState(DownloadState::OnQueue);
    }
}

// ===========================================================================
// availablePartCount
// ===========================================================================

uint16 UpDownClient::availablePartCount() const
{
    // complete source keeps no bitmap (processFileStatus) but has every part
    if (m_completeSource && m_partStatus.empty())
        return m_partCount;
    uint16 count = 0;
    for (const auto status : m_partStatus) {
        if (status != 0)
            ++count;
    }
    return count;
}

// ===========================================================================
// isPartAvailable
// ===========================================================================

bool UpDownClient::isPartAvailable(uint32 part) const
{
    if (m_completeSource && m_partStatus.empty())
        return part < m_partCount;
    if (part >= m_partStatus.size())
        return false;
    return m_partStatus[part] != 0;
}

// ===========================================================================
// setRemoteQueueRank
// ===========================================================================

void UpDownClient::setRemoteQueueRank(uint32 rank, bool updateDisplay)
{
    Q_UNUSED(updateDisplay);
    m_remoteQueueRank = rank;
}

// ===========================================================================
// UDP reask methods
// ===========================================================================

void UpDownClient::udpReaskACK(uint16 newQR)
{
    m_udpPending = false;
    setRemoteQueueRank(newQR);
    ++m_askedCountDown;   // MFC ClientUDPSocket.cpp:338
    // An answered UDP re-ask advances this peer's re-ask clock, exactly like a TCP one —
    // MFC DownloadClient.cpp:1310. Without it timeUntilReask() never leaves 0 on the UDP
    // path and the source would be re-asked on every pass.
    setLastAskedTime();
    offerEd3kAfterEd2k();
}

void UpDownClient::udpReaskQueueFull()
{
    // Not MFC (amule#2832): sent only by an uploader that did not find us in its queue. If our
    // last ask got us a place there, this re-ask just was not matched: it stays unanswered,
    // so the TCP re-ask follows on schedule and keeps the place.
    if (!m_remoteQueueFull) {
        logDebug([&]() -> QString { return QStringLiteral("OP_QUEUEFULL from %1 though we are queued: the TCP re-ask follows")
                     .arg(userName()); });
        return;
    }
    setRemoteQueueFull(true);
    udpReaskACK(0);
}

void UpDownClient::udpReaskFNF()
{
    m_udpPending = false;

    // ClientAnalyzer: "file not found" for a file it asks us for, after telling us in that
    // request it holds parts of it. Without such parts an honest peer may well have
    // nothing to share yet, so that case is left alone.
    if (thePrefs.clientAnalyzer()) {
        const bool contradicts = m_reqFile && m_uploadState != UploadState::None
            && md4equ(m_reqUpFileId.data(), m_reqFile->fileHash())
            && std::ranges::any_of(m_upPartStatus, [](uint8 part) { return part != 0; });
        analyzerFlag(AnalyzerRecord::kFlagUdpFnfFaker, contradicts,
                     contradicts ? QStringLiteral("says it lacks the file it asks us for (UDP)") : QString());
    }

    // MFC DownloadClient.cpp:1313-1335. Not while it is sending us data.
    if (m_downloadState == DownloadState::Downloading)
        return;

    if (m_reqFile)
        m_reqFile->deadSourceList().addDeadSource(deadSourceKey(), hasLowID());

    if (m_downloadState == DownloadState::OnQueue
        || m_downloadState == DownloadState::NoNeededParts)
    {
        dontSwapTo(m_reqFile);
        if (swapToAnotherFile(QStringLiteral("Source says it doesn't have the file (UDP)"),
                              true, true, true, nullptr, false, false))
            return;
    }
    if (theApp.downloadQueue)
        theApp.downloadQueue->removeSource(this);
    setDownloadState(DownloadState::None);
}

void UpDownClient::udpReaskForDownload()
{
    if (!m_reqFile)
        return;
    // ed3k §14.2: a queued source re-asked over UDP never passes askForDownload(); offer
    // its hash here, eD2K goes on alongside. Reached over ed3k: no eD2K re-ask (§14.4).
    if (m_ed3kRoute == Ed3kRoute::Preferred)
        return;
    (void)offerEd3kHint(false);
    if (!supportsUDP())
        return;

    if (m_udpPending)
        return;

    // Give up on UDP once over 30 % of more than three reasks went unanswered — MFC
    // DownloadClient.cpp:1344. Float, as there: integer percent rounded 4/13 down to 30.
    if (m_totalUDPPackets > 3
        && static_cast<float>(m_failedUDPPackets) / static_cast<float>(m_totalUDPPackets) > 0.3f)
        return;

    // The rest of MFC's precondition set (srchybrid/DownloadClient.cpp:1350-1351).
    // supportsUDP() above is only its first half — the peer's UDP port and version.
    //
    // The socket test is the load-bearing one: a UDP re-ask exists to keep a queue
    // position warm on a peer we are NOT connected to. Asking one we already hold a TCP
    // link to is pure overhead, and it drags the A4AF swap below along with it — that
    // swap fires on every pass (nothing stamps the re-ask clock on the swap path), so an
    // actively downloading source was bounced between two files once a second.
    if (theApp.listeningUdpPort() == 0
        || (m_socket && m_socket->isConnected())
        || thePrefs.proxySettings().useProxy)
        return;

    // Not MFC (#348, amule#2827/#2830): with IPv4 firewalled on either side the re-ask goes to
    // the IPv6 the source said hello from. Not to a merely advertised one: the uploader finds
    // us only by an address we said hello from, so ours has to be pinned too.
    const bool firewalled = theApp.isFirewalled();
    const bool overHelloIPv6 = (hasLowID() || firewalled) && !m_connectAddress.isIPv6()
                            && !IPv6SourcePin::sourceFor(m_helloIPv6).isNull();

    // m_connectAddress is only filled in by a dial or a hello, a source without one still has
    // its advertised IPv6.
    const Address& target = overHelloIPv6 ? m_helloIPv6
                          : m_connectAddress.isNull() ? m_userIPv6 : m_connectAddress;

    // isFirewalled() is IPv4 only. Over IPv6 our datagram opens our firewall for the answer.
    if (firewalled && !overHelloIPv6
        && !(m_userAddress.isIPv6() && !IPv6SourcePin::sourceFor(target).isNull()))
        return;

    // A source reachable over IPv6 takes the direct branch even though its ed2k ID reads as
    // a LowID: an IPv6-only source is constructed with the kNoIPv4SourceId placeholder, so
    // hasLowID() is true for every one of them and they would otherwise fall through to the
    // buddy branch and wait forever for a buddy they will never have. A LowID known only by
    // its IPv4 takes the buddy, also when it advertises an IPv6: its NAT drops a direct ping.
    const bool directReachable = !hasLowID() || target.isIPv6();

    // MFC DownloadClient.cpp:1347-1401
    if (directReachable) {
        // High-ID: direct OP_REASKFILEPING to the source
        // Don't use UDP to ask for sources (use TCP for that)
        if (isSourceRequestAllowed())
            return;

        if (swapToAnotherFile(QStringLiteral("A4AF check before OP_ReaskFilePing. udpReaskForDownload()"),
                              true, false, false, nullptr, true, true))
            return; // swapped → need TCP

        // No usable destination: nothing to send, so the in-flight flag must not be raised.
        // It would latch until the next TCP re-ask and be charged there as a failure that
        // never happened.
        if (!theApp.clientUDP || target.isNull())
            return;

        m_udpPending = true;
        m_totalUDPPackets++;

        SafeMemFile data;
        data.writeHash16(m_reqFile->fileHash());

        writeReaskFileInfo(data);

        auto packet = std::make_unique<Packet>(data, OP_EMULEPROT, OP_REASKFILEPING);
        // The same predicate the answering side uses, as MFC does (DownloadClient.cpp:1376):
        // obfuscating a ping a peer will not decrypt loses its queue rank.
        const bool encrypt = shouldReceiveCryptUDPPackets();
        if (theApp.downloadQueue)
            theApp.downloadQueue->addUDPFileReasks();  // MFC DownloadClient.cpp:1375
        // Endpoint form — toUint32() is 0 for an IPv6 peer, which sent every reask
        // to 0.0.0.0 and silently starved v6 sources of queue-rank refreshes.
        theApp.clientUDP->sendPacket(std::move(packet),
                                     Endpoint(target, m_udpPort),
                                     encrypt, m_userHash.data(), false, 0);
    } else if (hasLowID() && !m_buddyAddress.isNull() && m_buddyPort != 0 && hasValidBuddyID()) {
        // Low-ID with buddy: send OP_REASKCALLBACKUDP to buddy for relay.
        // MFC DownloadClient.cpp:1378-1401
        if (!theApp.clientUDP)
            return;   // nothing to send through — see the direct branch above

        SafeMemFile data;
        data.writeHash16(m_buddyID.data());             // buddy ID (16 bytes)
        data.writeHash16(m_reqFile->fileHash());         // file hash (16 bytes)

        writeReaskFileInfo(data);

        // Not MFC: over the relay's limit the reask would be dropped unanswered. Not sent
        // and not counted, so it is no failed UDP packet; the next pass asks again.
        if (theApp.clientList
            && !theApp.clientList->allowRelayRequest(m_buddyAddress, m_buddyID.data(),
                                                     RelayRequest::ReaskCallback,
                                                     static_cast<uint32>(data.length())))
        {
            logDebug([&]() -> QString { return QStringLiteral("udpReaskForDownload: relay limit of buddy %1 reached, reask to %2 held back")
                         .arg(m_buddyAddress.toString(), userName()); });
            return;
        }

        m_udpPending = true;
        m_totalUDPPackets++;

        auto packet = std::make_unique<Packet>(data, OP_EMULEPROT, OP_REASKCALLBACKUDP);
        if (theApp.downloadQueue)
            theApp.downloadQueue->addUDPFileReasks();  // MFC DownloadClient.cpp:1397
        // MFC FIXME: We don't know which kad version the buddy has, so send unencrypted
        theApp.clientUDP->sendPacket(std::move(packet),
                                      Endpoint(m_buddyAddress, m_buddyPort),
                                      false, nullptr, true, 0);
    }
}

// ===========================================================================
// isValidSource
// ===========================================================================

bool UpDownClient::isValidSource() const
{
    // A source we actually reached — MFC DownloadClient.cpp:1914-1926.
    switch (m_downloadState) {
    case DownloadState::Downloading:
    case DownloadState::OnQueue:
    case DownloadState::Connected:
    case DownloadState::NoNeededParts:
    case DownloadState::RemoteQueueFull:
    case DownloadState::ReqHashSet:
        return isEd2kClient();
    default:
        return false;
    }
}

// ===========================================================================
// Source swapping
// ===========================================================================

// MFC CUpDownClient::SwapToAnotherFile (srchybrid/DownloadClient.cpp:1534-1784).
// @p ignoreNoNeeded is unused there too: the NNP list is always walked.
bool UpDownClient::swapToAnotherFile(const QString& reason, bool /*ignoreNoNeeded*/,
                                      bool ignoreSuspensions, bool removeCompletely,
                                      PartFile* toFile, bool allowSame, bool isAboutToAsk)
{
    if (!m_reqFile)
        return false;

    // Only swap when the source cannot be kept
    if (!removeCompletely && allowSame && thePrefs.a4afSaveCpu())
        return false;

    const bool aggressiveSwapping = (removeCompletely || !allowSame || isAboutToAsk);

    // Not before the current file is due for a re-ask: until then the source is
    // doing its job where it is. An NNP source with somewhere to go is exempt.
    if (!removeCompletely && !ignoreSuspensions && allowSame
        && timeUntilReask(m_reqFile, aggressiveSwapping, true, false) > 0
        && (m_downloadState != DownloadState::NoNeededParts || m_otherRequests.empty()))
        return false;

    if (!removeCompletely) {
        // Nowhere to go, and staying is fine
        if (allowSame && m_otherRequests.empty() && m_otherNoNeeded.empty())
            return false;
        // Only an idle source may be moved — never one that is transferring,
        // connecting or mid-handshake.
        switch (m_downloadState) {
        case DownloadState::OnQueue:
        case DownloadState::NoNeededParts:
        case DownloadState::TooManyConns:
        case DownloadState::RemoteQueueFull:
        case DownloadState::Connected:
            break;
        default:
            return false;
        }
    }

    const auto isNNPNow = [this](const PartFile* file) {
        return file == m_reqFile && m_downloadState == DownloadState::NoNeededParts;
    };
    const auto usable = [this](const PartFile* file) {
        if (file == m_reqFile || file->isStopped())
            return false;
        if (theApp.downloadQueue && !theApp.downloadQueue->contains(file))
            return false;
        const PartFileStatus st = file->status();
        return st == PartFileStatus::Ready || st == PartFileStatus::Empty;
    };

    // The current file is in the comparison only when staying is an option; a source
    // that has to leave starts from nothing and takes the first usable candidate.
    PartFile* swapTo = (allowSame && !removeCompletely) ? m_reqFile : nullptr;
    bool swapToIsNNP = swapTo && isNNPNow(swapTo);

    // The best file passed over only because another one may be asked for sources
    PartFile* skipped = nullptr;
    bool skippedIsNNP = false;

    // Copies: a list is edited by doSwap() only, after the walk, but a candidate's
    // suspension test may not see a half-walked list either.
    const auto walk = [&](const std::list<PartFile*>& files, bool listIsNNP) {
        for (PartFile* cur : files) {
            if (!removeCompletely && !ignoreSuspensions && allowSame
                && isSwapSuspended(cur, aggressiveSwapping, listIsNNP))
                continue;
            if (!usable(cur))
                continue;

            if (toFile) {
                if (cur == toFile) {
                    swapTo = cur;
                    swapToIsNNP = listIsNNP;
                    return true;   // found the one asked for
                }
                continue;
            }

            bool skippedForSX = false;
            if (swapToRightFile(swapTo, cur, ignoreSuspensions, swapToIsNNP, listIsNNP,
                                skippedForSX, aggressiveSwapping)) {
                if (swapTo && skippedForSX) {
                    bool discard = false;
                    if (swapToRightFile(skipped, swapTo, ignoreSuspensions, skippedIsNNP,
                                        swapToIsNNP, discard, aggressiveSwapping)) {
                        skippedIsNNP = skippedIsNNP || isNNPNow(swapTo);
                        skipped = swapTo;
                    }
                }
                swapTo = cur;
                swapToIsNNP = listIsNNP;
            } else if (skippedForSX) {
                bool discard = false;
                if (swapToRightFile(skipped, cur, ignoreSuspensions, skippedIsNNP, listIsNNP,
                                    discard, aggressiveSwapping)) {
                    skipped = cur;
                    skippedIsNNP = listIsNNP;
                }
            }
        }
        return false;
    };

    if (!walk(std::list<PartFile*>(m_otherRequests), false))
        walk(std::list<PartFile*>(m_otherNoNeeded), true);

    if (!swapTo)
        return false;

    QString info = reason;
    if (skipped) {
        bool skippedForSX = false;
        const bool skippedIsBetter = swapToRightFile(swapTo, skipped, ignoreSuspensions,
                                                     swapToIsNNP, skippedIsNNP, skippedForSX,
                                                     aggressiveSwapping);
        if (skippedIsBetter || skippedForSX) {
            swapTo->setSwapForSourceExchangeTick();
            setSwapForSourceExchangeTick();
            info.prepend(QStringLiteral("SourceExchange-Swap: "));
        }
    }

    return swapTo != m_reqFile && doSwap(swapTo, removeCompletely, info);
}

bool UpDownClient::doSwap(PartFile* swapTo, bool removeCompletely, const QString& reason)
{
    // Control flow: oldFile.removeSource → clearDownloadBlockRequests (returns
    // old blocks to oldFile's gap list) → m_reqFile = swapTo → addSource.
    // clearDownloadBlockRequests must run BEFORE m_reqFile changes so that
    // removeBlockFromList operates on the correct file's gap list.
    if (!swapTo || !m_reqFile || swapTo == m_reqFile)
        return false;

    PartFile* oldFile = m_reqFile;
    m_manualSwapGrace = false;   // belongs to one swap only

    // Remove this client from old file's source list
    oldFile->removeSource(this);

    // Remove from new file's A4AF source list
    auto& a4afList = swapTo->a4afSrcList();
    a4afList.erase(std::remove(a4afList.begin(), a4afList.end(), this), a4afList.end());

    // If not removing completely, add to old file's A4AF list
    if (!removeCompletely) {
        oldFile->a4afSrcList().push_back(this);

        // Add to appropriate other-requests list
        if (m_downloadState == DownloadState::NoNeededParts) {
            m_otherNoNeeded.push_back(oldFile);
        } else {
            m_otherRequests.push_back(oldFile);
        }
    } else {
        m_fileReaskTimes.erase(oldFile);   // MFC :1825
    }

    // Remove old file from our other-requests/no-needed lists
    m_otherRequests.remove(swapTo);
    m_otherNoNeeded.remove(swapTo);

    // The state belonged to the old file. While m_reqFile is still that file, so the
    // downloading-source bookkeeping lands on it. MFC srchybrid/DownloadClient.cpp:1827.
    setDownloadState(DownloadState::None);

    // Clear stale pending block requests BEFORE switching m_reqFile —
    // the blocks reference the old file's offsets and removeBlockFromList
    // must run against the old file's gap list, not the new one.
    // Without this, sendBlockRequests finds all blocks already queued
    // and never requests data for the new file.
    clearDownloadBlockRequests();

    // The file we are leaving no longer has this source's parts — MFC
    // DownloadClient.cpp:1830.
    oldFile->updatePartsInfo();

    // Set the new request file
    m_reqFile = swapTo;

    // Add to new file's source list
    swapTo->addSource(this);

    // Reset download state for new file
    resetFileStatusInfo();
    m_sentCancelTransfer = false;

    if (thePrefs.wantsA4AFLog())
        logDebug([&]() -> QString { return QStringLiteral("Source swap: %1 from %2 to %3 reason: %4").arg(userName(), oldFile->fileName(), swapTo->fileName(), reason); });

    return true;
}

// MFC CUpDownClient::SwapToRightFile (srchybrid/DownloadClient.cpp:1425-1532): is
// @p curFile a better file for this source than @p swapTo, the best one so far?
bool UpDownClient::swapToRightFile(PartFile* swapTo, PartFile* curFile, bool ignoreSuspensions,
                                    bool swapToIsNNP, bool curFileIsNNP,
                                    bool& wasSkippedDueToSrcExch,
                                    bool aggressiveSwapping)
{
    if (!curFile)
        return false;
    if (!swapTo)
        return true;

    const auto sources = [](const PartFile* f) { return static_cast<uint32>(f->sourceCount()); };

    // A file with (nearly) too many sources takes no more
    const bool curHasRoom = curFileIsNNP ? sources(curFile) < curFile->maxSources() * 4 / 5
                                         : sources(curFile) < curFile->maxSources();
    if (!curHasRoom)
        return false;

    // swapTo is about to purge this source anyway, so it may as well go
    if (sources(swapTo) > swapTo->maxSources()
        || (sources(swapTo) >= swapTo->maxSources() * 4 / 5 && swapTo == m_reqFile
            && (m_downloadState == DownloadState::LowToLowIP
                || m_downloadState == DownloadState::RemoteQueueFull)))
        return true;

    if (!ignoreSuspensions && isSwapSuspended(curFile, aggressiveSwapping, curFileIsNNP))
        return false;

    const uint64 curTick = getTickCount();
    const uint64 curAsked = lastAskedTime(curFile);
    const uint64 swapAsked = lastAskedTime(swapTo);
    const bool higherPrio = PartFile::rightFileHasHigherPrio(swapTo, curFile);
    // two re-ask intervals for each NNP file before an NNP file is asked again
    const uint64 allNnpReaskTime = uint64{FILEREASKTIME} * 2
        * (m_otherNoNeeded.size() + (m_downloadState == DownloadState::NoNeededParts ? 1 : 0));
    const uint64 curReask = curAsked + allNnpReaskTime;

    // May a file be asked for sources right now — the reason to keep a source on it
    const auto sxWorthIt = [&](PartFile* file, bool sourceExchangeCheck) {
        return isSourceRequestAllowed(file, sourceExchangeCheck)
            && (file->allowSwapForSourceExchange(curTick)
                || (file == m_reqFile && recentlySwappedForSourceExchange()));
    };
    const bool queuedNearTheTop =
        m_downloadState == DownloadState::OnQueue && m_remoteQueueRank <= 50;

    const bool better =
        (!swapToIsNNP && (!curFileIsNNP || curAsked == 0 || curTick >= curReask) && higherPrio)
        || (swapToIsNNP && curFileIsNNP
            && ((swapAsked != 0
                 && (curAsked == 0
                     || (swapAsked > curAsked
                         && (curTick >= curReask
                             || (higherPrio && curTick < swapAsked + allNnpReaskTime)))))
                || (higherPrio && swapAsked == 0 && curAsked == 0)))
        || (swapToIsNNP && !curFileIsNNP);

    if (better) {
        if (sxWorthIt(curFile, false) || !sxWorthIt(swapTo, false) || queuedNearTheTop)
            return true;
        wasSkippedDueToSrcExch = true;
    }

    if (sxWorthIt(curFile, true) && !sxWorthIt(swapTo, true) && !queuedNearTheTop) {
        wasSkippedDueToSrcExch = true;
        return true;
    }
    return false;
}

void UpDownClient::dontSwapTo(PartFile* file)
{
    if (!file)
        return;

    const uint64 curTick = getTickCount();
    for (auto& stamp : m_dontSwap) {
        if (stamp.file == file) {
            stamp.timestamp = curTick;
            return;
        }
    }
    m_dontSwap.push_front({file, curTick});
}

void UpDownClient::forgetPartFile(const PartFile* file)
{
    std::erase_if(m_dontSwap, [file](const FileStamp& s) { return s.file == file; });
    m_fileReaskTimes.erase(file);
}

bool UpDownClient::isSwapSuspended(const PartFile* file, bool allowShortReaskTime,
                                    bool fileIsNNP) const
{
    if (!file || file == m_reqFile)
        return false;

    // Not a file we asked this source about a moment ago
    if (timeUntilReask(file, allowShortReaskTime, true, fileIsNNP) > 0)
        return true;

    const uint64 curTick = getTickCount();
    for (const auto& stamp : m_dontSwap) {
        if (stamp.file == file)
            return curTick < stamp.timestamp + PURGESOURCESWAPSTOP;
    }
    return false;
}

uint64 UpDownClient::swapBlockLeft(const PartFile* file, bool allowShortReaskTime,
                                   bool fileIsNNP, bool* byStamp) const
{
    // Same two gates as isSwapSuspended(), as time left: the block ends with the later one
    if (byStamp)
        *byStamp = false;
    if (!file || file == m_reqFile)
        return 0;

    const uint64 reask = timeUntilReask(file, allowShortReaskTime, true, fileIsNNP);
    uint64 stampLeft = 0;
    const uint64 curTick = getTickCount();
    for (const auto& stamp : m_dontSwap) {
        if (stamp.file == file) {
            const uint64 end = stamp.timestamp + PURGESOURCESWAPSTOP;
            stampLeft = curTick < end ? end - curTick : 0;
            break;
        }
    }
    if (byStamp)
        *byStamp = stampLeft > reask;
    return std::max(reask, stampLeft);
}

bool UpDownClient::isInNoNeededList(const PartFile* file) const
{
    for (const auto* f : m_otherNoNeeded) {
        if (f == file)
            return true;
    }
    return false;
}

bool UpDownClient::recentlySwappedForSourceExchange() const
{
    if (m_lastSwapForSourceExchangeTick == 0)
        return false;
    const uint64 curTick = getTickCount();
    return (curTick - m_lastSwapForSourceExchangeTick) < SEC2MS(30);
}

void UpDownClient::setSwapForSourceExchangeTick()
{
    m_lastSwapForSourceExchangeTick = getTickCount();
}

void UpDownClient::removeFileFromOtherLists(PartFile* file)
{
    if (!file)
        return;
    m_otherRequests.remove(file);
    m_otherNoNeeded.remove(file);
    // Both sides, as addRequestForAnotherFile() links them; a one-sided unlink left a
    // freed client in the file's A4AF list.
    std::erase(file->a4afSrcList(), this);
}

void UpDownClient::removeFromAllOtherLists()
{
    // Copies: removeFileFromOtherLists() edits both lists. MFC DownloadQueue.cpp:636-657.
    for (auto* file : std::list<PartFile*>(m_otherRequests))
        removeFileFromOtherLists(file);
    for (auto* file : std::list<PartFile*>(m_otherNoNeeded))
        removeFileFromOtherLists(file);
}

// ===========================================================================
// timeUntilReask
// ===========================================================================

uint32 UpDownClient::timeUntilReask() const
{
    return timeUntilReask(m_reqFile);
}

uint32 UpDownClient::timeUntilReask(const PartFile* file, bool allowShortReaskTime,
                                    bool useGivenNNP, bool givenNNP) const
{
    // Not before the pause after fruitless sessions is over.
    const uint64 curTick = getTickCount();
    const uint32 cooldown = file == m_reqFile
        ? static_cast<uint32>(std::min<uint64>(downloadCooldownLeft(curTick), UINT32_MAX)) : 0;

    const uint64 lastAsk = lastAskedTime(file);
    if (lastAsk == 0)
        return cooldown;

    uint32 reaskTime;
    if (allowShortReaskTime || (file == m_reqFile && m_downloadState == DownloadState::None)) {
        // A source we are not talking to at all may be re-asked far sooner than one that
        // answered and parked us. MFC srchybrid/DownloadClient.cpp:1885-1887.
        reaskTime = MIN_REQUESTTIME;
    } else if ((useGivenNNP && givenNNP)
               || (file == m_reqFile && m_downloadState == DownloadState::NoNeededParts)
               || (file != m_reqFile && isInNoNeededList(file)))
    {
        // MFC: NNP sources get doubled reask time to save connections and traffic
        reaskTime = FILEREASKTIME * 2;
    } else {
        reaskTime = FILEREASKTIME;
    }

    const uint64 elapsed = curTick - lastAsk;

    if (elapsed >= reaskTime)
        return cooldown;
    return std::max(reaskTime - static_cast<uint32>(elapsed), cooldown);
}

// ===========================================================================
// Sessions that deliver nothing
// ===========================================================================

void UpDownClient::noteDownloadSessionEndedByPeer()
{
    if (m_downloadState != DownloadState::Downloading || sessionPayloadDown() >= EMBLOCKSIZE)
        return;

    if (AnalyzerRecord* r = analyzerRecord())
        r->addDlSession(true);

    const uint64 now = getTickCount();
    if (auto* ledger = fruitlessLedger()) {
        using Verdict = FruitlessSessionLedger::Verdict;
        const Verdict verdict = ledger->noteFruitlessSession(userHash(), now);
        if (verdict != Verdict::Noted) {
            logDebug([&]() -> QString { return QStringLiteral("Download sessions with %1 gave no data; %2 for %3 s")
                         .arg(argStr(userName()), argStr(verdict == Verdict::Quarantined
                                              ? QStringLiteral("quarantined") : QStringLiteral("paused")),
                              argStr(ledger->heldBackFor(userHash(), now) / 1000)); });
        }
        return;
    }
    if (m_fruitlessSessionTick != 0 && now - m_fruitlessSessionTick <= kFruitlessWindowMs) {
        m_fruitlessSessionTick = 0;
        m_downloadCooldownUntil = now + kDownloadCooldownMs;
        logDebug([&]() -> QString { return QStringLiteral("Two download sessions with %1 gave no data; pausing it for %2 s")
                     .arg(argStr(userName()), argStr(kDownloadCooldownMs / 1000)); });
    } else {
        m_fruitlessSessionTick = now;
    }
}

bool UpDownClient::isDownloadCoolingDown() const
{
    return downloadCooldownLeft(getTickCount()) != 0;
}

uint64 UpDownClient::downloadCooldownLeft(uint64 curTick) const
{
    // The object's own pause (earned before the hash was known) still holds.
    const uint64 own = m_downloadCooldownUntil > curTick ? m_downloadCooldownUntil - curTick : 0;
    const auto* ledger = fruitlessLedger();
    return ledger ? std::max(own, ledger->heldBackFor(userHash(), curTick)) : own;
}

FruitlessSessionLedger* UpDownClient::fruitlessLedger() const
{
    return (theApp.clientList && hasValidHash()) ? &theApp.clientList->fruitlessSessions : nullptr;
}

bool UpDownClient::isInAbandonedBlock(uint64 offset)
{
    const uint64 now = getTickCount();
    std::erase_if(m_abandonedBlocks, [now](const AbandonedBlock& b) {
        return now - b.tick > kUnmatchedWindowMs;
    });
    return std::ranges::any_of(m_abandonedBlocks, [offset](const AbandonedBlock& b) {
        return offset >= b.start && offset <= b.end;
    });
}

// MFC DownloadClient.cpp:2019-2023. Purely the per-file re-ask map, keyed on the current
// request file when none is named, and 0 — "never asked" — when the file is absent.
uint64 UpDownClient::lastAskedTime(const PartFile* file) const
{
    const PartFile* key = file ? file : m_reqFile;
    const auto it = m_fileReaskTimes.find(key);
    return (it != m_fileReaskTimes.end()) ? it->second : 0;
}

// MFC UpDownClient.h:285 — this is the file *re-ask* stamp and nothing else. It must not
// touch m_lastAskedForSources (MFC's separate m_dwLastAskedForSources), which gates source
// exchange: writing both here made isSourceRequestAllowed() false from the very first file
// request onwards, so we never asked a peer for sources over TCP at all.
void UpDownClient::setLastAskedTime()
{
    if (m_reqFile)
        m_fileReaskTimes[m_reqFile] = getTickCount();
}

// ===========================================================================
// updateDisplayedInfo
// ===========================================================================

void UpDownClient::updateDisplayedInfo(bool force)
{
    const uint64 curTick = getTickCount();

    if (!force) {
        // Rate-limit display updates
        if ((curTick - m_lastRefreshedDLDisplay) < MIN2MS(1) + m_randomUpdateWait)
            return;
    }

    m_lastRefreshedDLDisplay = curTick;
    emit updateDisplayedInfoRequested();
}

// ===========================================================================
// AICH
// ===========================================================================

const AICHHash* UpDownClient::reqFileAICHHash() const
{
    // What the peer told us, not our own master hash. Returning ours made every
    // comparison against it trivially true, so an AICH-capable source was always
    // treated as agreeing with us and the part hashset was requested from anyone.
    return m_reqFileAICHHash.get();
}

void UpDownClient::setReqFileAICHHash(const AICHHash& hash)
{
    m_reqFileAICHHash = std::make_unique<AICHHash>(hash);
}

void UpDownClient::clearReqFileAICHHash()
{
    m_reqFileAICHHash.reset();
}

void UpDownClient::sendAICHRequest(PartFile* forFile, uint16 part)
{
    if (!forFile)
        return;

    // Tracked before the send: the answer is matched against this triple, and if the
    // answer never comes (or fails) the same part is asked of another source.
    // MFC DownloadClient.cpp:2033-2040.
    AICHRecoveryHashSet::addClientAICHRequest({part, forFile, this});
    m_aichRequested = true;

    // Build OP_AICHREQUEST: file hash (16) + part number (uint16) + master hash (20)
    SafeMemFile data;
    data.writeHash16(forFile->fileHash());
    data.writeUInt16(part);
    forFile->aichRecoveryHashSet().getMasterHash().write(data);

    // No socket precondition: safeConnectAndSendPacket() dials a source that is only
    // queued, as MFC's SafeConnectAndSendPacket does.
    auto packet = std::make_unique<Packet>(data, OP_EMULEPROT, OP_AICHREQUEST);
    safeConnectAndSendPacket(std::move(packet));
}

void UpDownClient::processAICHAnswer(const uint8* data, uint32 size)
{
    // MFC throws here (DownloadClient.cpp:2054), which drops the peer: an answer we
    // never asked for is either a protocol error or an attempt to feed us hashes.
    if (!m_aichRequested)
        throw FileException("Received unrequested AICH answer");

    m_aichRequested = false;

    if (!data || size <= 16) {
        // The peer's own "I cannot serve this" answer — 16 bytes, hash only.
        AICHRecoveryHashSet::clientAICHRequestFailed(this);
        return;
    }

    SafeMemFile file(data, size);

    uint8 fileHash[16];
    file.readHash16(fileHash);
    const uint16 partNumber = file.readUInt16();

    PartFile* partFile = theApp.downloadQueue ? theApp.downloadQueue->fileByID(fileHash) : nullptr;
    const AICHRecoveryHashSet::RequestedData request = AICHRecoveryHashSet::aichReqDetails(this);

    // The answer has to be the one we asked this client for. Without the triple check a
    // peer could hand us recovery data for any part of any file in the queue.
    if (partFile && request.file == partFile && request.client == this && request.part == partNumber) {
        AICHHash masterHash(file);
        auto& recoveryHashSet = partFile->aichRecoveryHashSet();

        // Status first, then the hash: readRecoveryData() asserts on anything but
        // Trusted/Verified, and one peer vote can push a Trusted set to Untrusted.
        const EAICHStatus status = recoveryHashSet.getStatus();
        if ((status == EAICHStatus::Trusted || status == EAICHStatus::Verified)
            && recoveryHashSet.hasValidMasterHash()
            && recoveryHashSet.getMasterHash() == masterHash)
        {
            if (recoveryHashSet.readRecoveryData(static_cast<uint64>(request.part) * PARTSIZE, file)) {
                AICHRecoveryHashSet::removeClientAICHRequest(this);
                partFile->aichRecoveryDataAvailable(request.part);
                return;
            }
            logDebug([&]() -> QString { return QStringLiteral("processAICHAnswer: recovery data failed to validate from %1")
                         .arg(userName()); });
        } else {
            logDebug([&]() -> QString { return QStringLiteral("processAICHAnswer: master hash differs or hash set not trusted (%1)")
                         .arg(userName()); });
        }
    } else {
        logDebug([&]() -> QString { return QStringLiteral("processAICHAnswer: answer does not match what we asked %1 for")
                     .arg(userName()); });
    }

    AICHRecoveryHashSet::clientAICHRequestFailed(this);
}

void UpDownClient::processAICHRequest(const uint8* data, uint32 size)
{
    // Exact size, as MFC (DownloadClient.cpp:2093) — a short packet drops the peer
    // rather than being silently ignored.
    if (!data || size != 16u + 2u + kAICHHashSize)
        throw FileException("Received AICH request packet with wrong size");

    SafeMemFile file(data, size);

    uint8 fileHash[16];
    file.readHash16(fileHash);
    const uint16 partNumber = file.readUInt16();
    AICHHash masterHash(file);

    if (canServeAICHRecovery(fileHash, partNumber, masterHash))
        return;

    // Every other path answers with the 16-byte hash alone: "asked, cannot serve".
    // It is what lets the asker fail fast and try another source instead of waiting for
    // a disconnect that may never come. MFC DownloadClient.cpp:2134-2137.
    sendAICHRefusal(fileHash);
}

void UpDownClient::processAICHFileHash(SafeMemFile* data, PartFile* file,
                                       const AICHHash* aichHash)
{
    PartFile* partFile = file;
    if (!partFile && data && theApp.downloadQueue) {
        // Standalone OP_AICHFILEHASHANS carries the file hash first.
        uint8 fileHash[16];
        data->readHash16(fileHash);
        partFile = theApp.downloadQueue->fileByID(fileHash);
    }

    AICHHash masterHash;
    if (aichHash)
        masterHash = *aichHash;
    else if (data)
        masterHash.read(*data);
    else
        return;

    if (!partFile || partFile != m_reqFile) {
        logDebug([&]() -> QString { return QStringLiteral("processAICHFileHash: not the file we asked %1 for")
                     .arg(userName()); });
        return;
    }

    // Remember what this peer claims, and let it vote on what the real hash is.
    setReqFileAICHHash(masterHash);
    partFile->voteAICHRoot(masterHash, m_connectAddress);

    const auto& ident = partFile->fileIdentifier();
    if (!ident.hasAICHHash() || ident.getAICHHash() == masterHash)
        return;

    // It answered with a different hash than the one we have verified, so it does not
    // have our file. Handle it like a file-not-found and drop it as a source —
    // MFC DownloadClient.cpp:2158-2187.
    logDebug([&]() -> QString { return QStringLiteral("Client %1 reports a different AICH hash for %2 — removing source")
                   .arg(userName(), partFile->fileName()); });

    // Dead for this file only: it may be a fine source for another one.
    partFile->deadSourceList().addDeadSource(deadSourceKey(), hasLowID());

    if (m_downloadState == DownloadState::ReqHashSet) {
        // Don't accept a hash set from it either — put the requests back.
        if (m_hashsetRequestingMD4) {
            partFile->setMD4HashsetNeeded(true);
            m_hashsetRequestingMD4 = false;
        }
        if (m_hashsetRequestingAICH) {
            partFile->setAICHPartHashsetNeeded(true);
            m_hashsetRequestingAICH = false;
        }
    }

    switch (m_downloadState) {
    case DownloadState::ReqHashSet:
    case DownloadState::Connected:
    case DownloadState::OnQueue:
    case DownloadState::NoNeededParts:
    case DownloadState::Downloading:
        dontSwapTo(partFile);
        if (!swapToAnotherFile(
                QStringLiteral("Source says it doesn't have the file (AICH mismatch). processAICHFileHash()"),
                true, true, true, nullptr, false, false)) {
            if (theApp.downloadQueue)
                theApp.downloadQueue->removeSource(this);
        }
        break;
    default:
        break;
    }
}

// ===========================================================================
// unzip — zlib decompression — faithful port of MFC CUpDownClient::unzip
//
// Called once per compressed sub-packet (~10 KB).  The z_stream persists
// across calls in block->zStream until Z_STREAM_END is reached for the
// full 180 KB block.  block->totalUnzipped tracks cumulative output via
// zS->total_out so that the caller can compute write offsets.
// ===========================================================================

int UpDownClient::unzip(Pending_Block_Struct* block, const uint8* zipped,
                         uint32 lenZipped, uint8** unzipped, uint32* lenUnzipped,
                         int iRecursion)
{
    int err = Z_DATA_ERROR;

    if (!block || !zipped || !unzipped || !lenUnzipped)
        return err;

    z_stream* zS = block->zStream;

    // First call for this block — create and initialise the z_stream
    if (zS == nullptr) {
        block->zStream = new z_stream;
        zS = block->zStream;

        zS->zalloc = nullptr;
        zS->zfree = nullptr;
        zS->opaque = nullptr;

        // Set output pointers here to avoid overwriting on recursive calls
        zS->next_out = *unzipped;
        zS->avail_out = *lenUnzipped;

        err = inflateInit(zS);
        if (err != Z_OK)
            return err;
    }

    // Feed input data
    zS->next_in = const_cast<Bytef*>(zipped);
    zS->avail_in = lenZipped;

    // Only set output pointers on non-recursive calls
    if (iRecursion == 0) {
        zS->next_out = *unzipped;
        zS->avail_out = *lenUnzipped;
    }

    err = inflate(zS, Z_SYNC_FLUSH);

    if (err == Z_STREAM_END) {
        // Stream completed — finish up
        err = inflateEnd(zS);
        if (err != Z_OK)
            return err;

        // Output = bytes produced in this call sequence
        *lenUnzipped = static_cast<uint32>(zS->total_out - block->totalUnzipped);
        block->totalUnzipped = static_cast<uint32>(zS->total_out);

        // zStream is done — null it so caller knows block is complete
        delete block->zStream;
        block->zStream = nullptr;

    } else if (err == Z_OK && zS->avail_out == 0 && zS->avail_in != 0) {
        // Output buffer was too small — expand and recurse
        // Never past what the block can still hold (+300 slack for the stream trailer):
        // a peer-chosen stream must not size our buffer. MFC has no cap here.
        uint64 remaining = EMBLOCKSIZE;
        if (block->block && block->block->endOffset >= block->block->startOffset) {
            const uint64 blockLen = block->block->endOffset - block->block->startOffset + 1;
            remaining = blockLen > block->totalUnzipped ? blockLen - block->totalUnzipped : 0;
        }
        const uint64 cap = std::min<uint64>(remaining, EMBLOCKSIZE) + 300;
        if (*lenUnzipped >= cap) {
            logDebug(QStringLiteral("unzip: output exceeds the requested block, dropping"));
            *lenUnzipped = 0;
            return Z_BUF_ERROR;
        }
        uint64 grown = static_cast<uint64>(*lenUnzipped) * 2;
        if (grown == 0)
            grown = static_cast<uint64>(lenZipped) * 2;
        const auto newLength = static_cast<uint32>(std::clamp<uint64>(grown, 1, cap));

        // Copy successfully unzipped data so far to a larger buffer
        uint8* temp = new (std::nothrow) uint8[newLength];
        uint32 alreadyOut = static_cast<uint32>(zS->total_out - block->totalUnzipped);
        if (!temp || alreadyOut > newLength) {
            delete[] temp;
            *lenUnzipped = 0;
            return Z_DATA_ERROR;
        }
        std::memcpy(temp, *unzipped, alreadyOut);
        delete[] *unzipped;
        *unzipped = temp;
        *lenUnzipped = newLength;

        // Reposition stream output into new buffer
        zS->next_out = *unzipped + alreadyOut;
        zS->avail_out = *lenUnzipped - alreadyOut;

        // Recurse with remaining input
        err = unzip(block, zS->next_in, zS->avail_in,
                    unzipped, lenUnzipped, iRecursion + 1);

    } else if (err == Z_OK && zS->avail_in == 0) {
        // All input consumed, output OK
        *lenUnzipped = static_cast<uint32>(zS->total_out - block->totalUnzipped);
        block->totalUnzipped = static_cast<uint32>(zS->total_out);

    } else {
        // Unexpected error — corrupt data
        logDebug([&]() -> QString { return QStringLiteral("unzip error: %1 %2").arg(err).arg(QString::fromUtf8(zS->msg ? zS->msg : zError(err))); });
    }

    if (err != Z_OK)
        *lenUnzipped = 0;

    return err;
}

// ===========================================================================
// writeReaskFileInfo — private
// ===========================================================================

void UpDownClient::writeReaskFileInfo(SafeMemFile& data) const
{
    // Gated on the UDP version the peer advertised, which is what it parses the ping by —
    // not on our SX or extended-request versions. MFC DownloadClient.cpp:1361-1369.
    if (m_udpVer > 2) {
        if (m_udpVer > 3)
            m_reqFile->writePartStatus(data);
        m_reqFile->writeCompleteSourcesCount(data);
    }
}

// ===========================================================================
// canServeAICHRecovery — private, MFC DownloadClient.cpp:2104-2133
// ===========================================================================

bool UpDownClient::canServeAICHRecovery(const uint8* fileHash, uint16 part,
                                        const AICHHash& masterHash)
{
    KnownFile* knownFile = theApp.sharedFileList ? theApp.sharedFileList->getFileByID(fileHash) : nullptr;
    if (!knownFile || !knownFile->isAICHRecoverHashSetAvailable()) {
        logDebug(QStringLiteral("processAICHRequest: file not found or AICH not available"));
        return false;
    }

    const auto& ident = knownFile->fileIdentifier();
    if (!ident.hasAICHHash() || ident.getAICHHash() != masterHash) {
        logDebug(QStringLiteral("processAICHRequest: master hash mismatch"));
        return false;
    }

    // A part beyond the file, or a trailing part no larger than one block, has no
    // recovery data to give. MFC DownloadClient.cpp:2107-2109.
    const uint64 fileSize = knownFile->fileSize();
    if (knownFile->partCount() <= part
        || fileSize <= static_cast<uint64>(part) * PARTSIZE + EMBLOCKSIZE)
    {
        logDebug([&]() -> QString { return QStringLiteral("processAICHRequest: invalid part number %1").arg(part); });
        return false;
    }

    // known2_64.met is read on a worker (a set missing from the index means a scan of the
    // whole file, and any peer may ask); one at a time, a peer's pile is cut off.
    static std::atomic<int> queued{0};
    if (m_aichAnswersPending >= kMaxAICHAnswersPending || queued.load() >= kMaxAICHAnswersQueued)
        return false;
    ++m_aichAnswersPending;
    ++queued;
    static QThreadPool* const pool = [] {
        auto* p = new QThreadPool;   // leaked: a hung disk must not hold up the exit
        p->setMaxThreadCount(1);
        return p;
    }();
    const QByteArray hash(reinterpret_cast<const char*>(fileHash), 16);
    pool->start([self = QPointer<UpDownClient>(this), hash, part, masterHash, fileSize] {
        const auto done = qScopeGuard([] { --queued; });
        if (!self)
            return;   // peer gone: no scan for nobody
        // HashSetComplete, not Verified: createPartRecoveryData() serves a complete set only
        // and refuses (asserting in a debug build) on anything else, so seeding Verified here
        // meant we never answered a single AICH request. MFC DownloadClient.cpp:2116.
        AICHRecoveryHashSet recoveryHashSet(fileSize);
        recoveryHashSet.setMasterHash(masterHash, EAICHStatus::HashSetComplete);

        auto response = std::make_shared<SafeMemFile>();
        response->writeHash16(reinterpret_cast<const uint8*>(hash.constData()));
        response->writeUInt16(part);
        masterHash.write(*response);
        bool ok = false;
        try {
            ok = recoveryHashSet.createPartRecoveryData(static_cast<uint64>(part) * PARTSIZE, *response);
        } catch (const std::exception&) {
        }
        postToMainThread([self, hash, response, ok] {
            if (!self)
                return;
            --self->m_aichAnswersPending;
            // left meanwhile: no new connection just to answer
            if (!self->m_socket || !self->m_socket->isConnected())
                return;
            if (!ok) {
                logDebug(QStringLiteral("processAICHRequest: createPartRecoveryData failed"));
                self->sendAICHRefusal(reinterpret_cast<const uint8*>(hash.constData()));
                return;
            }
            self->safeConnectAndSendPacket(std::make_unique<Packet>(*response, OP_EMULEPROT, OP_AICHANSWER));
        });
    });
    return true;
}

void UpDownClient::sendAICHRefusal(const uint8* fileHash)
{
    SafeMemFile failure;
    failure.writeHash16(fileHash);
    safeConnectAndSendPacket(std::make_unique<Packet>(failure, OP_EMULEPROT, OP_AICHANSWER));
}

// ===========================================================================
// addFileDown (private)
// ===========================================================================

void UpDownClient::addFileDown(uint64 bytes)
{
    if (!m_reqFile || bytes == 0)
        return;
    std::array<uint8, 16> key{};
    std::memcpy(key.data(), m_reqFile->fileHash(), key.size());
    m_fileDown[key] += bytes;
}

// ===========================================================================
// offerEd3kHint (private)
// ===========================================================================

bool UpDownClient::offerEd3kHint(bool wait)
{
    if (!theApp.ed3kHint || !m_reqFile || m_ed3kRoute != Ed3kRoute::Untried || !hasValidHash())
        return false;
    const auto hint = theApp.ed3kHint(*this, wait);
    if (hint == AppContext::Ed3kHint::NoHint) {
        m_ed3kRoute = Ed3kRoute::Failed;
        m_ed3kFailedAt = 0;   // not a derived hash: never retried
        return false;
    }
    // a derived hash taken over ed3k never sends an eD2K hello: seed Kad here too
    maybeSeedEd3kFromPeer();
    if (hint != AppContext::Ed3kHint::Started)
        return false;
    m_ed3kRoute = Ed3kRoute::Pending;
    return true;
}

// ===========================================================================
// offerEd3kAfterEd2k (private)
// ===========================================================================

void UpDownClient::offerEd3kAfterEd2k()
{
    // queued / transferring on eD2K meanwhile is fine; the peer may be reachable now
    if (m_ed3kRoute == Ed3kRoute::Failed && m_ed3kFailedAt != 0
        && getTickCount() - m_ed3kFailedAt >= ED3K_RETRY_AFTER) {
        logDebug([&]() -> QString { return QStringLiteral("eD2K reached %1: ed3k tried again").arg(userName()); });
        m_ed3kRoute = Ed3kRoute::Untried;
        m_ed3kFailedAt = 0;
    }
    (void)offerEd3kHint(false);
}

} // namespace eMule
