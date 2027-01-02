# emulecore — Core static library

TEMPLATE = lib
CONFIG  += staticlib c++2b
TARGET   = emulecore

QT += core network multimedia httpserver concurrent protobuf sql
QT -= gui

DEFINES += QT_NO_CAST_FROM_ASCII
# QUIC NAT-T: ngtcp2 + ngtcp2_crypto_ossl, OpenSSL >= 3.5
DEFINES += EMULE_HAVE_QUIC_NATT=1
# BitTorrent: always on, as CMake EMULE_BITTORRENT
DEFINES += EMULE_HAVE_BITTORRENT=1
# ed3k (packmule): the port mapping of its UDP port (CoreSession), as daemon.pro
exists($$PWD/../../libs/packmule/Cargo.toml): DEFINES += EMULE_HAVE_ED3K=1

INCLUDEPATH += \
    $$PWD

# OpenSSL & zlib
unix {
    LIBS += -lngtcp2_crypto_ossl -lngtcp2 -lssl -lcrypto -lz
}
win32 {
    DEFINES += NOMINMAX WIN32_LEAN_AND_MEAN

    OPENSSL_DIR = $$(OPENSSL_DIR)
    isEmpty(OPENSSL_DIR): OPENSSL_DIR = "C:/Program Files/OpenSSL-Win64"

    ZLIB_DIR = $$(ZLIB_DIR)
    isEmpty(ZLIB_DIR): ZLIB_DIR = "C:/Program Files/zlib"

    INCLUDEPATH += "$$OPENSSL_DIR/include" "$$ZLIB_DIR/include"
    LIBS += -L"$$OPENSSL_DIR/lib" -lngtcp2_crypto_ossl -lngtcp2 -lssl -lcrypto -L"$$ZLIB_DIR/lib" -lzlib
}

# Third-party: miniupnpc, yaml-cpp, libarchive, libmaxminddb
# Prefer pkg-config when available; fall back to system paths.
unix:!macx {
    CONFIG += link_pkgconfig
    PKGCONFIG += miniupnpc yaml-cpp libarchive libmaxminddb
}
macx {
    # Homebrew / system-installed
    LIBS += -lminiupnpc -lyaml-cpp -larchive -lmaxminddb
}
win32 {
    MINIUPNPC_DIR = $$(MINIUPNPC_DIR)
    isEmpty(MINIUPNPC_DIR): MINIUPNPC_DIR = "C:/Program Files/miniupnpc"

    YAMLCPP_DIR = $$(YAMLCPP_DIR)
    isEmpty(YAMLCPP_DIR): YAMLCPP_DIR = "C:/Program Files/yaml-cpp"

    LIBARCHIVE_DIR = $$(LIBARCHIVE_DIR)
    isEmpty(LIBARCHIVE_DIR): LIBARCHIVE_DIR = "C:/Program Files/libarchive"

    INCLUDEPATH += "$$MINIUPNPC_DIR/include" "$$YAMLCPP_DIR/include" "$$LIBARCHIVE_DIR/include"
    LIBS += \
        -L"$$MINIUPNPC_DIR/lib" -lminiupnpc \
        -L"$$YAMLCPP_DIR/lib" -lyaml-cpp \
        -L"$$LIBARCHIVE_DIR/lib" -larchive \
        -lmaxminddb
}

# macOS frameworks
macx {
    LIBS += -framework IOKit -framework CoreFoundation -framework CoreServices
}

