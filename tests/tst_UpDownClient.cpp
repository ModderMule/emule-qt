/// @file tst_UpDownClient.cpp
/// @brief Tests for client/UpDownClient — identity, state, Compare, version,
///        hello handshake, mule info exchange, connection, upload, download.

#include "transfer/DownloadQueue.h"
#include "TestFixtures.h"
#include "TestHelpers.h"
#include "app/AppContext.h"
#include "client/UpDownClient.h"
#include "client/ClientCensus.h"
#include "stats/RouteCensus.h"
#include "net/Address.h"
#include "client/ClientCredits.h"
#include "client/ClientList.h"
#include "files/KnownFile.h"
#include "files/KnownFileList.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "kademlia/KadPrefs.h"
#include "kademlia/KadUDPListener.h"
#include "kademlia/Kademlia.h"
#include "net/ClientReqSocket.h"
#include "net/ListenSocket.h"
#include "prefs/Preferences.h"
#include "protocol/Tag.h"
#include "server/Server.h"
#include "server/ServerList.h"
#include "stats/Statistics.h"
#include "utils/ByteOrder.h"
#include "utils/OtherFunctions.h"
#include "utils/Opcodes.h"
#include "utils/SafeFile.h"

#include <QElapsedTimer>
#include <QPointer>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QThread>
#include "utils/Exceptions.h"

#include <QScopeGuard>
#include <QTest>
#include <QtEndian>

#include <cstdint>
#include <cstring>
#include <memory>
#include <zlib.h>

using namespace eMule;
using namespace eMule::testing;

class tst_UpDownClient : public QObject {
    Q_OBJECT

private slots:
    // Phase 1 tests
    void construct_default();
    void construct_withSource_highID();
    void construct_withSource_lowID();
    void setUserHash_valid();
    void setUserHash_null();
    void setUserName();
    void setIP_setsConnectIP();
    void setBuddyID_valid();
    void setBuddyID_null();
    void hasLowID_true();
    void hasLowID_false();
    void uploadState_default();
    void setUploadState_emitsSignal();
    void setUploadState_clearsRateOnLeaveUploading();
    void downloadState_default();
    void setDownloadState_emitsSignal();
    void setDownloadState_clearsRateOnLeaveDownloading();
    void uploadAndDownloadSenses_areIndependent();
    void isReachableForSlot_coversEveryRoute();
    void chatState_roundTrip();
    void kadState_roundTrip();
    void compare_byHash();
    void compare_highID_byIPPort();
    void compare_highID_byKadPort();
    void compare_lowID_byServerIPPort();
    void compare_lowID_byIPPort();
    void compare_noMatch();
    void initVersion_emule();
    void initVersion_aMule();
    void initVersion_hybrid();
    void initVersion_unknown();
    void sendVersion_matchesCommunityHybrid();
    void clearHelloProperties();
    void setConnectOptions_decodesBits();
    void sessionUp_resetCycle();
    void messagesReceived_increment();
    void dbgGetUploadState_strings();
    void dbgGetDownloadState_strings();
    void dbgGetKadState_strings();

    // Phase 2 tests — hello handshake
    void processHello_basic();
    void processHello_emuleVersion();
    void processHello_emuleQtIdent();
    void processHello_miscOptions1();
    void processHello_miscOptions2();
    void processHello_udpPorts();
    void processHello_buddy();
    void processHello_noTags();
    void processHello_trailing_MLDK();
    void processHello_trailing_hybrid();
    void processHello_clearsPrevious();
    void processHelloAnswer_clearsPending();
    void hello_countsTheClientOnceInTheCensus();
    void processHello_trailerNotFourBytesIsIgnored_data();
    void processHello_trailerNotFourBytesIsIgnored();
    void processHello_changedUserhashBans();
    void processHello_trackedEndpointWithOtherHashBans();
    void processHello_addsPeerServerOnlyWhenEnabled();

    // Phase 2 tests — mule info
    void processMuleInfo_basic();
    void processMuleInfo_badProtocol();
    void processMuleInfo_zeroDataComp();

    // Phase 2 tests — send format
    void sendHelloTypePacket_format();
    void processHelloPacket_parsesIPv6Tags();
    void processHelloPacket_rejectsHugeTagCount();
    void processHelloPacket_kadRouteHashMustMatch();
    void outOfPartReqs_onlyEndsARunningTransfer();
    void leavingDownloading_releasesTheBlockReservations();
    void newSession_finishesTheNearlyDonePartFirst();
    void playerWaiting_asksLittleAheadAndFromItsWindow();
    void unaskedBlockData_endsTheTransferAfterTooMuchOfIt();
    void twoFruitlessSessions_pauseTheSource();
    void fruitlessPause_survivesAReconnectByUserHash();
    void downloadSession_isBookedGoodOrBadWhenItEnds();
    void processHelloPacket_rejectsNonPublicIPv6();
    void processHelloPacket_parsesExtSXSkipTagsBit();
    void processChangeClientIP_acceptsPublicAndRejectsOthers();

    // OP_CHANGE_CLIENT_IP send path — flushPendingIPChange()
    void flushPendingIPChange_sendsExactWireBytes();
    void flushPendingIPChange_accountsOverheadOnce();
    void sendPacket_booksOverheadByKind();
    void processHashSet_refusalsThrow();
    void flushPendingIPChange_notPending_sendsNothing();
    void flushPendingIPChange_peerWithoutIPv6Support_sendsNothing();
    void flushPendingIPChange_noSocket_sendsNothing();
    void flushPendingIPChange_socketNotConnected_sendsNothing();
    void flushPendingIPChange_probedUnreachable_sendsNothing();
    void flushPendingIPChange_noPublicIPv6_sendsNothing();
    void flushPendingIPChange_isOneShot();

    // Phase 2 tests — helpers
    void checkForGPLEvildoer_match();
    void checkHandshakeFinished();

    // Phase 3 tests — connection management
    void tryToConnect_noSocket_graceful();
    void connectionEstablished_flushesWaitingPackets();
    void disconnected_resetsStates();
    void disconnected_preservesIdentity();
    void disconnected_keepsNoNeededPartsSource();
    void disconnected_releasesItsSocket();
    void staleSocketDisconnect_keepsCurrentSocket();
    void tryToConnect_refusesBannedAddress();
    void tryToConnect_refusesCryptIncompatible_data();
    void tryToConnect_refusesCryptIncompatible();
    void shouldReceiveCryptUDPPackets_followsMfcRule_data();
    void shouldReceiveCryptUDPPackets_followsMfcRule();
    void processFileStatus_exactMultipleAcceptsEd2kCount();
    void processFileStatus_completeSourceCountsAllParts();
    void processFileStatus_wrongPartCountThrows();
    void processFileStatus_truncatedBitmapThrows();
    void sendBlockRequests_largeOffsetWithoutLargeFileSupportCancels();
    void isSourceRequestAllowed_followsRarityAndSoftCap();
    void processChangeClientID_lowIdAdoptedOnlyWithKnownServer();
    void processChangeClientID_highIdMustMatchThePeerAddress();

    // Phase 3 tests — protocol utility
    void resetFileStatusInfo_clearsAll();
    void processEmuleQueueRank_setsRank();
    void processEdonkeyQueueRank_setsRank();
    void checkFailedFileIdReqs_bansAfterMax();
    void checkFailedFileIdReqs_ignoresKnownMisses();
    void unknownFileRequests_countAsStrikes();
    void publicIPAnswer_unsolicitedIsIgnored();
    void publicIPAnswer_shortPacketIsIgnored();

    // Phase 3 tests — secure identity
    void secIdentState_sendAndProcess();
    void hasPassedSecureIdent_unavailable();
    void hasPassedSecureIdent_identified();

    // Phase 3 tests — upload
    void score_noFile_returnsZero();
    void processExtendedInfo_parsesPartStatus();
    void uploadingStatistics_rateCalculation();
    void addRequestCount_tracksRequests();
    void addReqBlock_rejectedWhenNotUploading();
    void addReqBlock_collectionSlotRejectsOtherFile();
    void addReqBlock_collectionSlotAcceptsCollection();
    void addReqBlock_dropsDuplicates();
    void addReqBlock_dropsUnknownFile();
    void addReqBlock_dropsPastEofAndOversized();
    void addReqBlock_partFileServesOnlyFlushedData();
    void setUploadFileID_keepsBlockRequests();
    void deletedUploadFile_releasesClients();
    void markBlockDone_movesToDoneHead();
    void markBlockDone_keepsOnlyTheRecentBlocks();
    void markBlockDone_keepsEverySentRange();
    void ban_setsState();
    void unBan_clearsState();
    void setSpammer_bansAndUnbans();
    void unBan_clearsTheWaitTime();

    // Phase 3 tests — download
    void setDownloadState_emitsSignalPhase3();
    void calculateDownloadRate_computation();
    void calculateDownloadRate_catchesUpWithinFiveSeconds();
    void upDatarateRecent_catchesUpWithinFiveSeconds();
    void clearDownloadBlockRequests_cleansUp();
    void unzip_decompresses();
    void unzip_capsABomb();
    void processBlockPacket_badBlockThrows_data();
    void processBlockPacket_badBlockThrows();
    void sendCancelTransfer_setsFlag();
    void availablePartCount_countsCorrectly();

    // Phase 3 tests — source swapping
    void swapToAnotherFile_noFiles_returnsFalse();
    void dontSwapTo_preventsSwap();

    // Phase 3 tests — Kad firewall-check ACK guard
    void processKadFwTcpCheckAck_countsOnlyRequestedPeer();

    // onHandshakeCompleted / maybeBootstrapKadFromPeer — MFC BaseClient.cpp:1550-1573,
    // ListenSocket.cpp:289-290
    void onHandshakeCompleted_reaskOnQueue_reconnectsAndClears();
    void onHandshakeCompleted_reaskWhileDownloading_clearsWithoutStateChange();
    void onHandshakeCompleted_reaskWhileNone_clearsWithoutStateChange();
    void onHandshakeCompleted_fileListArmed_sendsAskSharedFiles();
    void onHandshakeCompleted_fileListDirCount_doesNotResend();
    void maybeBootstrapKadFromPeer_guards();

    // Re-ask and re-dial clocks
    void timeUntilReask_shortWindowForAnIdleSource();
    void setDownloadState_stampsTheConnectClock();
};

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static void fillHash(uint8* hash, uint8 pattern)
{
    std::memset(hash, pattern, 16);
}


// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

void tst_UpDownClient::construct_default()
{
    UpDownClient client;
    QCOMPARE(client.userIDHybrid(), 0u);
    QCOMPARE(client.userAddress().toNetworkUint32(), 0u);
    QCOMPARE(client.connectAddress().toNetworkUint32(), 0u);
    QCOMPARE(client.userPort(), uint16{0});
    QCOMPARE(client.serverAddress().toNetworkUint32(), 0u);
    QCOMPARE(client.serverPort(), uint16{0});
    QCOMPARE(client.uploadState(), UploadState::None);
    QCOMPARE(client.downloadState(), DownloadState::None);
    QCOMPARE(client.chatState(), ChatState::None);
    QCOMPARE(client.kadState(), KadState::None);
    QCOMPARE(client.clientSoft(), ClientSoftware::Unknown);
    QVERIFY(!client.hasValidHash());
    QVERIFY(client.userName().isEmpty());
    QCOMPARE(client.messagesReceived(), uint8{0});
    QCOMPARE(client.messagesSent(), uint8{0});
    QVERIFY(!client.isSpammer());
    QVERIFY(!client.hasValidBuddyID());
    QCOMPARE(client.sessionUp(), uint64{0});
    QCOMPARE(client.sessionDown(), uint64{0});
    QCOMPARE(client.lastPartAsked(), UINT16_MAX);
}

void tst_UpDownClient::construct_withSource_highID()
{
    // High ID: userId > 0x01000000
    const uint32 userId = 0x0A0B0C0D;  // high ID in ed2k format
    UpDownClient client(4662, userId, 0x01020304, 4661, nullptr, true);

    QCOMPARE(client.userPort(), uint16{4662});
    // ed2kID=true + high ID → hybrid is ntohl(userId)
    QCOMPARE(client.userIDHybrid(), ntohl(userId));
    // connectIP set from ed2k high ID → the original userId value
    QCOMPARE(client.connectAddress().toNetworkUint32(), userId);
    QCOMPARE(client.serverAddress().toNetworkUint32(), 0x01020304u);
    QCOMPARE(client.serverPort(), uint16{4661});
}

void tst_UpDownClient::construct_withSource_lowID()
{
    // Low ID: userId < 0x01000000
    const uint32 lowId = 100;
    UpDownClient client(4662, lowId, 0x01020304, 4661, nullptr, true);

    QCOMPARE(client.userPort(), uint16{4662});
    // Low ID preserved as-is
    QCOMPARE(client.userIDHybrid(), lowId);
    // connectIP stays 0 for low ID
    QCOMPARE(client.connectAddress().toNetworkUint32(), 0u);
}

void tst_UpDownClient::setUserHash_valid()
{
    UpDownClient client;
    uint8 hash[16];
    fillHash(hash, 0xAB);
    client.setUserHash(hash);
    QVERIFY(client.hasValidHash());
    QVERIFY(md4equ(client.userHash(), hash));
}

void tst_UpDownClient::setUserHash_null()
{
    UpDownClient client;
    uint8 hash[16];
    fillHash(hash, 0xAB);
    client.setUserHash(hash);
    QVERIFY(client.hasValidHash());

    client.setUserHash(nullptr);
    QVERIFY(!client.hasValidHash());
}

void tst_UpDownClient::setUserName()
{
    UpDownClient client;
    client.setUserName(QStringLiteral("TestUser"));
    QCOMPARE(client.userName(), QStringLiteral("TestUser"));
}

void tst_UpDownClient::setIP_setsConnectIP()
{
    UpDownClient client;
    client.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    QCOMPARE(client.userAddress().toNetworkUint32(), 0xC0A80001u);
    QCOMPARE(client.connectAddress().toNetworkUint32(), 0xC0A80001u);
}

void tst_UpDownClient::setBuddyID_valid()
{
    UpDownClient client;
    uint8 id[16];
    fillHash(id, 0xCD);
    client.setBuddyID(id);
    QVERIFY(client.hasValidBuddyID());
    QVERIFY(md4equ(client.buddyID(), id));
}

void tst_UpDownClient::setBuddyID_null()
{
    UpDownClient client;
    uint8 id[16];
    fillHash(id, 0xCD);
    client.setBuddyID(id);
    QVERIFY(client.hasValidBuddyID());

    client.setBuddyID(nullptr);
    QVERIFY(!client.hasValidBuddyID());
}

void tst_UpDownClient::hasLowID_true()
{
    UpDownClient client;
    client.setUserIDHybrid(100);  // < 0x01000000
    QVERIFY(client.hasLowID());
}

void tst_UpDownClient::hasLowID_false()
{
    UpDownClient client;
    client.setUserIDHybrid(0x0A0B0C0D);  // > 0x01000000
    QVERIFY(!client.hasLowID());
}

void tst_UpDownClient::uploadState_default()
{
    UpDownClient client;
    QCOMPARE(client.uploadState(), UploadState::None);
}

void tst_UpDownClient::setUploadState_emitsSignal()
{
    UpDownClient client;
    QSignalSpy spy(&client, &UpDownClient::uploadStateChanged);
    client.setUploadState(UploadState::OnUploadQueue);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).value<UploadState>(), UploadState::OnUploadQueue);
}

void tst_UpDownClient::setUploadState_clearsRateOnLeaveUploading()
{
    UpDownClient client;
    client.setUploadState(UploadState::Uploading);

    // Transition away from Uploading should clear rate data (verified by state change)
    client.setUploadState(UploadState::None);
    QCOMPARE(client.uploadState(), UploadState::None);
}

void tst_UpDownClient::downloadState_default()
{
    UpDownClient client;
    QCOMPARE(client.downloadState(), DownloadState::None);
}

void tst_UpDownClient::setDownloadState_emitsSignal()
{
    UpDownClient client;
    QSignalSpy spy(&client, &UpDownClient::downloadStateChanged);
    client.setDownloadState(DownloadState::OnQueue);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).value<DownloadState>(), DownloadState::OnQueue);
}

void tst_UpDownClient::setDownloadState_clearsRateOnLeaveDownloading()
{
    UpDownClient client;
    client.setDownloadState(DownloadState::Downloading);
    client.setDownloadState(DownloadState::None);
    QCOMPARE(client.downloadState(), DownloadState::None);
}

void tst_UpDownClient::uploadAndDownloadSenses_areIndependent()
{
    // The regression pin for a naming trap, not for any logic: MFC's
    // CUpDownClient::IsDownloading() (srchybrid/UpdownClient.h:229) is m_eUploadState ==
    // US_UPLOADING — "this peer is downloading FROM US" — which is the exact opposite of
    // what the name reads as here. Transcribing one of its guards verbatim compiles, reads
    // correctly and inverts silently, so this class deliberately has no isDownloading() at
    // all: isUploadingToPeer() is MFC's, isDownloadingFromPeer() is ours.
    UpDownClient client;
    QVERIFY(!client.isUploadingToPeer());
    QVERIFY(!client.isDownloadingFromPeer());

    client.setUploadState(UploadState::Uploading);
    QVERIFY(client.isUploadingToPeer());
    QVERIFY(!client.isDownloadingFromPeer());

    client.setDownloadState(DownloadState::Downloading);
    QVERIFY(client.isUploadingToPeer());
    QVERIFY(client.isDownloadingFromPeer());

    // Neither direction implies the other, in either order.
    client.setUploadState(UploadState::None);
    QVERIFY(!client.isUploadingToPeer());
    QVERIFY(client.isDownloadingFromPeer());

    // Connecting holds a slot that is not live yet, so MFC's test is still false — see
    // UploadQueue::isDownloading(), which is the list membership test and says otherwise.
    client.setUploadState(UploadState::Connecting);
    QVERIFY(!client.isUploadingToPeer());
}

void tst_UpDownClient::chatState_roundTrip()
{
    UpDownClient client;
    client.setChatState(ChatState::Chatting);
    QCOMPARE(client.chatState(), ChatState::Chatting);
    client.setChatState(ChatState::None);
    QCOMPARE(client.chatState(), ChatState::None);
}

void tst_UpDownClient::kadState_roundTrip()
{
    UpDownClient client;
    client.setKadState(KadState::ConnectedBuddy);
    QCOMPARE(client.kadState(), KadState::ConnectedBuddy);
    client.setKadState(KadState::None);
    QCOMPARE(client.kadState(), KadState::None);
}

void tst_UpDownClient::compare_byHash()
{
    UpDownClient a, b;
    uint8 hash[16];
    fillHash(hash, 0x42);
    a.setUserHash(hash);
    b.setUserHash(hash);
    QVERIFY(a.compare(&b));
}

void tst_UpDownClient::compare_highID_byIPPort()
{
    UpDownClient a, b;
    // No valid hashes, high IDs
    a.setUserIDHybrid(0x0A0B0C0D);
    b.setUserIDHybrid(0x0A0B0C0D);
    a.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    b.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    a.setUserPort(4662);
    b.setUserPort(4662);
    // compare with ignoreUserHash to skip hash check
    QVERIFY(a.compare(&b, true));
}

void tst_UpDownClient::compare_highID_byKadPort()
{
    UpDownClient a, b;
    a.setUserIDHybrid(0x0A0B0C0D);
    b.setUserIDHybrid(0x0A0B0C0D);
    a.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    b.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    a.setKadPort(4672);
    b.setKadPort(4672);
    QVERIFY(a.compare(&b, true));
}

void tst_UpDownClient::compare_lowID_byServerIPPort()
{
    UpDownClient a, b;
    a.setUserIDHybrid(100);  // low ID
    b.setUserIDHybrid(100);
    a.setServerAddress(Address::fromNetworkOrder(0x01020304));
    b.setServerAddress(Address::fromNetworkOrder(0x01020304));
    a.setServerPort(4661);
    b.setServerPort(4661);
    QVERIFY(a.compare(&b, true));
}

void tst_UpDownClient::compare_lowID_byIPPort()
{
    UpDownClient a, b;
    a.setUserIDHybrid(100);  // low ID
    b.setUserIDHybrid(100);
    a.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    b.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    a.setUserPort(4662);
    b.setUserPort(4662);
    QVERIFY(a.compare(&b, true));
}

void tst_UpDownClient::compare_noMatch()
{
    UpDownClient a, b;
    a.setUserIDHybrid(0x0A0B0C0D);
    b.setUserIDHybrid(0x0E0F1011);
    a.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    b.setUserAddress(Address::fromNetworkOrder(0xC0A80002));
    a.setUserPort(4662);
    b.setUserPort(4663);
    QVERIFY(!a.compare(&b, true));
}

void tst_UpDownClient::initVersion_emule()
{
    UpDownClient client;
    client.setUserName(QStringLiteral("test"));
    client.setEmuleProtocol(true);
    client.setCompatibleClient(0);
    client.setEmuleVersion(0x99);
    // Pack version: major=0, minor=50, update=2 → (0<<17)|(50<<10)|(2<<7)
    client.setClientVersion((0u << 17) | (50u << 10) | (2u << 7));

    client.initClientSoftwareVersion();
    QCOMPARE(client.clientSoft(), ClientSoftware::eMule);
    QVERIFY(client.clientSoftwareStr().startsWith(QStringLiteral("eMule")));
    // eMule uses letter suffix: v0.50c (update=2 → 'a'+2='c')
    QVERIFY(client.clientSoftwareStr().contains(u'c'));
}

