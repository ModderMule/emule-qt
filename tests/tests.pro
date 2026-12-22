# eMuleQt tests — Single test executable with all test cases

TEMPLATE = app
CONFIG  += console testcase c++2b
TARGET   = emuleqt_tests

QT += core network multimedia httpserver testlib protobuf sql
QT -= gui

INCLUDEPATH += \
    $$PWD/../src/core \
    $$PWD/../src/ipc \
    $$OUT_PWD/../src/core/enodemeta_proto \
    $$PWD

LIBS += \
    -L$$OUT_PWD/../src/core -lemulecore \
    -L$$OUT_PWD/../src/ipc  -lemuleipc

# QUIC NAT-T: ngtcp2 + ngtcp2_crypto_ossl, OpenSSL >= 3.5
DEFINES += EMULE_HAVE_QUIC_NATT=1

# Third-party libraries
unix {
    LIBS += -lngtcp2_crypto_ossl -lngtcp2 -lssl -lcrypto -lz -lminiupnpc -lyaml-cpp -larchive
}
macx {
    LIBS += -framework IOKit -framework CoreFoundation -framework CoreServices
}
win32 {
    DEFINES += NOMINMAX WIN32_LEAN_AND_MEAN

    OPENSSL_DIR = $$(OPENSSL_DIR)
    isEmpty(OPENSSL_DIR): OPENSSL_DIR = "C:/Program Files/OpenSSL-Win64"

    ZLIB_DIR = $$(ZLIB_DIR)
    isEmpty(ZLIB_DIR): ZLIB_DIR = "C:/Program Files/zlib"

    MINIUPNPC_DIR = $$(MINIUPNPC_DIR)
    isEmpty(MINIUPNPC_DIR): MINIUPNPC_DIR = "C:/Program Files/miniupnpc"

    YAMLCPP_DIR = $$(YAMLCPP_DIR)
    isEmpty(YAMLCPP_DIR): YAMLCPP_DIR = "C:/Program Files/yaml-cpp"

    LIBARCHIVE_DIR = $$(LIBARCHIVE_DIR)
    isEmpty(LIBARCHIVE_DIR): LIBARCHIVE_DIR = "C:/Program Files/libarchive"

    INCLUDEPATH += \
        "$$OPENSSL_DIR/include" "$$ZLIB_DIR/include" \
        "$$MINIUPNPC_DIR/include" "$$YAMLCPP_DIR/include" "$$LIBARCHIVE_DIR/include"

    LIBS += \
        -L"$$OPENSSL_DIR/lib" -lngtcp2_crypto_ossl -lngtcp2 -lssl -lcrypto \
        -L"$$ZLIB_DIR/lib" -lzlib \
        -L"$$MINIUPNPC_DIR/lib" -lminiupnpc \
        -L"$$YAMLCPP_DIR/lib" -lyaml-cpp \
        -L"$$LIBARCHIVE_DIR/lib" -larchive \
        -lws2_32 -liphlpapi
}

# Test data paths
DEFINES += \
    EMULE_TEST_DATA_DIR=\\\"$$PWD/data/\\\" \
    EMULE_PROJECT_DATA_DIR=\\\"$$PWD/../data/\\\" \
    ENODEMETA_TESTDATA=\\\"$$PWD/../external/enodemeta/testdata\\\"

HEADERS += \
    FakeHttpServer.h \
    TestHelpers.h