SOURCES += \
    app/AppConfig.cpp \
    app/ConfigBackup.cpp \
    app/VersionManifest.cpp \
    app/InstallerCopy.cpp \
    app/TranslationRouter.cpp \
    app/AppContext.cpp \
    app/CoreSession.cpp \
    archive/ArchiveReader.cpp \
    archive/ArchiveListing.cpp \
    archive/ArchiveScan.cpp \
    archive/SevenZipScan.cpp \
    archive/ArchiveContentsHook.cpp \
    archive/ExternalUnpacker.cpp \
    archive/ArchiveVolumeWriter.cpp \
    archive/ArchiveRecovery.cpp \
    archive/ArchiveUnpack.cpp \
    chat/IrcClient.cpp \
    client/ClientCredits.cpp \
    client/ClientList.cpp \
    client/CorruptionBlackBox.cpp \
    client/DeadSourceList.cpp \
    client/DownloadClient.cpp \
    client/UpDownClient.cpp \
    client/UploadClient.cpp \
    client/URLClient.cpp \
    crypto/AICHData.cpp \
    crypto/AICHHashSet.cpp \
    crypto/AICHHashTree.cpp \
    crypto/AICHSyncThread.cpp \
    crypto/FileIdentifier.cpp \
    crypto/MD4Hash.cpp \
    crypto/AesCbc.cpp \
    crypto/SecretCompare.cpp \
    crypto/SelfSignedCert.cpp \
    crypto/MD5Hash.cpp \
    crypto/SHAHash.cpp \
    files/AbstractFile.cpp \
    files/CollectionFile.cpp \
    files/KnownFile.cpp \
    files/DownloadHistory.cpp \
    files/KnownFileList.cpp \
    files/PartFile.cpp \
    files/PartFileConvert.cpp \
    files/PartFileSizeLookup.cpp \
    files/SourceAvailability.cpp \
    files/AvailabilityLookup.cpp \
    transfer/PowerShare.cpp \
    search/ServerHashSearch.cpp \
    files/PartFileWriteThread.cpp \
    files/MacDirWatcher.cpp \
    files/PublishKeywordList.cpp \
    files/ShareableFile.cpp \
    files/ShareDiskWorker.cpp \
    files/SharedFileList.cpp \
    files/SharedFileUpgrade.cpp \
    files/SourceSaver.cpp \
    files/StatisticFile.cpp \
    friends/Friend.cpp \
    friends/FriendList.cpp \
    ipfilter/IPFilter.cpp \
    ipfilter/BtIpFilterUpdater.cpp \
    ipfilter/IpFilterUpdater.cpp \
    geo/GeoIpUpdater.cpp \
    geo/HostCountryResolver.cpp \
    geo/IP2Country.cpp \
    kademlia/Kademlia.cpp \
    kademlia/KadNetworkWatch.cpp \
    kademlia/KadContact.cpp \
    kademlia/KadEntry.cpp \
    kademlia/KadFirewallTester.cpp \
    kademlia/KadIndexed.cpp \
    kademlia/KadIO.cpp \
    kademlia/KadLog.cpp \
    kademlia/KadLookupHistory.cpp \
    kademlia/KadMiscUtils.cpp \
    kademlia/KadPacketTracking.cpp \
    kademlia/KadOutboundGuard.cpp \
    kademlia/KadPrefs.cpp \
    kademlia/KadRoutingBin.cpp \
    kademlia/KadRoutingZone.cpp \
    kademlia/KadSearch.cpp \
    kademlia/KadPointerRoute.cpp \
    kademlia/KadSearchManager.cpp \
    kademlia/KadUDPListener.cpp \
    kademlia/KadUInt128.cpp \
    media/FfmpegLog.cpp \
    media/FrameGrabThread.cpp \
    media/ContainerSniffer.cpp \
    media/Mp4Moov.cpp \
    media/MediaContainers.cpp \
    media/MediaFilter.cpp \
    media/MediaInfo.cpp \
    media/PreviewApps.cpp \
    media/PreviewThread.cpp \
    net/BindAddress.cpp \
    net/OwnAddress.cpp \
    net/I2pRouter.cpp \
    net/I2pdInstaller.cpp \
    net/ClientReqSocket.cpp \
    net/ClientUDPSocket.cpp \
    net/EMSocket.cpp \
    net/ProxySettings.cpp \
    net/RouterLocator.cpp \
    net/EncryptedDatagramSocket.cpp \
    net/EncryptedStreamSocket.cpp \
    net/HttpClientReqSocket.cpp \
    httpcache/HttpCacheClient.cpp \
    httpcache/HttpCacheManager.cpp \
    httpcache/HttpCacheOffer.cpp \
    httpcache/HttpCachePublisher.cpp \
    httpcache/HttpCacheServerProbe.cpp \
    net/ConnectionChecker.cpp \
    net/HttpFileDownload.cpp \
    net/ScheduledUpdater.cpp \
    net/HttpStreamDownload.cpp \

    net/MetaFileCache.cpp \
    net/PortTestApi.cpp \
    net/PortTestGate.cpp \
    net/LastCommonRouteFinder.cpp \
    net/ListenSocket.cpp \
    net/Packet.cpp \
    net/PeerVetting.cpp \
    net/Pinger.cpp \
    net/ServerSocket.cpp \
    net/SmtpClient.cpp \
    net/PinnedRelay.cpp \
    net/TlsRelay.cpp \
    net/UDPSocket.cpp \
    net/quic/QuicNatConnection.cpp \
    net/quic/QuicNatEndpoint.cpp \
    net/quic/QuicTls.cpp \
    prefs/IndexerConfig.cpp \
    prefs/DownloadCategory.cpp \
    prefs/IndexerFeed.cpp \
    prefs/Preferences.cpp \
    protocol/ED2KLink.cpp \
    protocol/Tag.cpp \
    search/GlobalSearchScheduler.cpp \
    search/SearchExpr.cpp \
    search/SearchExprParser.cpp \
    search/SearchFile.cpp \
    enodemeta/GrpcWeb.cpp \
    enodemeta/MetaAccountStore.cpp \
    enodemeta/MetaApiClient.cpp \
    enodemeta/MetaHash.cpp \
    enodemeta/MetaIdentity.cpp \
    enodemeta/WebLinks.cpp \
    search/SearchList.cpp \
    search/SearchParams.cpp \
    search/SearchStarter.cpp \
    server/DeadServers.cpp \
    server/Server.cpp \
    server/ServerConnect.cpp \
    server/ServerList.cpp \
    stats/Statistics.cpp \
    stats/StatsHistory.cpp \
    stats/SaveFolderSpace.cpp \
    stats/StatsSnapshot.cpp \
    transfer/BandwidthSplit.cpp \
    transfer/QueuePositions.cpp \
    transfer/DownloadQueue.cpp \
    transfer/ImportParts.cpp \
    transfer/Scheduler.cpp \
    transfer/UploadBandwidthThrottler.cpp \
    transfer/UploadDiskIOThread.cpp \
    transfer/UploadQueue.cpp \
    transfer/UploadQueueStore.cpp \
    upnp/UPnPManager.cpp \
    utils/BlockRuns.cpp \
    utils/DebugUtils.cpp \
    utils/AtomicFile.cpp \
    utils/CoreConnectScript.cpp \
    utils/OwnerOnly.cpp \
    utils/SystemMemory.cpp \
    utils/BackgroundFileWriter.cpp \
    utils/BlockFileWriter.cpp \
    utils/DiskLoadLimiter.cpp \
    utils/CompletionCommand.cpp \
    utils/HashReads.cpp \
    utils/ReadOnceHint.cpp \
    utils/StallWatchdog.cpp \
    utils/BuildId.cpp \
    utils/FileDate.cpp \
    utils/Log.cpp \
    utils/MassRename.cpp \
    utils/OtherFunctions.cpp \
    utils/SidecarProcess.cpp \
    utils/FileRelocate.cpp \
    utils/FolderList.cpp \
    utils/CandidateName.cpp \
    utils/SearchMerge.cpp \
    utils/RoomIdentity.cpp \
    utils/SmileyCodes.cpp \
    utils/LocalCaptchaOcr.cpp \
    utils/FileTypeNames.cpp \
    utils/OpenLocalPath.cpp \
    utils/PathUtils.cpp \
    utils/PerfLog.cpp \
    utils/SafeFile.cpp \
    utils/SettingsUtils.cpp \
    utils/StringUtils.cpp \
    webserver/WebServer.cpp \
    app/CoreInfo.cpp \
    app/CoreOps.cpp \
    prefs/PreferenceSchema.cpp \
    webserver/ApiEventHub.cpp \
    webserver/ApiRegistry.cpp \
    webserver/OpenApiWriter.cpp \
    webserver/WebServerApi.cpp \
    webserver/WebServerMcp.cpp \
    webserver/WebServerTorrents.cpp \
    webserver/WebServerBridge.cpp \
    webserver/WebServerUi.cpp \
    webserver/WebServerEd3k.cpp \
    webserver/WebServerIndexer.cpp \
    webserver/WebServerMedia.cpp \
    webserver/WebServerArr.cpp \
    webserver/ArrCompat.cpp \
    webserver/ArrSearchBridge.cpp \
    webserver/ArrWanted.cpp \
    webserver/StreamTokenStore.cpp \
    webserver/WebSessionManager.cpp \
    webserver/WebTemplateEngine.cpp