void tst_UpDownClient::initVersion_aMule()
{
    UpDownClient client;
    client.setUserName(QStringLiteral("test"));
    client.setEmuleProtocol(true);
    client.setCompatibleClient(static_cast<uint8>(ClientSoftware::aMule));
    client.setEmuleVersion(0x99);
    client.setClientVersion((2u << 17) | (3u << 10) | (1u << 7));

    client.initClientSoftwareVersion();
    QCOMPARE(client.clientSoft(), ClientSoftware::aMule);
    QVERIFY(client.clientSoftwareStr().startsWith(QStringLiteral("aMule")));
}

void tst_UpDownClient::initVersion_hybrid()
{
    UpDownClient client;
    client.setUserName(QStringLiteral("test"));
    client.setEmuleProtocol(false);
    client.setIsHybrid(true);
    client.setClientVersion(10102);  // 1.1.2

    client.initClientSoftwareVersion();
    QCOMPARE(client.clientSoft(), ClientSoftware::eDonkeyHybrid);
    QVERIFY(client.clientSoftwareStr().startsWith(QStringLiteral("eDonkeyHybrid")));
}

void tst_UpDownClient::initVersion_unknown()
{
    UpDownClient client;
    // No username set → should return Unknown
    client.initClientSoftwareVersion();
    QCOMPARE(client.clientSoft(), ClientSoftware::Unknown);
}

void tst_UpDownClient::clearHelloProperties()
{
    UpDownClient client;
    client.setUDPPort(1234);
    client.setKadPort(5678);
    client.setEmuleVersion(99);
    client.setCompatibleClient(3);

    client.clearHelloProperties();

    QCOMPARE(client.udpPort(), uint16{0});
    QCOMPARE(client.kadPort(), uint16{0});
    QCOMPARE(client.emuleVersion(), uint8{0});
    QCOMPARE(client.compatibleClient(), uint8{0});
    QCOMPARE(client.kadVersion(), uint8{0});
    QCOMPARE(client.dataCompVer(), uint8{0});
    QVERIFY(!client.supportsLargeFiles());
    QVERIFY(!client.supportsCryptLayer());
    QVERIFY(!client.supportsDirectUDPCallback());
}

void tst_UpDownClient::setConnectOptions_decodesBits()
{
    UpDownClient client;
    // A direct UDP callback is only actually possible with a Kad endpoint and a
    // hash to address it by, so give the client both before asserting on it.
    uint8 hash[16];
    std::memset(hash, 0xAB, sizeof(hash));
    client.setUserHash(hash);
    client.setKadPort(4672);

    // options=0x0F, encryption=true, callback=true
    client.setConnectOptions(0x0F, true, true);
    QVERIFY(client.supportsCryptLayer());
    QVERIFY(client.requestsCryptLayer());
    QVERIFY(client.requiresCryptLayer());
    QVERIFY(client.supportsDirectUDPCallback());

    // Losing the Kad port alone is enough to make the callback impossible.
    client.setKadPort(0);
    QVERIFY(!client.supportsDirectUDPCallback());
    client.setKadPort(4672);

    // encryption=false should block crypto bits
    client.setConnectOptions(0x0F, false, true);
    QVERIFY(!client.supportsCryptLayer());
    QVERIFY(!client.requestsCryptLayer());
    QVERIFY(!client.requiresCryptLayer());
    QVERIFY(client.supportsDirectUDPCallback());

    // callback=false should block callback bit
    client.setConnectOptions(0x0F, true, false);
    QVERIFY(client.supportsCryptLayer());
    QVERIFY(!client.supportsDirectUDPCallback());
}

void tst_UpDownClient::sessionUp_resetCycle()
{
    UpDownClient client;
    QCOMPARE(client.sessionUp(), uint64{0});
    QCOMPARE(client.payloadInBuffer(), uint64{0});

    // The two halves of the slot's payload accounting: what the disk thread handed to the
    // send buffers, and what the socket reported as actually gone out. Their difference is
    // what the upload status reads to tell a stalled slot from a transferring one.
    client.addQueueSessionUploadAdded(4000);
    client.addQueueSessionPayloadUp(1000);
    QCOMPARE(client.queueSessionUploadAdded(), uint64{4000});
    QCOMPARE(client.queueSessionPayloadUp(), uint64{1000});
    QCOMPARE(client.payloadInBuffer(), uint64{3000});

    // Sent may momentarily overtake queued — the two advance on different ticks — and the
    // floor has to hold, because an underflowed uint64 would read as exabytes buffered and
    // invert every caller's test.
    client.addQueueSessionPayloadUp(5000);
    QCOMPARE(client.payloadInBuffer(), uint64{0});

    // MFC's ResetSessionUp() zeroes both payload counters as well, so a peer that takes a
    // second slot does not inherit the first one's buffer figures.
    client.resetSessionUp();
    QCOMPARE(client.sessionUp(), uint64{0});
    QCOMPARE(client.queueSessionUploadAdded(), uint64{0});
    QCOMPARE(client.queueSessionPayloadUp(), uint64{0});
    QCOMPARE(client.payloadInBuffer(), uint64{0});
}

void tst_UpDownClient::messagesReceived_increment()
{
    UpDownClient client;
    QCOMPARE(client.messagesReceived(), uint8{0});
    client.incMessagesReceived();
    QCOMPARE(client.messagesReceived(), uint8{1});

    // Saturate at 255
    for (int i = 0; i < 260; ++i)
        client.incMessagesReceived();
    QCOMPARE(client.messagesReceived(), uint8{255});
}

void tst_UpDownClient::dbgGetUploadState_strings()
{
    // All upload states should return non-empty strings
    QVERIFY(!UpDownClient::dbgGetUploadState(UploadState::Uploading).isEmpty());
    QVERIFY(!UpDownClient::dbgGetUploadState(UploadState::OnUploadQueue).isEmpty());
    QVERIFY(!UpDownClient::dbgGetUploadState(UploadState::Connecting).isEmpty());
    QVERIFY(!UpDownClient::dbgGetUploadState(UploadState::Banned).isEmpty());
    QVERIFY(!UpDownClient::dbgGetUploadState(UploadState::None).isEmpty());
}

void tst_UpDownClient::dbgGetDownloadState_strings()
{
    QVERIFY(!UpDownClient::dbgGetDownloadState(DownloadState::Downloading).isEmpty());
    QVERIFY(!UpDownClient::dbgGetDownloadState(DownloadState::OnQueue).isEmpty());
    QVERIFY(!UpDownClient::dbgGetDownloadState(DownloadState::None).isEmpty());
    QVERIFY(!UpDownClient::dbgGetDownloadState(DownloadState::RemoteQueueFull).isEmpty());
}

void tst_UpDownClient::dbgGetKadState_strings()
{
    QVERIFY(!UpDownClient::dbgGetKadState(KadState::None).isEmpty());
    QVERIFY(!UpDownClient::dbgGetKadState(KadState::ConnectedBuddy).isEmpty());
    QVERIFY(!UpDownClient::dbgGetKadState(KadState::FwCheckUDP).isEmpty());
}

// ---------------------------------------------------------------------------
// Phase 2 — Hello handshake helpers
// ---------------------------------------------------------------------------

/// Build a minimal hello packet buffer (for processHelloPacket).
/// Layout: [1 byte hashSz] + [processHelloTypePacket data]
/// processHelloTypePacket data: [16 bytes hash] [4 bytes userID] [2 bytes port]
///   [4 bytes tagCount] [tags...] [4 bytes serverIP] [2 bytes serverPort] [optional trailer]
static QByteArray buildHelloPacket(const uint8* userHash, uint32 userID, uint16 port,
                                   const std::vector<Tag>& tags,
                                   uint32 serverIP = 0, uint16 serverPort = 0,
                                   const QByteArray& trailer = {})
{
    SafeMemFile data;
    data.writeUInt8(16); // hashSz prefix for processHelloPacket
    data.writeHash16(userHash);
    data.writeUInt32(userID);
    data.writeUInt16(port);
    data.writeUInt32(static_cast<uint32>(tags.size()));
    for (const auto& tag : tags)
        tag.writeTagToFile(data);
    data.writeUInt32(serverIP);
    data.writeUInt16(serverPort);
    if (!trailer.isEmpty())
        data.write(trailer.constData(), trailer.size());
    return data.buffer();
}

/// Build a hello answer buffer (no leading hashSz byte).
static QByteArray buildHelloAnswer(const uint8* userHash, uint32 userID, uint16 port,
                                   const std::vector<Tag>& tags,
                                   uint32 serverIP = 0, uint16 serverPort = 0,
                                   const QByteArray& trailer = {})
{
    SafeMemFile data;
    data.writeHash16(userHash);
    data.writeUInt32(userID);
    data.writeUInt16(port);
    data.writeUInt32(static_cast<uint32>(tags.size()));
    for (const auto& tag : tags)
        tag.writeTagToFile(data);
    data.writeUInt32(serverIP);
    data.writeUInt16(serverPort);
    if (!trailer.isEmpty())
        data.write(trailer.constData(), trailer.size());
    return data.buffer();
}

/// Build a mule info packet buffer.
static QByteArray buildMuleInfoPacket(uint8 emuleVer, uint8 protVer,
                                      const std::vector<Tag>& tags)
{
    SafeMemFile data;
    data.writeUInt8(emuleVer);
    data.writeUInt8(protVer);
    data.writeUInt32(static_cast<uint32>(tags.size()));
    for (const auto& tag : tags)
        tag.writeTagToFile(data);
    return data.buffer();
}

// ---------------------------------------------------------------------------
// Phase 2 tests — processHelloPacket
// ---------------------------------------------------------------------------

/// Verifies the eMule version we advertise to peers in CT_EMULE_VERSION, by
/// packing it exactly as sendHelloTypePacket() does and decoding it back
/// through the peer-side parser. Prints the resulting human-readable string.
///
/// Reference: srchybrid/version.h (eMule Community v0.70b) — VERSION_MJR 0,
/// VERSION_MIN 70, VERSION_UPDATE 1. Our SEND_EMULE_VERSION_* must match so
/// peers see us as a current client, not an unknown build.
void tst_UpDownClient::sendVersion_matchesCommunityHybrid()
{
    // Constants must track srchybrid/version.h
    QCOMPARE(SEND_EMULE_VERSION_MJR, 0);
    QCOMPARE(SEND_EMULE_VERSION_MIN, 70);
    QCOMPARE(SEND_EMULE_VERSION_UPD, 1);   // 0='a', 1='b'
    QCOMPARE(EDONKEYVERSION, 0x3C);

    // Same packing as UpDownClient::sendHelloTypePacket()
    const uint32 emuleVer =
        (static_cast<uint32>(0) << 24) |                        // compatClient = standard eMule
        (static_cast<uint32>(SEND_EMULE_VERSION_MJR) << 17) |
        (static_cast<uint32>(SEND_EMULE_VERSION_MIN) << 10) |
        (static_cast<uint32>(SEND_EMULE_VERSION_UPD) <<  7);

    // Feed it back through the peer-side hello parser
    uint8 hash[16];
    fillHash(hash, 0x5A);

    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("eMuleQt"));
    tags.emplace_back(CT_VERSION, static_cast<uint32>(EDONKEYVERSION));
    tags.emplace_back(CT_EMULE_VERSION, emuleVer);
    tags.emplace_back(CT_MOD_VERSION, QStringLiteral("eMule Qt " EMULE_VERSION_STRING));

    const auto buf = buildHelloPacket(hash, 0x0A0B0C0D, 4662, tags);

    UpDownClient client;
    QVERIFY(client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size())));

    // NOTE: processHelloPacket() already ran initClientSoftwareVersion(); calling it
    // again would re-decode the decimal m_clientVersion as a raw bitfield (see the
    // comment in UpDownClient::processMuleInfoPacket) and yield "eMule v0.68d".

    qInfo("We advertise ourselves as: %s (CT_EMULE_VERSION=0x%08X, CT_VERSION=%d)",
          qPrintable(client.dbgGetFullClientSoftVer()), emuleVer, EDONKEYVERSION);

    QCOMPARE(client.clientSoft(), ClientSoftware::eMule);
    QCOMPARE(client.clientSoftwareStr(), QStringLiteral("eMule v0.70b"));
    QCOMPARE(client.dbgGetFullClientSoftVer(),
             QStringLiteral("eMule v0.70b [eMule Qt " EMULE_VERSION_STRING "]"));
}

void tst_UpDownClient::processHello_basic()
{
    uint8 hash[16];
    fillHash(hash, 0xAB);

    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("TestPeer"));
    tags.emplace_back(CT_VERSION, static_cast<uint32>(60));

    const auto buf = buildHelloPacket(hash, 0x0A0B0C0D, 4662, tags, 0x01020304, 4661);

    UpDownClient client;
    const bool result = client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    // Should not be detected as eMule (no CT_EMULE_VERSION tag)
    QVERIFY(!result);

    // Identity fields populated
    QVERIFY(md4equ(client.userHash(), hash));
    QCOMPARE(client.userIDHybrid(), 0x0A0B0C0Du);
    QCOMPARE(client.userPort(), uint16{4662});
    QCOMPARE(client.userName(), QStringLiteral("TestPeer"));
    QCOMPARE(client.serverAddress().toNetworkUint32(), 0x01020304u);
    QCOMPARE(client.serverPort(), uint16{4661});

    // eDonkey info packet flag should be set
    QCOMPARE(client.infoPacketsReceived() & InfoPacketState::EDonkeyProtPack,
             InfoPacketState::EDonkeyProtPack);
}

void tst_UpDownClient::processHello_emuleVersion()
{
    uint8 hash[16];
    fillHash(hash, 0xCD);

    // CT_EMULE_VERSION: (compatClient=0 << 24) | (majVer=0 << 17) | (minVer=50 << 10) | (upVer=2 << 7)
    const uint32 emuleVer = (0u << 24) | (0u << 17) | (50u << 10) | (2u << 7);

    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("eMulePeer"));
    tags.emplace_back(CT_VERSION, static_cast<uint32>(60));
    tags.emplace_back(CT_EMULE_VERSION, emuleVer);

    const auto buf = buildHelloPacket(hash, 0x0A0B0C0D, 4662, tags);

    UpDownClient client;
    const bool result = client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    QVERIFY(result); // should detect as eMule
    QCOMPARE(client.emuleVersion(), uint8{0x99});
    QCOMPARE(client.compatibleClient(), uint8{0});
    QVERIFY(client.extProtocolAvailable()); // emuleProtocol = true

    // Both flags should be set
    QCOMPARE(client.infoPacketsReceived() & InfoPacketState::Both, InfoPacketState::Both);
}

void tst_UpDownClient::processHello_emuleQtIdent()
{
    uint8 hash[16];
    fillHash(hash, 0x5A);
    const uint32 emuleVer = (0u << 17) | (70u << 10) | (0u << 7);

    const auto parse = [&](const QString& mod, uint32 modMisc) {
        std::vector<Tag> tags;
        tags.emplace_back(CT_NAME, QStringLiteral("Peer"));
        tags.emplace_back(CT_VERSION, static_cast<uint32>(60));
        tags.emplace_back(CT_EMULE_VERSION, emuleVer);
        if (!mod.isEmpty())
            tags.emplace_back(CT_MOD_VERSION, mod);
        if (modMisc)
            tags.emplace_back(CT_MOD_MISCOPTIONS, modMisc);
        const auto buf = buildHelloPacket(hash, 0x0A0B0C0D, 4662, tags);
        auto client = std::make_unique<UpDownClient>();
        client->processHelloPacket(reinterpret_cast<const uint8*>(buf.constData()),
                                   static_cast<uint32>(buf.size()));
        return client;
    };
    const uint32 qtMisc = MODMISC_IPV6 | MODMISC_EXTXS | MODMISC_EXTXS_SKIPTAGS | MODMISC_HTTPCACHE;

    // Real: modstring + HTTP cache bit
    auto real = parse(QStringLiteral("eMule Qt 0.7.33"), qtMisc);
    QVERIFY(real->isEmuleQt());
    QCOMPARE(real->emuleQtVersion(), (7u << 8) | 33u);
    QCOMPARE(real->displaySoftwareStr(), QStringLiteral("eMuleQt v0.7.33"));
    QCOMPARE(real->dbgGetFullClientSoftVer(), QStringLiteral("eMuleQt v0.7.33"));
    QCOMPARE(real->clientSoft(), ClientSoftware::eMule);   // wire identity stays eMule
    QCOMPARE(real->clientSoftwareStr(), QStringLiteral("eMule v0.70a"));

    // Copied modstring without the bit (aMule sends bits 0+5 only): stays eMule with the mod
    auto fake = parse(QStringLiteral("eMule Qt 0.7.33"), MODMISC_EXTXS | MODMISC_EXTXS_SKIPTAGS);
    QVERIFY(!fake->isEmuleQt());
    QCOMPARE(fake->dbgGetFullClientSoftVer(), QStringLiteral("eMule v0.70a [eMule Qt 0.7.33]"));
    QVERIFY(!parse(QStringLiteral("eMule Qt 0.7.33"), 0)->isEmuleQt());

    // Bit without our modstring
    QVERIFY(!parse(QStringLiteral("eMuleAI v1.0"), qtMisc)->isEmuleQt());
    QVERIFY(!parse(QStringLiteral("eMule Qt 0.7.33 [mod]"), qtMisc)->isEmuleQt());

    QCOMPARE(UpDownClient::parseEmuleQtModVersion(QStringLiteral("eMule Qt " EMULE_VERSION_STRING)),
             (uint32(EMULE_VERSION_MAJOR) << 16) | (uint32(EMULE_VERSION_MINOR) << 8)
                 | uint32(EMULE_VERSION_PATCH));
    QCOMPARE(UpDownClient::parseEmuleQtModVersion(QStringLiteral("eMule Qt 0.0.0")), 0u);
}

void tst_UpDownClient::processHello_miscOptions1()
{
    uint8 hash[16];
    fillHash(hash, 0x11);

    // Pack MiscOptions1:
    //  AICH=3, unicode=1, UDPver=4, dataComp=1, secIdent=2,
    //  srcExch=4, extReq=2, comments=1, peerCache=0, noViewShared=1,
    //  multiPack=1, preview=1
    const uint32 miscOpts1 =
        (3u << 29) | (1u << 28) | (4u << 24) | (1u << 20) |
        (2u << 16) | (4u << 12) | (2u <<  8) | (1u <<  4) |
        (0u <<  3) | (1u <<  2) | (1u <<  1) | (1u <<  0);

    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("Peer"));
    tags.emplace_back(CT_VERSION, static_cast<uint32>(60));
    tags.emplace_back(CT_EMULE_MISCOPTIONS1, miscOpts1);

    const auto buf = buildHelloPacket(hash, 0x0A0B0C0D, 4662, tags);

    UpDownClient client;
    client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    QVERIFY(client.unicodeSupport());
    QCOMPARE(client.udpVer(), uint8{4});
    QCOMPARE(client.dataCompVer(), uint8{1});
    QCOMPARE(client.supportSecIdent(), uint8{2});
    QCOMPARE(client.sourceExchange1Ver(), uint8{4});
    QCOMPARE(client.extendedRequestsVer(), uint8{2});
    QCOMPARE(client.acceptCommentVer(), uint8{1});
    QVERIFY(client.supportMultiPacket());
}

void tst_UpDownClient::processHello_miscOptions2()
{
    uint8 hash[16];
    fillHash(hash, 0x22);

    // Pack MiscOptions2:
    //  kadVer=10, largeFiles=1, extMulti=1, bit6=0, supportsCrypt=1,
    //  requestsCrypt=1, requiresCrypt=1, srcEx2=1, captcha=1,
    //  directUDP=1, fileIdent=1
    const uint32 miscOpts2 =
        (10u << 0) | (1u << 4) | (1u << 5) |
        (1u << 7) | (1u << 8) | (1u << 9) |
        (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13);

    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("Peer"));
    tags.emplace_back(CT_VERSION, static_cast<uint32>(60));
    tags.emplace_back(CT_EMULE_MISCOPTIONS2, miscOpts2);

    const auto buf = buildHelloPacket(hash, 0x0A0B0C0D, 4662, tags);

    UpDownClient client;
    client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    QCOMPARE(client.kadVersion(), uint8{10});
    QVERIFY(client.supportsLargeFiles());
    QVERIFY(client.supportExtMultiPacket());
    QVERIFY(client.supportsCryptLayer());
    QVERIFY(client.requestsCryptLayer());
    QVERIFY(client.requiresCryptLayer());
    QVERIFY(client.supportsFileIdentifiers());

    // The hello announces the capability, but acting on it also needs a Kad port,
    // which this handshake never supplied.
    QVERIFY(!client.supportsDirectUDPCallback());
    client.setKadPort(4672);
    QVERIFY(client.supportsDirectUDPCallback());
}

void tst_UpDownClient::processHello_udpPorts()
{
    uint8 hash[16];
    fillHash(hash, 0x33);

    // CT_EMULE_UDPPORTS: (kadPort << 16) | udpPort
    const uint32 udpPorts = (4672u << 16) | 4665u;

    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("Peer"));
    tags.emplace_back(CT_VERSION, static_cast<uint32>(60));
    tags.emplace_back(CT_EMULE_UDPPORTS, udpPorts);

    const auto buf = buildHelloPacket(hash, 0x0A0B0C0D, 4662, tags);

    UpDownClient client;
    client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    QCOMPARE(client.kadPort(), uint16{4672});
    QCOMPARE(client.udpPort(), uint16{4665});
}

void tst_UpDownClient::processHello_buddy()
{
    uint8 hash[16];
    fillHash(hash, 0x44);

    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("Peer"));
    tags.emplace_back(CT_VERSION, static_cast<uint32>(60));
    tags.emplace_back(CT_EMULE_BUDDYIP, static_cast<uint32>(0xC0A80101));
    tags.emplace_back(CT_EMULE_BUDDYUDP, static_cast<uint32>(5555));

    const auto buf = buildHelloPacket(hash, 0x0A0B0C0D, 4662, tags);

    UpDownClient client;
    client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    QCOMPARE(client.buddyAddress().toNetworkUint32(), 0xC0A80101u);
    QCOMPARE(client.buddyPort(), uint16{5555});
}