SOURCES += \
    tst_AbstractFile.cpp \
    tst_AICHHashSet.cpp \
    tst_AICHHashTree.cpp \
    tst_ArchiveReader.cpp \
    tst_ArchiveRecovery.cpp \
    tst_ArchiveUnpack.cpp \
    tst_AtomicOps.cpp \
    tst_ClientCredits.cpp \
    tst_ClientList.cpp \
    tst_ClientStateDefs.cpp \
    tst_ClientUDPSocket.cpp \
    tst_CollectionFile.cpp \
    tst_CorruptionBlackBox.cpp \
    tst_DeadSourceList.cpp \
    tst_DownloadQueue.cpp \
    tst_NatRendezvous.cpp \
    tst_NatRendezvousPaths.cpp \
    tst_QuicNatProtocol.cpp \
    tst_QuicNatTransport.cpp \
    tst_ED2KLink.cpp \
    tst_EMSocket.cpp \
    tst_EncryptedDatagram.cpp \
    tst_FileDownloadLive.cpp \
    tst_FileIdentifier.cpp \
    tst_FrameGrabThread.cpp \
    tst_Friend.cpp \
    tst_FriendList.cpp \
    tst_FriendConnect.cpp \
    tst_HttpClientReqSocket.cpp \
    tst_HttpFileDownload.cpp \
    tst_MetaFileCache.cpp \
    tst_ImportParts.cpp \
    tst_IPFilter.cpp \
    tst_IPFilterMatch.cpp \
    tst_IpFilterUpdater.cpp \
    tst_IpcConnection.cpp \
    tst_IpcMessage.cpp \
    tst_IpcProtocol.cpp \
    tst_IpcStream.cpp \
    tst_ArchiveListing.cpp \
    tst_ArchiveListingBridge.cpp \
    tst_ArchivePreviewLoader.cpp \
    tst_IpcTls.cpp \
    tst_IrcClient.cpp \
    tst_IrcProtocol.cpp \
    tst_Kademlia.cpp \
    tst_KadEntry.cpp \
    tst_KadFirewallTester.cpp \
    tst_KadIndexed.cpp \
    tst_KadIO.cpp \
    tst_KadLookupHistory.cpp \
    tst_KadMiscUtils.cpp \
    tst_KadNodeCensus.cpp \
    tst_KadNetworkWatch.cpp \
    tst_ConnectionChecker.cpp \
    tst_KadNodesData.cpp \
    tst_KadPacketTracking.cpp \
    tst_KadPrefs.cpp \
    tst_KadRoutingBin.cpp \
    tst_KadRoutingZone.cpp \
    tst_KadSearch.cpp \
    tst_KadSearchManager.cpp \
    tst_KadUDPListener.cpp \
    tst_KadUInt128.cpp \
    tst_KnownFile.cpp \
    tst_KnownFileList.cpp \
    tst_LastCommonRouteFinder.cpp \
    tst_ListenSocket.cpp \
    tst_Log.cpp \
    tst_BlockFileWriter.cpp \
    tst_HashReads.cpp \
    tst_MD4.cpp \
    tst_MD5.cpp \
    tst_MediaInfo.cpp \
    tst_MassRename.cpp \
    tst_MassRenameDialog.cpp \
    tst_OtherFunctions.cpp \
    tst_Packet.cpp \
    tst_PartFile.cpp \
    tst_PartFileConvert.cpp \
    tst_PartFileData.cpp \
    tst_PartFileSharing.cpp \
    tst_PartFileWriteThread.cpp \
    tst_PathUtils.cpp \
    tst_Pinger.cpp \
    tst_PreviewApps.cpp \
    tst_PreviewThread.cpp \
    tst_SafeFile.cpp \
    tst_Scheduler.cpp \
    tst_SearchExpr.cpp \
    tst_SearchExprParser.cpp \
    tst_FakeFileDetector.cpp \
    tst_SearchFile.cpp \
    tst_EnodeMeta.cpp \
    tst_SearchList.cpp \
    tst_SearchParams.cpp \
    tst_Server.cpp \
    tst_ServerDownloadLive.cpp \
    tst_ServerList.cpp \
    tst_ServerMetData.cpp \
    tst_ServerSocket.cpp \
    tst_SHA.cpp \
    tst_SharedFileData.cpp \
    tst_SharedFileList.cpp \
    tst_SizeContradiction.cpp \
    tst_Smoke.cpp \
    tst_StatisticFile.cpp \
    tst_CardinalitySketch.cpp \
    tst_Statistics.cpp \
    tst_StatisticsReset.cpp \
    tst_StringConversion.cpp \
    tst_Tags.cpp \
    tst_TcpConnect.cpp \
    tst_TimeUtils.cpp \
    tst_TypeDefs.cpp \
    tst_UDPSocket.cpp \
    tst_UpDownClient.cpp \
    tst_UploadBandwidthThrottler.cpp \
    tst_UploadDiskIOThread.cpp \
    tst_UploadQueue.cpp \
    tst_UPnPManager.cpp \
    tst_AesCbc.cpp \
    tst_SecretCompare.cpp \
    tst_HttpCacheOffer.cpp \
    tst_HttpCacheCorruptBan.cpp \
    tst_HttpCacheRelay.cpp \
    tst_HttpCacheResume.cpp \
    tst_HttpCachePublish.cpp \
    tst_HttpCacheMultiPeer.cpp \
    tst_HttpCacheConfigLink.cpp \
    tst_URLClient.cpp \
    tst_WebServer.cpp