HEADERS += \
    app/AppConfig.h \
    app/ConfigBackup.h \
    app/VersionManifest.h \
    app/InstallerCopy.h \
    app/TranslationRouter.h \
    app/AppContext.h \
    app/CoreSession.h \
    archive/ArchiveReader.h \
    archive/ArchiveListing.h \
    archive/ArchiveScan.h \
    archive/SevenZipScan.h \
    archive/ArchiveContentsHook.h \
    archive/ExternalUnpacker.h \
    archive/ArchiveVolumeWriter.h \
    archive/ArchiveRecovery.h \
    archive/ArchiveUnpack.h \
    chat/IrcClient.h \
    chat/IrcMessage.h \
    client/ClientCredits.h \
    client/ClientList.h \
    client/ClientStateDefs.h \
    client/ClientStructs.h \
    client/CorruptionBlackBox.h \
    client/DeadSourceList.h \
    client/UpDownClient.h \
    client/URLClient.h \
    crypto/AICHData.h \
    crypto/AICHHashSet.h \
    crypto/AICHHashTree.h \
    crypto/AICHSyncThread.h \
    crypto/FileIdentifier.h \
    crypto/MD4Hash.h \
    crypto/AesCbc.h \
    crypto/SecretCompare.h \
    crypto/SelfSignedCert.h \
    crypto/MD5Hash.h \
    crypto/SHAHash.h \
    files/AbstractFile.h \
    files/CollectionFile.h \
    files/KnownFile.h \
    files/DownloadHistory.h \
    files/KnownFileList.h \
    files/HashProgress.h \
    files/SideHasher.h \
    files/PartFile.h \
    files/PartFileConvert.h \
    files/PartFileSizeLookup.h \
    files/MacDirWatcher.h \
    files/PathId.h \
    files/SourceAvailability.h \
    files/AvailabilityLookup.h \
    transfer/PowerShare.h \
    search/ServerHashSearch.h \
    transfer/PowerShareMode.h \
    files/PartFileWriteThread.h \
    files/PublishKeywordList.h \
    files/ShareableFile.h \
    files/ShareDiskWorker.h \
    files/SharedFileList.h \
    files/SharedFileUpgrade.h \
    files/SourceSaver.h \
    files/StatisticFile.h \
    friends/Friend.h \
    friends/FriendConnectProgress.h \
    friends/FriendList.h \
    ipfilter/IPFilter.h \
    ipfilter/BtIpFilterUpdater.h \
    ipfilter/IpFilterUpdater.h \
    geo/GeoIpUpdater.h \
    geo/HostCountryResolver.h \
    geo/IP2Country.h \
    kademlia/Kademlia.h \
    kademlia/KadNetworkWatch.h \
    kademlia/KadClientSearcher.h \
    kademlia/KadContact.h \
    kademlia/KadEntry.h \
    kademlia/KadError.h \
    kademlia/KadFirewallTester.h \
    kademlia/KadIO.h \
    kademlia/KadIndexed.h \
    kademlia/KadLog.h \
    kademlia/KadLookupHistory.h \
    kademlia/KadMiscUtils.h \
    kademlia/KadPacketTracking.h \
    kademlia/KadOutboundGuard.h \
    kademlia/KadPrefs.h \
    kademlia/KadRoutingBin.h \
    kademlia/KadRoutingZone.h \
    kademlia/KadSearch.h \
    kademlia/KadSearchDefs.h \
    kademlia/KadPointerRoute.h \
    kademlia/KadSearchManager.h \
    kademlia/KadTypes.h \
    kademlia/KadUDPKey.h \
    kademlia/KadUDPListener.h \
    kademlia/KadUInt128.h \
    media/FfmpegLog.h \
    media/FrameGrabThread.h \
    media/ContainerSniffer.h \
    media/Mp4Moov.h \
    media/MediaFilter.h \
    media/MediaInfo.h \
    media/PreviewApps.h \
    media/PreviewThread.h \
    net/BindAddress.h \
    net/OwnAddress.h \
    net/I2pRouter.h \
    net/I2pdInstaller.h \
    net/I2pdRelease.h \
    net/ClientReqSocket.h \
    net/ClientUDPSocket.h \
    net/EMSocket.h \
    net/ProxySettings.h \
    net/RouterLocator.h \
    net/EncryptedDatagramSocket.h \
    net/EncryptedStreamSocket.h \
    net/HttpClientReqSocket.h \
    httpcache/HttpCacheClient.h \
    httpcache/HttpCacheManager.h \
    httpcache/HttpCacheOffer.h \
    httpcache/HttpCachePublisher.h \
    httpcache/HttpCacheServerProbe.h \
    httpcache/HttpCacheTypes.h \
    net/HttpDefaults.h \
    net/ConnectionChecker.h \
    net/HttpFileDownload.h \
    net/HttpValidators.h \
    net/ScheduledUpdater.h \
    net/HttpStreamDownload.h \
    net/MetaFileCache.h \
    net/PortTestApi.h \
    net/PortTestGate.h \
    net/LastCommonRouteFinder.h \
    net/ListenSocket.h \
    net/Packet.h \
    net/PeerVetting.h \
    net/Pinger.h \
    net/ServerSocket.h \
    net/SmtpClient.h \
    net/PinnedRelay.h \
    net/TlsRelay.h \
    net/ThrottledSocket.h \
    net/UDPSocket.h \
    net/StreamTransport.h \
    net/quic/QuicNatConnection.h \
    net/quic/QuicNatEndpoint.h \
    net/quic/QuicNatIo.h \
    net/quic/QuicNatProtocol.h \
    net/quic/QuicTls.h \
    prefs/DownloadCategory.h \
    prefs/CategoryView.h \
    prefs/IndexerConfig.h \
    prefs/ArrInstance.h \
    prefs/IndexerFeed.h \
    prefs/Preferences.h \
    prefs/SpeedRules.h \
    prefs/UsenetSubjectPattern.h \
    protocol/ED2KLink.h \
    protocol/Tag.h \
    search/GlobalSearchScheduler.h \
    search/SearchExpr.h \
    search/SearchExprParser.h \
    search/SearchFile.h \
    enodemeta/GrpcWeb.h \
    enodemeta/MetaAccountStore.h \
    enodemeta/MetaApiClient.h \
    enodemeta/MetaHash.h \
    enodemeta/MetaIdentity.h \
    enodemeta/WebLinks.h \
    enodemeta/LinkContainer.h \
    search/SearchList.h \
    search/SearchParams.h \
    search/SearchStarter.h \
    server/DeadServers.h \
    server/Server.h \
    server/ServerConnect.h \
    server/ServerList.h \
    stats/NetworkCounters.h \
    stats/Statistics.h \
    stats/StatsHistory.h \
    stats/SaveFolderSpace.h \
    stats/StatsSnapshot.h \
    transfer/BandwidthSplit.h \
    transfer/EndgameTrim.h \
    transfer/QueuePositions.h \
    transfer/DownloadQueue.h \
    transfer/ImportParts.h \
    transfer/Scheduler.h \
    transfer/UploadBandwidthThrottler.h \
    transfer/UploadDiskIOThread.h \
    transfer/UploadQueue.h \
    transfer/UploadQueueStore.h \
    upnp/UPnPManager.h \
    utils/ByteOrder.h \
    utils/ContainerUtils.h \
    utils/CorroborationTally.h \
    utils/BlockRuns.h \
    utils/DebugUtils.h \
    utils/AtomicFile.h \
    utils/MediaSniff.h \
    utils/CoreConnectScript.h \
    utils/OwnerOnly.h \
    utils/HeapEstimate.h \
    utils/SystemMemory.h \
    utils/BackgroundFileWriter.h \
    utils/BlockFileWriter.h \
    utils/CounterRate.h \
    utils/DiskLoadLimiter.h \
    utils/CompletionCommand.h \
    utils/HashReads.h \
    utils/ReadOnceHint.h \
    utils/StallWatchdog.h \
    utils/BuildId.h \
    utils/FileDate.h \
    utils/Exceptions.h \
    utils/Log.h \
    utils/MapKey.h \
    utils/MassRename.h \
    utils/OtherFunctions.h \
    utils/SidecarProcess.h \
    utils/FileRelocate.h \
    utils/LateRemovals.h \
    utils/YamlFile.h \
    utils/CreditsText.h \
    utils/HosterLinkPrivacy.h \
    utils/FolderList.h \
    utils/CandidateName.h \
    utils/SearchMerge.h \
    utils/RoomIdentity.h \
    utils/SmileyCodes.h \
    utils/LocalCaptchaOcr.h \
    utils/FileTypeNames.h \
    utils/Base32.h \
    utils/OfficialRooms.h \
    utils/OpenLocalPath.h \
    utils/PathUtils.h \
    utils/SafeRemove.h \
    utils/FileTypeFilter.h \
    utils/PerfLog.h \
    utils/PlatformUtils.h \
    utils/SafeFile.h \
    utils/SettingsUtils.h \
    utils/StringUtils.h \
    utils/DateTimeText.h \
    utils/UsenetDisplay.h \
    utils/ThreadUtils.h \
    utils/RowSerial.h \
    utils/TimeUtils.h \
    utils/Types.h \
    utils/WinCompat.h \
    webserver/JsonSerializers.h \
    app/CoreInfo.h \
    app/CoreOps.h \
    prefs/PreferenceSchema.h \
    webserver/ApiBackend.h \
    webserver/ApiRegistry.h \
    webserver/ApiRowFilter.h \
    webserver/ApiTypes.h \
    webserver/OpenApiWriter.h \
    webserver/ApiEventHub.h \
    webserver/HosterWebBackend.h \
    webserver/Ed3kWebBackend.h \
    webserver/IndexerWebBackend.h \
    webserver/ArrCompat.h \
    webserver/ArrSearchBridge.h \
    webserver/ArrWanted.h \
    webserver/FormParts.h \
    webserver/ApiOpBuilder.h \
    webserver/MetaGrabWebBackend.h \
    webserver/TorrentWebBackend.h \
    webserver/UsenetWebBackend.h \
    webserver/WebTemplateStrings.h \
    webserver/WebServer.h \
    webserver/StreamTokenStore.h \
    webserver/WebSessionManager.h \
    webserver/WebTemplateEngine.h