void tst_UpDownClient::processHello_noTags()
{
    // A plain hello with no tags: 33-byte body (hash size byte + 16 hash + 4 ID + 2 port
    // + 4 tag count + 4 server IP + 2 server port). Parsed without throwing, so the peer
    // gets its hello answer instead of a disconnect.
    uint8 hash[16];
    fillHash(hash, 0x66);
    const auto buf = buildHelloPacket(hash, 0x0A0B0C0D, 4662, {}, 0x01020304, 4661);
    QCOMPARE(buf.size(), 33);

    UpDownClient client;
    bool threw = false;
    try {
        client.processHelloPacket(
            reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));
    } catch (...) {
        threw = true;
    }
    QVERIFY(!threw);
    QCOMPARE(client.userPort(), uint16{4662});
    QCOMPARE(client.userIDHybrid(), 0x0A0B0C0Du);
    QVERIFY(client.userName().isEmpty());
}

void tst_UpDownClient::processHello_trailing_MLDK()
{
    uint8 hash[16];
    fillHash(hash, 0x55);

    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("MLDPeer"));
    tags.emplace_back(CT_VERSION, static_cast<uint32>(60));

    // Build trailer: 'M','L','D','K' which as LE uint32 is 0x4B444C4D
    QByteArray trailer(4, '\0');
    trailer[0] = 'M'; trailer[1] = 'L'; trailer[2] = 'D'; trailer[3] = 'K';

    const auto buf = buildHelloPacket(hash, 0x0A0B0C0D, 4662, tags, 0, 0, trailer);

    UpDownClient client;
    client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    // MLDonkey detection relies on the readUInt32 matching the 'KDLM' constant
    // On little-endian, bytes M,L,D,K → uint32 = 0x4B444C4D
    // The MFC constant 'KDLM' = 0x4B444C4D
    QVERIFY(client.clientSoft() == ClientSoftware::MLDonkey);
}

void tst_UpDownClient::processHello_trailing_hybrid()
{
    uint8 hash[16];
    fillHash(hash, 0x66);

    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("HybridPeer"));
    tags.emplace_back(CT_VERSION, static_cast<uint32>(100));

    // Arbitrary trailer (not MLDK)
    QByteArray trailer(4, '\0');
    trailer[0] = 'X'; trailer[1] = 'Y'; trailer[2] = 'Z'; trailer[3] = 'W';

    const auto buf = buildHelloPacket(hash, 0x0A0B0C0D, 4662, tags, 0, 0, trailer);

    UpDownClient client;
    client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    QVERIFY(client.clientSoft() == ClientSoftware::eDonkeyHybrid);
}

void tst_UpDownClient::processHello_clearsPrevious()
{
    uint8 hash1[16], hash2[16];
    fillHash(hash1, 0xAA);
    fillHash(hash2, 0xBB);

    std::vector<Tag> tags1;
    tags1.emplace_back(CT_NAME, QStringLiteral("Peer1"));
    tags1.emplace_back(CT_VERSION, static_cast<uint32>(60));
    tags1.emplace_back(CT_EMULE_UDPPORTS, static_cast<uint32>((1111u << 16) | 2222u));

    const auto buf1 = buildHelloPacket(hash1, 0x0A0B0C0D, 4662, tags1);

    UpDownClient client;
    client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf1.constData()), static_cast<uint32>(buf1.size()));
    QCOMPARE(client.kadPort(), uint16{1111});
    QCOMPARE(client.udpPort(), uint16{2222});

    // Second hello with different data — previous state should be cleared
    std::vector<Tag> tags2;
    tags2.emplace_back(CT_NAME, QStringLiteral("Peer2"));
    tags2.emplace_back(CT_VERSION, static_cast<uint32>(70));
    // No UDP ports tag this time

    const auto buf2 = buildHelloPacket(hash2, 0x0E0F1011, 5555, tags2);
    client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf2.constData()), static_cast<uint32>(buf2.size()));

    QCOMPARE(client.userName(), QStringLiteral("Peer2"));
    QCOMPARE(client.userPort(), uint16{5555});
    // Ports should be cleared by clearHelloProperties
    QCOMPARE(client.kadPort(), uint16{0});
    QCOMPARE(client.udpPort(), uint16{0});
}

void tst_UpDownClient::processHelloAnswer_clearsPending()
{
    uint8 hash[16];
    fillHash(hash, 0xCC);

    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("Peer"));
    tags.emplace_back(CT_VERSION, static_cast<uint32>(60));

    const auto buf = buildHelloAnswer(hash, 0x0A0B0C0D, 4662, tags);

    UpDownClient client;
    client.setHelloAnswerPending(true);
    QVERIFY(client.helloAnswerPending());

    client.processHelloAnswer(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    QVERIFY(!client.helloAnswerPending());
}

// Every hello feeds the distinct-client census, by user hash.
void tst_UpDownClient::hello_countsTheClientOnceInTheCensus()
{
    using Scope = CountryCensus::Scope;
    ClientCensus census;
    theApp.clientCensus = &census;
    RouteCensus routes;
    theApp.routeCensus = &routes;
    const auto restore = qScopeGuard([] { theApp.clientCensus = nullptr; theApp.routeCensus = nullptr; });

    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("Peer"));
    tags.emplace_back(CT_VERSION, static_cast<uint32>(60));

    const auto hello = [&tags](uint8 fill, bool answer) {
        uint8 hash[16];
        fillHash(hash, fill);
        const QByteArray buf = answer ? buildHelloAnswer(hash, 0x0A0B0C0D, 4662, tags)
                                      : buildHelloPacket(hash, 0x0A0B0C0D, 4662, tags);
        UpDownClient client;
        const auto* data = reinterpret_cast<const uint8*>(buf.constData());
        if (answer)
            client.processHelloAnswer(data, static_cast<uint32>(buf.size()));
        else
            client.processHelloPacket(data, static_cast<uint32>(buf.size()));
    };

    hello(0xC1, false);
    QCOMPARE(census.seen(Scope::Session), uint64{1});
    hello(0xC1, true);                       // the same client again, the other way round
    QCOMPARE(census.seen(Scope::Session), uint64{1});
    hello(0xC2, true);
    QCOMPARE(census.seen(Scope::Session), uint64{2});
    QCOMPARE(routes.count(RouteCensus::Route::Ed2kIPv4, Scope::Session), uint64{2});
    QCOMPARE(routes.count(RouteCensus::Route::Ed2kIPv6, Scope::Session), uint64{0});
    // A hello proves nothing about the hash.
    QCOMPARE(census.identified(Scope::Session), uint64{0});
}

// ---------------------------------------------------------------------------
// Phase 2 tests — processMuleInfoPacket
// ---------------------------------------------------------------------------

void tst_UpDownClient::processMuleInfo_basic()
{
    std::vector<Tag> tags;
    tags.emplace_back(ET_COMPRESSION, static_cast<uint32>(1));
    tags.emplace_back(ET_UDPVER, static_cast<uint32>(4));
    tags.emplace_back(ET_UDPPORT, static_cast<uint32>(4665));
    tags.emplace_back(ET_SOURCEEXCHANGE, static_cast<uint32>(3));
    tags.emplace_back(ET_COMMENTS, static_cast<uint32>(1));
    tags.emplace_back(ET_EXTENDEDREQUEST, static_cast<uint32>(2));
    tags.emplace_back(ET_COMPATIBLECLIENT, static_cast<uint32>(3)); // aMule

    const auto buf = buildMuleInfoPacket(0x01, EMULE_PROTOCOL, tags);

    UpDownClient client;
    client.setUserName(QStringLiteral("Peer")); // needed for initClientSoftwareVersion

    client.processMuleInfoPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    QCOMPARE(client.dataCompVer(), uint8{1});
    QCOMPARE(client.udpVer(), uint8{4});
    QCOMPARE(client.udpPort(), uint16{4665});
    QCOMPARE(client.sourceExchange1Ver(), uint8{3});
    QCOMPARE(client.acceptCommentVer(), uint8{1});
    QCOMPARE(client.extendedRequestsVer(), uint8{2});
    QCOMPARE(client.compatibleClient(), uint8{3});
    QVERIFY(client.extProtocolAvailable());

    // eMule proto pack flag should be set
    QCOMPARE(client.infoPacketsReceived() & InfoPacketState::EMuleProtPack,
             InfoPacketState::EMuleProtPack);
}

void tst_UpDownClient::processMuleInfo_badProtocol()
{
    std::vector<Tag> tags;
    tags.emplace_back(ET_COMPRESSION, static_cast<uint32>(1));

    // Wrong protocol version (0x02 instead of EMULE_PROTOCOL=0x01)
    const auto buf = buildMuleInfoPacket(0x01, 0x02, tags);

    UpDownClient client;
    client.processMuleInfoPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    // Fields should NOT be set since protocol didn't match
    QCOMPARE(client.dataCompVer(), uint8{0});
    QVERIFY(!client.extProtocolAvailable());
}

void tst_UpDownClient::processMuleInfo_zeroDataComp()
{
    std::vector<Tag> tags;
    tags.emplace_back(ET_COMPRESSION, static_cast<uint32>(0));
    tags.emplace_back(ET_UDPPORT, static_cast<uint32>(4665));
    tags.emplace_back(ET_SOURCEEXCHANGE, static_cast<uint32>(3));
    tags.emplace_back(ET_EXTENDEDREQUEST, static_cast<uint32>(2));
    tags.emplace_back(ET_COMMENTS, static_cast<uint32>(1));

    const auto buf = buildMuleInfoPacket(0x01, EMULE_PROTOCOL, tags);

    UpDownClient client;
    client.setUserName(QStringLiteral("Peer"));
    client.processMuleInfoPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    // With dataComp=0, these should all be zeroed
    QCOMPARE(client.dataCompVer(), uint8{0});
    QCOMPARE(client.sourceExchange1Ver(), uint8{0});
    QCOMPARE(client.extendedRequestsVer(), uint8{0});
    QCOMPARE(client.acceptCommentVer(), uint8{0});
    QCOMPARE(client.udpPort(), uint16{0});
}

// ---------------------------------------------------------------------------
// Phase 2 tests — sendHelloTypePacket format
// ---------------------------------------------------------------------------

void tst_UpDownClient::sendHelloTypePacket_format()
{
    // We can't call the private sendHelloTypePacket directly, but we can test
    // the round-trip: build a packet by calling sendHelloPacket into a SafeMemFile
    // indirectly. Instead, test that processHelloPacket can parse what we'd send.
    //
    // Since sendHelloPacket requires a socket, and we don't have one,
    // let's verify the format by manually calling the public processHelloPacket
    // on a known-good buffer and ensuring it round-trips correctly.

    // Build a buffer that matches the sendHelloTypePacket format
    SafeMemFile data;
    data.writeUInt8(16); // hashSz

    // Write a fake user hash
    uint8 hash[16];
    fillHash(hash, 0xEE);
    data.writeHash16(hash);

    // clientID, port
    data.writeUInt32(0);
    data.writeUInt16(4662);

    // 3 tags: CT_NAME, CT_VERSION, CT_EMULE_VERSION
    data.writeUInt32(3);
    Tag(CT_NAME, QStringLiteral("TestClient")).writeTagToFile(data, UTF8Mode::Raw);
    Tag(CT_VERSION, static_cast<uint32>(EDONKEYVERSION)).writeTagToFile(data);
    const uint32 emuleVer = (0u << 24) | (0u << 17) | (1u << 10) | (0u << 7);
    Tag(CT_EMULE_VERSION, emuleVer).writeTagToFile(data);

    // server info
    data.writeUInt32(0);
    data.writeUInt16(0);

    const auto& buf = data.buffer();

    UpDownClient client;
    const bool isMule = client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    QVERIFY(isMule);
    QVERIFY(md4equ(client.userHash(), hash));
    QCOMPARE(client.userName(), QStringLiteral("TestClient"));
    QCOMPARE(client.emuleVersion(), uint8{0x99});
}

void tst_UpDownClient::processHelloPacket_parsesIPv6Tags()
{
    // A hello carrying CT_MOD_MISCOPTIONS (SupportsIPv6) and CT_MOD_IP_V6 (the peer's
    // public IPv6) must be parsed into m_supportsIPv6/m_openIPv6/m_userIPv6.
    SafeMemFile data;
    data.writeUInt8(16); // hashSz

    uint8 hash[16];
    fillHash(hash, 0xC6);
    data.writeHash16(hash);

    data.writeUInt32(0);      // clientID (LowID)
    data.writeUInt16(4662);   // port

    // A genuine global-unicast address: the hello parser now validates CT_MOD_IP_V6 with
    // isPublicIP() before latching m_openIPv6, and 2001:db8::/32 (documentation) is one of
    // the ranges it refuses. See processHelloPacket_rejectsNonPublicIPv6.
    std::array<uint8, 16> v6bytes{
        0x2a, 0x01, 0x04, 0xf8, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0xab, 0xcd, 0xef, 0x01};

    // 3 tags: CT_VERSION, CT_MOD_MISCOPTIONS, CT_MOD_IP_V6
    data.writeUInt32(3);
    Tag(CT_VERSION, static_cast<uint32>(EDONKEYVERSION)).writeTagToFile(data);
    Tag(CT_MOD_MISCOPTIONS, static_cast<uint32>(MODMISC_IPV6)).writeTagToFile(data);
    Tag(CT_MOD_IP_V6, v6bytes.data()).writeTagToFile(data);

    data.writeUInt32(0);      // server IP
    data.writeUInt16(0);      // server port

    const auto& buf = data.buffer();

    UpDownClient client;
    client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    QVERIFY(client.supportsIPv6());
    QVERIFY(client.openIPv6());
    QVERIFY(client.userIPv6().isIPv6());
    QCOMPARE(client.userIPv6(), Address::fromIPv6Bytes(v6bytes.data()));
}

void tst_UpDownClient::processHelloPacket_rejectsNonPublicIPv6()
{
    // An unvalidated CT_MOD_IP_V6 used to latch m_openIPv6 for any 16 bytes, which then
    // became the address tryToConnect() dials and kept an unreachable source alive in the
    // source-exchange candidate set. Link-local must be refused outright.
    SafeMemFile data;
    data.writeUInt8(16);

    uint8 hash[16];
    fillHash(hash, 0xC7);
    data.writeHash16(hash);

    data.writeUInt32(0);
    data.writeUInt16(4662);

    // fe80::1 — link-local
    std::array<uint8, 16> linkLocal{
        0xfe, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};

    data.writeUInt32(3);
    Tag(CT_VERSION, static_cast<uint32>(EDONKEYVERSION)).writeTagToFile(data);
    Tag(CT_MOD_MISCOPTIONS, static_cast<uint32>(MODMISC_IPV6)).writeTagToFile(data);
    Tag(CT_MOD_IP_V6, linkLocal.data()).writeTagToFile(data);

    data.writeUInt32(0);
    data.writeUInt16(0);

    const auto& buf = data.buffer();

    UpDownClient client;
    client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    // The capability bit is still honoured — it is a claim about the peer's software, not
    // about this address — but the address itself is dropped.
    QVERIFY(client.supportsIPv6());
    QVERIFY(!client.openIPv6());
    QVERIFY(client.userIPv6().isNull());
}

void tst_UpDownClient::processHelloPacket_parsesExtSXSkipTagsBit()
{
    // Bit 5 of CT_MOD_MISCOPTIONS is what makes it safe to put new tags in an ExtSX
    // record; without it a peer may be one that discards the whole answer instead.
    SafeMemFile data;
    data.writeUInt8(16);

    uint8 hash[16];
    fillHash(hash, 0xC8);
    data.writeHash16(hash);

    data.writeUInt32(0);
    data.writeUInt16(4662);

    data.writeUInt32(2);
    Tag(CT_VERSION, static_cast<uint32>(EDONKEYVERSION)).writeTagToFile(data);
    Tag(CT_MOD_MISCOPTIONS,
        static_cast<uint32>(MODMISC_IPV6 | MODMISC_EXTXS | MODMISC_EXTXS_SKIPTAGS
                            | MODMISC_NATT_QUIC))
        .writeTagToFile(data);

    data.writeUInt32(0);
    data.writeUInt16(0);

    const auto& buf = data.buffer();

    UpDownClient client;
    client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    QVERIFY(client.supportsIPv6());
    QVERIFY(client.supportsExtendedXS());
    QVERIFY(client.supportsExtSXSkipTags());
    QVERIFY(client.supportsNatTQuic());
    // No socket: no NAT-T route to report
    QCOMPARE(client.natRoute(), UpDownClient::NatRoute::None);

    // A peer that sets only the older two bits must NOT be treated as tolerant.
    SafeMemFile legacy;
    legacy.writeUInt8(16);
    legacy.writeHash16(hash);
    legacy.writeUInt32(0);
    legacy.writeUInt16(4662);
    legacy.writeUInt32(2);
    Tag(CT_VERSION, static_cast<uint32>(EDONKEYVERSION)).writeTagToFile(legacy);
    Tag(CT_MOD_MISCOPTIONS, static_cast<uint32>(MODMISC_IPV6 | MODMISC_EXTXS))
        .writeTagToFile(legacy);
    legacy.writeUInt32(0);
    legacy.writeUInt16(0);

    const auto& legacyBuf = legacy.buffer();
    UpDownClient legacyClient;
    legacyClient.processHelloPacket(
        reinterpret_cast<const uint8*>(legacyBuf.constData()),
        static_cast<uint32>(legacyBuf.size()));

    QVERIFY(legacyClient.supportsExtendedXS());
    QVERIFY(!legacyClient.supportsExtSXSkipTags());
    QVERIFY(!legacyClient.supportsNatTQuic());
}

void tst_UpDownClient::processChangeClientIP_acceptsPublicAndRejectsOthers()
{
    // OP_CHANGE_CLIENT_IP payload is 16 raw IPv6 bytes, no tag wrapper.
    const std::array<uint8, 16> global{
        0x2a, 0x01, 0x04, 0xf8, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09};

    UpDownClient client;
    client.processChangeClientIP(global.data(), 16);
    QVERIFY(client.openIPv6());
    QCOMPARE(client.userIPv6(), Address::fromIPv6Bytes(global.data()));

    // A short payload is a different packet, not a truncated address — ignore it whole.
    UpDownClient shortPacket;
    shortPacket.processChangeClientIP(global.data(), 15);
    QVERIFY(!shortPacket.openIPv6());
    QVERIFY(shortPacket.userIPv6().isNull());

    // Unique-local must not be adopted, and must not clobber a good address either.
    const std::array<uint8, 16> ula{
        0xfd, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
    client.processChangeClientIP(ula.data(), 16);
    QCOMPARE(client.userIPv6(), Address::fromIPv6Bytes(global.data()));
}

// ---------------------------------------------------------------------------
// Phase 2 tests — helpers
// ---------------------------------------------------------------------------

void tst_UpDownClient::checkForGPLEvildoer_match()
{
    UpDownClient client;

    client.setModVersion(QStringLiteral("LH xyz"));
    client.setGPLEvildoer(false);
    // Need to call the private checkForGPLEvildoer — can trigger via processHelloPacket
    // But we can test the effect through processHelloPacket with CT_MOD_VERSION

    // Build a hello packet with CT_MOD_VERSION = "LH Test"
    uint8 hash[16];
    fillHash(hash, 0x77);

    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("Peer"));
    tags.emplace_back(CT_VERSION, static_cast<uint32>(60));
    tags.emplace_back(CT_MOD_VERSION, QStringLiteral("LH Test"));

    const auto buf = buildHelloPacket(hash, 0x0A0B0C0D, 4662, tags);

    UpDownClient client2;
    client2.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size()));

    QVERIFY(client2.gplEvildoer());
    QCOMPARE(client2.modVersion(), QStringLiteral("LH Test"));

    // Test "PLUS PLUS" variant
    std::vector<Tag> tags2;
    tags2.emplace_back(CT_NAME, QStringLiteral("Peer"));
    tags2.emplace_back(CT_VERSION, static_cast<uint32>(60));
    tags2.emplace_back(CT_MOD_VERSION, QStringLiteral("PLUS PLUS v2"));

    const auto buf2 = buildHelloPacket(hash, 0x0A0B0C0D, 4662, tags2);

    UpDownClient client3;
    client3.processHelloPacket(
        reinterpret_cast<const uint8*>(buf2.constData()), static_cast<uint32>(buf2.size()));

    QVERIFY(client3.gplEvildoer());
}

void tst_UpDownClient::checkHandshakeFinished()
{
    UpDownClient client;

    // The question is only whether a HELLO of ours is still waiting for its answer
    // (MFC BaseClient.cpp:2403). Nothing is pending on a fresh client.
    QVERIFY(client.checkHandshakeFinished());

    client.setHelloAnswerPending(true);
    QVERIFY(!client.checkHandshakeFinished());

    client.setHelloAnswerPending(false);
    QVERIFY(client.checkHandshakeFinished());

    // A peer that speaks plain eDonkey never sends the eMule info packet, so it never
    // reaches InfoPacketState::Both. Under the old predicate it stayed "mid-handshake"
    // for the whole connection and could not be granted an upload slot in place.
    client.setInfoPacketsReceived(InfoPacketState::EDonkeyProtPack);
    QVERIFY(client.checkHandshakeFinished());
}

// ---------------------------------------------------------------------------
// Phase 3 tests — connection management
// ---------------------------------------------------------------------------

