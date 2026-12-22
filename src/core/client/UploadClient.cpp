#include "pch.h"
/// @file UploadClient.cpp
/// @brief UpDownClient upload methods — scoring, block management, upload statistics.
///
/// Ported from MFC srchybrid/UploadClient.cpp.
/// Methods of UpDownClient related to upload functionality.

#include "client/UpDownClient.h"
#include "client/ClientCredits.h"
#include "client/ClientList.h"
#include "app/AppContext.h"
#include "crypto/FileIdentifier.h"
#include "files/Collection.h"
#include "files/KnownFile.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "stats/RouteCensus.h"
#include "stats/Statistics.h"
#include "net/EMSocket.h"
#include "net/Packet.h"
#include "transfer/DownloadQueue.h"
#include "transfer/UploadDiskIOThread.h"
#include "transfer/UploadQueue.h"
#include "utils/TimeUtils.h"

#include "prefs/Preferences.h"
#include "utils/Log.h"
#include "utils/OtherFunctions.h"
#include "utils/SafeFile.h"
#include "utils/StringUtils.h"
#include "utils/ArgStr.h"


namespace eMule {

// ===========================================================================
// score — MFC UploadClient.cpp:182-233
// ===========================================================================

uint64 UpDownClient::score(bool sysValue, bool isDownloading, bool onlyBaseValue) const
{
    if (!m_uploadFile)
        return 0;

    // A URL client has no credits and never competes for a queue slot.
    // MFC asserts on the type here (srchybrid/UploadClient.cpp:187-190).
    if (!m_credits)
        return 0;

    // Verify upload file is still shared
    if (theApp.sharedFileList && !theApp.sharedFileList->getFileByID(m_reqUpFileId.data()))
        return 0;

    // The identity checks below key off MFC's GetIP(), which is m_dwUserIP — the address we
    // actually saw this peer at, 0 until we have had a connection (srchybrid/UpdownClient.h:457).
    // That is m_userAddress here, not m_connectAddress: the latter can hold an IPv6 we merely
    // intend to dial. The whole Address, so an IPv6 peer is bound to its address too.
    const Address& identIP = m_userAddress;

    // A peer whose secure identity does not match the address it is talking from. MFC
    // srchybrid/UploadClient.cpp:196-197 — "bad clients", scored out of the queue entirely.
    if (m_credits->currentIdentState(identIP) == IdentState::IdBadGuy)
        return 0;

    // The friend slot: flat, and ahead of the ban check exactly as MFC has it
    // (srchybrid/UploadClient.cpp:199-200), so a friend we granted the slot to keeps it even
    // while banned — the grant is a deliberate manual act and outranks the automatic gates.
    //
    // All three conjuncts are MFC's, and all three are load-bearing here. friendPtr()
    // validates against the friend list, so a slot left over from a removed friend or from a
    // client whose user hash changed does not count; friendSlot() carries MFC's ident gate;
    // and !hasLowID() keeps the priority slot away from a peer we cannot dial anyway.
    if (friendPtr() && friendSlot() && !hasLowID())
        return kFriendSlotScore;

    // MFC srchybrid/UploadClient.cpp:202. isBanned() rather than the bare upload state: it
    // also covers an IP ban held by ClientList, which is the test checkWaitingListAdmission()
    // already applies when the peer asks. gplEvildoer() gets its only reader here, as in MFC.
    if (isBanned() || m_gplEvildoer)
        return 0;

    // MFC srchybrid/UploadClient.cpp:205-206. Only for a system-value query — a caller
    // ranking the waiting list must not zero a Low-ID peer, or it could never climb back to
    // the top when it reconnects. See the note on the declaration.
    if (sysValue && !isReachableForSlot())
        return 0;

    // Base value — MFC srchybrid/UploadClient.cpp:208-227, kept in milliseconds where MFC
    // divides by SEC2MS(1.0f). See the note on the declaration for why.
    const uint64 curTick = getTickCount();
    const uint64 waitTime = waitStartTime();

    // double, not float: the product below outgrows float's exact-integer range within an
    // hour of waiting, so the low bits of two clients' scores would be rounding noise.
    double score = (waitTime != 0) ? static_cast<double>(curTick - waitTime) : 0.0;

    if (onlyBaseValue) {
        // A fixed base, so the caller gets the credit ratio on its own instead of a second
        // copy of the queue score. This is what feeds the "Rating" figure in Client Details.
        score = SEC2MS(100);
    } else if (isDownloading && m_uploadTime != 0) {
        // isDownloading is MFC's sense: this peer is downloading *from us*, i.e. it holds a
        // live slot. We don't want one client to download forever, so the first 15 min of
        // download time counts as 15 min of waiting and earns a 15 min bonus while still
        // inside that window (which avoids 20-second uploads). After it the score stops
        // rising, because m_uploadTime is frozen at the moment the slot went live.
        // MFC srchybrid/UploadClient.cpp:216-223.
        //
        // m_uploadTime == 0 would mean the flag was passed for a client that never started
        // uploading, and the subtraction would wrap to ~UINT32_MAX; leave the waiting base
        // alone in that case. Unreachable through isUploadingToPeer(), which implies
        // setUploadState(Uploading) ran and stamped the time.
        score  = static_cast<double>(m_uploadTime - waitTime);
        // a resumed slot's 15 min count from where it started before the restart
        const uint64 slotStart = m_uploadTime - std::min<uint64>(m_slotCarryMs, m_uploadTime);
        score += (curTick >= slotStart + MIN2MS(15)) ? MIN2MS(15) : MIN2MS(30);
    }

    // The credit ratio, gated on the preference — MFC srchybrid/UploadClient.cpp:224-225.
    // This is the preference's only consumer in MFC too, so without the gate the Options
    // checkbox "Use credit system (reward uploaders)" changes nothing at all.
    if (thePrefs.useCreditSystem())
        score *= static_cast<double>(m_credits->scoreRatio(identIP));

    // ClientAnalyzer behaviour score, on top of the credit ratio. Not eMuleFuture, which
    // used it instead of the credits.
    if (thePrefs.clientAnalyzer())
        score *= static_cast<double>(analyzerScore());

    // The file priority, for a full score only — MFC srchybrid/UploadClient.cpp:226-227.
    // Skipping it is what makes the onlyBaseValue figure a different number from the queue
    // score rather than a duplicate of it.
    //
    // Not routed through getCombinedFilePrioAndCredit(): that helper carries MFC's extra 10x
    // for the soft queue-limit comparison, and it bundles the ratio, which now has to be
    // gated separately. Both factors are therefore applied here in MFC's own shape and
    // magnitude, so a score printed by this port matches GetScore once the millisecond base
    // is divided out.
    if (!onlyBaseValue)
        score *= static_cast<double>(filePrioAsNumber()) * 0.1;

    // Ancient eMules are worth half. MFC srchybrid/UploadClient.cpp:230-231.
    //
    // Transcribed from m_emuleVersion rather than through isEmuleClient(): MFC's
    // IsEmuleClient() is literally `m_byEmuleVersion != 0` (srchybrid/UpdownClient.h:133),
    // whereas this port redefined it as `m_emuleProtocol || hashType() == eMule`, so reusing
    // our spelling would change which clients are penalised. ClientSoftware's values are
    // EClientSoftware's verbatim, so `< 10` still means "eMule or an eMule-compatible" and
    // excludes the default Unknown.
    if ((m_emuleVersion != 0 || static_cast<uint8>(m_clientSoft) < 10) && m_emuleVersion <= 0x19)
        score *= 0.5;

    // Soft anti-leecher verdict: a third of the score. Xtreme srchybrid/UploadClient.cpp:469-471.
    // With DLP off a verdict only feeds the ClientAnalyzer.
    if (m_leecherCategory != LeecherCategory::None && thePrefs.antiLeecher())
        score *= 0.33;

    // A file we have not yet given away half of once: its requesters move up by a
    // fixed 50 points, so a fresh release spreads before the well-seeded ones.
    if (!onlyBaseValue && m_uploadFile->allTimeUploadRatio() < kUnderServedRatio)
        score += kUnderServedBonus;

    if (!onlyBaseValue && !sysValue) {
        // A peer we are also downloading from gets a one-unit nudge — enough to break a tie
        // in its favour and nothing more. Deliberately kept, and deliberately not MFC:
        // neither eMule nor MorphXT has this term, and the test really is the *download*
        // sense (we are downloading from this peer), not isUploadingToPeer(). The reciprocal
        // case is what the isDownloading base value above covers.
        if (m_downloadState == DownloadState::Downloading)
            score += 1.0;
    }

    // No clamp. See the note on the declaration: capping at UINT32_MAX collapsed every
    // client past a few hours of waiting into a tie, and slot selection silently degraded
    // to insertion order.
    return static_cast<uint64>(score);
}

// ===========================================================================
// queueScore — PowerShare lane on top of score()
// ===========================================================================

uint64 UpDownClient::queueScore(bool sysValue) const
{
    // 0 (banned, identity mismatch, unreachable) stays 0
    const uint64 s = score(sysValue);
    if (s == 0 || s >= kFriendSlotScore)
        return s;
    if (m_slotPreempted)
        return std::min(s + kPreemptedLane, kFriendSlotScore - 1);
    return inPowerShareLane() ? std::min(s + kPowerShareLane, kPreemptedLane - 1) : s;
}

bool UpDownClient::inPowerShareLane() const
{
    return m_uploadFile && m_uploadFile->isPowerShared()
        && !(m_leecherCategory != LeecherCategory::None && thePrefs.antiLeecher())
        && !m_gplEvildoer && !isBanned()
        && !(friendPtr() && friendSlot() && !hasLowID());
}

// ===========================================================================
// getCombinedFilePrioAndCredit
// ===========================================================================

float UpDownClient::getCombinedFilePrioAndCredit() const
{
    // MFC srchybrid/UploadClient.cpp:139. No credits means a URL client, which never
    // competes for a queue slot, so it contributes 0 rather than the bare file priority —
    // otherwise it would drag UploadQueue's average towards a value it cannot itself reach.
    if (!m_credits)
        return 0.0f;

    const float analyzer = thePrefs.clientAnalyzer() ? analyzerScore() : 1.0f;
    return 10.0f * m_credits->scoreRatio(m_userAddress) * analyzer
                 * static_cast<float>(filePrioAsNumber());
}

// ===========================================================================
// processExtendedInfo — MFC UploadClient.cpp:235-279
// ===========================================================================

bool UpDownClient::processExtendedInfo(SafeMemFile& data, KnownFile* file)
{
    // Whatever this peer said about a previous file is void — MFC UploadClient.cpp:237-240.
    m_upPartStatus.clear();
    m_upPartCount = 0;
    m_upCompleteSourcesCount = 0;

    if (m_extendedRequestsVer == 0)
        return true;

    if (!file)
        return false;

    // The wire count is the ED2K one; our data part count is one lower for a size that
    // is an exact multiple of PARTSIZE. Comparing it against partCount() made us answer
    // every such request from an MFC peer with OP_FILEREQANSNOFIL.
    const uint16 wirePartCount = data.readUInt16();

    if (wirePartCount == 0) {
        // Peer doesn't say — assume it holds nothing yet (MFC UploadClient.cpp:245-249).
        m_upPartCount = file->partCount();
        if (m_upPartCount == 0)
            return false;
        m_upPartStatus.assign(m_upPartCount, 0);
    } else {
        if (file->ed2kPartCount() != wirePartCount)
            return false;   // part count stays 0 — MFC UploadClient.cpp:251-255

        m_upPartCount = file->partCount();
        m_upPartStatus.assign(m_upPartCount, 0);

        // Framed by the ED2K count the sender wrote, not by our part count: reading one
        // byte fewer would misalign the complete-source count that follows.
        const uint16 byteCount = (wirePartCount + 7) / 8;
        std::vector<uint8> bitmap(byteCount);
        data.read(bitmap.data(), byteCount);

        for (uint16 i = 0; i < m_upPartCount; ++i)
            m_upPartStatus[i] = (bitmap[i / 8] & (1 << (i % 8))) ? 1 : 0;
    }

    // Complete-source count for ExtendedRequests v2+. It used to be read and dropped,
    // which left every peer's contribution to the file's estimate at zero.
    if (m_extendedRequestsVer > 1) {
        const uint16 previous = m_upCompleteSourcesCount;
        const uint16 reported = data.readUInt16();
        setUpCompleteSourcesCount(reported);
        if (previous != reported)
            file->updatePartsInfo();
    }

    checkAnalyzerFileFaker();
    return true;
}

// ===========================================================================
// setUploadFileID — MFC UploadClient.cpp:281-319
// ===========================================================================

void UpDownClient::setUploadFileID(KnownFile* newReqFile)
{
    if (thePrefs.logRawSocketPackets())
        logDebug([&]() -> QString { return QStringLiteral("setUploadFileID: old=%1 new=%2 for %3")
                     .arg(argStr(m_uploadFile ? m_uploadFile->fileName() : QStringLiteral("null")),
                          argStr(newReqFile ? newReqFile->fileName() : QStringLiteral("null")),
                          argStr(userName())); });
    if (m_uploadFile == newReqFile)
        return;

    // Block lists stay: they belong to the slot, not the file (MFC SetUploadFileID leaves
    // them alone). Flushing here dropped the old file's in-flight blocks mid-slot.

    // Remove from old file's uploading list
    if (m_uploadFile) {
        m_uploadFile->removeUploadingClient(this);
    }

    m_uploadFile = newReqFile;

    if (m_uploadFile) {
        // Copy file hash to reqUpFileId
        if (m_uploadFile->fileHash()) {
            md4cpy(m_reqUpFileId.data(), m_uploadFile->fileHash());
        }

        m_uploadFile->addUploadingClient(this);

        // Reset part status for new file
        m_upPartStatus.clear();
        m_upPartCount = 0;
    } else {
        md4clr(m_reqUpFileId.data());
        m_upPartStatus.clear();
        m_upPartCount = 0;
    }
}

// ===========================================================================
// addReqBlock — MFC UploadClient.cpp:322-418
// ===========================================================================

void UpDownClient::addReqBlock(Requested_Block_Struct* reqBlock)
{
    if (!reqBlock)
        return;

    // A peer only learns it may request parts from the OP_ACCEPTUPLOADREQ sent as the slot
    // is activated, so anything arriving before that is either a confused or a probing
    // client. MFC srchybrid/UploadClient.cpp:327-332.
    if (m_uploadState != UploadState::Uploading) {
        if (thePrefs.logUlDlEvents()) {
            logDebug([&]() -> QString { return QStringLiteral("addReqBlock: %1 requested a block without holding an "
                                    "upload slot — dropped").arg(userName()); });
        }
        delete reqBlock;
        return;
    }
    ++m_slotBlocksAsked;
    m_slotLastRequestTick = getTickCount();

    // A collection slot bypassed the whole queue for one small file; it must not become a
    // free pass for anything else. MFC srchybrid/UploadClient.cpp:335-345.
    if (m_collectionUploadSlot && theApp.sharedFileList) {
        const KnownFile* srcFile = theApp.sharedFileList->getFileByID(reqBlock->fileID.data());
        if (srcFile
            && (!Collection::hasCollectionExtension(srcFile->fileName())
                || srcFile->fileSize() > MAXPRIORITYCOLL_SIZE))
        {
            logDebug([&]() -> QString { return QStringLiteral("addReqBlock: %1 tried to use its collection slot for "
                                    "%2 — dropped").arg(userName(), srcFile->fileName()); });
            delete reqBlock;
            return;
        }
    }

    // MFC srchybrid/UploadClient.cpp:347-410. Every check runs here so the disk thread can
    // trust what it is handed; a bad request is dropped, never fatal to the slot.
    const auto drop = [&](const QString& why) {
        if (thePrefs.logUlDlEvents()) {
            logDebug([&]() -> QString { return QStringLiteral("addReqBlock: %1 — %2 (%3-%4) dropped")
                         .arg(argStr(userName()), argStr(why),
                              argStr(reqBlock->startOffset), argStr(reqBlock->endOffset)); });
        }
        delete reqBlock;
    };

    // The block names its file; the disk read follows it, not m_uploadFile, which an A4AF
    // peer may have pointed elsewhere mid-slot.
    KnownFile* srcFile = theApp.sharedFileList
        ? theApp.sharedFileList->getFileByID(reqBlock->fileID.data()) : nullptr;
    if (!srcFile) {
        drop(QStringLiteral("requested file not found"));
        return;
    }

    // A part file must not serve a gap or unflushed bytes: they would go out as zeros and
    // read as corruption.
    if (srcFile->isPartFile() && reqBlock->endOffset > reqBlock->startOffset
        && !static_cast<PartFile*>(srcFile)->isCompleteBDSafe(reqBlock->startOffset,
                                                               reqBlock->endOffset - 1))
    {
        drop(QStringLiteral("requested block is not complete"));
        return;
    }

    if (reqBlock->startOffset >= reqBlock->endOffset
        || reqBlock->endOffset > srcFile->fileSize())
    {
        drop(QStringLiteral("invalid block range or past EOF"));
        return;
    }

    if (reqBlock->endOffset - reqBlock->startOffset > EMBLOCKSIZE * 3) {
        drop(QStringLiteral("requested block too large"));
        return;
    }

    // Older clients re-request blocks still pending; serving each copy again doubles the
    // upload and lets the buffer grow past the peer's request window.
    const auto sameBlock = [reqBlock](const Requested_Block_Struct* b) {
        return b && b->startOffset == reqBlock->startOffset
            && b->endOffset == reqBlock->endOffset
            && md4equ(b->fileID.data(), reqBlock->fileID.data());
    };
    if (std::ranges::any_of(m_doneBlocks, sameBlock)
        || std::ranges::any_of(m_blockRequests, sameBlock))
    {
        delete reqBlock;
        return;
    }

    // Not MFC (emule-qt#54): a part this peer already got from us twice in full (once
    // plus one repair) is not served a third time. Checked after the dedup above, so a
    // block still in flight being asked for again never counts.
    if (isRepeatChunkRequest(*reqBlock)) {
        const uint64 part = reqBlock->startOffset / PARTSIZE;
        // When the last copy went out, so the log shows this is no burst
        const uint64 now = getTickCount();
        const uint64 last = theApp.clientList->repeatChunks.lastDelivery(
            userHash(), reqBlock->fileID.data(), reqBlock->startOffset, now);
        const auto ago = std::chrono::seconds((now - last) / 1000);
        const QString reason = QStringLiteral("re-requested part %1 of '%2' after getting it %3 times "
                                              "within %4 h (last %5 ago)")
                                   .arg(argStr(part), argStr(srcFile->fileName()),
                                        argStr(RepeatChunkGuard::kMaxDeliveries),
                                        argStr(RepeatChunkGuard::kWindowMs / 3'600'000),
                                        argStr(formatDuration(ago)));
        delete reqBlock;
        if (thePrefs.logBannedClients())
            logLeecher(QStringLiteral("Clients: %1 (%2), %3")
                           .arg(userName(), ipstr(m_userAddress), reason));
        ban(reason);   // CLIENTBANTIME, 2 h
        if (theApp.uploadQueue)
            theApp.uploadQueue->removeFromUploadQueue(this, QStringLiteral("Banned: ") + reason);
        return;
    }

    // Requests are cheap to keep (MFC keeps them all) and some clients ask far ahead, so
    // the limit is generous: more than one session can serve. It only stops hoarding.
    if (m_blockRequests.size() >= kMaxPendingBlockRequests) {
        drop(QStringLiteral("too many pending block requests"));
        return;
    }

    m_blockRequests.push_back(reqBlock);
    ++m_slotBlocksAccepted;
    startBlockReads();
}

// ===========================================================================
// startBlockReads — MFC UploadDiskIOThread.cpp:173-262 (StartCreateNextBlockPackage)
// ===========================================================================

void UpDownClient::startBlockReads()
{
    if (m_uploadState != UploadState::Uploading || !theApp.uploadQueue || !theApp.sharedFileList)
        return;
    auto* diskIO = theApp.uploadQueue->diskIOThread();
    if (!diskIO)
        return;

    // MFC buffers one block, five for a fast upload. The rate term keeps a slot faster
    // than that fed between two calls; the cap bounds what one peer can make us hold.
    uint64 limit = m_upDatarate > BIGBUFFER_MINDATARATE ? 5 * EMBLOCKSIZE + 1 : EMBLOCKSIZE + 1;
    limit = std::max(limit, std::min<uint64>(uint64{m_upDatarate} * 2, kMaxUploadBufferBytes));

    for (auto it = m_blockRequests.begin(); it != m_blockRequests.end();) {
        Requested_Block_Struct* block = *it;
        if (block->readQueued) {
            ++it;
            continue;
        }
        if (payloadInBuffer() + m_blockReadBytesQueued >= limit)
            break;

        const KnownFile* srcFile = theApp.sharedFileList->getFileByID(block->fileID.data());
        if (!srcFile) {
            // Unshared since it was requested.
            delete block;
            it = m_blockRequests.erase(it);
            continue;
        }
        // Being moved to incoming: wait, the next pass reads from the new path.
        // MFC srchybrid/UploadDiskIOThread.cpp:216.
        if (srcFile->uploadReadsOnHold())
            break;

        if (thePrefs.logRawSocketPackets())
            logDebug([&]() -> QString { return QStringLiteral("startBlockReads: start=%1 end=%2 file=%3")
                         .arg(block->startOffset).arg(block->endOffset).arg(srcFile->fileName()); });

        BlockReadRequest readReq;
        readReq.setFile(*srcFile, m_dataCompVer != 0);
        readReq.client = this;
        readReq.startOffset = block->startOffset;
        readReq.endOffset = block->endOffset;
        diskIO->queueBlockRead(std::move(readReq));

        block->readQueued = true;
        if (m_blockReadBytesQueued == 0)
            m_readWaitSinceTick = getTickCount();
        m_blockReadBytesQueued += block->endOffset - block->startOffset;
        ++it;
    }
}

// ===========================================================================
// updateUploadingStatisticsData — MFC UploadClient.cpp:425-484
// ===========================================================================

void UpDownClient::updateUploadingStatisticsData()
{
    const uint64 curTick = getTickCount();

    uint32 sentBytesCompleteFile = 0;
    uint32 sentBytesPartFile = 0;

    if (m_socket) {
        sentBytesCompleteFile = static_cast<uint32>(m_socket->getSentBytesCompleteFileSinceLastCallAndReset());
        sentBytesPartFile = static_cast<uint32>(m_socket->getSentBytesPartFileSinceLastCallAndReset());

        // Two different quantities, and MFC keeps them apart (srchybrid/UploadClient.cpp:441-451).
        // sentWire is what actually went out on the wire — file payload plus the 6-byte ed2k
        // header and the 24/28/32-byte in-packet header of every data packet — and it feeds
        // the transfer totals and the credit system. sentPayload is the file data alone, and
        // it feeds the per-slot session counter that gates slot rotation, so that a peer is
        // not rotated out early on framing overhead it never asked for.
        const uint32 sentWire = sentBytesCompleteFile + sentBytesPartFile;
        const uint32 sentPayload = m_socket->getSentPayloadSinceLastCall(true);

        m_transferredUp += sentWire;
        m_curQueueSessionPayloadUp += sentPayload;
        if (sentPayload > 0)
            confirmSentBlocks();

        // Reward this peer for what we just gave it — MFC srchybrid/UploadClient.cpp:442.
        // Keyed on m_userAddress (MFC's GetIP()), matching the ident gate in score().
        if (m_credits && sentWire > 0)
            m_credits->addUploaded(sentWire, m_userAddress);
        if (sentWire > 0) {
            if (AnalyzerRecord* r = analyzerRecord()) {
                r->addUploaded(sentBytesCompleteFile, false);
                r->addUploaded(sentBytesPartFile, true);
            }
        }

        // Per-file "Transferred" — MFC srchybrid/UploadClient.cpp:447-450. Looked up by the
        // requested file ID rather than through the cached m_uploadFile, because a file switch
        // can leave data for the previous file still in the send queue; MFC accepts the same
        // rare misattribution rather than paying for exact tracking.
        if (sentPayload > 0 && theApp.sharedFileList) {
            if (KnownFile* upFile = theApp.sharedFileList->getFileByID(m_reqUpFileId.data()))
                upFile->statistic.addTransferred(sentPayload);
        }

        // Per-client/port/source breakdown tracking
        if (sentWire > 0)
            countFileData(sentWire, true);
        if (sentWire > 0 && theApp.statistics) {
            if (sentBytesCompleteFile > 0)
                theApp.statistics->addTransferData(clientSoft(), userPort(),
                                                   false, true, sentBytesCompleteFile, isEmuleQt());
            if (sentBytesPartFile > 0)
                theApp.statistics->addTransferData(clientSoft(), userPort(),
                                                   true, true, sentBytesPartFile, isEmuleQt());

            // MFC passes `IsFriend() && GetFriendSlot()` as the last argument to both
            // Add2SessionTransferData calls above (srchybrid/UploadClient.cpp:438-439);
            // here it is a separate counter. This is its only writer — without it
            // sessionSentBytesToFriend, the Statistics panel figure and the
            // cumTotalUploadedToFriend it feeds are all permanently zero, and
            // UploadQueue's friend datarate has nothing monotonic to subtract.
            //
            // Takes the wire figure, because that is what the two calls above carry the
            // friend flag alongside in MFC.
            if (friendPtr() && friendSlot())
                theApp.statistics->addSessionSentBytesToFriend(sentWire);
        }
    }

    addUpRateSample(sentBytesCompleteFile + sentBytesPartFile, curTick);
}

void UpDownClient::addUpRateSample(uint32 sentBytesFile, uint64 curTick)
{
    // MFC gating: only add sample when data was sent, list is empty, or 1s gap
    if (sentBytesFile > 0 || m_averageUDR.empty() ||
        curTick >= m_averageUDR.back().timestamp + 1000)
    {
        m_averageUDR.push_back({sentBytesFile, curTick});
        m_sumForAvgUpDataRate += sentBytesFile;
    }

    // Remove entries older than 10 seconds
    while (!m_averageUDR.empty() && (curTick - m_averageUDR.front().timestamp) > 10000) {
        m_sumForAvgUpDataRate -= m_averageUDR.front().dataLen;
        m_averageUDR.pop_front();
    }

    // Calculate rate — require 2s since upload start (MFC guard)
    if (!m_averageUDR.empty() &&
        curTick > m_averageUDR.front().timestamp &&
        getUpStartTimeDelay() > 2000)
    {
        const auto elapsed = static_cast<uint32>(curTick - m_averageUDR.front().timestamp);
        m_upDatarate = static_cast<uint32>((m_sumForAvgUpDataRate * 1000) / elapsed);
    } else {
        m_upDatarate = 0;
    }
}

// ===========================================================================
// sendOutOfPartReqsAndAddToWaitingQueue
// ===========================================================================

bool UpDownClient::sendOutOfPartReqs()
{
    if (m_sentOutOfPartReqs)
        return false;

    if (m_socket) {
        auto packet = std::make_unique<Packet>(OP_OUTOFPARTREQS, 0);
        packet->prot = OP_EDONKEYPROT;
        sendPacket(std::move(packet));
    }

    // MFC: set flag AFTER sending packet
    m_sentOutOfPartReqs = true;
    return true;
}

void UpDownClient::sendOutOfPartReqsAndAddToWaitingQueue()
{
    if (!sendOutOfPartReqs())
        return;

    // ignoreTimeLimit (MFC srchybrid/UploadClient.cpp:499): we put the peer back, it
    // did not ask — so this is not one of its requests and must not count as one.
    if (theApp.uploadQueue)
        theApp.uploadQueue->addClientToQueue(this, /*ignoreTimeLimit=*/true);
}

UpDownClient::UpSlotActivity UpDownClient::upSlotActivity(uint32 slotAgeMs) const
{
    if (m_blockRequests.empty() && payloadInBuffer() == 0 && m_blockReadBytesQueued == 0) {
        // MFC asks for the next block only once the last one is in
        // (srchybrid/DownloadClient.cpp:1121-1129); our 1 MiB SO_SNDBUF takes a whole
        // block at once, so a peer still receiving it has not had the chance to ask.
        // Unless nothing of it has been acked for kUnackedStuckMs: the data is not
        // getting through, and the socket timeout alone would hold the slot longer.
        const EMSocket* sock = getFileUploadSocket();
        if (sock && sock->sendBacklog() != 0)
            return m_slotUnackedStuckMs >= kUnackedStuckMs ? UpSlotActivity::Stalled : UpSlotActivity::Busy;
        return UpSlotActivity::Idle;
    }
    // Nothing to send because our own read has not come back: a stalling drive (USB),
    // not the peer. Giving the slot away would only queue the next peer behind it.
    if (m_blockReadBytesQueued != 0 && payloadInBuffer() == 0 && m_readWaitSinceTick != 0
        && getTickCount() - m_readWaitSinceTick < kDiskWaitMaxMs) {
        const EMSocket* sock = getFileUploadSocket();
        if (!sock || sock->sendBacklog() == 0)
            return UpSlotActivity::Busy;
    }
    // m_upDatarate is an average over ten seconds: zero means nothing left in all of them.
    if (slotAgeMs > kUpSlotWarmupMs && m_upDatarate == 0)
        return UpSlotActivity::Stalled;
    return UpSlotActivity::Busy;
}

QString UpDownClient::upSlotDebugInfo() const
{
    if (m_upSlotInfoAtSocketGone)
        return *m_upSlotInfoAtSocketGone + QStringLiteral(" (at disconnect)");
    const uint64 now = getTickCount();
    const auto age = [now](uint64 tick) {
        return tick ? QStringLiteral("%1 s ago").arg((now - tick) / 1000) : QStringLiteral("never");
    };
    // Unacked tells the two stalls apart: > 0 the peer has not got the data, 0 it has
    // and did not ask again.
    const EMSocket* sock = getFileUploadSocket();
    const QString unacked = sock ? QString::number(sock->sendBacklog()) : QStringLiteral("n/a");

    // Wire = payload + 30 B framing per data packet; it is what the Upload column shows (#110).
    return QStringLiteral("slot %1 s, payload sent %2 B (wire %13 B), in buffer %3 B, unacked %4 B (no ack %12 s), "
                          "requests asked %5 accepted %6 served %7 pending %8, "
                          "last request %9, last block queued %10, rate %11 B/s")
        .arg(getUpStartTimeDelay() / 1000)
        .arg(m_curQueueSessionPayloadUp)
        .arg(payloadInBuffer())
        .arg(unacked)
        .arg(m_slotBlocksAsked)
        .arg(m_slotBlocksAccepted)
        .arg(m_slotBlocksServed)
        .arg(m_blockRequests.size())
        .arg(age(m_slotLastRequestTick), age(m_slotLastServedTick))
        .arg(m_upDatarate)
        .arg(m_slotUnackedStuckMs / 1000)
        .arg(sessionUp());
}

void UpDownClient::noteSendBacklog(uint64 curTick)
{
    const EMSocket* sock = getFileUploadSocket();
    const uint64 backlog = sock ? sock->sendBacklog() : 0;
    // Any drop means the peer acked something; new writes alone only raise it.
    if (backlog == 0 || backlog < m_slotLastBacklog || m_slotAckProgressTick == 0)
        m_slotAckProgressTick = curTick;
    m_slotLastBacklog = backlog;
    m_slotUnackedStuckMs = backlog == 0 ? 0
        : static_cast<uint32>(std::min<uint64>(curTick - m_slotAckProgressTick, UINT32_MAX));

    // the peer has everything it asked for and asks nothing more
    const bool noRequest = backlog == 0 && m_blockRequests.empty() && payloadInBuffer() == 0
                        && m_blockReadBytesQueued == 0;
    if (!noRequest)
        m_slotNoRequestSinceTick = 0;
    else if (m_slotNoRequestSinceTick == 0)
        m_slotNoRequestSinceTick = curTick;
    m_slotNoRequestMs = noRequest ? curTick - m_slotNoRequestSinceTick : 0;
}

void UpDownClient::noteUpSlotSocketGone()
{
    if (m_uploadState == UploadState::Uploading && thePrefs.verbose())
        m_upSlotInfoAtSocketGone = upSlotDebugInfo();
}

// ===========================================================================
// flushSendBlocks
// ===========================================================================

void UpDownClient::flushSendBlocks()
{
    // Clean up pending block requests
    for (auto* block : m_blockRequests)
        delete block;
    m_blockRequests.clear();
    m_blockReadBytesQueued = 0;
    m_readWaitSinceTick = 0;

    for (auto* block : m_doneBlocks)
        delete block;
    m_doneBlocks.clear();
    m_sentRanges.clear();

    // What has not gone out by now is not known to have reached the peer.
    m_unconfirmedSends.clear();

    m_slotBlocksAsked = 0;
    m_slotBlocksAccepted = 0;
    m_slotBlocksServed = 0;
    m_slotLastRequestTick = 0;
    m_slotLastServedTick = 0;
    m_slotLastBacklog = 0;
    m_slotAckProgressTick = 0;
    m_slotUnackedStuckMs = 0;
    m_slotNoRequestSinceTick = 0;
    m_slotNoRequestMs = 0;
    m_upSlotInfoAtSocketGone.reset();
}

// ===========================================================================
// markBlockDone — MFC UploadDiskIOThread.cpp:262 (queue head → done head)
// ===========================================================================

bool UpDownClient::requeueBlockRead(const uint8* fileId, uint64 startOffset, uint64 endOffset)
{
    const auto it = std::ranges::find_if(m_blockRequests, [&](const Requested_Block_Struct* b) {
        return b && b->readQueued && b->startOffset == startOffset && b->endOffset == endOffset
            && md4equ(b->fileID.data(), fileId);
    });
    if (it == m_blockRequests.end())
        return false;
    (*it)->readQueued = false;
    m_blockReadBytesQueued -= std::min(m_blockReadBytesQueued, endOffset - startOffset);
    if (m_blockReadBytesQueued == 0)
        m_readWaitSinceTick = 0;
    return true;
}

bool UpDownClient::markBlockDone(const uint8* fileId, uint64 startOffset, uint64 endOffset)
{
    const auto it = std::ranges::find_if(m_blockRequests, [&](const Requested_Block_Struct* b) {
        return b && b->startOffset == startOffset && b->endOffset == endOffset
            && md4equ(b->fileID.data(), fileId);
    });
    if (it == m_blockRequests.end())
        return false;
    if ((*it)->readQueued) {
        const uint64 len = endOffset - startOffset;
        m_blockReadBytesQueued -= std::min(m_blockReadBytesQueued, len);
        // A read came back: the wait for the rest starts over
        m_readWaitSinceTick = m_blockReadBytesQueued == 0 ? 0 : getTickCount();
    }
    m_doneBlocks.push_front(*it);
    noteSentRange(**it);
    m_blockRequests.erase(it);
    ++m_slotBlocksServed;
    m_slotLastServedTick = getTickCount();
    while (m_doneBlocks.size() > kMaxDoneBlocks) {
        delete m_doneBlocks.back();
        m_doneBlocks.pop_back();
    }
    return true;
}

void UpDownClient::noteBlockQueuedForSend(const uint8* fileId, uint64 fileSize,
                                          uint64 startOffset, uint64 endOffset)
{
    if (!fileId || !thePrefs.banRepeatChunkRequests() || !hasValidHash())
        return;
    if (m_unconfirmedSends.size() >= kMaxUnconfirmedSends)
        m_unconfirmedSends.pop_front();
    UnconfirmedSend sent;
    md4cpy(sent.fileId.data(), fileId);
    sent.fileSize = fileSize;
    sent.start = startOffset;
    sent.end = endOffset;
    sent.sentMark = m_addedPayloadQueueSession;
    m_unconfirmedSends.push_back(sent);
}

// ===========================================================================
// sendHashsetPacket — MFC UploadClient.cpp:512-558
// ===========================================================================

void UpDownClient::sendHashsetPacket(const uint8* data, uint32 size, bool fileIdentifiers)
{
    if (!data || size < 16)
        return;

    // OP_HASHSETREQUEST2 uses a FileIdentifier (descriptor + MD4 + optional
    // size/AICH) whereas OP_HASHSETREQUEST is just a raw 16-byte MD4 hash.
    // A request for a file we don't share is a strike and ends the connection —
    // MFC sends no answer for it (UploadClient.cpp:522-525, :547-550).
    SafeMemFile response;

    if (fileIdentifiers) {
        SafeMemFile io(data, size);
        FileIdentifierSA ident;
        if (!ident.readIdentifier(io))
            throw FileException("OP_HASHSETREQUEST2: bad file identifier");
        KnownFile* file = theApp.sharedFileList
            ? theApp.sharedFileList->getFileByID(ident.getMD4Hash()) : nullptr;
        if (!file || !file->fileIdentifier().compareRelaxed(ident)) {
            checkFailedFileIdReqs(ident.getMD4Hash());
            throw FileException("OP_HASHSETREQUEST2: file not found");
        }
        const uint8 requestedOptions = io.readUInt8();
        const bool sendMD4  = (requestedOptions & 0x01) != 0;
        const bool sendAICH = (requestedOptions & 0x02) != 0;
        if (!sendMD4 && !sendAICH)
            return; // nothing we know was asked for

        // OP_HASHSETANSWER2: FileIdentifier + hashset blob
        file->fileIdentifier().writeIdentifier(response);
        file->fileIdentifier().writeHashSetsToPacket(response, sendMD4, sendAICH);
        sendPacket(std::make_unique<Packet>(response, OP_EMULEPROT, OP_HASHSETANSWER2));
    } else {
        if (size != 16)
            return;
        KnownFile* file = theApp.sharedFileList
            ? theApp.sharedFileList->getFileByID(data) : nullptr;
        if (!file) {
            checkFailedFileIdReqs(data);
            throw FileException("OP_HASHSETREQUEST: file not found");
        }
        // OP_HASHSETANSWER: hash(16) + count(2) + N×hash(16)
        response.writeHash16(data);
        const uint16 hashCount = file->fileIdentifier().getAvailableMD4PartHashCount();
        response.writeUInt16(hashCount);
        for (uint16 i = 0; i < hashCount; ++i) {
            const uint8* partHash = file->fileIdentifier().getMD4PartHash(i);
            if (partHash)
                response.writeHash16(partHash);
        }
        sendPacket(std::make_unique<Packet>(response, OP_EDONKEYPROT, OP_HASHSETANSWER));
    }
}

// ===========================================================================
// sendRankingInfo
// ===========================================================================

void UpDownClient::sendRankingInfo()
{
    if (!m_socket || !extProtocolAvailable())
        return;

    uint16 rank = 0;
    if (theApp.uploadQueue)
        rank = static_cast<uint16>(theApp.uploadQueue->waitingPosition(this));
    if (!rank)
        return;

    // MFC: fixed 12-byte packet: uint16(rank) + 10 bytes padding
    auto packet = std::make_unique<Packet>(OP_QUEUERANKING, 12, OP_EMULEPROT);
    pokeUInt16(reinterpret_cast<uint8*>(packet->pBuffer), rank);
    std::memset(packet->pBuffer + 2, 0, 10);
    sendPacket(std::move(packet));
}

// ===========================================================================
// sendCommentInfo
// ===========================================================================

void UpDownClient::sendCommentInfo(const KnownFile* file)
{
    if (!m_commentDirty || !m_socket || !file || m_acceptCommentVer < 1)
        return;
    m_commentDirty = false;

    const uint8 rating = static_cast<uint8>(const_cast<KnownFile*>(file)->getFileRating());
    const QString& comment = const_cast<KnownFile*>(file)->getFileComment();
    if (rating == 0 && comment.isEmpty())
        return;

    SafeMemFile data;
    data.writeUInt8(rating);
    data.writeLongString(comment, peerStringMode());

    auto packet = std::make_unique<Packet>(data, OP_EMULEPROT, OP_FILEDESC);
    sendPacket(std::move(packet));
}

// ===========================================================================
// addRequestCount — MFC UploadClient.cpp:370-395
// ===========================================================================

// A request is only "bad" when the client asks for the same file again sooner than
// MIN_REQUESTTIME — re-asking on a sane interval is normal and *heals* the counter.
// Counting every request instead (as this did) banned well-behaved clients after four
// legitimate asks, and never updating lastAsked left the interval test unusable.
void UpDownClient::addRequestCount(const uint8* fileID)
{
    if (!fileID)
        return;

    const auto now = getTickCount();

    for (auto* req : m_requestedFiles) {
        if (md4equ(req->fileID.data(), fileID)) {
            if (now < req->lastAsked + MIN_REQUESTTIME && !friendSlot()) {
                // A client we are downloading from is exempt: its re-asks are part of a
                // legitimate exchange, so the counter only rises for pure leeching.
                if (m_downloadState != DownloadState::Downloading) {
                    ++req->badRequests;
                    if (req->badRequests == BADCLIENTBAN)
                        registerBadRequest(QStringLiteral("Too many file requests"));
                }
            } else if (req->badRequests > 0) {
                --req->badRequests;
            }
            req->lastAsked = now;
            return;
        }
    }

    // New file request — starts clean; the first ask can never be "too soon".
    auto* newReq = new Requested_File_Struct;
    md4cpy(newReq->fileID.data(), fileID);
    newReq->lastAsked = now;
    newReq->badRequests = 0;
    m_requestedFiles.push_back(newReq);
}

// ===========================================================================
// ban / unBan / registerBadRequest
// ===========================================================================

// Two-strikes, scoped to the peer's ADDRESS rather than to this object (MFC
// BaseClient.cpp:2547-2550, DownloadClient.cpp:2004-2007). The first offence only
// records a strike; the second bans and resets the counter so the ban expiring is a
// clean slate. Because the counter lives in ClientList's tracked map it outlives this
// UpDownClient — an abuser cannot clear its record by reconnecting.
void UpDownClient::registerBadRequest(const QString& reason)
{
    if (!theApp.clientList)
        return;

    if (theApp.clientList->badRequests(this) < 2)
        theApp.clientList->trackBadRequest(this, 1);

    if (theApp.clientList->badRequests(this) == 2) {
        theApp.clientList->trackBadRequest(this, -2);
        ban(reason);
    }
}

void UpDownClient::ban(const QString& reason, uint64 durationMs, bool uploadOnly)
{
    if (m_chatState != ChatState::None) {
        m_chatState = ChatState::None;
        emit chatStateChanged();
    }
    if (theApp.clientList)
        theApp.clientList->addTrackClient(this);

    // One Leecher-tab line per ban (Xtreme UploadClient.cpp:1681)
    if (!isBanned() && thePrefs.logBannedClients())
        logLeecher(QStringLiteral("Banned: %1; %2").arg(reason, leecherLogInfo()));
    // Every offence restarts the 2 h — MFC UploadClient.cpp:649.
    if (theApp.clientList)
        theApp.clientList->addBannedClient(m_connectAddress, durationMs, uploadOnly);
    // A full ban already on this object wins, as in the list
    m_uploadOnlyBan = uploadOnly && (m_uploadState != UploadState::Banned || m_uploadOnlyBan);
    setUploadState(UploadState::Banned);
}

void UpDownClient::unBan()
{
    if (theApp.clientList)
        theApp.clientList->addTrackClient(this);

    // Unconditional: the IP may be banned without this object being in the state.
    if (theApp.clientList)
        theApp.clientList->removeBannedClient(m_connectAddress);
    m_uploadOnlyBan = false;
    setUploadState(UploadState::None);
    // A clean slate, as MFC (srchybrid/UploadClient.cpp:628-634)
    clearWaitStartTime();
    for (auto* req : m_requestedFiles) {
        req->badRequests = 0;
        req->lastAsked = 0;
    }
}

// ===========================================================================
// Wait time management — delegates to ClientCredits
// ===========================================================================

uint64 UpDownClient::waitStartTime() const
{
    if (!m_credits)
        return 0;

    // MFC's GetIP() — the address we have actually seen this peer at. Same choice as
    // score()'s ident and credit-ratio lookups; see the note there.
    uint64 result = m_credits->secureWaitStartTime(m_userAddress);

    // Only reachable when two clients with an invalid secure hash are queued at once — if at
    // all — but score()'s uploading branch computes m_uploadTime - waitStartTime(), which
    // would wrap to a base of nearly UINT32_MAX and hand the collision winner every slot.
    // MFC srchybrid/UploadClient.cpp:665-672.
    if (result > m_uploadTime && isUploadingToPeer()) {
        result = m_uploadTime - 1;
        if (thePrefs.verbose()) {
            logDebug([&]() -> QString { return QStringLiteral("Warning: UpDownClient::waitStartTime() waittime collision (%1)")
                         .arg(userName()); });
        }
    }
    return result;
}

uint32 UpDownClient::getWaitTimeDelay() const
{
    if (!m_credits)
        return 0;
    const uint64 wst = waitStartTime();
    if (wst == 0)
        return 0;
    // Frozen while it holds the slot (MFC GetWaitTime = m_dwUploadTime - GetWaitStartTime).
    // m_uploadTime outlives the slot, so back on the waiting list the clock runs again.
    if (isUploadingToPeer() && m_uploadTime >= wst)
        return static_cast<uint32>(m_uploadTime - wst);
    const uint64 curTick = getTickCount();
    return (curTick >= wst) ? static_cast<uint32>(curTick - wst) : 0;
}

void UpDownClient::setWaitStartTime()
{
    // MFC's GetIP() (srchybrid/UploadClient.cpp:679), the same key waitStartTime() reads
    // back with. They must agree: ClientCredits treats a different IP as "the peer moved"
    // and restarts the wait, so writing under one address and reading under another resets
    // the queue position on every single read.
    if (m_credits)
        m_credits->setSecWaitStartTime(m_userAddress);
}

void UpDownClient::restoreWaitStartTime(uint32 elapsedMs)
{
    if (m_credits)
        m_credits->restoreWaitStartTime(m_userAddress, elapsedMs);
}

void UpDownClient::clearWaitStartTime()
{
    if (m_credits)
        m_credits->clearWaitStartTime();
}

void UpDownClient::restartStaleWait()
{
    if (m_credits && m_credits->restartStaleWait(m_userAddress)) {
        logDebug([&]() -> QString { return QStringLiteral("%1 was silent for an hour or more: its queue wait starts over")
                     .arg(userName()); });
    }
}

void UpDownClient::setLastUpRequest(uint64 t)
{
    m_lastUpRequest = t;
    if (m_credits)
        m_credits->setLastUpActivity(t);
}

// ===========================================================================
// getFileUploadSocket
// ===========================================================================

EMSocket* UpDownClient::getFileUploadSocket() const
{
    return m_socket;
}

// ===========================================================================
// isUpPartAvailable
// ===========================================================================

bool UpDownClient::isUpPartAvailable(uint32 part) const
{
    if (part >= m_upPartStatus.size())
        return false;
    return m_upPartStatus[part] != 0;
}

// ===========================================================================
// filePrioAsNumber (private)
// ===========================================================================

bool UpDownClient::friendSlot() const
{
    // MFC srchybrid/UploadClient.cpp:688-699. Only meaningful once crypto is up: without it
    // there is no secure identity to fail, and every peer would look unidentified.
    if (m_credits && theApp.clientCredits && theApp.clientCredits->cryptoAvailable()) {
        switch (m_credits->currentIdentState(m_userAddress)) {
        case IdentState::IdFailed:
        case IdentState::IdNeeded:
        case IdentState::IdBadGuy:
            return false;
        default:
            break;
        }
    }

    return m_friendSlot;
}

int UpDownClient::filePrioAsNumber() const
{
    if (!m_uploadFile)
        return 0;

    switch (m_uploadFile->upPriority()) {
    // Values are MFC's verbatim (srchybrid/UploadClient.cpp:158-175). Release priority is
    // deliberately double High rather than a hair above it — 18, not 10.
    case kPrVeryLow:  return 2;
    case kPrLow:      return 6;
    case kPrNormal:   return 7;
    case kPrHigh:     return 9;
    case kPrVeryHigh: return 18;
    default:          return 7;   // Normal default
    }
}

uint32 UpDownClient::getUpStartTimeDelay() const
{
    if (m_uploadTime == 0)
        return 0;
    const uint64 curTick = getTickCount();
    return (curTick >= m_uploadTime) ? static_cast<uint32>(curTick - m_uploadTime) : 0;
}

uint32 UpDownClient::slotSessionAgeMs() const
{
    const uint64 age = uint64{getUpStartTimeDelay()} + m_slotCarryMs;
    return static_cast<uint32>(std::min<uint64>(age, UINT32_MAX));
}

// ===========================================================================
// findUploadFile — look up a file by hash for upload purposes
// ===========================================================================

KnownFile* UpDownClient::findUploadFile(const uint8* fileHash) const
{
    KnownFile* file = nullptr;
    if (theApp.sharedFileList)
        file = theApp.sharedFileList->getFileByID(fileHash);

    if (!file && theApp.downloadQueue) {
        auto* partFile = theApp.downloadQueue->fileByID(fileHash);
        if (partFile && static_cast<uint64>(partFile->completedSize()) >= PARTSIZE)
            file = partFile;
    }
    return file;
}

// ===========================================================================
// sendFileNotFound — send OP_FILEREQANSNOFIL
// ===========================================================================

void UpDownClient::sendFileNotFound(const uint8* fileHash)
{
    auto packet = std::make_unique<Packet>(OP_FILEREQANSNOFIL, 16);
    md4cpy(reinterpret_cast<uint8*>(packet->pBuffer), fileHash);
    sendPacket(std::move(packet));
}

// ===========================================================================
// sendFileStatus — send OP_FILESTATUS for a file we share
// ===========================================================================

void UpDownClient::sendFileStatus(const uint8* fileHash, KnownFile* file)
{
    SafeMemFile response;
    response.writeHash16(fileHash);

    if (file->isPartFile()) {
        static_cast<PartFile*>(file)->writePartStatus(response);
    } else {
        response.writeUInt16(0); // 0 = complete file
    }

    auto packet = std::make_unique<Packet>(response, OP_EDONKEYPROT, OP_FILESTATUS);
    sendPacket(std::move(packet));
}

// ===========================================================================
// processRequestParts — handle OP_REQUESTPARTS / OP_REQUESTPARTS_I64
// ===========================================================================

void UpDownClient::processRequestParts(const uint8* data, uint32 size, bool i64Offsets)
{
    if (thePrefs.logRawSocketPackets())
        logDebug([&]() -> QString { return QStringLiteral("processRequestParts: size=%1 i64=%2 uploadFile=%3 from %4")
                     .arg(argStr(size), argStr(i64Offsets),
                          argStr(m_uploadFile ? m_uploadFile->fileName() : QStringLiteral("null")),
                          argStr(userName())); });

    const uint32 expectedSize = i64Offsets ? 64u : 40u; // 16 + 3*(4 or 8) + 3*(4 or 8)
    if (size < expectedSize)
        return;

    SafeMemFile io(data, size);

    // Read file hash (16 bytes)
    uint8 fileHash[16];
    io.readHash16(fileHash);

    // Read 3 start offsets, then 3 end offsets
    std::array<uint64, 3> starts{};
    std::array<uint64, 3> ends{};

    for (size_t i = 0; i < 3; ++i)
        starts[i] = i64Offsets ? io.readUInt64() : io.readUInt32();
    for (size_t i = 0; i < 3; ++i)
        ends[i] = i64Offsets ? io.readUInt64() : io.readUInt32();

    for (size_t i = 0; i < 3; ++i) {
        if (starts[i] < ends[i]) {
            auto* reqBlock = new Requested_Block_Struct;
            reqBlock->startOffset = starts[i];
            reqBlock->endOffset = ends[i];
            md4cpy(reqBlock->fileID.data(), fileHash);
            reqBlock->transferredByClient = 0;
            addReqBlock(reqBlock);
        }
    }
}

// ===========================================================================
// processSetReqFileID — handle OP_SETREQFILEID (upload side)
// ===========================================================================

void UpDownClient::processSetReqFileID(const uint8* data, uint32 size)
{
    if (size < 16)
        return;

    // Only when unset: a re-ask must not restamp the wait (MFC ListenSocket.cpp:301).
    if (!waitStartTime())
        setWaitStartTime();

    KnownFile* file = findUploadFile(data);
    if (!file) {
        // A download without a complete part yet: MFC ListenSocket.cpp:371-385 says so
        if (theApp.downloadQueue) {
            if (const auto* pf = theApp.downloadQueue->fileByID(data);
                pf && static_cast<uint64>(pf->fileSize()) > PARTSIZE)
                sendFileNotFound(data);
        }
        checkFailedFileIdReqs(data);
        return;
    }

    if (file->isLargeFile() && !supportsLargeFiles()) {
        sendFileNotFound(data);
        return;
    }

    if (!md4equ(data, m_reqUpFileId.data()))
        setCommentDirty(true);

    setUploadFileID(file);
    sendFileStatus(data, file);
}

// ===========================================================================
// processRequestFileName — handle OP_REQUESTFILENAME (upload side)
// ===========================================================================

void UpDownClient::processRequestFileName(const uint8* data, uint32 size)
{
    if (size < 16)
        return;

    // Only when unset: a re-ask must not restamp the wait (MFC ListenSocket.cpp:301).
    if (!waitStartTime())
        setWaitStartTime();

    SafeMemFile io(data, size);
    uint8 fileHash[16];
    io.readHash16(fileHash);

    KnownFile* file = findUploadFile(fileHash);
    if (!file) {
        checkFailedFileIdReqs(fileHash);
        return;
    }

    if (file->isLargeFile() && !supportsLargeFiles()) {
        sendFileNotFound(fileHash);
        return;
    }

    if (!md4equ(fileHash, m_reqUpFileId.data()))
        setCommentDirty(true);

    // Before the extended info, not after: setUploadFileID() resets the reported part
    // status when the file changes, which silently threw away what we had just parsed.
    // MFC ListenSocket.cpp:324-327.
    setUploadFileID(file);

    // Process extended info (part status) if available
    if (m_extendedRequestsVer > 0 && (io.length() - io.position()) >= 2) {
        if (!processExtendedInfo(io, file)) {
            sendFileNotFound(fileHash);
            return;
        }
    }

    // After the part status, so the source is added knowing what it has.
    maybeAddAsPassiveSource(file);

    // Send OP_REQFILENAMEANSWER: hash + filename
    SafeMemFile response;
    response.writeHash16(fileHash);
    response.writeString(file->fileName(), peerStringMode());

    auto packet = std::make_unique<Packet>(response, OP_EDONKEYPROT, OP_REQFILENAMEANSWER);
    sendPacket(std::move(packet));

    sendCommentInfo(file);
}

// ===========================================================================
// processMultiPacketExt2 — handle OP_MULTIPACKET_EXT2 (upload side)
// ===========================================================================

void UpDownClient::processMultiPacketExt2(const uint8* data, uint32 size)
{
    (void)checkHandshakeFinished();
    maybeBootstrapKadFromPeer();   // MFC ListenSocket.cpp:865-866

    if (size < 1)
        return;

    SafeMemFile dataIn(data, size);

    // Read file identifier
    FileIdentifierSA fileIdent;
    if (!fileIdent.readIdentifier(dataIn)) {
        logDebug(QStringLiteral("MultiPacketExt2: failed to read file identifier"));
        return;
    }

    // Look up the file
    KnownFile* reqFile = findUploadFile(fileIdent.getMD4Hash());
    if (!reqFile) {
        checkFailedFileIdReqs(fileIdent.getMD4Hash());
        sendFileNotFound(fileIdent.getMD4Hash());
        return;
    }
    // Known hash, other size or AICH root: not found, but no strike
    // (MFC ListenSocket.cpp:880-891).
    if (!reqFile->fileIdentifier().compareRelaxed(fileIdent)) {
        sendFileNotFound(fileIdent.getMD4Hash());
        return;
    }

    if (reqFile->isLargeFile() && !supportsLargeFiles()) {
        sendFileNotFound(fileIdent.getMD4Hash());
        return;
    }

    // Only when unset: a re-ask must not restamp the wait (MFC ListenSocket.cpp:301).
    if (!waitStartTime())
        setWaitStartTime();

    if (!md4equ(fileIdent.getMD4Hash(), m_reqUpFileId.data()))
        setCommentDirty(true);

    // MFC adds the passive source before SetUploadFileID here (ListenSocket.cpp:928-937).
    maybeAddAsPassiveSource(reqFile);

    setUploadFileID(reqFile);

    if (thePrefs.logRawSocketPackets())
        logDebug([&]() -> QString { return QStringLiteral("processMultiPacketExt2: file=%1 hash=%2 from %3")
                     .arg(argStr(reqFile->fileName()),
                          argStr(md4str(fileIdent.getMD4Hash())),
                          argStr(userName())); });

    // Build response
    SafeMemFile dataOut;
    reqFile->fileIdentifier().writeIdentifier(dataOut);
    bool hasResponse = false;
    bool answerFNF = false;

    // Process sub-opcodes
    while ((dataIn.length() - dataIn.position()) > 0 && !answerFNF) {
        const uint8 subOpcode = dataIn.readUInt8();

        switch (subOpcode) {
        case OP_REQUESTFILENAME: {
            // Read extended info if available
            if (m_extendedRequestsVer > 0 && (dataIn.length() - dataIn.position()) >= 2) {
                if (!processExtendedInfo(dataIn, reqFile)) {
                    sendFileNotFound(fileIdent.getMD4Hash());
                    answerFNF = true;
                    break;
                }
            }
            // Write filename answer
            dataOut.writeUInt8(OP_REQFILENAMEANSWER);
            dataOut.writeString(reqFile->fileName(), peerStringMode());
            hasResponse = true;
            break;
        }

        case OP_SETREQFILEID:
            // Write file status
            dataOut.writeUInt8(OP_FILESTATUS);
            if (reqFile->isPartFile()) {
                static_cast<PartFile*>(reqFile)->writePartStatus(dataOut);
            } else {
                dataOut.writeUInt16(0); // complete file
            }
            hasResponse = true;
            break;

        case OP_REQUESTSOURCES2:
        case OP_REQUESTSOURCES: {
            // MFC ListenSocket.cpp:988-1029. Only the SX2 form carries version + options,
            // and consuming them is what keeps the rest of the multipacket aligned — the
            // version byte would otherwise be read as the next sub-opcode.
            if (thePrefs.wantsSourceExchangeLog())
                logDebug([&]() -> QString { return QStringLiteral("SXRecv: Client source request; %1, File=\"%2\"")
                             .arg(userName(), reqFile->fileName()); });
            uint8 requestedVersion = 0;
            uint16 requestedOptions = 0;
            if (subOpcode == OP_REQUESTSOURCES2) {
                requestedVersion = dataIn.readUInt8();
                requestedOptions = dataIn.readUInt16();
            }
            // "We still send the source packet separately" (MFC ListenSocket.cpp:987), so
            // hasResponse stays untouched: a multipacket asking only for sources produces
            // an OP_ANSWERSOURCES* packet and no multipacket answer.
            answerSourceRequest(reqFile, requestedVersion, requestedOptions);
            break;
        }

        case OP_AICHFILEHASHREQ:
            // Not answered for a file-identifier peer: the identifier at the head of our
            // answer already carries the AICH hash (MFC ListenSocket.cpp:970-971).
            logDebug([&]() -> QString { return QStringLiteral("MultiPacketExt2: AICH hash sub-request from %1 ignored, "
                                    "it supports file identifiers").arg(userName()); });
            break;

        default:
            // Unknown sub-opcode: its length is unknown too, so the rest of the packet
            // cannot be parsed. MFC ListenSocket.cpp:1030-1035 throws, which disconnects.
            throw FileException("OP_MULTIPACKET_EXT2: invalid sub opcode");
        }
    }

    // An EXT2 answer is never empty — it starts with the identifier — so it goes
    // out whatever was asked (MFC ListenSocket.cpp:1038: length > 16).
    Q_UNUSED(hasResponse);
    if (!answerFNF) {
        if (thePrefs.logRawSocketPackets())
            logDebug([&]() -> QString { return QStringLiteral("processMultiPacketExt2: sending OP_MULTIPACKETANSWER_EXT2 size=%1 for %2")
                         .arg(dataOut.length()).arg(reqFile->fileName()); });
        auto packet = std::make_unique<Packet>(dataOut, OP_EMULEPROT, OP_MULTIPACKETANSWER_EXT2);
        sendPacket(std::move(packet));
        sendCommentInfo(reqFile);
    }
}

// ===========================================================================
// processMultiPacketLegacy — handle OP_MULTIPACKET / OP_MULTIPACKET_EXT
//                            (upload side, deprecated opcodes)
// MFC ListenSocket.cpp ProcessExtPacket OP_MULTIPACKET / OP_MULTIPACKET_EXT
// ===========================================================================

void UpDownClient::processMultiPacketLegacy(const uint8* data, uint32 size, bool hasFileSize)
{
    (void)checkHandshakeFinished();
    maybeBootstrapKadFromPeer();   // MFC ListenSocket.cpp:865-866

    if (size < 16)
        return;

    SafeMemFile dataIn(data, size);

    // Legacy header: hash16 [+ filesize64 for OP_MULTIPACKET_EXT]
    uint8 fileHash[16];
    dataIn.readHash16(fileHash);

    uint64 fileSize = 0;
    if (hasFileSize)
        fileSize = dataIn.readUInt64();

    // Look up the file
    KnownFile* reqFile = findUploadFile(fileHash);
    if (!reqFile) {
        checkFailedFileIdReqs(fileHash);
        sendFileNotFound(fileHash);
        return;
    }

    // size 0 = not given (MFC ListenSocket.cpp:903)
    if (hasFileSize && fileSize != 0 && static_cast<uint64>(reqFile->fileSize()) != fileSize) {
        sendFileNotFound(fileHash);
        return;
    }

    if (reqFile->isLargeFile() && !supportsLargeFiles()) {
        sendFileNotFound(fileHash);
        return;
    }

    // Only when unset: a re-ask must not restamp the wait (MFC ListenSocket.cpp:301).
    if (!waitStartTime())
        setWaitStartTime();

    if (!md4equ(fileHash, m_reqUpFileId.data()))
        setCommentDirty(true);

    maybeAddAsPassiveSource(reqFile);

    setUploadFileID(reqFile);

    // Build response — legacy answer uses hash16 prefix
    SafeMemFile dataOut;
    dataOut.writeHash16(fileHash);
    bool hasResponse = false;
    bool answerFNF = false;

    // Process sub-opcodes (same as EXT2)
    while ((dataIn.length() - dataIn.position()) > 0 && !answerFNF) {
        const uint8 subOpcode = dataIn.readUInt8();

        switch (subOpcode) {
        case OP_REQUESTFILENAME: {
            if (m_extendedRequestsVer > 0 && (dataIn.length() - dataIn.position()) >= 2) {
                if (!processExtendedInfo(dataIn, reqFile)) {
                    sendFileNotFound(fileHash);
                    answerFNF = true;
                    break;
                }
            }
            dataOut.writeUInt8(OP_REQFILENAMEANSWER);
            dataOut.writeString(reqFile->fileName(), peerStringMode());
            hasResponse = true;
            break;
        }

        case OP_SETREQFILEID:
            dataOut.writeUInt8(OP_FILESTATUS);
            if (reqFile->isPartFile()) {
                static_cast<PartFile*>(reqFile)->writePartStatus(dataOut);
            } else {
                dataOut.writeUInt16(0); // complete file
            }
            hasResponse = true;
            break;

        case OP_REQUESTSOURCES2:
        case OP_REQUESTSOURCES: {
            // Same case as the EXT2 path: MFC ListenSocket.cpp:852-854 routed all three
            // multipacket opcodes into one handler, so both of our handlers need it.
            if (thePrefs.wantsSourceExchangeLog())
                logDebug([&]() -> QString { return QStringLiteral("SXRecv: Client source request; %1, File=\"%2\"")
                             .arg(userName(), reqFile->fileName()); });
            uint8 requestedVersion = 0;
            uint16 requestedOptions = 0;
            if (subOpcode == OP_REQUESTSOURCES2) {
                requestedVersion = dataIn.readUInt8();
                requestedOptions = dataIn.readUInt16();
            }
            answerSourceRequest(reqFile, requestedVersion, requestedOptions);
            break;
        }

        case OP_AICHFILEHASHREQ:
            // The legacy way of asking for our AICH root hash, which is what we ask a
            // legacy peer for too. MFC ListenSocket.cpp:966-976.
            if (supportsFileIdentifiers()) {
                logDebug([&]() -> QString { return QStringLiteral("MultiPacketLegacy: AICH hash sub-request from %1 "
                                        "ignored, it supports file identifiers").arg(userName()); });
            } else if (isSupportingAICH() && reqFile->fileIdentifier().hasAICHHash()) {
                dataOut.writeUInt8(OP_AICHFILEHASHANS);
                reqFile->fileIdentifier().getAICHHash().write(dataOut);
                hasResponse = true;
            }
            break;

        default:
            // Unknown sub-opcode with unknown length — the rest of the packet cannot be
            // parsed. MFC ListenSocket.cpp:1030-1035 throws, which disconnects.
            throw FileException("OP_MULTIPACKET: invalid sub opcode");
        }
    }

    if (hasResponse && !answerFNF) {
        auto packet = std::make_unique<Packet>(dataOut, OP_EMULEPROT, OP_MULTIPACKETANSWER);
        sendPacket(std::move(packet));
        sendCommentInfo(reqFile);
    }
}

// ===========================================================================
// processMultiPacketAnswerLegacy — handle OP_MULTIPACKETANSWER (download side)
// MFC DownloadClient.cpp ProcessMultiPacketAnswer for deprecated 0x93
// ===========================================================================

void UpDownClient::processMultiPacketAnswerLegacy(const uint8* data, uint32 size)
{
    (void)checkHandshakeFinished();
    maybeBootstrapKadFromPeer();   // MFC ListenSocket.cpp:1056-1057

    if (size < 16)
        return;

    SafeMemFile dataIn(data, size);

    // Legacy header: hash16 only (no FileIdentifier)
    uint8 fileHash[16];
    dataIn.readHash16(fileHash);

    // An answer about a file we don't download at all is a strike and a disconnect
    // (MFC ListenSocket.cpp:1080-1083)
    if (!theApp.downloadQueue || !theApp.downloadQueue->fileByID(fileHash)) {
        checkFailedFileIdReqs(fileHash);
        throw FileException("OP_MULTIPACKETANSWER: unknown file");
    }

    // An answer for a file we never asked this client for (MFC ListenSocket.cpp:1085-1088)
    if (!m_reqFile || !md4equ(fileHash, m_reqFile->fileHash()))
        throw FileException("OP_MULTIPACKETANSWER: not the requested file");

    // Snapshot like MFC: a sub-answer may swap m_reqFile (A4AF on NNP); later ones are
    // still about this file. Info/status for a swapped-away file throw, as MFC's checks.
    PartFile* const reqFile = m_reqFile;

    // Process sub-responses (same as EXT2 answer)
    while ((dataIn.length() - dataIn.position()) > 0) {
        const uint8 subOpcode = dataIn.readUInt8();

        switch (subOpcode) {
        case OP_REQFILENAMEANSWER:
            if (reqFile != m_reqFile)
                throw FileException("OP_MULTIPACKETANSWER: reqfile!=file (ProcessFileInfo)");
            processFileInfo(dataIn, reqFile);
            break;

        case OP_FILESTATUS:
            if (reqFile != m_reqFile)
                throw FileException("OP_MULTIPACKETANSWER: reqfile!=file (ProcessFileStatus)");
            processFileStatus(false, dataIn, reqFile);
            break;

        case OP_AICHFILEHASHANS:
            // The answer to the sub-request we send a legacy peer. Falling into the
            // default below meant we never read it — and skipped the upload-slot request
            // that follows this loop, because that default returned.
            processAICHFileHash(&dataIn, reqFile, nullptr);
            break;

        default:
            // Unknown sub-response with unknown length — can't continue.
            // MFC ListenSocket.cpp:1110-1115 throws, which disconnects.
            throw FileException("OP_MULTIPACKETANSWER: invalid sub opcode");
        }
    }

    // Initiate download if processFileStatus didn't already handle it
    if (m_reqFile && m_reqFile == reqFile && (m_downloadState == DownloadState::Connected
                      || m_downloadState == DownloadState::Connecting)) {
        sendStartupLoadReq();
    }
}

// ===========================================================================
// processMultiPacketAnswer — handle OP_MULTIPACKETANSWER_EXT2 (download side)
// ===========================================================================

void UpDownClient::processMultiPacketAnswer(const uint8* data, uint32 size)
{
    (void)checkHandshakeFinished();
    maybeBootstrapKadFromPeer();   // MFC ListenSocket.cpp:1056-1057

    if (size < 1)
        return;

    SafeMemFile dataIn(data, size);

    // Read file identifier
    FileIdentifierSA fileIdent;
    if (!fileIdent.readIdentifier(dataIn))
        return;

    // MFC ListenSocket.cpp:1067-1070
    if (!theApp.downloadQueue || !theApp.downloadQueue->fileByID(fileIdent.getMD4Hash())) {
        checkFailedFileIdReqs(fileIdent.getMD4Hash());
        throw FileException("OP_MULTIPACKETANSWER_EXT2: unknown file");
    }

    // Find the file we requested
    if (!m_reqFile || !md4equ(fileIdent.getMD4Hash(), m_reqFile->fileHash())) {
        if (thePrefs.logRawSocketPackets())
            logDebug([&]() -> QString { return QStringLiteral("processMultiPacketAnswer: hash mismatch or no reqFile, reqFile=%1")
                         .arg(m_reqFile ? m_reqFile->fileName() : QStringLiteral("null")); });
        // MFC ListenSocket.cpp:1085-1088
        throw FileException("OP_MULTIPACKETANSWER_EXT2: not the requested file");
    }

    // Same MD4 but a different identifier means a different file — MFC treats that as a
    // wrong file ID and disconnects (ListenSocket.cpp:1071-1072).
    if (!m_reqFile->fileIdentifier().compareRelaxed(fileIdent))
        throw FileException("OP_MULTIPACKETANSWER_EXT2: file identifier mismatch");

    // With file identifiers the peer's AICH root hash rides in the identifier itself
    // rather than in a sub-answer (MFC ListenSocket.cpp:1073-1074).
    if (fileIdent.hasAICHHash())
        processAICHFileHash(nullptr, m_reqFile, &fileIdent.getAICHHash());

    if (thePrefs.logRawSocketPackets())
        logDebug([&]() -> QString { return QStringLiteral("processMultiPacketAnswer: file=%1 dlState=%2 from %3")
                     .arg(argStr(m_reqFile->fileName()),
                          argStr(static_cast<int>(m_downloadState)),
                          argStr(userName())); });

    // Snapshot like MFC, see processMultiPacketAnswerLegacy
    PartFile* const reqFile = m_reqFile;

    // Process sub-responses
    while ((dataIn.length() - dataIn.position()) > 0) {
        const uint8 subOpcode = dataIn.readUInt8();

        switch (subOpcode) {
        case OP_REQFILENAMEANSWER:
            if (reqFile != m_reqFile)
                throw FileException("OP_MULTIPACKETANSWER_EXT2: reqfile!=file (ProcessFileInfo)");
            processFileInfo(dataIn, reqFile);
            break;

        case OP_FILESTATUS:
            if (reqFile != m_reqFile)
                throw FileException("OP_MULTIPACKETANSWER_EXT2: reqfile!=file (ProcessFileStatus)");
            processFileStatus(false, dataIn, reqFile);
            break;

        case OP_AICHFILEHASHANS:
            // accepted in both answer opcodes (MFC ListenSocket.cpp:1104-1109)
            processAICHFileHash(&dataIn, reqFile, nullptr);
            break;

        default:
            // Unknown sub-response, can't continue (unknown length).
            // MFC ListenSocket.cpp:1110-1115 throws, which disconnects.
            throw FileException("OP_MULTIPACKETANSWER_EXT2: invalid sub opcode");
        }
    }

    // Ask for a slot unless processFileStatus() / processFileInfo() already did.
    if (m_reqFile && m_reqFile == reqFile && (m_downloadState == DownloadState::Connected
                      || m_downloadState == DownloadState::Connecting)) {
        sendStartupLoadReq();
    }
}

// ===========================================================================
// maybeAddAsPassiveSource — private, MFC ListenSocket.cpp:339-342 / :928-931
// ===========================================================================

void UpDownClient::maybeAddAsPassiveSource(KnownFile* file)
{
    // A peer asking us for a file we are downloading is a source we never had to look
    // for. MFC skips single-part files — the swap machinery cannot do anything useful
    // with them — and stops at the per-file source cap.
    if (!file || !file->isPartFile() || static_cast<uint64>(file->fileSize()) <= PARTSIZE)
        return;

    auto* partFile = static_cast<PartFile*>(file);
    if (partFile->sourceCount() >= static_cast<int>(partFile->maxSources()))
        return;

    if (theApp.downloadQueue)
        theApp.downloadQueue->checkAndAddKnownSource(partFile, this, /*ignoreGlobalDeadList*/ true);
}

// ===========================================================================
// Repeat chunk guard — emule-qt#54, not MFC
// ===========================================================================

void UpDownClient::confirmSentBlocks()
{
    // Both counters are file payload of whole packets, so once the sent one reaches a
    // block's mark every byte of it has left the socket.
    while (!m_unconfirmedSends.empty()
           && m_curQueueSessionPayloadUp >= m_unconfirmedSends.front().sentMark)
    {
        const UnconfirmedSend& sent = m_unconfirmedSends.front();
        if (theApp.clientList && hasValidHash())
            theApp.clientList->repeatChunks.noteSent(userHash(), sent.fileId.data(),
                                                     sent.fileSize, sent.start, sent.end);
        m_unconfirmedSends.pop_front();
    }
}

bool UpDownClient::isRepeatChunkRequest(const Requested_Block_Struct& block) const
{
    // Friends are trusted to know why they re-download.
    if (!thePrefs.banRepeatChunkRequests() || !theApp.clientList || !hasValidHash() || friendPtr())
        return false;
    return theApp.clientList->repeatChunks.deliveries(userHash(), block.fileID.data(),
                                                      block.startOffset)
        >= RepeatChunkGuard::kMaxDeliveries;
}

void UpDownClient::noteSentRange(const Requested_Block_Struct& block)
{
    if (m_sentRangesFileId != block.fileID) {
        m_sentRanges.clear();
        m_sentRangesFileId = block.fileID;
    }
    // Ranges are sorted and disjoint; swallow every one that touches the new block
    uint64 start = block.startOffset;
    uint64 end = block.endOffset;
    auto first = std::ranges::lower_bound(m_sentRanges, start,
                                          {}, [](const auto& r) { return r.second + 1; });
    auto last = first;
    while (last != m_sentRanges.end() && last->first <= end + 1) {
        start = std::min(start, last->first);
        end = std::max(end, last->second);
        ++last;
    }
    first = m_sentRanges.erase(first, last);
    m_sentRanges.insert(first, {start, end});
}

void UpDownClient::countFileData(uint64 bytes, bool upload)
{
    if (!m_socket || !theApp.statistics)
        return;
    const bool quic = m_socket->isTransportSocket();   // QUIC is the only transport
    Ed2kRouteCounters& c = theApp.statistics->ed2kRouteSession();
    (quic ? (upload ? c.quicUpBytes : c.quicDownBytes) : (upload ? c.tcpUpBytes : c.tcpDownBytes)) += bytes;

    bool& counted = quic ? m_countedQuic : m_countedTcp;
    if (!counted && theApp.routeCensus && hasValidHash()) {
        counted = true;
        theApp.routeCensus->note(quic ? RouteCensus::Route::Ed2kQuic : RouteCensus::Route::Ed2kTcp,
                                 m_userHash.data());
    }
}

} // namespace eMule