# eNode Meta API messages, generated from the shared enodemeta .proto (see
# src/core/CMakeLists.txt). The protos import "enode/meta/v1/x.proto", so they are
# flattened into the build dir with that prefix dropped, then run through protoc
# with Qt's qtprotobufgen plugin. Needs protoc on PATH and the Qt Protobuf module.
ENODEMETA_PROTO_SRC = $$PWD/../../external/enodemeta/proto/enode/meta/v1
ENODEMETA_PROTO_OUT = $$OUT_PWD/enodemeta_proto
QTPROTOBUFGEN = $$[QT_HOST_LIBEXECS]/qtprotobufgen
win32: QTPROTOBUFGEN = $${QTPROTOBUFGEN}.exe
mkpath($$ENODEMETA_PROTO_OUT)
for(proto, $$list(meta api)) {
    PROTO_TEXT = $$cat($$ENODEMETA_PROTO_SRC/$${proto}.proto, blob)
    PROTO_TEXT = $$replace(PROTO_TEXT, "enode/meta/v1/", "")
    write_file($$ENODEMETA_PROTO_OUT/$${proto}.proto, PROTO_TEXT)
}
!system(protoc --plugin=protoc-gen-qtprotobufgen=$$shell_quote($$QTPROTOBUFGEN) \
        --qtprotobufgen_out=$$shell_quote($$ENODEMETA_PROTO_OUT) \
        -I$$shell_quote($$ENODEMETA_PROTO_OUT) meta.proto api.proto): \
    error("protoc failed generating the eNode Meta API messages")
# ToDo: runs at qmake time only — re-run qmake after the enodemeta submodule moves
INCLUDEPATH += $$ENODEMETA_PROTO_OUT
SOURCES += \
    $$ENODEMETA_PROTO_OUT/meta.qpb.cpp \
    $$ENODEMETA_PROTO_OUT/api.qpb.cpp \
    $$ENODEMETA_PROTO_OUT/meta_qtprotoreg.cpp \
    $$ENODEMETA_PROTO_OUT/api_qtprotoreg.cpp
HEADERS += \
    $$ENODEMETA_PROTO_OUT/meta.qpb.h \
    $$ENODEMETA_PROTO_OUT/api.qpb.h