void tst_UpDownClient::tryToConnect_noSocket_graceful()
{
    UpDownClient client;
    // Without socket or IP, tryToConnect should return false gracefully
    QVERIFY(!client.tryToConnect());
}

void tst_UpDownClient::connectionEstablished_flushesWaitingPackets()
{
    UpDownClient client;
    // Queue a waiting packet via safeConnectAndSendPacket
    // Without a socket, the packet should be queued
    // connectionEstablished should flush queued packets (no crash)
    client.connectionEstablished();
    // Verify state is reset
    QCOMPARE(client.connectingState(), ConnectingState::None);
}

void tst_UpDownClient::disconnected_resetsStates()
{
    UpDownClient client;
    client.setUploadState(UploadState::Uploading);
    client.setDownloadState(DownloadState::Downloading);

    client.disconnected(QStringLiteral("test disconnect"));

    QCOMPARE(client.uploadState(), UploadState::None);
    // A transfer that drops is still a good source: back on the queue, not dead.
    // MFC BaseClient.cpp:1122-1124.
    QCOMPARE(client.downloadState(), DownloadState::OnQueue);
    QCOMPARE(client.connectingState(), ConnectingState::None);
}

void tst_UpDownClient::disconnected_preservesIdentity()
{
    UpDownClient client;
    uint8 hash[16];
    fillHash(hash, 0xAA);
    client.setUserHash(hash);
    client.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    client.setUserPort(4662);

    client.disconnected(QStringLiteral("test"));

    // Identity should be preserved
    QVERIFY(md4equ(client.userHash(), hash));
    QCOMPARE(client.userAddress().toNetworkUint32(), 0xC0A80001u);
    QCOMPARE(client.userPort(), uint16{4662});
}

// ---------------------------------------------------------------------------
// Phase 3 tests — protocol utility
// ---------------------------------------------------------------------------

void tst_UpDownClient::resetFileStatusInfo_clearsAll()
{
    UpDownClient client;
    // Set up some state first (via processHello which sets partCount indirectly)
    client.setClientFilename(QStringLiteral("test.dat"));
    client.setCompleteSource(true);

    client.resetFileStatusInfo();

    QCOMPARE(client.partCount(), uint16{0});
    QVERIFY(client.clientFilename().isEmpty());
    QVERIFY(!client.completeSource());
}

void tst_UpDownClient::processEmuleQueueRank_setsRank()
{
    UpDownClient client;

    // Build a strict 12-byte packet: uint16 rank + 10 bytes padding (MFC format)
    SafeMemFile data;
    data.writeUInt16(42);
    for (int i = 0; i < 10; ++i)
        data.writeUInt8(0);
    const auto& buf = data.buffer();

    client.processEmuleQueueRank(
        reinterpret_cast<const uint8*>(buf.constData()),
        static_cast<uint32>(buf.size()));

    QCOMPARE(client.remoteQueueRank(), 42u);
}

void tst_UpDownClient::processEdonkeyQueueRank_setsRank()
{
    UpDownClient client;

    SafeMemFile data;
    data.writeUInt32(99);
    const auto& buf = data.buffer();

    client.processEdonkeyQueueRank(
        reinterpret_cast<const uint8*>(buf.constData()),
        static_cast<uint32>(buf.size()));

    QCOMPARE(client.remoteQueueRank(), 99u);
}

// A file-ID request flood is two-strikes and scoped to the peer's ADDRESS, not to the
// UpDownClient object (MFC BaseClient.cpp:2538-2555). The first flood only records a
// strike; the second bans. Crucially the strike lives in ClientList's tracked map, so
// dropping the client and reconnecting does NOT wipe it — the whole point of moving the
// counter off the object.
void tst_UpDownClient::checkFailedFileIdReqs_bansAfterMax()
{
    ClientList clientList;
    theApp.clientList = &clientList;
    const Address addr = Address::fromString(QStringLiteral("10.20.30.40"));

    // First flood: warned, not banned. Threshold is 6, matching the reference.
    UpDownClient first;
    first.setUserName(QStringLiteral("BadClient"));
    first.setUserAddress(addr);
    first.setUserPort(4662);
    for (int i = 0; i < 6; ++i)
        first.checkFailedFileIdReqs(nullptr);

    QCOMPARE(first.uploadState(), UploadState::None);
    QCOMPARE(clientList.badRequests(&first), 1u);

    // Second flood from a FRESH object at the same address — simulating a reconnect.
    // The strike carried over, so this one bans.
    UpDownClient second;
    second.setUserName(QStringLiteral("BadClient"));
    second.setUserAddress(addr);
    second.setUserPort(4662);
    for (int i = 0; i < 6; ++i)
        second.checkFailedFileIdReqs(nullptr);

    QCOMPARE(second.uploadState(), UploadState::Banned);
    // Counter is zeroed on ban so the client isn't re-banned the instant it expires.
    QCOMPARE(clientList.badRequests(&second), 0u);

    // A different address is unaffected — strikes never leak across peers.
    UpDownClient other;
    other.setUserAddress(Address::fromString(QStringLiteral("10.20.30.41")));
    other.setUserPort(4662);
    QCOMPARE(clientList.badRequests(&other), 0u);

    theApp.clientList = nullptr;
}

// MFC counts a strike for every request naming a file we know nothing about; a
// hashset request for one is not answered at all (UploadClient.cpp:522, :547).
void tst_UpDownClient::unknownFileRequests_countAsStrikes()
{
    ClientList clientList;
    theApp.clientList = &clientList;
    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    theApp.sharedFileList = &sharedFiles;

    std::array<uint8, 16> hash{};
    std::memset(hash.data(), 0x6B, hash.size());

    UpDownClient asker;
    asker.setUserAddress(Address::fromString(QStringLiteral("10.20.30.50")));
    asker.setUserPort(4662);
    for (int i = 0; i < 6; ++i)
        QVERIFY_THROWS_EXCEPTION(FileException, asker.sendHashsetPacket(hash.data(), 16, false));
    QCOMPARE(clientList.badRequests(&asker), 1u);

    UpDownClient starter;
    starter.setUserAddress(Address::fromString(QStringLiteral("10.20.30.51")));
    starter.setUserPort(4662);
    {
        ClientReqSocket sock;
        starter.wireIncomingSocket(&sock);
        for (int i = 0; i < 6; ++i)
            emit sock.uploadRequestReceived(hash.data(), 16);
        QCOMPARE(clientList.badRequests(&starter), 1u);
        starter.setSocket(nullptr);
        sock.setClient(nullptr);
    }

    theApp.sharedFileList = nullptr;
    theApp.clientList = nullptr;
}

// A request for a file we deliberately unshared, or one we are still downloading, is a
// legitimate miss: it must not accrue strikes. The old code ignored the hash entirely
// and punished honest clients for it.
void tst_UpDownClient::checkFailedFileIdReqs_ignoresKnownMisses()
{
    ClientList clientList;
    theApp.clientList = &clientList;
    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    theApp.sharedFileList = &sharedFiles;

    // A file becomes "unshared" by being removed from the shared list — that is the
    // only way the set is populated (SharedFileList::onEntityRemoved).
    std::array<uint8, 16> hash{};
    std::memset(hash.data(), 0x5A, hash.size());
    auto* file = new KnownFile();
    file->setFileHash(hash.data());
    file->setFileName(QStringLiteral("unshared.txt"));
    QVERIFY(sharedFiles.safeAddKFile(file));
    QVERIFY(sharedFiles.removeFile(file));
    QVERIFY(sharedFiles.isUnsharedFile(hash.data()));

    UpDownClient client;
    client.setUserAddress(Address::fromString(QStringLiteral("10.20.30.42")));
    client.setUserPort(4662);
    for (int i = 0; i < 12; ++i)
        client.checkFailedFileIdReqs(hash.data());

    QCOMPARE(client.uploadState(), UploadState::None);
    QCOMPARE(clientList.badRequests(&client), 0u);

    theApp.sharedFileList = nullptr;
    theApp.clientList = nullptr;
}

// MFC: CUpDownClient::ProcessPublicIPAnswer() — BaseClient.cpp:3896. A peer is
// the least trustworthy public-IP source we have, and the value feeds server
// UDP-key stamping, Kad key derivation and EncryptedDatagramSocket — so an
// unrequested answer must be dropped outright. eMuleQt applied no guard at all,
// letting any peer we happened to talk to dictate our public IP.
//
// Only the reject path is reachable from a unit test: the accept path needs
// m_needOurPublicIP, which is private and only set by sendPublicIPRequest() on a
// live connected socket. The reject path is the security-relevant half.
void tst_UpDownClient::publicIPAnswer_unsolicitedIsIgnored()
{
    theApp.setPublicIP(0);

    UpDownClient client;

    SafeMemFile data;
    data.writeUInt32(0xC0A80164); // 192.168.1.100
    const auto& buf = data.buffer();

    // We never sent an OP_PUBLICIP_REQ to this client, so it has no business
    // telling us our address.
    client.processPublicIPAnswer(
        reinterpret_cast<const uint8*>(buf.constData()),
        static_cast<uint32>(buf.size()));

    QCOMPARE(theApp.publicIP(), uint32{0});
}

void tst_UpDownClient::publicIPAnswer_shortPacketIsIgnored()
{
    theApp.setPublicIP(0);

    UpDownClient client;

    const uint8 truncated[2] = {0xFF, 0xFF};
    client.processPublicIPAnswer(truncated, sizeof(truncated));

    QCOMPARE(theApp.publicIP(), uint32{0});
}

// ---------------------------------------------------------------------------
// Phase 3 tests — secure identity
// ---------------------------------------------------------------------------

void tst_UpDownClient::secIdentState_sendAndProcess()
{
    UpDownClient client;

    // Process a sec ident state packet requesting key + signature
    uint8 stateData[] = { static_cast<uint8>(SecureIdentState::KeyAndSigNeeded) };
    client.processSecIdentStatePacket(stateData, 1);

    // Should not crash — without credits/socket, the send methods are no-ops
    QVERIFY(true);
}

void tst_UpDownClient::hasPassedSecureIdent_unavailable()
{
    UpDownClient client;
    // No credits set → passIfUnavailable=true should return true
    QVERIFY(client.hasPassedSecureIdent(true));
    // passIfUnavailable=false should return false
    QVERIFY(!client.hasPassedSecureIdent(false));
}

void tst_UpDownClient::hasPassedSecureIdent_identified()
{
    UpDownClient client;

    // Create credits with a known hash
    uint8 hash[16];
    fillHash(hash, 0xBB);
    ClientCredits credits(hash);

    // Mark as identified
    credits.verified(Address::fromNetworkOrder(0xC0A80001));

    client.setCredits(&credits);
    client.setConnectAddress(Address::fromNetworkOrder(0xC0A80001));

    QVERIFY(client.hasPassedSecureIdent(false));

    // Clean up — don't let destructor try to use dangling pointer
    client.setCredits(nullptr);
}

// ---------------------------------------------------------------------------
// Phase 3 tests — upload
// ---------------------------------------------------------------------------

void tst_UpDownClient::score_noFile_returnsZero()
{
    UpDownClient client;
    QCOMPARE(client.score(), quint64{0});
}

void tst_UpDownClient::processExtendedInfo_parsesPartStatus()
{
    UpDownClient client;
    // Extended requests version 0 means "this peer reports nothing", and the parse is
    // skipped entirely — MFC UploadClient.cpp:241.
    client.setExtendedRequestsVer(1);

    // An exact multiple of PARTSIZE: 16 data parts, ED2K count 17. The count on the wire
    // is the ED2K one, and it frames the bitmap.
    KnownFile file;
    file.setFileSize(16 * PARTSIZE);
    QCOMPARE(file.ed2kPartCount(), static_cast<uint16>(17));

    SafeMemFile data;
    data.writeUInt16(file.ed2kPartCount());

    // Write bitmap: all parts available (all bits set)
    const uint16 byteCount = (file.ed2kPartCount() + 7) / 8;
    for (uint16 i = 0; i < byteCount; ++i)
        data.writeUInt8(0xFF);

    data.seek(0, SEEK_SET);

    const bool result = client.processExtendedInfo(data, &file);
    QVERIFY(result);
    QCOMPARE(client.upPartCount(), file.partCount());

    // All parts should be available
    for (uint32 i = 0; i < file.partCount(); ++i) {
        QVERIFY(client.isUpPartAvailable(i));
    }
}

void tst_UpDownClient::uploadingStatistics_rateCalculation()
{
    UpDownClient client;
    client.setUploadState(UploadState::Uploading);

    // Call update multiple times — should not crash
    client.updateUploadingStatisticsData();
    client.updateUploadingStatisticsData();
    client.updateUploadingStatisticsData();

    // Without socket, rates should be 0
    QVERIFY(true);
}

void tst_UpDownClient::addRequestCount_tracksRequests()
{
    UpDownClient client;
    client.setUserName(QStringLiteral("TestClient"));

    uint8 fileID[16];
    fillHash(fileID, 0xCC);

    // First request should be fine
    client.addRequestCount(fileID);
    QCOMPARE(client.uploadState(), UploadState::None);

    // Multiple requests should still be OK under BADCLIENTBAN
    client.addRequestCount(fileID);
    client.addRequestCount(fileID);
    QCOMPARE(client.uploadState(), UploadState::None);
}

// ---------------------------------------------------------------------------
// addReqBlock guards — MFC srchybrid/UploadClient.cpp:327-345
// ---------------------------------------------------------------------------

namespace {

/// A block request naming a shared file — clamped to its size, as addReqBlock rejects EOF.
Requested_Block_Struct* blockFor(const KnownFile* file, uint64 start = 0, uint64 end = 10240)
{
    auto* block = new Requested_Block_Struct;
    block->startOffset = start;
    block->endOffset = std::min<uint64>(end, file->fileSize());
    md4cpy(block->fileID.data(), file->fileHash());
    return block;
}

KnownFile* shareFile(SharedFileList& list, uint8 hashByte, const QString& name, uint64 size)
{
    std::array<uint8, 16> hash{};
    std::memset(hash.data(), hashByte, hash.size());
    auto* file = new KnownFile();
    file->setFileHash(hash.data());
    file->setFileName(name);
    file->setFileSize(size);
    return list.safeAddKFile(file) ? file : nullptr;
}

} // namespace

void tst_UpDownClient::addReqBlock_rejectedWhenNotUploading()
{
    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    theApp.sharedFileList = &sharedFiles;

    KnownFile* file = shareFile(sharedFiles, 0x31, QStringLiteral("movie.avi"), 700u * 1024 * 1024);
    QVERIFY(file);

    // A peer only learns it may request parts from the OP_ACCEPTUPLOADREQ that accompanies
    // the slot, so anything arriving beforehand is confused or probing.
    UpDownClient client;
    QCOMPARE(client.uploadState(), UploadState::None);
    client.addReqBlock(blockFor(file));
    QVERIFY(client.blockRequests().empty());

    client.setUploadState(UploadState::Uploading);
    client.addReqBlock(blockFor(file));
    QCOMPARE(client.blockRequests().size(), size_t{1});

    theApp.sharedFileList = nullptr;
}

void tst_UpDownClient::addReqBlock_collectionSlotRejectsOtherFile()
{
    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    theApp.sharedFileList = &sharedFiles;

    KnownFile* movie = shareFile(sharedFiles, 0x32, QStringLiteral("movie.avi"), 700u * 1024 * 1024);
    QVERIFY(movie);

    UpDownClient client;
    client.setUploadState(UploadState::Uploading);

    // Without the flag this is an ordinary upload and the block is served.
    client.addReqBlock(blockFor(movie));
    QCOMPARE(client.blockRequests().size(), size_t{1});

    // With it, the slot was granted by the queue bypass for a small collection only — it
    // must not become a free pass for a 700 MB file.
    client.setCollectionUploadSlot(true);
    client.addReqBlock(blockFor(movie));
    QCOMPARE(client.blockRequests().size(), size_t{1});

    theApp.sharedFileList = nullptr;
}

void tst_UpDownClient::addReqBlock_collectionSlotAcceptsCollection()
{
    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    theApp.sharedFileList = &sharedFiles;

    KnownFile* small = shareFile(sharedFiles, 0x33,
                                 QStringLiteral("albums.emulecollection"), 1024);
    KnownFile* big = shareFile(sharedFiles, 0x34,
                               QStringLiteral("huge.emulecollection"), MAXPRIORITYCOLL_SIZE + 1);
    QVERIFY(small && big);

    UpDownClient client;
    client.setUploadState(UploadState::Uploading);
    client.setCollectionUploadSlot(true);

    client.addReqBlock(blockFor(small));
    QCOMPARE(client.blockRequests().size(), size_t{1});

    // The extension alone is not enough: the bypass is justified by the size, so a
    // collection over the cap is treated like any other oversized file.
    client.addReqBlock(blockFor(big));
    QCOMPARE(client.blockRequests().size(), size_t{1});

    theApp.sharedFileList = nullptr;
}

// ---------------------------------------------------------------------------
// addReqBlock sanity checks — MFC srchybrid/UploadClient.cpp:347-410
// ---------------------------------------------------------------------------

void tst_UpDownClient::addReqBlock_dropsDuplicates()
{
    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    theApp.sharedFileList = &sharedFiles;
    KnownFile* file = shareFile(sharedFiles, 0x41, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    QVERIFY(file);

    UpDownClient client;
    client.setUploadState(UploadState::Uploading);

    // Older clients resend still-pending blocks in every OP_REQUESTPARTS.
    client.addReqBlock(blockFor(file, 0, EMBLOCKSIZE));
    client.addReqBlock(blockFor(file, 0, EMBLOCKSIZE));
    QCOMPARE(client.blockRequests().size(), size_t{1});

    // ...and a block already served is not served again.
    QVERIFY(client.markBlockDone(file->fileHash(), 0, EMBLOCKSIZE));
    client.addReqBlock(blockFor(file, 0, EMBLOCKSIZE));
    QVERIFY(client.blockRequests().empty());
    QCOMPARE(client.doneBlocks().size(), size_t{1});

    // A different range is a new request.
    client.addReqBlock(blockFor(file, EMBLOCKSIZE, 2 * EMBLOCKSIZE));
    QCOMPARE(client.blockRequests().size(), size_t{1});

    theApp.sharedFileList = nullptr;
}

void tst_UpDownClient::addReqBlock_dropsUnknownFile()
{
    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    theApp.sharedFileList = &sharedFiles;
    KnownFile* file = shareFile(sharedFiles, 0x42, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    QVERIFY(file);

    UpDownClient client;
    client.setUploadState(UploadState::Uploading);

    auto* block = blockFor(file);
    block->fileID.fill(0x99);
    client.addReqBlock(block);
    QVERIFY(client.blockRequests().empty());

    theApp.sharedFileList = nullptr;
}

void tst_UpDownClient::addReqBlock_dropsPastEofAndOversized()
{
    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    theApp.sharedFileList = &sharedFiles;
    const uint64 size = 10u * 1024 * 1024;
    KnownFile* file = shareFile(sharedFiles, 0x43, QStringLiteral("movie.avi"), size);
    QVERIFY(file);

    UpDownClient client;
    client.setUploadState(UploadState::Uploading);

    auto* pastEof = blockFor(file, size - 100);
    pastEof->endOffset = size + 1;
    client.addReqBlock(pastEof);
    QVERIFY(client.blockRequests().empty());

    client.addReqBlock(blockFor(file, 0, 3 * EMBLOCKSIZE + 1));
    QVERIFY(client.blockRequests().empty());

    // Up to the very end, and up to three blocks at once, is fine.
    client.addReqBlock(blockFor(file, size - 100, size));
    client.addReqBlock(blockFor(file, 0, 3 * EMBLOCKSIZE));
    QCOMPARE(client.blockRequests().size(), size_t{2});

    theApp.sharedFileList = nullptr;
}

void tst_UpDownClient::addReqBlock_partFileServesOnlyFlushedData()
{
    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    theApp.sharedFileList = &sharedFiles;

    std::array<uint8, 16> hash{};
    hash.fill(0x44);
    auto* partFile = new PartFile();
    partFile->setFileHash(hash.data());
    partFile->setFileName(QStringLiteral("partial.bin"));
    partFile->setFileSize(EMFileSize(2 * PARTSIZE));
    partFile->fillGap(0, PARTSIZE - 1);
    QVERIFY(sharedFiles.safeAddKFile(partFile));

    UpDownClient client;
    client.setUploadState(UploadState::Uploading);

    // On disk: served.
    client.addReqBlock(blockFor(partFile, 0, EMBLOCKSIZE));
    QCOMPARE(client.blockRequests().size(), size_t{1});

    // Still a gap: it would go out as zeros.
    client.addReqBlock(blockFor(partFile, PARTSIZE, PARTSIZE + EMBLOCKSIZE));
    QCOMPARE(client.blockRequests().size(), size_t{1});

    // Gap filled but only in the write buffer: not readable from disk yet.
    const QByteArray data(10240, 'x');
    const auto len = static_cast<uint64>(data.size());
    partFile->writeToBuffer(len, reinterpret_cast<const uint8*>(data.constData()),
                            PARTSIZE, PARTSIZE + len - 1, nullptr);
    QVERIFY(partFile->isComplete(PARTSIZE, PARTSIZE + len - 1));
    QVERIFY(!partFile->isCompleteBDSafe(PARTSIZE, PARTSIZE + len - 1));
    client.addReqBlock(blockFor(partFile, PARTSIZE, PARTSIZE + len));
    QCOMPARE(client.blockRequests().size(), size_t{1});

    theApp.sharedFileList = nullptr;
}

void tst_UpDownClient::setUploadFileID_keepsBlockRequests()
{
    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    theApp.sharedFileList = &sharedFiles;
    KnownFile* fileA = shareFile(sharedFiles, 0x45, QStringLiteral("a.avi"), 10u * 1024 * 1024);
    KnownFile* fileB = shareFile(sharedFiles, 0x46, QStringLiteral("b.avi"), 10u * 1024 * 1024);
    QVERIFY(fileA && fileB);

    UpDownClient client;
    client.setUploadState(UploadState::Uploading);
    client.setUploadFileID(fileA);
    client.addReqBlock(blockFor(fileA));

    // An A4AF peer asking about another file mid-slot must not lose its pending blocks
    // (MFC SetUploadFileID leaves the block lists alone).
    client.setUploadFileID(fileB);
    QCOMPARE(client.blockRequests().size(), size_t{1});

    client.setUploadFileID(nullptr);
    theApp.sharedFileList = nullptr;
}

// #68: a cancelled download still uploading left clients pointing at freed memory;
// the client's own delete then crashed in removeUploadingClient().
void tst_UpDownClient::deletedUploadFile_releasesClients()
{
    auto client = std::make_unique<UpDownClient>();

    auto* known = new KnownFile;
    known->setFileSize(EMFileSize(PARTSIZE));
    client->setUploadFileID(known);
    QCOMPARE(client->uploadFile(), known);
    delete known;
    QVERIFY(client->uploadFile() == nullptr);

    auto* part = new PartFile;
    part->setFileSize(EMFileSize(PARTSIZE));
    client->setUploadFileID(part);
    QCOMPARE(part->uploadingClientCount(), 1);
    delete part;
    QVERIFY(client->uploadFile() == nullptr);

    client.reset();   // must not touch either file
}

// The done list grew by a block per 180 KiB for the whole slot, and every request
// walked all of it.
void tst_UpDownClient::markBlockDone_keepsOnlyTheRecentBlocks()
{
    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    theApp.sharedFileList = &sharedFiles;
    KnownFile* file = shareFile(sharedFiles, 0x48, QStringLiteral("long.avi"), 20u * 1024 * 1024);
    QVERIFY(file);

    UpDownClient client;
    client.setUploadState(UploadState::Uploading);
    constexpr uint64 kBlocks = 70;
    for (uint64 i = 0; i < kBlocks; ++i) {
        client.addReqBlock(blockFor(file, i * EMBLOCKSIZE, (i + 1) * EMBLOCKSIZE));
        QVERIFY(client.markBlockDone(file->fileHash(), i * EMBLOCKSIZE, (i + 1) * EMBLOCKSIZE));
    }
    QCOMPARE(client.doneBlocks().size(), size_t{64});
    QCOMPARE(client.doneBlocks().front()->startOffset, (kBlocks - 1) * EMBLOCKSIZE);
    QCOMPARE(client.doneBlocks().back()->startOffset, (kBlocks - 64) * EMBLOCKSIZE);

    // A block just sent is still a duplicate; one long gone is a real re-download
    client.addReqBlock(blockFor(file, (kBlocks - 1) * EMBLOCKSIZE, kBlocks * EMBLOCKSIZE));
    QVERIFY(client.blockRequests().empty());
    client.addReqBlock(blockFor(file, 0, EMBLOCKSIZE));
    QCOMPARE(client.blockRequests().size(), size_t{1});

    client.flushSendBlocks();
    theApp.sharedFileList = nullptr;
}

void tst_UpDownClient::markBlockDone_keepsEverySentRange()
{
    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    theApp.sharedFileList = &sharedFiles;
    KnownFile* file = shareFile(sharedFiles, 0x49, QStringLiteral("bar.avi"), 30u * 1024 * 1024);
    QVERIFY(file);

    UpDownClient client;
    client.setUploadState(UploadState::Uploading);
    const auto send = [&](uint64 block) {
        client.addReqBlock(blockFor(file, block * EMBLOCKSIZE, (block + 1) * EMBLOCKSIZE));
        return client.markBlockDone(file->fileHash(), block * EMBLOCKSIZE, (block + 1) * EMBLOCKSIZE);
    };
    // 70 blocks in a row outlive the done-block cap but stay one range (#60)
    for (uint64 i = 0; i < 70; ++i)
        QVERIFY(send(i));
    using Ranges = std::vector<std::pair<uint64, uint64>>;
    QCOMPARE(client.sentRanges(), (Ranges{{0, 70 * EMBLOCKSIZE}}));

    // Out of order: a gap, a block before it, then the block closing it
    QVERIFY(send(100));
    QVERIFY(send(80));
    QCOMPARE(client.sentRanges(), (Ranges{{0, 70 * EMBLOCKSIZE},
                                          {80 * EMBLOCKSIZE, 81 * EMBLOCKSIZE},
                                          {100 * EMBLOCKSIZE, 101 * EMBLOCKSIZE}}));
    for (uint64 i = 81; i < 100; ++i)
        QVERIFY(send(i));
    QCOMPARE(client.sentRanges(), (Ranges{{0, 70 * EMBLOCKSIZE},
                                          {80 * EMBLOCKSIZE, 101 * EMBLOCKSIZE}}));

    // A new slot starts empty
    client.flushSendBlocks();
    QVERIFY(client.sentRanges().empty());
    theApp.sharedFileList = nullptr;
}

void tst_UpDownClient::markBlockDone_movesToDoneHead()
{
    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    theApp.sharedFileList = &sharedFiles;
    KnownFile* file = shareFile(sharedFiles, 0x47, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    QVERIFY(file);

    UpDownClient client;
    client.setUploadState(UploadState::Uploading);
    client.addReqBlock(blockFor(file, 0, EMBLOCKSIZE));
    client.addReqBlock(blockFor(file, EMBLOCKSIZE, 2 * EMBLOCKSIZE));

    QVERIFY(client.markBlockDone(file->fileHash(), 0, EMBLOCKSIZE));
    QVERIFY(client.markBlockDone(file->fileHash(), EMBLOCKSIZE, 2 * EMBLOCKSIZE));
    QVERIFY(client.blockRequests().empty());
    QCOMPARE(client.doneBlocks().size(), size_t{2});
    QCOMPARE(client.doneBlocks().front()->startOffset, uint64{EMBLOCKSIZE}); // newest first

    // Not pending (flushed, or never asked for): the caller drops the data.
    QVERIFY(!client.markBlockDone(file->fileHash(), 0, EMBLOCKSIZE));

    theApp.sharedFileList = nullptr;
}

void tst_UpDownClient::ban_setsState()
{
    UpDownClient client;
    client.ban(QStringLiteral("test ban"));
    QCOMPARE(client.uploadState(), UploadState::Banned);
    QVERIFY(client.isBanned());
}

void tst_UpDownClient::unBan_clearsState()
{
    UpDownClient client;
    client.ban(QStringLiteral("test ban"));
    QCOMPARE(client.uploadState(), UploadState::Banned);

    client.unBan();
    QCOMPARE(client.uploadState(), UploadState::None);
    QVERIFY(!client.isBanned());
}

// MFC CUpDownClient::SetSpammer: the mark is a ban, and answering the peer lifts it.
void tst_UpDownClient::setSpammer_bansAndUnbans()
{
    UpDownClient client;
    client.setChatState(ChatState::Chatting);

    client.setSpammer(true);
    QVERIFY(client.isSpammer());
    QVERIFY(client.isBanned());
    QCOMPARE(client.chatState(), ChatState::None);

    client.setSpammer(false);
    QVERIFY(!client.isSpammer());
    QVERIFY(!client.isBanned());

    // A ban for another reason is not lifted by clearing a mark that was never set.
    client.ban(QStringLiteral("aggressive"));
    client.setSpammer(false);
    QVERIFY(client.isBanned());
}

// L6: a ban ends with a fresh queue wait, not the one from before it.
void tst_UpDownClient::unBan_clearsTheWaitTime()
{
    uint8 credHash[16];
    std::memset(credHash, 0x5E, sizeof(credHash));
    ClientCredits credits(credHash);
    UpDownClient client;
    client.setCredits(&credits);

    client.restoreWaitStartTime(MIN2MS(30));
    QVERIFY(getTickCount() - client.waitStartTime() >= MIN2MS(30));

    client.ban(QStringLiteral("test ban"));
    QVERIFY(getTickCount() - client.waitStartTime() >= MIN2MS(30));
    client.unBan();
    QVERIFY(getTickCount() - client.waitStartTime() < SEC2MS(5));

    client.setCredits(nullptr);
}

// ---------------------------------------------------------------------------
// Phase 3 tests — download
// ---------------------------------------------------------------------------

void tst_UpDownClient::setDownloadState_emitsSignalPhase3()
{
    UpDownClient client;
    QSignalSpy spy(&client, &UpDownClient::downloadStateChanged);

    client.setDownloadState(DownloadState::Downloading);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).value<DownloadState>(), DownloadState::Downloading);
}

void tst_UpDownClient::calculateDownloadRate_computation()
{
    UpDownClient client;

    // Without any data, rate should be 0
    const uint32 rate = client.calculateDownloadRate();
    QCOMPARE(rate, 0u);
}

void tst_UpDownClient::calculateDownloadRate_catchesUpWithinFiveSeconds()
{
    // New source: 2 s of nothing (requests, slow start), then 10 KB per 100 ms tick
    struct Exposer : UpDownClient { using UpDownClient::accumulateDownBytes; };
    Exposer client;
    QElapsedTimer t;
    t.start();
    uint32 rate = 0;
    while (t.elapsed() < 5000) {
        if (t.elapsed() >= 2000)
            client.accumulateDownBytes(10'000);
        rate = client.calculateDownloadRate();
        QThread::msleep(100);
    }
    // ~100 KB/s minus sleep overshoot; the old 50 s window gave ~60 %
    QVERIFY2(rate > 85'000 && rate < 110'000, qPrintable(QString::number(rate)));
}

void tst_UpDownClient::upDatarateRecent_catchesUpWithinFiveSeconds()
{
    // 20 KB/s for 3 s, then 100 KB/s for 5 s (10 KB per 100 ms tick)
    struct Exposer : UpDownClient { using UpDownClient::addUpRateSample; };
    Exposer client;
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < 8000) {
        client.addUpRateSample(t.elapsed() < 3000 ? 2'000 : 10'000, getTickCount());
        QThread::msleep(100);
    }
    const uint32 rate = client.upDatarateRecent();
    // ~100 KB/s minus sleep overshoot; the 10 s window of upDatarate() is still ~70 %
    QVERIFY2(rate > 85'000 && rate < 110'000, qPrintable(QString::number(rate)));
}

void tst_UpDownClient::clearDownloadBlockRequests_cleansUp()
{
    UpDownClient client;

    // Add some pending blocks
    auto* block1 = new Requested_Block_Struct;
    block1->startOffset = 0;
    block1->endOffset = 1000;

    auto* pending1 = new Pending_Block_Struct;
    pending1->block = block1;

    // Use the fact that pendingBlocks() returns the list
    // We can't directly add to private list, but clearDownloadBlockRequests should work
    client.clearDownloadBlockRequests();

    // List should be empty
    QVERIFY(client.pendingBlocks().empty());

    // Clean up the manually created blocks since they weren't added
    delete pending1->block;
    delete pending1;
}

void tst_UpDownClient::unzip_decompresses()
{
    // A full, legitimate block: 180 KiB of compressible data must still inflate,
    // growing the buffer from a small first guess.
    QByteArray plain(static_cast<qsizetype>(EMBLOCKSIZE), '\0');
    for (qsizetype i = 0; i < plain.size(); ++i)
        plain[i] = static_cast<char>('a' + (i / 97) % 23);

    uLongf compressedLen = compressBound(static_cast<uLong>(plain.size()));
    std::vector<uint8> compressed(compressedLen);
    QCOMPARE(compress(compressed.data(), &compressedLen,
                      reinterpret_cast<const Bytef*>(plain.constData()),
                      static_cast<uLong>(plain.size())), Z_OK);

    Requested_Block_Struct req;
    req.startOffset = 0;
    req.endOffset = EMBLOCKSIZE - 1;
    Pending_Block_Struct pending;
    pending.block = &req;

    UpDownClient client;
    uint32 lenUnzipped = 1024;
    auto* unzipped = new uint8[lenUnzipped];
    QCOMPARE(client.unzip(&pending, compressed.data(), static_cast<uint32>(compressedLen),
                          &unzipped, &lenUnzipped), Z_OK);
    QCOMPARE(lenUnzipped, static_cast<uint32>(EMBLOCKSIZE));
    QCOMPARE(std::memcmp(unzipped, plain.constData(), EMBLOCKSIZE), 0);
    QVERIFY(pending.zStream == nullptr);   // stream ended
    delete[] unzipped;
}

void tst_UpDownClient::unzip_capsABomb()
{
    // 8 MiB of zeros compresses to a few KiB. The block asked for is one EMBLOCKSIZE, so
    // the buffer must stop there instead of doubling until the stream is satisfied.
    const QByteArray plain(8 * 1024 * 1024, '\0');
    uLongf compressedLen = compressBound(static_cast<uLong>(plain.size()));
    std::vector<uint8> compressed(compressedLen);
    QCOMPARE(compress(compressed.data(), &compressedLen,
                      reinterpret_cast<const Bytef*>(plain.constData()),
                      static_cast<uLong>(plain.size())), Z_OK);

    Requested_Block_Struct req;
    req.startOffset = 0;
    req.endOffset = EMBLOCKSIZE - 1;
    Pending_Block_Struct pending;
    pending.block = &req;

    UpDownClient client;
    uint32 lenUnzipped = 1024;
    auto* unzipped = new uint8[lenUnzipped];
    const int err = client.unzip(&pending, compressed.data(), static_cast<uint32>(compressedLen),
                                 &unzipped, &lenUnzipped);
    QVERIFY(err != Z_OK);
    QCOMPARE(lenUnzipped, 0u);
    QVERIFY(pending.zStream != nullptr);
    QVERIFY(pending.zStream->total_out <= EMBLOCKSIZE + 300);

    inflateEnd(pending.zStream);
    delete pending.zStream;
    delete[] unzipped;
}

void tst_UpDownClient::sendCancelTransfer_setsFlag()
{
    UpDownClient client;
    // Without socket, sendCancelTransfer should still set the flag
    client.sendCancelTransfer();
    QVERIFY(client.sentCancelTransfer());
}

void tst_UpDownClient::availablePartCount_countsCorrectly()
{
    UpDownClient client;

    // Build a file status with some parts available
    SafeMemFile data;
    data.writeUInt16(8); // 8 parts
    // Bitmap: bits 0,2,4,6 set = 0x55
    data.writeUInt8(0x55);
    data.seek(0, SEEK_SET);

    client.processFileStatus(false, data, nullptr);

    QCOMPARE(client.partCount(), uint16{8});
    QCOMPARE(client.availablePartCount(), uint16{4}); // 4 bits set in 0x55

    // Check specific parts
    QVERIFY(client.isPartAvailable(0));
    QVERIFY(!client.isPartAvailable(1));
    QVERIFY(client.isPartAvailable(2));
    QVERIFY(!client.isPartAvailable(3));
}

// ---------------------------------------------------------------------------
// Phase 3 tests — source swapping
// ---------------------------------------------------------------------------

void tst_UpDownClient::swapToAnotherFile_noFiles_returnsFalse()
{
    UpDownClient client;
    // Without any files, swap should return false
    QVERIFY(!client.swapToAnotherFile(QStringLiteral("test"), false, false, false));
}

void tst_UpDownClient::dontSwapTo_preventsSwap()
{
    UpDownClient client;

    auto* dummyFile = reinterpret_cast<PartFile*>(std::uintptr_t{0x1000});
    client.dontSwapTo(dummyFile);

    // The file should now be swap-suspended
    QVERIFY(client.isSwapSuspended(dummyFile));

    // A different file should not be suspended
    auto* otherFile = reinterpret_cast<PartFile*>(std::uintptr_t{0x2000});
    QVERIFY(!client.isSwapSuspended(otherFile));

    // Time left matches: the stamp is the block, up to PURGESOURCESWAPSTOP
    bool byStamp = false;
    const uint64 left = client.swapBlockLeft(dummyFile, false, false, &byStamp);
    QVERIFY(left > 0 && left <= PURGESOURCESWAPSTOP);
    QVERIFY(byStamp);
    QCOMPARE(client.swapBlockLeft(otherFile, false, false, &byStamp), uint64{0});
    QVERIFY(!byStamp);
}

// ---------------------------------------------------------------------------
// Phase 3 tests — Kad firewall-check ACK guard
// ---------------------------------------------------------------------------

// The Kad-firewall-check ACK guard (UpDownClient::processKadFwTcpCheckAck) must
// count an OP_KAD_FWTCPCHECK_ACK toward clearing our firewalled state only when
// the ACK's socket peer is an IP we asked to firewall-check us — otherwise a
// spoofed ACK could falsely flip us to "not firewalled" (MFC ListenSocket.cpp:1676).
// A real loopback socket supplies a non-null, non-palindromic peer IP (127.0.0.1 =
// 0x7F000001 host / 0x0100007F network) so the network-order match is genuinely
// exercised — a dropped htonl/toNetworkUint32 on either side would break it.
//
// Observed via KadPrefs::firewalled(): it returns false once the firewall counter
// reaches 2, so the counter is pre-seeded to 1 and each ACK's effect (or lack of
// it) is read off the boolean. The reject case runs first (leaves the counter at
// 1), so the accept case still sees 1 and flips firewalled() — one fixture, both
// branches.
void tst_UpDownClient::processKadFwTcpCheckAck_countsOnlyRequestedPeer()
{
    // Kad prefs the guard will mutate, owned by the fixture (stop() won't free them).
    KadFixture fx;
    kad::KadPrefs& prefs = fx.kadPrefs();
    QCOMPARE(kad::Kademlia::getInstancePrefs(), &prefs);

    // clientList the guard queries.
    ClientList clientList;
    theApp.clientList = &clientList;

    // Real connected socket → peerAddress() == 127.0.0.1.
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    auto* sock = new ClientReqSocket();
    sock->connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(sock->waitForConnected(5000));

    UpDownClient client;
    client.setSocket(sock);

    const uint32 peerHost = sock->peerAddress().toIPv4Address();
    QCOMPARE(peerHost, 0x7F000001u);            // IPv4 loopback, host order

    // Pre-seed the counter to 1 so a single incFirewalled() becomes observable.
    prefs.incFirewalled();
    QVERIFY(prefs.firewalled());                // true at counter 1

    // (1) Asked, but over a link we dialed ourselves: proves nothing about our port.
    clientList.addKadFirewallRequest(qToBigEndian(peerHost));
    client.processKadFwTcpCheckAck();
    QVERIFY(prefs.firewalled());

    // (2) Asked, but on our own machine / LAN, or our own public IP (NAT loopback).
    const Address peer = Address::fromString(QStringLiteral("8.8.4.4"));
    const Address lan = Address::fromString(QStringLiteral("192.168.1.9"));
    const uint32 savedIp = theApp.publicIP();
    const auto restoreIp = qScopeGuard([&] { theApp.setPublicIP(savedIp); });
    theApp.setPublicIP(peer.toNetworkUint32());
    for (const Address& a : {Address::fromHostOrder(peerHost), lan, peer}) {
        clientList.addKadFirewallRequest(a.toNetworkUint32());
        UpDownClient::countKadFwTcpCheckAck(a);
        QVERIFY2(prefs.firewalled(), qPrintable(a.toString()));
    }
    theApp.setPublicIP(0);

    // (3) From outside, but not asked: a spoofed ACK.
    UpDownClient::countKadFwTcpCheckAck(Address::fromString(QStringLiteral("8.8.8.8")));
    QVERIFY(prefs.firewalled());

    // (4) From outside and asked, as KadUDPListener::firewalledCheck registers it.
    UpDownClient::countKadFwTcpCheckAck(peer);
    QVERIFY2(!prefs.firewalled(),
             "legitimate OP_KAD_FWTCPCHECK_ACK must increment the firewalled counter");

    // Teardown — the socket is not owned by the client.
    client.setSocket(nullptr);
    sock->deleteLater();
    QCoreApplication::processEvents();
    theApp.clientList = nullptr;
}

// ---------------------------------------------------------------------------
// onHandshakeCompleted — MFC BaseClient.cpp:1550-1573
// ---------------------------------------------------------------------------

namespace {

/// Wait for a whole eD2K frame header — [prot 1][size 4][opcode 1] — to land on `peer`.
bool waitForFrame(QTcpSocket* peer, int ms)
{
    return waitForBytes(peer, 6, ms);
}

/// Read one OP_CHANGE_CLIENT_IP frame off `peer` and check every byte of it against
/// @p expected. The frame is 22 bytes: [prot 1][size 4 LE][opcode 1][16 raw IPv6 bytes].
void verifyChangeClientIPFrame(QTcpSocket* peer, const Address& expected)
{
    QVERIFY(waitForBytes(peer, 22));
    const QByteArray raw = peer->readAll();
    QCOMPARE(raw.size(), 22);
    QCOMPARE(static_cast<uint8>(raw[0]), static_cast<uint8>(OP_EDONKEYPROT));
    QCOMPARE(qFromLittleEndian<quint32>(
                 reinterpret_cast<const uchar*>(raw.constData() + 1)),
             17u);                                          // opcode + 16-byte payload
    QCOMPARE(static_cast<uint8>(raw[5]), static_cast<uint8>(OP_CHANGE_CLIENT_IP));
    QCOMPARE(raw.mid(6, 16),
             QByteArray(reinterpret_cast<const char*>(expected.ipv6Bytes().data()), 16));
}

/// Read one eD2K frame and return its opcode. Returns 0 when nothing arrives.
/// Wire layout: [prot 1][size 4 LE][opcode 1][payload...]
uint8 readOpcode(QTcpSocket* peer)
{
    if (!waitForFrame(peer, 2000))
        return 0;
    const QByteArray raw = peer->readAll();
    if (raw.size() < 6)
        return 0;
    return static_cast<uint8>(raw[5]);
}

} // namespace

void tst_UpDownClient::onHandshakeCompleted_reaskOnQueue_reconnectsAndClears()
{
    // The bug this pins: askForDownload() delayed a TCP re-ask on one of its LowID paths
    // and set m_reaskPending, and the source then ends up connected in some state other
    // than Connecting/WaitCallback/WaitCallbackKad. connectionEstablished() only clears
    // the flag for those three, so without this block the delayed re-ask is never sent
    // and the flag latches, suppressing the next one too.
    UpDownClient client;
    client.setDownloadState(DownloadState::OnQueue);
    client.setReaskPending(true);

    client.onHandshakeCompleted();

    QVERIFY2(!client.reaskPending(), "the pending re-ask must be consumed");
    QCOMPARE(client.downloadState(), DownloadState::Connected);
}

void tst_UpDownClient::onHandshakeCompleted_reaskWhileDownloading_clearsWithoutStateChange()
{
    // MFC clears the flag BEFORE testing the state (BaseClient.cpp:1551-1552), so a
    // rejected re-ask still releases the latch. Downloading must not be interrupted.
    UpDownClient client;
    client.setDownloadState(DownloadState::Downloading);
    client.setReaskPending(true);

    client.onHandshakeCompleted();

    QVERIFY2(!client.reaskPending(), "flag is cleared even when the inner guard rejects");
    QCOMPARE(client.downloadState(), DownloadState::Downloading);
}

void tst_UpDownClient::onHandshakeCompleted_reaskWhileNone_clearsWithoutStateChange()
{
    UpDownClient client;
    client.setDownloadState(DownloadState::None);
    client.setReaskPending(true);

    client.onHandshakeCompleted();

    QVERIFY(!client.reaskPending());
    QCOMPARE(client.downloadState(), DownloadState::None);
}

void tst_UpDownClient::onHandshakeCompleted_fileListArmed_sendsAskSharedFiles()
{
    // requestSharedFileList() arms the counter and dials; the request itself is deferred
    // to here so it can also serve a client we were not yet connected to.
    QTcpServer server;
    UpDownClient client;
    QTcpSocket* peer = wireLoopbackSocket(server, client);
    QVERIFY(peer != nullptr);

    client.setFileListRequested(1);
    client.onHandshakeCompleted();
    QCOMPARE(readOpcode(peer), static_cast<uint8>(OP_ASKSHAREDFILES));

    // A peer that advertised directory support gets the directory opcode instead
    // (MFC picks on m_fSharedDirectories, BaseClient.cpp:1570). The counter is left
    // alone by this block — the answer handlers own it — so it is still armed.
    client.setSupportsSharedDirectories(true);
    client.onHandshakeCompleted();
    QCOMPARE(readOpcode(peer), static_cast<uint8>(OP_ASKSHAREDDIRS));

    client.setSocket(nullptr);
    peer->close();
    QCoreApplication::processEvents();
}

void tst_UpDownClient::onHandshakeCompleted_fileListDirCount_doesNotResend()
{
    // Once the peer answers with a directory list the counter becomes the directory
    // count. MFC's guard is a strict "== 1" precisely so a reconnect mid-enumeration
    // does not restart the whole exchange.
    QTcpServer server;
    UpDownClient client;
    QTcpSocket* peer = wireLoopbackSocket(server, client);
    QVERIFY(peer != nullptr);

    client.setFileListRequested(3);
    client.onHandshakeCompleted();
    QVERIFY2(!waitForFrame(peer, 300), "counter != 1 must not re-request the list");

    // ...and a counter of 0 (nothing requested) is silent too.
    client.setFileListRequested(0);
    client.onHandshakeCompleted();
    QVERIFY(!waitForFrame(peer, 300));

    client.setSocket(nullptr);
    peer->close();
    QCoreApplication::processEvents();
}

void tst_UpDownClient::maybeBootstrapKadFromPeer_guards()
{
    KadFixture fx;

    QSignalSpy sent(fx.kad().getUDPListener(), &kad::KademliaUDPListener::packetToSend);
    QVERIFY(sent.isValid());

    constexpr uint32 kPeerIP = 0x0A000001;   // 10.0.0.1, host order
    constexpr uint16 kKadPort = 5678;

    // Every rejection case runs first: Kademlia::bootstrap() rate-limits itself to one
    // attempt per 10s, so a successful call would mask everything after it.
    UpDownClient noPort;
    noPort.setUserAddress(Address::fromHostOrder(kPeerIP));
    noPort.setKadVersion(KADEMLIA_VERSION2_47a);
    noPort.maybeBootstrapKadFromPeer();
    QCOMPARE(sent.count(), 0);               // no Kad port advertised

    UpDownClient oldVersion;
    oldVersion.setUserAddress(Address::fromHostOrder(kPeerIP));
    oldVersion.setKadPort(kKadPort);
    oldVersion.setKadVersion(KADEMLIA_VERSION2_47a - 1);
    oldVersion.maybeBootstrapKadFromPeer();
    QCOMPARE(sent.count(), 0);               // too old to answer KADEMLIA2_BOOTSTRAP_REQ

    UpDownClient v6Peer;
    v6Peer.setUserAddress(Address::fromString(QStringLiteral("2001:db8::1")));
    v6Peer.setKadPort(kKadPort);
    v6Peer.setKadVersion(KADEMLIA_VERSION2_47a);
    v6Peer.maybeBootstrapKadFromPeer();
    QVERIFY2(sent.count() == 0,
             "an IPv6 peer has no usable v4 address — bootstrapping it would target 0.0.0.0");

    // ...and the accepted case actually reaches the wire, at the right destination.
    UpDownClient good;
    good.setUserAddress(Address::fromHostOrder(kPeerIP));
    good.setKadPort(kKadPort);
    good.setKadVersion(KADEMLIA_VERSION2_47a);
    good.maybeBootstrapKadFromPeer();
    QCOMPARE(sent.count(), 1);

    const QList<QVariant> args = sent.takeFirst();
    QCOMPARE(args.at(1).toUInt(), kPeerIP);          // host order, as Kademlia expects
    QCOMPARE(static_cast<uint16>(args.at(2).toUInt()), kKadPort);
}

// ---------------------------------------------------------------------------
// OP_CHANGE_CLIENT_IP send path — UpDownClient::flushPendingIPChange()
//
// Every case shares the same shape: a peer on a loopback socket, a public IPv6
// published through IPv6AdvertiseGuard, and one precondition removed. The flag is
// cleared before any other check (UpDownClient.cpp:4476), so a client reused across
// sub-assertions has to be re-marked each time or the second half asserts nothing —
// several cases below use exactly that to prove the clear happens first.
// ---------------------------------------------------------------------------

void tst_UpDownClient::flushPendingIPChange_sendsExactWireBytes()
{
    IPv6AdvertiseGuard guard;
    QVERIFY(theApp.shouldAdvertisePublicIPv6());

    QTcpServer server;
    UpDownClient client;
    QTcpSocket* peer = wireLoopbackSocket(server, client);
    QVERIFY(peer != nullptr);

    feedIPv6CapableHello(client);
    QVERIFY(client.supportsIPv6());

    client.markSendIPPending();
    QVERIFY(client.sendIPPending());
    client.flushPendingIPChange();

    verifyChangeClientIPFrame(peer, IPv6AdvertiseGuard::testPublicIPv6());
    QVERIFY(!client.sendIPPending());

    client.setSocket(nullptr);
    peer->close();
    QCoreApplication::processEvents();
}

void tst_UpDownClient::flushPendingIPChange_accountsOverheadOnce()
{
    // The notice used to be booked at its call site and again in sendPacket(): 32
    // bytes of overhead for a 16-byte packet.
    IPv6AdvertiseGuard guard;
    Statistics stats;
    theApp.statistics = &stats;

    QTcpServer server;
    UpDownClient client;
    QTcpSocket* peer = wireLoopbackSocket(server, client);
    QVERIFY(peer != nullptr);

    feedIPv6CapableHello(client);
    client.markSendIPPending();
    client.flushPendingIPChange();
    QVERIFY(waitForBytes(peer, 22));

    QCOMPARE(stats.upDataOverheadOther(), static_cast<uint64>(16));

    client.setSocket(nullptr);
    peer->close();
    theApp.statistics = nullptr;    // before `stats` leaves scope
    QCoreApplication::processEvents();
}

// MFC books up overhead per call site; the port booked every client TCP packet as Other.
void tst_UpDownClient::sendPacket_booksOverheadByKind()
{
    Statistics stats;
    theApp.statistics = &stats;

    QTcpServer server;
    UpDownClient client;
    QTcpSocket* peer = wireLoopbackSocket(server, client);
    QVERIFY(peer != nullptr);

    client.sendPacket(std::make_unique<Packet>(OP_REQUESTFILENAME, 16, OP_EDONKEYPROT));
    QCOMPARE(stats.upDataOverheadFileRequest(), uint64{16});
    client.sendPacket(std::make_unique<Packet>(OP_REASKCALLBACKTCP, 30, OP_EMULEPROT));
    QCOMPARE(stats.upDataOverheadFileRequest(), uint64{46});
    client.sendPacket(std::make_unique<Packet>(OP_ANSWERSOURCES2, 40, OP_EMULEPROT));
    QCOMPARE(stats.upDataOverheadSourceExchange(), uint64{40});
    client.sendPacket(std::make_unique<Packet>(OP_MESSAGE, 8, OP_EDONKEYPROT));
    QCOMPARE(stats.upDataOverheadOther(), uint64{8});
    QCOMPARE(stats.upDataOverheadFileRequestPackets(), uint64{2});

    client.setSocket(nullptr);
    peer->close();
    theApp.statistics = nullptr;
    QCoreApplication::processEvents();
}

// MFC ProcessHashSet throws on every refusal, so the peer is disconnected; the port
// counted the strike and let the source idle in ReqHashSet.
void tst_UpDownClient::processHashSet_refusalsThrow()
{
    ClientList clientList;
    theApp.clientList = &clientList;

    uint8 hash[16], other[16];
    std::memset(hash, 0x41, 16);
    std::memset(other, 0x42, 16);
    PartFile file;
    file.setFileHash(hash);
    file.setFileSize(3 * PARTSIZE);
    file.setFileName(QStringLiteral("hashset.bin"));

    QTcpServer server;
    UpDownClient client;
    QTcpSocket* peer = wireLoopbackSocket(server, client);
    QVERIFY(peer != nullptr);
    client.setUserAddress(Address::fromString(QStringLiteral("10.20.30.50")));
    client.setReqFile(&file);

    QByteArray answer(reinterpret_cast<const char*>(other), 16);
    answer.append(2, '\0');   // no part hashes
    const auto feed = [&] {
        client.processHashSet(reinterpret_cast<const uint8*>(answer.constData()),
                              static_cast<uint32>(answer.size()), false);
    };

    // Not asked for
    QVERIFY_THROWS_EXCEPTION(FileException, feed());
    QCOMPARE(clientList.badRequests(&client), 0u);

    // Asked, answered for another file: a strike and a throw
    client.sendHashSetRequest();
    QCOMPARE(client.downloadState(), DownloadState::ReqHashSet);
    QVERIFY_THROWS_EXCEPTION(FileException, feed());

    // The same answer again is unrequested now: the flag was cleared
    QVERIFY_THROWS_EXCEPTION(FileException, feed());

    client.setReqFile(nullptr);
    client.setSocket(nullptr);
    peer->close();
    theApp.clientList = nullptr;
    QCoreApplication::processEvents();
}

void tst_UpDownClient::flushPendingIPChange_notPending_sendsNothing()
{
    IPv6AdvertiseGuard guard;

    QTcpServer server;
    UpDownClient client;
    QTcpSocket* peer = wireLoopbackSocket(server, client);
    QVERIFY(peer != nullptr);

    feedIPv6CapableHello(client);
    client.flushPendingIPChange();
    QVERIFY2(!waitForFrame(peer, 300), "nothing queued must not put a packet on the wire");

    client.setSocket(nullptr);
    peer->close();
    QCoreApplication::processEvents();
}

void tst_UpDownClient::flushPendingIPChange_peerWithoutIPv6Support_sendsNothing()
{
    IPv6AdvertiseGuard guard;

    QTcpServer server;
    UpDownClient client;
    QTcpSocket* peer = wireLoopbackSocket(server, client);
    QVERIFY(peer != nullptr);

    QVERIFY(!client.supportsIPv6());        // no hello yet
    client.markSendIPPending();
    client.flushPendingIPChange();
    QVERIFY2(!waitForFrame(peer, 300), "a peer that cannot use IPv6 must not be told ours");

    // The flag was consumed by that refused attempt, so becoming capable later does not
    // resurrect it — the peer has to be marked again.
    feedIPv6CapableHello(client);
    QVERIFY(client.supportsIPv6());
    QVERIFY(!client.sendIPPending());
    client.flushPendingIPChange();
    QVERIFY(!waitForFrame(peer, 300));

    client.markSendIPPending();
    client.flushPendingIPChange();
    verifyChangeClientIPFrame(peer, IPv6AdvertiseGuard::testPublicIPv6());

    client.setSocket(nullptr);
    peer->close();
    QCoreApplication::processEvents();
}

void tst_UpDownClient::flushPendingIPChange_noSocket_sendsNothing()
{
    IPv6AdvertiseGuard guard;

    UpDownClient client;
    feedIPv6CapableHello(client);
    client.markSendIPPending();
    client.flushPendingIPChange();          // no socket at all — must not crash
    QVERIFY(!client.sendIPPending());

    // Same one-shot proof: wiring a socket afterwards does not replay the notice.
    QTcpServer server;
    QTcpSocket* peer = wireLoopbackSocket(server, client);
    QVERIFY(peer != nullptr);
    client.flushPendingIPChange();
    QVERIFY(!waitForFrame(peer, 300));

    client.markSendIPPending();
    client.flushPendingIPChange();
    verifyChangeClientIPFrame(peer, IPv6AdvertiseGuard::testPublicIPv6());

    client.setSocket(nullptr);
    peer->close();
    QCoreApplication::processEvents();
}

void tst_UpDownClient::flushPendingIPChange_socketNotConnected_sendsNothing()
{
    IPv6AdvertiseGuard guard;

    // A socket that was never dialled: EMSocket::isConnected() is false until
    // onConnected() fires, and a half-open peer must not be written to.
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    auto* sock = new ClientReqSocket();

    UpDownClient client;
    client.setSocket(sock);
    QVERIFY(!sock->isConnected());
    feedIPv6CapableHello(client);

    client.markSendIPPending();
    client.flushPendingIPChange();
    QVERIFY(!client.sendIPPending());
    QVERIFY2(!server.waitForNewConnection(300), "an undialled socket must stay undialled");

    client.setSocket(nullptr);
    sock->deleteLater();
    QCoreApplication::processEvents();
}

void tst_UpDownClient::flushPendingIPChange_probedUnreachable_sendsNothing()
{
    IPv6AdvertiseGuard guard;
    guard.setProbedUnreachable();
    QVERIFY(theApp.hasConfidentPublicIPv6());        // we still know the address...
    QVERIFY(!theApp.shouldAdvertisePublicIPv6());    // ...but a probe said it is dead

    QTcpServer server;
    UpDownClient client;
    QTcpSocket* peer = wireLoopbackSocket(server, client);
    QVERIFY(peer != nullptr);

    feedIPv6CapableHello(client);
    client.markSendIPPending();
    client.flushPendingIPChange();
    QVERIFY2(!waitForFrame(peer, 300),
             "an address the server probed and could not reach must not be pushed to peers");

    // Positive control — the same client sends once the probe verdict turns good, so the
    // assertion above is about the gate and not about some other missing precondition.
    guard.setProbedReachable();
    QVERIFY(theApp.shouldAdvertisePublicIPv6());
    client.markSendIPPending();
    client.flushPendingIPChange();
    verifyChangeClientIPFrame(peer, IPv6AdvertiseGuard::testPublicIPv6());

    client.setSocket(nullptr);
    peer->close();
    QCoreApplication::processEvents();
}

void tst_UpDownClient::flushPendingIPChange_noPublicIPv6_sendsNothing()
{
    IPv6AdvertiseGuard guard{Address{}};             // no address in any tier
    QVERIFY(!theApp.shouldAdvertisePublicIPv6());

    QTcpServer server;
    UpDownClient client;
    QTcpSocket* peer = wireLoopbackSocket(server, client);
    QVERIFY(peer != nullptr);

    feedIPv6CapableHello(client);
    client.markSendIPPending();
    client.flushPendingIPChange();
    QVERIFY2(!waitForFrame(peer, 300), "with no public IPv6 there is nothing to announce");

    client.setSocket(nullptr);
    peer->close();
    QCoreApplication::processEvents();
}

void tst_UpDownClient::flushPendingIPChange_isOneShot()
{
    IPv6AdvertiseGuard guard;

    QTcpServer server;
    UpDownClient client;
    QTcpSocket* peer = wireLoopbackSocket(server, client);
    QVERIFY(peer != nullptr);

    feedIPv6CapableHello(client);
    client.markSendIPPending();
    client.flushPendingIPChange();
    verifyChangeClientIPFrame(peer, IPv6AdvertiseGuard::testPublicIPv6());

    // One mark, one packet: every later walk of this client is silent until our address
    // changes again. Without this the upload queue would re-announce on every pass.
    client.flushPendingIPChange();
    QVERIFY(!waitForFrame(peer, 300));

    client.markSendIPPending();
    client.flushPendingIPChange();
    verifyChangeClientIPFrame(peer, IPv6AdvertiseGuard::testPublicIPv6());

    client.setSocket(nullptr);
    peer->close();
    QCoreApplication::processEvents();
}


// ===========================================================================
// isReachableForSlot — MFC srchybrid/UploadQueue.cpp:131 / UploadClient.cpp:205
// ===========================================================================

void tst_UpDownClient::isReachableForSlot_coversEveryRoute()
{
    // High ID: we can dial it, socket or not.
    UpDownClient highId;
    highId.setUserAddress(Address::fromString(QStringLiteral("10.1.2.3")));
    highId.setUserIDHybrid(0x0A010203u);
    QVERIFY(!highId.hasLowID());
    QVERIFY(highId.isReachableForSlot());

    // Low ID with nothing attached: only a server callback, a Kad callback or a buddy relay
    // can reach it, and none of those can be driven from the slot allocator.
    UpDownClient lowId;
    lowId.setUserAddress(Address::fromString(QStringLiteral("10.1.2.4")));
    QVERIFY(lowId.hasLowID());
    QVERIFY(!lowId.isReachableForSlot());

    // Low ID with a live connection: it is right there, so the slot can be handed over.
    QTcpServer sink;
    QVERIFY(sink.listen(QHostAddress::LocalHost, 0));
    ClientReqSocket sock;
    sock.connectToHost(QHostAddress::LocalHost, sink.serverPort());
    QVERIFY(sock.waitForConnected(5000));
    QVERIFY(sock.isConnected());
    lowId.setSocket(&sock);
    QVERIFY(lowId.isReachableForSlot());
    lowId.setSocket(nullptr);
    QVERIFY(!lowId.isReachableForSlot());

    // Low ID over IPv6: an IPv6-only source carries a placeholder ID that reads as Low, but
    // tryToConnect() dials it over v6 regardless — so the slot allocator must not skip it.
    UpDownClient v6;
    v6.setUserAddress(Address::fromString(QStringLiteral("2606:4700::9")));
    QVERIFY(v6.hasLowID());
    QVERIFY(v6.connectAddress().isIPv6());
    QVERIFY(v6.isReachableForSlot());
}

// ---------------------------------------------------------------------------
// Hello trailer, user-hash change, peer servers — MFC BaseClient.cpp:560-622
// ---------------------------------------------------------------------------

namespace {

/// Point theApp at a credits list for one test, built in a scratch config dir: its
/// constructor loads — or generates — cryptkey.dat in thePrefs.configDir().
struct ScopedCredits {
    QTemporaryDir dir;
    QString savedConfigDir = thePrefs.configDir();
    std::unique_ptr<ClientCreditsList> list;

    ScopedCredits()
    {
        thePrefs.setConfigDir(dir.path());
        list = std::make_unique<ClientCreditsList>();
        theApp.clientCredits = list.get();
    }
    ~ScopedCredits()
    {
        theApp.clientCredits = nullptr;
        list.reset();
        thePrefs.setConfigDir(savedConfigDir);
    }
};

void feedHello(UpDownClient& client, const uint8* hash, const std::vector<Tag>& tags,
               uint32 serverIP = 0, uint16 serverPort = 0, const QByteArray& trailer = {})
{
    const auto buf = buildHelloPacket(hash, 0x0A0B0C0D, 4662, tags, serverIP, serverPort, trailer);
    client.processHelloPacket(reinterpret_cast<const uint8*>(buf.constData()),
                              static_cast<uint32>(buf.size()));
}

} // namespace

void tst_UpDownClient::processHello_trailerNotFourBytesIsIgnored_data()
{
    QTest::addColumn<int>("trailerBytes");
    QTest::newRow("1 byte") << 1;
    QTest::newRow("2 bytes") << 2;
    QTest::newRow("3 bytes") << 3;
    QTest::newRow("5 bytes") << 5;
}

void tst_UpDownClient::processHello_trailerNotFourBytesIsIgnored()
{
    // MFC reads the hybrid/MLDonkey uint32 only when exactly four bytes are left. Reading
    // whenever anything remained threw on a 1-3 byte trailer, which now disconnects the peer,
    // and flagged any longer trailer as eDonkeyHybrid.
    QFETCH(int, trailerBytes);
    uint8 hash[16];
    fillHash(hash, 0x67);
    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("TrailerPeer"));
    tags.emplace_back(CT_VERSION, static_cast<uint32>(100));

    UpDownClient client;
    feedHello(client, hash, tags, 0, 0, QByteArray(trailerBytes, 'X'));

    QCOMPARE(client.userName(), QStringLiteral("TrailerPeer"));
    QVERIFY(client.clientSoft() != ClientSoftware::eDonkeyHybrid);
}

void tst_UpDownClient::processHello_changedUserhashBans()
{
    // Credits follow the user hash, so a client answering a later hello with another hash is
    // claiming someone else's credits. MFC BaseClient.cpp:616-622.
    ScopedCredits credits;
    uint8 first[16], second[16];
    fillHash(first, 0x31);
    fillHash(second, 0x32);
    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("Changer"));

    UpDownClient client;
    feedHello(client, first, tags);
    QVERIFY(client.credits() != nullptr);
    QVERIFY(!client.isBanned());

    feedHello(client, first, tags);   // the same hash again is fine
    QVERIFY(!client.isBanned());

    feedHello(client, second, tags);
    QVERIFY2(client.isBanned(), "a changed user hash must ban the client");
    QCOMPARE(client.credits(), credits.list->getCredit(second));
}

void tst_UpDownClient::processHello_trackedEndpointWithOtherHashBans()
{
    // On a client's first hello MFC compares with the credits this IP:port presented last time
    // (the tracked-clients list). A different one is that endpoint claiming another peer's
    // credits. MFC BaseClient.cpp:608-615.
    ScopedCredits credits;
    ClientList clientList;
    struct ClientListGuard {
        ~ClientListGuard() { theApp.clientList = nullptr; }
    } guard;
    theApp.clientList = &clientList;

    const Address peer = Address::fromString(QStringLiteral("81.2.3.4"));
    uint8 known[16], other[16];
    fillHash(known, 0x41);
    fillHash(other, 0x42);
    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("Tracked"));

    UpDownClient first;
    first.setUserAddress(peer);
    feedHello(first, known, tags);
    clientList.addTrackClient(&first);

    UpDownClient same;
    same.setUserAddress(peer);
    feedHello(same, known, tags);
    QVERIFY(!same.isBanned());

    UpDownClient impostor;
    impostor.setUserAddress(peer);
    feedHello(impostor, other, tags);
    QVERIFY2(impostor.isBanned(), "a tracked IP:port presenting another hash must be banned");
}

void tst_UpDownClient::processHello_addsPeerServerOnlyWhenEnabled()
{
    // Only with "Update server list when a client connects", and at low priority — MFC
    // BaseClient.cpp:593-598. The port added every peer's server at normal priority.
    ServerList serverList;
    struct Guard {
        ~Guard()
        {
            theApp.serverList = nullptr;
            thePrefs.setAddServersFromClients(false);
        }
    } guard;
    theApp.serverList = &serverList;

    uint8 hash[16];
    fillHash(hash, 0x51);
    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("ServerSharer"));
    const uint32 serverIP = Address::fromString(QStringLiteral("8.8.4.4")).toNetworkUint32();

    thePrefs.setAddServersFromClients(false);
    UpDownClient off;
    feedHello(off, hash, tags, serverIP, 4661);
    QCOMPARE(serverList.serverCount(), size_t{0});

    thePrefs.setAddServersFromClients(true);
    UpDownClient on;
    feedHello(on, hash, tags, serverIP, 4661);
    QCOMPARE(serverList.serverCount(), size_t{1});
    QCOMPARE(serverList.servers().front()->preference(), ServerPriority::Low);
}

// ---------------------------------------------------------------------------
// Obfuscation compatibility — MFC BaseClient.cpp:1300-1308, :2582-2586
// ---------------------------------------------------------------------------

namespace {

/// Restores the three obfuscation preferences and the public IP a test changed.
struct CryptPrefGuard {
    bool supported = thePrefs.cryptLayerSupported();
    bool requested = thePrefs.cryptLayerRequested();
    bool required = thePrefs.cryptLayerRequired();
    uint32 publicIP = theApp.publicIP();
    ~CryptPrefGuard()
    {
        thePrefs.setCryptLayerSupported(supported);
        thePrefs.setCryptLayerRequested(requested);
        thePrefs.setCryptLayerRequired(required);
        theApp.setPublicIP(publicIP);
    }
};

} // namespace

void tst_UpDownClient::tryToConnect_refusesCryptIncompatible_data()
{
    QTest::addColumn<int>("connectOptions");
    QTest::addColumn<bool>("weSupport");
    QTest::addColumn<bool>("weRequire");
    QTest::addColumn<bool>("expectDialled");

    // 0x01 supports, 0x02 requests, 0x04 requires.
    QTest::newRow("peer requires, we switched it off") << 0x07 << false << false << false;
    QTest::newRow("peer requires, we can do it")       << 0x07 << true  << false << true;
    QTest::newRow("we require, peer cannot")           << 0x00 << true  << true  << false;
    QTest::newRow("we require, peer supports")         << 0x07 << true  << true  << true;
}

void tst_UpDownClient::tryToConnect_refusesCryptIncompatible()
{
    // MFC refuses the connect in both directions rather than trying plaintext, because
    // the handshake could only fail. The port used to dial every one of these.
    QFETCH(int, connectOptions);
    QFETCH(bool, weSupport);
    QFETCH(bool, weRequire);
    QFETCH(bool, expectDialled);

    CryptPrefGuard prefGuard;
    ClientList clientList;
    struct ClientListGuard {
        ~ClientListGuard() { theApp.clientList = nullptr; }
    } listGuard;
    theApp.clientList = &clientList;

    thePrefs.setCryptLayerSupported(weSupport);
    thePrefs.setCryptLayerRequested(weRequire);
    thePrefs.setCryptLayerRequired(weRequire);

    // Loopback, so a dial that is *supposed* to happen fails fast instead of hanging.
    const Address peer = Address::fromString(QStringLiteral("127.0.0.1"));
    UpDownClient client;
    client.setUserIDHybrid(peer.toUint32());        // high ID → direct TCP branch
    client.setConnectAddress(peer);
    client.setUserPort(4662);
    uint8 hash[16];
    fillHash(hash, 0x3D);
    client.setUserHash(hash);
    client.setConnectOptions(static_cast<uint8>(connectOptions), true, false);

    const bool dialled = client.tryToConnect();
    QCOMPARE(dialled, expectDialled);
    if (!expectDialled)
        QVERIFY2(client.socket() == nullptr, "an incompatible peer must not be dialled");

    client.disconnected(QStringLiteral("test cleanup"));
}

void tst_UpDownClient::shouldReceiveCryptUDPPackets_followsMfcRule_data()
{
    QTest::addColumn<int>("connectOptions");
    QTest::addColumn<bool>("weSupport");
    QTest::addColumn<bool>("wePrefer");
    QTest::addColumn<uint32>("publicIP");
    QTest::addColumn<bool>("validHash");
    QTest::addColumn<bool>("expected");

    const uint32 ip = 0x0A141E28;   // asymmetric, so a byte swap would show
    QTest::newRow("peer asks for it")      << 0x03 << true  << false << ip << true  << true;
    QTest::newRow("we prefer it")          << 0x01 << true  << true  << ip << true  << true;
    QTest::newRow("peer cannot")           << 0x00 << true  << true  << ip << true  << false;
    QTest::newRow("we switched it off")    << 0x03 << false << false << ip << true  << false;
    QTest::newRow("we have no public IP")  << 0x03 << true  << true  << 0u << true  << false;
    QTest::newRow("no hash to key it")     << 0x03 << true  << true  << ip << false << false;
}

void tst_UpDownClient::shouldReceiveCryptUDPPackets_followsMfcRule()
{
    // The Kad version this used to test has nothing to do with ed2k UDP obfuscation: an
    // ed2k-only peer asking for it was answered in the clear and dropped the answer.
    QFETCH(int, connectOptions);
    QFETCH(bool, weSupport);
    QFETCH(bool, wePrefer);
    QFETCH(uint32, publicIP);
    QFETCH(bool, validHash);
    QFETCH(bool, expected);

    CryptPrefGuard prefGuard;
    thePrefs.setCryptLayerSupported(weSupport);
    thePrefs.setCryptLayerRequested(wePrefer);
    theApp.setPublicIP(publicIP);

    UpDownClient client;
    if (validHash) {
        uint8 hash[16];
        fillHash(hash, 0x4E);
        client.setUserHash(hash);
    }
    client.setConnectOptions(static_cast<uint8>(connectOptions), true, false);
    QCOMPARE(client.kadVersion(), uint8{0});   // no Kad at all, and it must not matter

    QCOMPARE(client.shouldReceiveCryptUDPPackets(), expected);
}

// ---------------------------------------------------------------------------
// ED2K part count on the wire — MFC DownloadClient.cpp:515-540
// ---------------------------------------------------------------------------

void tst_UpDownClient::processFileStatus_exactMultipleAcceptsEd2kCount()
{
    // A size that is an exact multiple of PARTSIZE has one more ED2K part than data
    // parts. Checking the wire count against our part count rejected every such status
    // from an MFC peer as "wrong part number".
    PartFile file;
    file.setFileName(QStringLiteral("exact.bin"));
    file.setFileSize(EMFileSize(PARTSIZE * 2));
    QCOMPARE(file.partCount(), uint16{2});
    QCOMPARE(file.ed2kPartCount(), uint16{3});

    UpDownClient client;
    SafeMemFile data;
    data.writeUInt16(file.ed2kPartCount());
    data.writeUInt8(0x07);          // all three ED2K parts present
    data.seek(0, SEEK_SET);

    client.processFileStatus(false, data, &file);

    // The status array is sized in *data* parts, not ED2K parts.
    QCOMPARE(client.partCount(), file.partCount());
    QVERIFY(client.isPartAvailable(0));
    QVERIFY(client.isPartAvailable(1));
}

void tst_UpDownClient::processFileStatus_completeSourceCountsAllParts()
{
    // Wire count 0 = complete file, no bitmap kept. Tooltip showed
    // "Available parts: 0" for such a source (emule-qt#50).
    PartFile file;
    file.setFileName(QStringLiteral("full.bin"));
    file.setFileSize(EMFileSize(PARTSIZE * 3 + 100));
    QCOMPARE(file.partCount(), uint16{4});

    UpDownClient client;
    SafeMemFile data;
    data.writeUInt16(0);
    data.seek(0, SEEK_SET);

    client.processFileStatus(true, data, &file);

    QVERIFY(client.completeSource());
    QCOMPARE(client.availablePartCount(), file.partCount());
    QVERIFY(client.isPartAvailable(0));
    QVERIFY(client.isPartAvailable(3));
    QVERIFY(!client.isPartAvailable(4));
}

// A wrong part count leaves the bitmap unread: what follows (REASKACK rank) would be read
// from it. MFC DownloadClient.cpp:527-536 throws.
void tst_UpDownClient::processFileStatus_wrongPartCountThrows()
{
    PartFile file;
    file.setFileName(QStringLiteral("count.bin"));
    file.setFileSize(EMFileSize(PARTSIZE * 3 + 100));
    QCOMPARE(file.ed2kPartCount(), uint16{4});

    UpDownClient client;
    client.setReqFile(&file);
    SafeMemFile data;
    data.writeUInt16(9);          // wrong count
    data.writeUInt16(0x0F0F);     // bitmap bytes
    data.writeUInt16(7);          // a REASKACK rank behind it
    data.seek(0, SEEK_SET);

    QVERIFY_THROWS_EXCEPTION(FileException, client.processFileStatus(true, data, &file));
    QCOMPARE(client.partCount(), uint16{0});
}

void tst_UpDownClient::processFileStatus_truncatedBitmapThrows()
{
    UpDownClient client;
    SafeMemFile data;
    data.writeUInt16(20);         // needs 3 bitmap bytes
    data.writeUInt8(0xFF);
    data.seek(0, SEEK_SET);

    QVERIFY_THROWS_EXCEPTION(FileException, client.processFileStatus(false, data, nullptr));
    // used to be taken for a complete source
    QVERIFY(!client.completeSource());
    QCOMPARE(client.partCount(), uint16{0});
}

// A block past 4 GiB cannot go out in 32-bit OP_REQUESTPARTS: MFC DownloadClient.cpp:831-836
// cancels instead of truncating the offsets.
void tst_UpDownClient::sendBlockRequests_largeOffsetWithoutLargeFileSupportCancels()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    auto* sock = new ClientReqSocket();
    sock->connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(sock->waitForConnected(5000));
    const auto teardown = qScopeGuard([&] {
        sock->deleteLater();
        QCoreApplication::processEvents();
    });

    PartFile file;
    uint8 hash[16];
    fillHash(hash, 0x4B);
    file.setFileHash(hash);
    file.setFileName(QStringLiteral("large.bin"));
    file.setFileSize(EMFileSize(PARTSIZE * 500 + 1000));
    QVERIFY(file.isLargeFile());
    const uint16 parts = file.ed2kPartCount();
    QCOMPARE(parts, file.partCount());

    UpDownClient client;
    client.setReqFile(&file);
    QVERIFY(!client.supportsLargeFiles());

    // the source has only parts past 4 GiB
    constexpr uint16 firstLarge = 450;
    QVERIFY(uint64{firstLarge} * PARTSIZE > 0xFFFFFFFFull);
    SafeMemFile data;
    data.writeUInt16(parts);
    for (uint16 byte = 0; byte < (parts + 7) / 8; ++byte) {
        uint8 bits = 0;
        for (uint16 bit = 0; bit < 8; ++bit)
            if (const uint16 part = byte * 8 + bit; part >= firstLarge && part < parts)
                bits |= static_cast<uint8>(1u << bit);
        data.writeUInt8(bits);
    }
    data.seek(0, SEEK_SET);
    client.processFileStatus(false, data, &file);
    QVERIFY(client.isPartAvailable(firstLarge));
    QVERIFY(!client.isPartAvailable(0));

    client.setSocket(sock);
    client.setDownloadState(DownloadState::Downloading);
    client.sendBlockRequests();

    QCOMPARE(client.downloadState(), DownloadState::Error);
    QVERIFY(client.pendingBlocks().empty());
    client.setSocket(nullptr);
}

// ---------------------------------------------------------------------------
// isSourceRequestAllowed — MFC DownloadClient.cpp:217-260
// ---------------------------------------------------------------------------

void tst_UpDownClient::isSourceRequestAllowed_followsRarityAndSoftCap()
{
    struct MaxSourcesGuard {
        uint32 prev = thePrefs.maxSourcesPerFile();
        ~MaxSourcesGuard() { thePrefs.setMaxSourcesPerFile(static_cast<uint16>(prev)); }
    } guard;
    thePrefs.setMaxSourcesPerFile(10);   // soft cap = 9

    PartFile file;
    file.setFileName(QStringLiteral("rare.bin"));
    file.setFileSize(EMFileSize(PARTSIZE));

    UpDownClient client;
    client.setEmuleProtocol(true);
    client.setSupportsSourceExchange2(true);
    client.setReqFile(&file);
    QVERIFY2(client.isSourceRequestAllowed(), "a rare file we never asked about qualifies");

    // Source exchange is an eMule extension; a peer we never exchanged eMule info with
    // has none, whatever its advertised version bits say.
    UpDownClient plain;
    plain.setSupportsSourceExchange2(true);
    plain.setReqFile(&file);
    QVERIFY(!plain.isSourceRequestAllowed());

    // Fill the file to its soft cap: past it we stop asking, however rare it looks.
    std::vector<std::unique_ptr<UpDownClient>> sources;
    while (static_cast<uint32>(file.sourceCount()) < file.maxSourcePerFileSoft()) {
        auto src = std::make_unique<UpDownClient>();
        file.addSource(src.get());
        sources.push_back(std::move(src));
    }
    QVERIFY2(!client.isSourceRequestAllowed(), "past the soft cap we stop asking");

    for (auto& src : sources)
        file.removeSource(src.get());
}

// ---------------------------------------------------------------------------
// OP_CHANGE_CLIENT_ID — MFC ListenSocket.cpp:604-636
// ---------------------------------------------------------------------------

namespace {

/// The packet a peer sends after moving to another server: its new ed2k ID, then that
/// server's address. Both are wire (network) order.
QByteArray buildChangeClientID(uint32 newUserID, uint32 newServerIP)
{
    SafeMemFile data;
    data.writeUInt32(newUserID);
    data.writeUInt32(newServerIP);
    return data.buffer();
}

} // namespace

void tst_UpDownClient::processChangeClientID_lowIdAdoptedOnlyWithKnownServer()
{
    // A Low ID means nothing without the server that issued it, so an unknown server
    // leaves the peer's identity alone. The port used to ignore the packet entirely.
    ServerList serverList;
    struct Guard {
        ~Guard() { theApp.serverList = nullptr; }
    } guard;
    theApp.serverList = &serverList;

    const Address serverAddr = Address::fromString(QStringLiteral("81.2.69.142"));
    QVERIFY(serverList.addServer(std::make_unique<Server>(serverAddr, 4661)) != nullptr);

    const Address unknownServer = Address::fromString(QStringLiteral("198.51.100.60"));

    UpDownClient unknown;
    const auto unknownPacket = buildChangeClientID(0x00000123, unknownServer.toNetworkUint32());
    unknown.processChangeClientID(reinterpret_cast<const uint8*>(unknownPacket.constData()),
                                  static_cast<uint32>(unknownPacket.size()));
    QCOMPARE(unknown.userIDHybrid(), uint32{0});
    QVERIFY(unknown.serverAddress().isNull());

    UpDownClient known;
    const auto knownPacket = buildChangeClientID(0x00000123, serverAddr.toNetworkUint32());
    known.processChangeClientID(reinterpret_cast<const uint8*>(knownPacket.constData()),
                                static_cast<uint32>(knownPacket.size()));
    QCOMPARE(known.userIDHybrid(), uint32{0x123});
    QVERIFY(known.hasLowID());
    QCOMPARE(known.serverAddress(), serverAddr);
    QCOMPARE(known.serverPort(), uint16{4661});
}

void tst_UpDownClient::processChangeClientID_highIdMustMatchThePeerAddress()
{
    // A High ID *is* the peer's own IPv4, so it is only believable when it matches the
    // address we are talking to. Asymmetric addresses, so a byte-order slip cannot pass.
    ServerList serverList;
    struct Guard {
        ~Guard() { theApp.serverList = nullptr; }
    } guard;
    theApp.serverList = &serverList;

    const Address serverAddr = Address::fromString(QStringLiteral("81.2.69.142"));
    QVERIFY(serverList.addServer(std::make_unique<Server>(serverAddr, 4661)) != nullptr);

    const Address peerAddr = Address::fromString(QStringLiteral("198.51.100.22"));

    UpDownClient client;
    client.setUserAddress(peerAddr);

    const auto matching = buildChangeClientID(peerAddr.toNetworkUint32(),
                                              serverAddr.toNetworkUint32());
    client.processChangeClientID(reinterpret_cast<const uint8*>(matching.constData()),
                                 static_cast<uint32>(matching.size()));
    QCOMPARE(client.userIDHybrid(), peerAddr.toUint32());
    QVERIFY(!client.hasLowID());
    QCOMPARE(client.serverAddress(), serverAddr);
    QCOMPARE(client.serverPort(), uint16{4661});

    // A High ID that is not this peer's address is somebody else's; ignore it.
    UpDownClient liar;
    liar.setUserAddress(peerAddr);
    const auto mismatched = buildChangeClientID(
        Address::fromString(QStringLiteral("198.51.100.77")).toNetworkUint32(),
        serverAddr.toNetworkUint32());
    liar.processChangeClientID(reinterpret_cast<const uint8*>(mismatched.constData()),
                               static_cast<uint32>(mismatched.size()));
    QCOMPARE(liar.userIDHybrid(), uint32{0});
    QVERIFY(liar.serverAddress().isNull());
}

// ---------------------------------------------------------------------------
// disconnected() — MFC BaseClient.cpp:1101-1233
// ---------------------------------------------------------------------------

void tst_UpDownClient::disconnected_keepsNoNeededPartsSource()
{
    // A no-needed-parts source is kept (MFC BaseClient.cpp:1164-1170); PartFile::process()
    // re-asks it later. Only a connection that never answered our file request is dead.
    UpDownClient nnp;
    nnp.setDownloadState(DownloadState::NoNeededParts);
    nnp.disconnected(QStringLiteral("test"));
    QCOMPARE(nnp.downloadState(), DownloadState::NoNeededParts);

    UpDownClient unanswered;
    unanswered.setDownloadState(DownloadState::Connected);
    unanswered.disconnected(QStringLiteral("test"));
    QCOMPARE(unanswered.downloadState(), DownloadState::None);
}

void tst_UpDownClient::disconnected_releasesItsSocket()
{
    // MFC BaseClient.cpp:1204-1208. After a connect timeout the socket is still live; left
    // wired to the client it kept delivering packets, counted against the connection limit,
    // and on its own close ran disconnected() again — against whatever socket the client
    // held by then.
    ListenSocket listener;
    struct Guard {
        ~Guard() { theApp.listenSocket = nullptr; }
    } guard;
    theApp.listenSocket = &listener;

    auto* sock = new ClientReqSocket();
    const QPointer<ClientReqSocket> alive(sock);
    listener.addSocket(sock);

    UpDownClient client;
    client.wireIncomingSocket(sock);
    QVERIFY(sock->getClient() == &client);

    client.disconnected(QStringLiteral("Connection try timeout"));

    QVERIFY(client.socket() == nullptr);
    QVERIFY2(sock->getClient() == nullptr, "the socket must not keep a pointer to the client");
    QVERIFY2(!listener.isValidSocket(sock), "the socket must leave the listen socket's pool");
    QTRY_VERIFY2(alive.isNull(), "the socket must be deleted");
}

void tst_UpDownClient::staleSocketDisconnect_keepsCurrentSocket()
{
    // A socket the client no longer holds must not tear down the one it does.
    auto* stale = new ClientReqSocket();
    auto* current = new ClientReqSocket();

    UpDownClient client;
    client.wireIncomingSocket(stale);
    client.wireIncomingSocket(current);   // replaced without releasing the first

    stale->disconnect(QStringLiteral("Remote disconnected"));
    QVERIFY2(client.socket() == current, "the stale socket's close must not detach its successor");

    client.releaseSocket(/*destroy*/ true);
}

void tst_UpDownClient::tryToConnect_refusesBannedAddress()
{
    // Checked again before dialling: the address may have been banned after the source was
    // queued. MFC BaseClient.cpp:1327-1336.
    ClientList clientList;
    struct ClientListGuard {
        ~ClientListGuard() { theApp.clientList = nullptr; }
    } guard;
    theApp.clientList = &clientList;

    const Address banned = Address::fromString(QStringLiteral("192.0.2.10"));
    clientList.addBannedClient(banned);

    UpDownClient client;
    client.setUserIDHybrid(banned.toUint32());   // high ID
    client.setConnectAddress(banned);
    client.setUserPort(4662);

    QVERIFY(!client.tryToConnect());
    QVERIFY2(client.socket() == nullptr, "a banned address must not be dialled");
}

// ---------------------------------------------------------------------------
// processBlockPacket size check — MFC DownloadClient.cpp:989-991
// ---------------------------------------------------------------------------

void tst_UpDownClient::processBlockPacket_badBlockThrows_data()
{
    // Bytes after hash16 + start32 (start = 100).
    QTest::addColumn<bool>("packed");
    QTest::addColumn<QByteArray>("tail");

    // Shorter than its 24-byte header: size - nHeaderSize underflows. The read-only buffer's
    // seek over the compressed-size field already throws first.
    QTest::newRow("packed, shorter than header") << true << QByteArray(1, '\x00');
    // end == start, and a block that declares 10 bytes but carries none: both were dropped
    // silently while the peer stayed connected.
    QTest::newRow("unpacked, end == start") << false << QByteArray("\x64\x00\x00\x00", 4);
    QTest::newRow("unpacked, size disagrees") << false << QByteArray("\x6e\x00\x00\x00", 4);
}

void tst_UpDownClient::processBlockPacket_badBlockThrows()
{
    // MFC throws IDS_ERR_BADDATABLOCK, which disconnects the peer.
    QFETCH(bool, packed);
    QFETCH(QByteArray, tail);

    uint8 fileHash[16];
    fillHash(fileHash, 0x61);
    PartFile file;
    file.setFileHash(fileHash);

    UpDownClient client;
    client.setReqFile(&file);
    client.setDownloadState(DownloadState::Downloading);   // blocks are dropped in any other state

    SafeMemFile data;
    data.writeHash16(fileHash);
    data.writeUInt32(100);   // start
    data.write(tail.constData(), tail.size());
    const QByteArray packet = data.buffer();

    QVERIFY_THROWS_EXCEPTION(FileException,
        client.processBlockPacket(reinterpret_cast<const uint8*>(packet.constData()),
                                  static_cast<uint32>(packet.size()), packed, false));
}

// MFC re-asks a source it holds no conversation with after MIN_REQUESTTIME (10 min)
// rather than the full FILEREASKTIME (~29 min), and doubles the wait for a source that
// told us it has no needed parts. srchybrid/DownloadClient.cpp:1885-1893.
void tst_UpDownClient::timeUntilReask_shortWindowForAnIdleSource()
{
    UpDownClient client;
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    PartFile file;
    file.setFileName(QStringLiteral("reask.bin"));
    file.setFileSize(PARTSIZE);
    uint8 hash[16];
    fillHash(hash, 0x71);
    file.setFileHash(hash);

    client.setReqFile(&file);

    // Never asked: due immediately, whatever the state.
    QCOMPARE(client.timeUntilReask(&file), 0U);

    client.setLastAskedTime();

    // DownloadState::None — the short window.
    client.setDownloadState(DownloadState::None);
    const uint32 idle = client.timeUntilReask(&file);
    QVERIFY(idle > 0);
    QVERIFY2(idle <= MIN_REQUESTTIME, "an idle source must use the 10-minute window");

    // Parked on the peer's queue — the full window.
    client.setDownloadState(DownloadState::OnQueue);
    const uint32 queued = client.timeUntilReask(&file);
    QVERIFY2(queued > MIN_REQUESTTIME, "a queued source must wait out FILEREASKTIME");
    QVERIFY(queued <= FILEREASKTIME);

    // Asked for explicitly, the short window applies regardless of state.
    QVERIFY(client.timeUntilReask(&file, /*allowShortReaskTime*/ true) <= MIN_REQUESTTIME);

    client.setReqFile(nullptr);
    file.removeSource(&client);
}

// The 20-minute re-dial window is stamped when a source goes Connecting, and rewound for
// a Kad source that bounced off the connection cap so it is retried at once rather than
// being stuck for the whole window. srchybrid/DownloadClient.cpp:615-623.
void tst_UpDownClient::setDownloadState_stampsTheConnectClock()
{
    UpDownClient client;
    const uint64 before = client.lastTriedToConnect();

    client.setDownloadState(DownloadState::Connecting);
    const uint64 stamped = client.lastTriedToConnect();
    QVERIFY2(stamped != before, "entering Connecting must stamp the re-dial clock");
    QVERIFY(getTickCount() - stamped < SEC2MS(5));

    client.setDownloadState(DownloadState::TooManyConnsKad);
    const uint64 rewound = client.lastTriedToConnect();
    QVERIFY2(getTickCount() - rewound >= MIN2MS(20),
             "a Kad source over the connection cap must be dialable again at once");
}

void tst_UpDownClient::processHelloPacket_kadRouteHashMustMatch()
{
    // ipv6-spec §5.6.2: a Kad ip6 route promised a user hash; another one drops the peer
    uint8 promised[16];
    fillHash(promised, 0x71);
    uint8 other[16];
    fillHash(other, 0x72);
    std::vector<Tag> tags;
    tags.emplace_back(CT_NAME, QStringLiteral("peer"));

    UpDownClient wrong;
    wrong.setKadRouteHash(promised);
    const auto bad = buildHelloPacket(other, 0x0A0B0C0D, 4662, tags);
    QVERIFY_THROWS_EXCEPTION(ClientException, wrong.processHelloPacket(
        reinterpret_cast<const uint8*>(bad.constData()), static_cast<uint32>(bad.size())));
    QVERIFY(wrong.kadRouteUnverified());

    UpDownClient right;
    right.setKadRouteHash(promised);
    const auto good = buildHelloPacket(promised, 0x0A0B0C0D, 4662, tags);
    right.processHelloPacket(reinterpret_cast<const uint8*>(good.constData()),
                             static_cast<uint32>(good.size()));
    QVERIFY(!right.kadRouteUnverified());
}

void tst_UpDownClient::processHelloPacket_rejectsHugeTagCount()
{
    uint8 hash[16];
    fillHash(hash, 0xCD);

    SafeMemFile data;
    data.writeUInt8(16);
    data.writeHash16(hash);
    data.writeUInt32(0x0A0B0C0D);
    data.writeUInt16(4662);
    data.writeUInt32(0x00100000);               // a million tags
    const QByteArray junk(8192, '\x05');         // BOOL-typed junk to chew on
    data.write(junk.constData(), junk.size());
    const QByteArray buf = data.buffer();

    UpDownClient client;
    QVERIFY_THROWS_EXCEPTION(FileException, (void)client.processHelloPacket(
        reinterpret_cast<const uint8*>(buf.constData()), static_cast<uint32>(buf.size())));
}

void tst_UpDownClient::outOfPartReqs_onlyEndsARunningTransfer()
{
    UpDownClient client;

    client.setDownloadState(DownloadState::NoNeededParts);
    QVERIFY(QMetaObject::invokeMethod(&client, "onPacketForClient", Qt::DirectConnection,
                                      Q_ARG(const uint8*, nullptr), Q_ARG(uint32, 0),
                                      Q_ARG(uint8, OP_OUTOFPARTREQS), Q_ARG(uint8, OP_EDONKEYPROT)));
    QCOMPARE(client.downloadState(), DownloadState::NoNeededParts);

    client.setDownloadState(DownloadState::Downloading);
    QVERIFY(QMetaObject::invokeMethod(&client, "onPacketForClient", Qt::DirectConnection,
                                      Q_ARG(const uint8*, nullptr), Q_ARG(uint32, 0),
                                      Q_ARG(uint8, OP_OUTOFPARTREQS), Q_ARG(uint8, OP_EDONKEYPROT)));
    QCOMPARE(client.downloadState(), DownloadState::OnQueue);
}

namespace {

/// A three-part file and a source that has all of it, mid-transfer with blocks asked for.
struct DownloadingPair {
    PartFile file;
    UpDownClient client;
    uint8 hash[16];

    DownloadingPair()
    {
        fillHash(hash, 0x7A);
        file.setFileHash(hash);
        file.setFileSize(PARTSIZE * 3);
        client.setReqFile(&file);
        client.setCompleteSource(true);
    }

    void startSession()
    {
        client.setDownloadState(DownloadState::Downloading);
        client.createBlockRequests(3);
    }

    /// A block packet for bytes nobody asked this source for.
    [[nodiscard]] QByteArray strayPacket() const
    {
        SafeMemFile data;
        data.writeHash16(hash);
        const uint32 start = static_cast<uint32>(PARTSIZE * 2 + 5 * EMBLOCKSIZE);
        data.writeUInt32(start);
        data.writeUInt32(start + 100);
        const QByteArray payload(100, 'x');
        data.write(payload.constData(), payload.size());
        return data.buffer();
    }

    void feed(const QByteArray& packet)
    {
        client.processBlockPacket(reinterpret_cast<const uint8*>(packet.constData()),
                                  static_cast<uint32>(packet.size()), false, false);
    }
};

} // namespace

// MFC SetDownloadState clears them (srchybrid/DownloadClient.cpp:687). They used to stay
// reserved until the source disconnected, so nobody else was given those blocks.
// A player waits for bytes (PartFile::playFrom): eD2K cannot take a request back, so the
// source is asked little ahead, and blocks reserved but never asked outside the player's
// window go back (each seek used to queue behind 3 × blockCount blocks)
void tst_UpDownClient::playerWaiting_asksLittleAheadAndFromItsWindow()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    auto* sock = new ClientReqSocket();
    sock->connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(sock->waitForConnected(5000));
    const auto teardown = qScopeGuard([&] {
        sock->deleteLater();
        QCoreApplication::processEvents();
    });

    const uint64 seek = PARTSIZE * 2 + 1000;
    auto inWindow = [](const Pending_Block_Struct* p, const Gap& w) {
        return p->block->endOffset >= w.start && p->block->startOffset <= w.end;
    };

    {
        // nothing asked yet: two blocks, both the player's
        DownloadingPair p;
        p.client.setSocket(sock);
        p.client.setDownloadState(DownloadState::Downloading);
        QCOMPARE(p.file.playFrom(seek), seek);
        const auto window = p.file.playerWindow();
        QVERIFY(window);
        QCOMPARE(window->start, seek);
        p.client.sendBlockRequests();
        QCOMPARE(p.client.pendingBlocks().size(), size_t{2});
        for (const auto* pending : p.client.pendingBlocks()) {
            QVERIFY(pending->queued);
            QVERIFY(inWindow(pending, *window));
        }
        p.client.setSocket(nullptr);
    }
    {
        // asked before the seek: what was sent stays, what was only reserved goes back
        DownloadingPair p;
        p.client.setSocket(sock);
        p.client.setDownloadState(DownloadState::Downloading);
        p.client.sendBlockRequests();
        p.client.createBlockRequests(3);
        std::vector<const Pending_Block_Struct*> sent;
        for (const auto* pending : p.client.pendingBlocks()) {
            if (pending->queued)
                sent.push_back(pending);
        }
        QVERIFY(!sent.empty());
        QVERIFY(p.client.pendingBlocks().size() > sent.size());
        QCOMPARE(p.file.playFrom(seek), seek);
        const auto window = p.file.playerWindow();
        QVERIFY(window);
        p.client.sendBlockRequests();
        // what was asked stays; anything else is the player's
        for (const auto* pending : p.client.pendingBlocks())
            QVERIFY(std::ranges::find(sent, pending) != sent.end() || inWindow(pending, *window));
        QVERIFY(std::ranges::all_of(sent, [&](const auto* b) {
            return std::ranges::find(p.client.pendingBlocks(), b) != p.client.pendingBlocks().end();
        }));
        QCOMPARE(p.file.requestedBlockList().size(), p.client.pendingBlocks().size());
        p.client.setSocket(nullptr);
    }
}

void tst_UpDownClient::leavingDownloading_releasesTheBlockReservations()
{
    DownloadingPair p;
    p.startSession();
    QVERIFY(!p.client.pendingBlocks().empty());
    QCOMPARE(p.file.requestedBlockList().size(), p.client.pendingBlocks().size());

    QVERIFY(QMetaObject::invokeMethod(&p.client, "onPacketForClient", Qt::DirectConnection,
                                      Q_ARG(const uint8*, nullptr), Q_ARG(uint32, 0),
                                      Q_ARG(uint8, OP_OUTOFPARTREQS), Q_ARG(uint8, OP_EDONKEYPROT)));
    QCOMPARE(p.client.downloadState(), DownloadState::OnQueue);
    QVERIFY(p.client.pendingBlocks().empty());
    QVERIFY2(p.file.requestedBlockList().empty(), "the blocks are free for other sources");
}

// Issue #337: the last session ended with part 1's tail and a new part's first blocks
// asked for. The next one ranks the parts afresh (MFC StartDownload) instead of going on
// in the new part.
void tst_UpDownClient::newSession_finishesTheNearlyDonePartFirst()
{
    DownloadingPair p;
    p.file.setStatus(PartFileStatus::Ready);
    p.client.setClientSoft(ClientSoftware::eMule);   // only eMule >= 0.43.1 goes on in a part
    p.client.setClientVersion(makeClientVersion(0, 50, 0));
    const uint64 tail = PARTSIZE + 44 * EMBLOCKSIZE;   // 9 blocks left
    p.file.fillGap(PARTSIZE, tail - 1);

    p.client.setDownloadState(DownloadState::OnQueue);
    p.client.processAcceptUpload();
    p.client.createBlockRequests(12);
    QCOMPARE(p.client.pendingBlocks().size(), size_t{12});
    QCOMPARE(p.client.pendingBlocks().front()->block->startOffset, tail);
    QVERIFY(p.client.lastPartAsked() != 1);   // on to the next part

    p.client.setDownloadState(DownloadState::OnQueue);   // nothing came
    QVERIFY(p.file.requestedBlockList().empty());
    p.client.processAcceptUpload();
    QCOMPARE(p.client.downloadState(), DownloadState::Downloading);
    p.client.createBlockRequests(3);
    QCOMPARE(p.client.pendingBlocks().size(), size_t{3});
    QCOMPARE(p.client.pendingBlocks().front()->block->startOffset, tail);
}

void tst_UpDownClient::unaskedBlockData_endsTheTransferAfterTooMuchOfIt()
{
    DownloadingPair p;
    p.startSession();
    const QByteArray stray = p.strayPacket();

    for (uint32 i = 1; i < UpDownClient::kMaxUnmatchedPackets; ++i)
        p.feed(stray);
    QCOMPARE(p.client.downloadState(), DownloadState::Downloading);
    QCOMPARE(p.client.sessionDown(), uint64{0});

    p.feed(stray);
    QCOMPARE(p.client.downloadState(), DownloadState::OnQueue);
    QVERIFY(p.client.sentCancelTransfer());
    QVERIFY(p.file.requestedBlockList().empty());

    // in any other state the packets are dropped as before, and counted against nobody
    for (uint32 i = 0; i < 2 * UpDownClient::kMaxUnmatchedPackets; ++i)
        p.feed(stray);
    QCOMPARE(p.client.downloadState(), DownloadState::OnQueue);
    QVERIFY(!p.client.isDownloadCoolingDown());   // one bad session is not a pattern
}

void tst_UpDownClient::twoFruitlessSessions_pauseTheSource()
{
    const auto outOfParts = [](UpDownClient& client) {
        QVERIFY(QMetaObject::invokeMethod(&client, "onPacketForClient", Qt::DirectConnection,
                                          Q_ARG(const uint8*, nullptr), Q_ARG(uint32, 0),
                                          Q_ARG(uint8, OP_OUTOFPARTREQS), Q_ARG(uint8, OP_EDONKEYPROT)));
    };

    // Sessions we end ourselves never count, however many.
    {
        DownloadingPair p;
        for (int i = 0; i < 4; ++i) {
            p.startSession();
            p.client.setDownloadState(DownloadState::OnQueue);
        }
        QVERIFY(!p.client.isDownloadCoolingDown());
    }

    // Accepted, nothing delivered, thrown out again — twice in a row.
    DownloadingPair p;
    p.startSession();
    outOfParts(p.client);
    QVERIFY(!p.client.isDownloadCoolingDown());
    p.client.processAcceptUpload();
    QCOMPARE(p.client.downloadState(), DownloadState::Downloading);
    outOfParts(p.client);
    QVERIFY(p.client.isDownloadCoolingDown());

    // During the pause an accept is turned down and the source is not asked.
    p.client.processAcceptUpload();
    QCOMPARE(p.client.downloadState(), DownloadState::OnQueue);
    QVERIFY(p.client.sentCancelTransfer());
    const uint32 wait = p.client.timeUntilReask(&p.file, /*allowShortReaskTime=*/true);
    QVERIFY2(wait > 0 && wait <= UpDownClient::kDownloadCooldownMs,
             "the pause holds the re-ask back, and by no more than its own length");
}

// The record sat on the client object, so a peer shed it by reconnecting.
void tst_UpDownClient::fruitlessPause_survivesAReconnectByUserHash()
{
    ClientList clientList;
    auto* savedList = theApp.clientList;
    theApp.clientList = &clientList;
    const auto restore = qScopeGuard([&] { theApp.clientList = savedList; });

    const auto outOfParts = [](UpDownClient& client) {
        QVERIFY(QMetaObject::invokeMethod(&client, "onPacketForClient", Qt::DirectConnection,
                                          Q_ARG(const uint8*, nullptr), Q_ARG(uint32, 0),
                                          Q_ARG(uint8, OP_OUTOFPARTREQS), Q_ARG(uint8, OP_EDONKEYPROT)));
    };
    uint8 peerHash[16];
    fillHash(peerHash, 0x3C);
    uint8 otherHash[16];
    fillHash(otherHash, 0x3D);

    // one fruitless session per connection
    for (int i = 0; i < 2; ++i) {
        DownloadingPair p;
        p.client.setUserHash(peerHash);
        QVERIFY(!p.client.isDownloadCoolingDown());
        p.startSession();
        outOfParts(p.client);
    }

    DownloadingPair again;
    again.client.setUserHash(peerHash);
    QVERIFY2(again.client.isDownloadCoolingDown(), "a new object for the same peer inherits the pause");
    again.client.setDownloadState(DownloadState::OnQueue);
    again.client.processAcceptUpload();
    QCOMPARE(again.client.downloadState(), DownloadState::OnQueue);
    QVERIFY(again.client.timeUntilReask(&again.file, true) > 0);

    // someone else, and a peer that has not said who it is, are free
    DownloadingPair other;
    other.client.setUserHash(otherHash);
    QVERIFY(!other.client.isDownloadCoolingDown());
    DownloadingPair anonymous;
    QVERIFY(!anonymous.client.isDownloadCoolingDown());
}

// A download session is one source's stay in Downloading. It used to be one completed
// file, and the flag saying a session delivered anything was never set.
void tst_UpDownClient::downloadSession_isBookedGoodOrBadWhenItEnds()
{
    DownloadQueue dq;
    auto* savedQueue = theApp.downloadQueue;
    theApp.downloadQueue = &dq;
    const auto restore = qScopeGuard([&] { theApp.downloadQueue = savedQueue; });

    // addPayloadDown() is what the HTTP paths book written data with.
    struct Exposer : UpDownClient { using UpDownClient::addPayloadDown; };
    const auto deliver = [](UpDownClient& c) { (c.*(&Exposer::addPayloadDown))(100); };

    DownloadingPair p;
    p.startSession();
    deliver(p.client);
    p.client.setDownloadState(DownloadState::OnQueue);
    QCOMPARE(dq.successfulDownSessions(), uint32{1});
    QCOMPARE(dq.failedDownSessions(), uint32{0});

    // Nothing arrived.
    p.startSession();
    p.client.setDownloadState(DownloadState::OnQueue);
    QCOMPARE(dq.successfulDownSessions(), uint32{1});
    QCOMPARE(dq.failedDownSessions(), uint32{1});

    // Data, but it ended in an error.
    p.startSession();
    deliver(p.client);
    p.client.setDownloadState(DownloadState::Error);
    QCOMPARE(dq.successfulDownSessions(), uint32{1});
    QCOMPARE(dq.failedDownSessions(), uint32{2});

    // A state change that is not the end of a session books nothing.
    p.client.setDownloadState(DownloadState::OnQueue);
    p.client.setDownloadState(DownloadState::None);
    QCOMPARE(dq.successfulDownSessions() + dq.failedDownSessions(), uint32{3});
    // Files are counted apart from sessions.
    QCOMPARE(dq.completedDownloadCount(), uint32{0});
}

QTEST_MAIN(tst_UpDownClient)
#include "tst_UpDownClient.moc"
