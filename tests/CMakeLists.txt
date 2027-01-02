# ---------------------------------------------------------------------------
# eMule Qt — Unit Test Infrastructure
#
# Uses Qt 6 Test framework (QTest).
# Each tst_*.cpp file becomes a standalone test executable registered
# with CTest so that `ctest` or `cmake --build . --target test` runs them.
#
# See: https://doc.qt.io/qt-6/qtest-overview.html
# ---------------------------------------------------------------------------

find_package(Qt6 REQUIRED COMPONENTS Test)

option(EMULE_TEST_PDB "MSVC Debug: write a PDB for each test exe (slow, ~1 GB each)" OFF)

# EMULE_HAVE_BITTORRENT: inherited from the top-level EMULE_BITTORRENT switch

# All tests are independent executables — safe to run in parallel:
#   ctest --parallel    (or set CTEST_PARALLEL_LEVEL env var)

# ---------------------------------------------------------------------------
# Shared test helpers (fixtures, mock factories, temp dir utilities)
# ---------------------------------------------------------------------------
add_library(emule_test_helpers INTERFACE)
add_library(eMule::TestHelpers ALIAS emule_test_helpers)

target_include_directories(emule_test_helpers INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(emule_test_helpers INTERFACE
    Qt6::Test
    eMule::Core
    eMule::CommonSettings
)

# Test data directory — available to test code via EMULE_TEST_DATA_DIR define
# Project data directory — available via EMULE_PROJECT_DATA_DIR (server.met, nodes.dat)
target_compile_definitions(emule_test_helpers INTERFACE
    "EMULE_TEST_DATA_DIR=${CMAKE_CURRENT_SOURCE_DIR}/data"
    "EMULE_PROJECT_DATA_DIR=${CMAKE_SOURCE_DIR}/data"
)

# ---------------------------------------------------------------------------
# Helper function: add a Qt Test executable
#
# Usage:
#   emule_add_test(tst_MD4)
#
# This expects a file named tst_MD4.cpp in the current source directory,
# creates an executable tst_MD4, links it, and registers it with CTest.
# ---------------------------------------------------------------------------
function(emule_add_test TEST_NAME)
    set(options "")
    set(oneValueArgs FOLDER)
    set(multiValueArgs SOURCES LIBRARIES)
    cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    # Default source file: <TEST_NAME>.cpp
    if(NOT ARG_SOURCES)
        set(ARG_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/${TEST_NAME}.cpp")
    endif()

    # Daemon/GUI sources: link the emuledaemon/emulegui lib instead of compiling
    # a private copy per test. Lists stay as docs of what a test exercises.
    foreach(_lib emuledaemon emulegui)
        get_target_property(_lib_sources ${_lib} SOURCES)
        set(_kept "")
        set(_uses_lib FALSE)
        foreach(_src IN LISTS ARG_SOURCES)
            if(_src IN_LIST _lib_sources)
                set(_uses_lib TRUE)
            else()
                list(APPEND _kept "${_src}")
            endif()
        endforeach()
        if(_uses_lib)
            set(ARG_SOURCES ${_kept})
            list(APPEND ARG_LIBRARIES ${_lib})
        endif()
    endforeach()

    qt_add_executable(${TEST_NAME} ${ARG_SOURCES})

    target_link_libraries(${TEST_NAME} PRIVATE
        eMule::TestHelpers
        ${ARG_LIBRARIES}
    )

    # MSVC Debug: a full PDB per test is ~1 GB and makes the link ~5x slower
    # (372s vs 70s for tst_Ed3kHide). 300+ tests -> disk-bound, idle CPU.
    # Turn EMULE_TEST_PDB on to get symbols when debugging a test.
    if(MSVC AND NOT EMULE_TEST_PDB)
        target_link_options(${TEST_NAME} PRIVATE
            "$<$<CONFIG:Debug>:/DEBUG:NONE>" "$<$<CONFIG:Debug>:/INCREMENTAL:NO>")
    endif()

    add_test(NAME ${TEST_NAME} COMMAND ${TEST_NAME})

    # Ensure Qt platform plugin is found during CTest runs
    set_tests_properties(${TEST_NAME} PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    )

    if(ARG_FOLDER)
        set_target_properties(${TEST_NAME} PROPERTIES FOLDER "Tests/${ARG_FOLDER}")
    else()
        set_target_properties(${TEST_NAME} PROPERTIES FOLDER "Tests")
    endif()
endfunction()

# ---------------------------------------------------------------------------
# Register test suites — uncomment as tests are implemented
# ---------------------------------------------------------------------------

# Module 29: Smoke test to verify test infrastructure works
emule_add_test(tst_Smoke)

# Module 29a: Platform abstraction
emule_add_test(tst_TypeDefs         FOLDER "Platform")
emule_add_test(tst_StringConversion FOLDER "Platform")
emule_add_test(tst_PathUtils        FOLDER "Platform")
emule_add_test(tst_TimeUtils        FOLDER "Platform")
emule_add_test(tst_AtomicOps        FOLDER "Platform")

# Module 29b: Core utility functions
emule_add_test(tst_OtherFunctions  FOLDER "Utils")
emule_add_test(tst_StallWatchdog   FOLDER "Utils")
emule_add_test(tst_MassRename      FOLDER "Utils")
emule_add_test(tst_SimilarNames    FOLDER "Files")
# Own comment + rating, one file or a batch (#123, IPC SetFileComment)
emule_add_test(tst_FileComments    FOLDER "Files")
emule_add_test(tst_SafeFile        FOLDER "Utils")
emule_add_test(tst_ConfigBackup    FOLDER "Utils")
emule_add_test(tst_Log             FOLDER "Utils")
emule_add_test(tst_BlockFileWriter FOLDER "Utils")
emule_add_test(tst_HashReads       FOLDER "Utils")
emule_add_test(tst_CorroborationTally FOLDER "Utils")

# Module 29c: Cryptography
emule_add_test(tst_AesCbc           FOLDER "Crypto")
emule_add_test(tst_SecretCompare    FOLDER "Crypto")
emule_add_test(tst_MD4              FOLDER "Crypto")
emule_add_test(tst_MD5              FOLDER "Crypto")
emule_add_test(tst_SHA              FOLDER "Crypto")
emule_add_test(tst_AICHHashTree     FOLDER "Crypto")
emule_add_test(tst_AICHHashSet      FOLDER "Crypto")
emule_add_test(tst_AICHSyncThread   FOLDER "Crypto")
emule_add_test(tst_FileIdentifier   FOLDER "Crypto")

# Module 29d: Networking
emule_add_test(tst_Address            FOLDER "Net")
emule_add_test(tst_DohResolver        FOLDER "Net")
emule_add_test(tst_LocalIPv6         FOLDER "Net")
emule_add_test(tst_IPv6SourcePin     FOLDER "Net")
emule_add_test(tst_ConnectionChecker FOLDER "Net")
emule_add_test(tst_ReachabilityWatch FOLDER "Net")
emule_add_test(tst_BindInterface     FOLDER "Net")
emule_add_test(tst_Packet            FOLDER "Net")
emule_add_test(tst_EncryptedDatagram FOLDER "Net")
emule_add_test(tst_EMSocket          FOLDER "Net")
emule_add_test(tst_Pinger            FOLDER "Net")
emule_add_test(tst_HostResolver      FOLDER "Net")
emule_add_test(tst_DefaultGateway    FOLDER "Net")
emule_add_test(tst_PortMapWire       FOLDER "PortMap")
emule_add_test(tst_PortMapper        FOLDER "PortMap")
emule_add_test(tst_I2pRouter         FOLDER "Net")
emule_add_test(tst_SidecarProcess    FOLDER "Net")
emule_add_test(tst_UdpMappingBackend FOLDER "PortMap")

# Module 5: Remaining networking classes
emule_add_test(tst_LastCommonRouteFinder FOLDER "Net")
emule_add_test(tst_ServerSocket          FOLDER "Net")
emule_add_test(tst_UDPSocket             FOLDER "Net")
emule_add_test(tst_ListenSocket          FOLDER "Net")
emule_add_test(tst_HttpClientReqSocket   FOLDER "Net")
emule_add_test(tst_HttpFileDownload      FOLDER "Net")
emule_add_test(tst_MetaFileCache         FOLDER "Net")
emule_add_test(tst_ClientUDPSocket       FOLDER "Net")
emule_add_test(tst_NatRendezvous         FOLDER "Net")
emule_add_test(tst_NatRendezvousPaths    FOLDER "Net")
emule_add_test(tst_QuicNatProtocol       FOLDER "Net")
emule_add_test(tst_QuicNatTransport      FOLDER "Net")
set_tests_properties(tst_QuicNatTransport PROPERTIES TIMEOUT 120)
# Manual interop driver against an ngtcp2 + GnuTLS peer over localhost UDP; not a CTest
option(EMULE_QUIC_INTEROP_TEST "Build quic_interop_driver (manual QUIC NAT-T interop)" OFF)
if(EMULE_QUIC_INTEROP_TEST AND EMULE_QUIC_NATT)
    qt_add_executable(quic_interop_driver EXCLUDE_FROM_ALL
        "${CMAKE_CURRENT_SOURCE_DIR}/interop/quic_interop_driver.cpp")
    target_link_libraries(quic_interop_driver PRIVATE eMule::Core Qt6::Network)
    set_target_properties(quic_interop_driver PROPERTIES FOLDER "Tests/Net")
endif()
emule_add_test(tst_TcpConnect            FOLDER "Net")
set_tests_properties(tst_TcpConnect PROPERTIES TIMEOUT 30)

# Module 29e: Firewall & UPnP
emule_add_test(tst_UPnPBackend   FOLDER "PortMap")

# Module 29f: Protocol
emule_add_test(tst_Tags            FOLDER "Protocol")
emule_add_test(tst_HttpCacheOffer  FOLDER "Protocol")
emule_add_test(tst_HttpCacheResume FOLDER "Protocol")
set_tests_properties(tst_HttpCacheResume PROPERTIES TIMEOUT 120)
emule_add_test(tst_HttpCachePublish FOLDER "Protocol")
set_tests_properties(tst_HttpCachePublish PROPERTIES TIMEOUT 120)
emule_add_test(tst_HttpCacheMultiPeer FOLDER "Protocol")
target_compile_definitions(tst_HttpCacheMultiPeer PRIVATE QTEST_FUNCTION_TIMEOUT=120000)
set_tests_properties(tst_HttpCacheMultiPeer PROPERTIES TIMEOUT 180)
emule_add_test(tst_HttpCacheCorruptBan FOLDER "Protocol")
emule_add_test(tst_HttpCacheRelay FOLDER "Protocol")
target_compile_definitions(tst_HttpCacheRelay PRIVATE QTEST_FUNCTION_TIMEOUT=180000)
set_tests_properties(tst_HttpCacheRelay PROPERTIES TIMEOUT 240)
target_compile_definitions(tst_HttpCacheCorruptBan PRIVATE QTEST_FUNCTION_TIMEOUT=180000)
set_tests_properties(tst_HttpCacheCorruptBan PROPERTIES TIMEOUT 240)
emule_add_test(tst_HttpCacheConfigLink FOLDER "Protocol")
set_tests_properties(tst_HttpCacheConfigLink PROPERTIES TIMEOUT 120)
emule_add_test(tst_ED2KLink        FOLDER "Protocol")

# Module 29g: Server management
emule_add_test(tst_Server           FOLDER "Server")
emule_add_test(tst_ServerList       FOLDER "Server")
emule_add_test(tst_ServerConnect    FOLDER "Server")

# Module 29h: Client management & credits
emule_add_test(tst_ClientStateDefs    FOLDER "Client")
emule_add_test(tst_DeadSourceList     FOLDER "Client")
emule_add_test(tst_RepeatChunkGuard   FOLDER "Client")
emule_add_test(tst_ClientAnalyzer     FOLDER "Client")
emule_add_test(tst_CorruptionBlackBox FOLDER "Client")
emule_add_test(tst_ClientCredits      FOLDER "Client")

# Module 9: UpDownClient, ClientList & URLClient
emule_add_test(tst_UpDownClient       FOLDER "Client")
if(TARGET specialdlp)
    # loads the real library from the build tree
    emule_add_test(tst_Dlp              FOLDER "Client")
    add_dependencies(tst_Dlp specialdlp)
    target_compile_definitions(tst_Dlp PRIVATE SPECIALDLP_LIB_PATH="$<TARGET_FILE:specialdlp>")
endif()
emule_add_test(tst_ClientList         FOLDER "Client")
emule_add_test(tst_URLClient          FOLDER "Client" LIBRARIES OpenSSL::Crypto)

# Module 29j: File management
emule_add_test(tst_AbstractFile       FOLDER "Files")
emule_add_test(tst_ContainerSniffer   FOLDER "Media")
emule_add_test(tst_PreviewGapFiller   FOLDER "Media")
emule_add_test(tst_ShareableFile      FOLDER "Files")
emule_add_test(tst_StatisticFile      FOLDER "Files")
emule_add_test(tst_Collection         FOLDER "Files")
emule_add_test(tst_PublishKeywordList FOLDER "Files")
emule_add_test(tst_SharedDirWatcher   FOLDER "Files")
emule_add_test(tst_FolderMounts       FOLDER "Files")
# Lost drives, folder states, the look for keys before sharing (#371)
emule_add_test(tst_FolderWatch        FOLDER "Files")
emule_add_test(tst_CollectionFile     FOLDER "Files")
emule_add_test(tst_KnownFile          FOLDER "Files")

# Module 29i: Kademlia
emule_add_test(tst_KadUInt128      FOLDER "Kademlia")
emule_add_test(tst_KadContact      FOLDER "Kademlia")
emule_add_test(tst_KadRoutingBin   FOLDER "Kademlia")
emule_add_test(tst_KadPrefs        FOLDER "Kademlia")
emule_add_test(tst_KadRoutingZone  FOLDER "Kademlia")

# Module 10: Kademlia / DHT — Complete Implementation
emule_add_test(tst_KadIO             FOLDER "Kademlia")
emule_add_test(tst_KadMiscUtils      FOLDER "Kademlia")
emule_add_test(tst_KadEntry          FOLDER "Kademlia")
emule_add_test(tst_KadLookupHistory  FOLDER "Kademlia")
emule_add_test(tst_KadPacketTracking FOLDER "Kademlia")
emule_add_test(tst_KadCallbackCrypt FOLDER "Kademlia")
emule_add_test(tst_KadOutboundGuard  FOLDER "Kademlia")
emule_add_test(tst_KadNetworkWatch   FOLDER "Kademlia")
emule_add_test(tst_KadSearch         FOLDER "Kademlia")
emule_add_test(tst_KadSearchExpr     FOLDER "Kademlia")
emule_add_test(tst_KadSearchManager  FOLDER "Kademlia")
emule_add_test(tst_KadFirewallTester FOLDER "Kademlia")
emule_add_test(tst_KadIndexed        FOLDER "Kademlia")
emule_add_test(tst_KadUDPListener    FOLDER "Kademlia")
emule_add_test(tst_Kademlia          FOLDER "Kademlia")
emule_add_test(tst_SafeKadFastKad    FOLDER "Kademlia")

# Module 29o: Preferences & configuration
emule_add_test(tst_ConfigSeeding   FOLDER "Prefs" LIBRARIES yaml-cpp::yaml-cpp)
emule_add_test(tst_Preferences     FOLDER "Prefs")
emule_add_test(tst_SpeedRules      FOLDER "Prefs")
emule_add_test(tst_LegacyConfigImport FOLDER "Prefs")
emule_add_test(tst_InstallerCopy   FOLDER "Prefs")
emule_add_test(tst_CategoryPrefs   FOLDER "Prefs")

# Module 29s: Media & Preview
emule_add_test(tst_MediaInfo       FOLDER "Media")

# Module 20: Media & Preview
emule_add_test(tst_PreviewApps     FOLDER "Media")
emule_add_test(tst_PreviewThread   FOLDER "Media")
emule_add_test(tst_FrameGrabThread FOLDER "Media")

# Module 11: PartFile & Download Integration
emule_add_test(tst_PartFile          FOLDER "Files")
emule_add_test(tst_SourceExchange       FOLDER "Files")
emule_add_test(tst_SourceExchangeCompat FOLDER "Files")
emule_add_test(tst_SourceSaver          FOLDER "Files")
emule_add_test(tst_DownloadQueue     FOLDER "Transfer" LIBRARIES eMule::Ipc)

# Module 11 Phase 3: Complete File Management
emule_add_test(tst_KnownFileList       FOLDER "Files")
emule_add_test(tst_SharedFileList      FOLDER "Files")
emule_add_test(tst_SharedFileLargeSet  FOLDER "Files")
target_compile_definitions(tst_SharedFileLargeSet PRIVATE QTEST_FUNCTION_TIMEOUT=300000)
set_tests_properties(tst_SharedFileLargeSet PROPERTIES TIMEOUT 300)
# 50k files; skipped unless EMULE_STRESS_HASH=1
emule_add_test(tst_SharedFileStress    FOLDER "Files")
target_compile_definitions(tst_SharedFileStress PRIVATE QTEST_FUNCTION_TIMEOUT=3600000)
set_tests_properties(tst_SharedFileStress PROPERTIES TIMEOUT 3600)
emule_add_test(tst_PartFileSharing  FOLDER "Files")
emule_add_test(tst_PartFileWriteThread FOLDER "Files")
emule_add_test(tst_PartFileConvert     FOLDER "Files")
emule_add_test(tst_SizeContradiction  FOLDER "Files")
emule_add_test(tst_ArchiveReader       FOLDER "Archive")
emule_add_test(tst_ArchiveRecovery     FOLDER "Archive")
emule_add_test(tst_ArchiveScan         FOLDER "Archive")
emule_add_test(tst_ArchiveListing      FOLDER "Archive")
emule_add_test(tst_ArchiveUnpack       FOLDER "Archive")

# Module 12: Upload Queue & Transfer Engine
emule_add_test(tst_UploadBandwidthThrottler FOLDER "Transfer")
emule_add_test(tst_UploadDiskIOThread       FOLDER "Transfer")
emule_add_test(tst_UploadQueue              FOLDER "Transfer")
emule_add_test(tst_UploadQueueStore         FOLDER "Transfer")
emule_add_test(tst_PowerShare               FOLDER "Transfer")
# program run for a finished download (Options > Automation)
emule_add_test(tst_CompletionCommand FOLDER "Transfer"
    SOURCES tst_CompletionCommand.cpp
            "${CMAKE_SOURCE_DIR}/src/daemon/CompletionRunner.cpp")
target_include_directories(tst_CompletionCommand PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
emule_add_test(tst_MockPeerUpload           FOLDER "Net")
target_compile_definitions(tst_MockPeerUpload PRIVATE QTEST_FUNCTION_TIMEOUT=150000)
set_tests_properties(tst_MockPeerUpload PROPERTIES TIMEOUT 150)
# Opt-in (EMULE_UPLOAD_STABILITY=1): upload graph flat on a fast line, ~3 min per row
emule_add_test(tst_UploadRateStability      FOLDER "Net")
target_compile_definitions(tst_UploadRateStability PRIVATE QTEST_FUNCTION_TIMEOUT=600000)
set_tests_properties(tst_UploadRateStability PROPERTIES TIMEOUT 900)
emule_add_test(tst_MockPeerDownload         FOLDER "Net")
target_compile_definitions(tst_MockPeerDownload PRIVATE QTEST_FUNCTION_TIMEOUT=300000)
set_tests_properties(tst_MockPeerDownload PROPERTIES TIMEOUT 300)
emule_add_test(tst_CallbackAndQueueRank     FOLDER "Net")
target_compile_definitions(tst_CallbackAndQueueRank PRIVATE QTEST_FUNCTION_TIMEOUT=60000)
set_tests_properties(tst_CallbackAndQueueRank PROPERTIES TIMEOUT 60)
emule_add_test(tst_CoreSessionHandlers      FOLDER "Net")
target_compile_definitions(tst_CoreSessionHandlers PRIVATE QTEST_FUNCTION_TIMEOUT=60000)
set_tests_properties(tst_CoreSessionHandlers PROPERTIES TIMEOUT 60)
emule_add_test(tst_Scheduler                FOLDER "Transfer")
emule_add_test(tst_ImportParts              FOLDER "Transfer")

# Module 13: Search Engine
emule_add_test(tst_SearchExpr    FOLDER "Search")
emule_add_test(tst_SearchParams  FOLDER "Search")
emule_add_test(tst_SearchFile    FOLDER "Search")
emule_add_test(tst_SearchList    FOLDER "Search" LIBRARIES eMule::Ipc)
emule_add_test(tst_FakeFileDetector FOLDER "Search")
emule_add_test(tst_EnodeMeta     FOLDER "Search")
target_compile_definitions(tst_EnodeMeta PRIVATE
    ENODEMETA_TESTDATA="${CMAKE_SOURCE_DIR}/external/enodemeta/testdata")
emule_add_test(tst_SearchExprParser FOLDER "Search")
emule_add_test(tst_GlobalSearchScheduler FOLDER "Search")

# Module 14: IP Filter & Security
emule_add_test(tst_IPFilter      FOLDER "IPFilter")
emule_add_test(tst_IPFilterMatch FOLDER "IPFilter")
emule_add_test(tst_IP2Country   FOLDER "IPFilter")
emule_add_test(tst_IpFilterUpdater FOLDER "IPFilter")

# Module 17: Chat & IRC
emule_add_test(tst_IrcProtocol   FOLDER "Chat")
emule_add_test(tst_IrcClient     FOLDER "Chat")
emule_add_test(tst_SmtpClient    FOLDER "Chat")

# Module 18: Friend System
emule_add_test(tst_Friend       FOLDER "Friends")
emule_add_test(tst_FriendList   FOLDER "Friends")
emule_add_test(tst_FriendConnect FOLDER "Friends")
emule_add_test(tst_ChatCaptcha   FOLDER "Friends")
# Messages panel against the real IPC server: a friend added by IP has no hash
emule_add_test(tst_FriendChatIpc FOLDER "Friends"
    SOURCES tst_FriendChatIpc.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/panels/MessagesPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ChatFindBar.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/panels/ChatNetwork.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/FriendListModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/daemon/IpcServer.cpp"
            "${CMAKE_SOURCE_DIR}/src/daemon/CoreNotifierBridge.cpp")
target_include_directories(tst_FriendChatIpc PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/daemon")
# local captcha OCR on MFC-style captchas (built with EMULE_LOCAL_OCR only)
if(EMULE_LOCAL_OCR)
    emule_add_test(tst_LocalCaptchaOcr FOLDER "Friends" LIBRARIES Qt6::Gui)
endif()

# Module 15: Statistics & Logging
emule_add_test(tst_Statistics      FOLDER "Stats")
emule_add_test(tst_StatisticsReset FOLDER "Stats")
emule_add_test(tst_StatsHistory    FOLDER "Stats")
emule_add_test(tst_CardinalitySketch FOLDER "Stats")
emule_add_test(tst_KadNodeCensus   FOLDER "Stats")
emule_add_test(tst_ClientCensus    FOLDER "Stats")

# Module 19: Web Server
emule_add_test(tst_WebServer FOLDER "WebServer")
# Sonarr/Radarr bridge helpers (qBittorrent, Torznab, Wanted lists, Gluetun)
emule_add_test(tst_ArrCompat FOLDER "WebServer")
# The stdio bridge is driven as a real process against the test server.
add_dependencies(tst_WebServer emuleqt-mcp)
# shippedGermanTranslatesTheWebContext reads the .qm; lrelease is only in ALL.
# release_translations is created at the end of the root scope: test the .ts, not the target
file(GLOB _emule_ts "${CMAKE_SOURCE_DIR}/lang/emuleqt_*.ts")
if(_emule_ts)
    add_dependencies(tst_WebServer release_translations)
endif()
target_compile_definitions(tst_WebServer PRIVATE
    "EMULE_MCP_BRIDGE_PATH=\"$<TARGET_FILE:emuleqt-mcp>\"")

# IPC Protocol
emule_add_test(tst_IpcProtocol   FOLDER "Ipc" LIBRARIES eMule::Ipc)
emule_add_test(tst_IpcMessage    FOLDER "Ipc" LIBRARIES eMule::Ipc)
# StatStream / ReadStream over IPC (qDonkey phone app): links the daemon lib
emule_add_test(tst_IpcStream FOLDER "Ipc"
    SOURCES tst_IpcStream.cpp "${CMAKE_SOURCE_DIR}/src/daemon/IpcStreamBridge.cpp"
            "${CMAKE_SOURCE_DIR}/src/daemon/ArchiveCopies.cpp"
            "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kTunnelBridge.cpp"
    LIBRARIES eMule::Core eMule::Usenet)
target_include_directories(tst_IpcStream PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
# GetSharedFiles with a query (qDonkey phone app)
emule_add_test(tst_SharedFilesWindow FOLDER "Ipc"
    SOURCES tst_SharedFilesWindow.cpp "${CMAKE_SOURCE_DIR}/src/daemon/SharedFileRows.cpp"
    LIBRARIES eMule::Core)
target_include_directories(tst_SharedFilesWindow PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
# Archive Preview over IPC, every network, and the copies for a GUI elsewhere
emule_add_test(tst_ArchiveListingBridge FOLDER "Ipc"
    SOURCES tst_ArchiveListingBridge.cpp "${CMAKE_SOURCE_DIR}/src/daemon/ArchiveListingBridge.cpp"
            "${CMAKE_SOURCE_DIR}/src/daemon/ArchiveCopies.cpp"
            "${CMAKE_SOURCE_DIR}/src/daemon/ArchiveRecoveryJob.cpp"
            "${CMAKE_SOURCE_DIR}/src/daemon/IpcStreamBridge.cpp"
    LIBRARIES eMule::Core)
target_include_directories(tst_ArchiveListingBridge PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
emule_add_test(tst_IpcConnection FOLDER "Ipc" LIBRARIES eMule::Ipc)
emule_add_test(tst_PreferencesIpc FOLDER "Ipc" LIBRARIES eMule::Ipc yaml-cpp::yaml-cpp)
# Push broadcast rate limiter — pure Qt Core, so it links the real library directly.
emule_add_test(tst_PushCoalescer FOLDER "Ipc" LIBRARIES eMule::Ipc)
# Daemon log buffer and its main-thread forward to the IPC sockets.
emule_add_test(tst_LogRelay FOLDER "Ipc" LIBRARIES eMule::Ipc)

# The GUI's IPC client against a mock core that is slow, silent, loading or gone:
# polls must not stack, a late pong is not a dead core, and a start-up that goes
# nowhere says why. IpcClient and CoreStartWatch compile standalone, as below.
emule_add_test(tst_IpcBusyStates FOLDER "Ipc"
    SOURCES tst_IpcBusyStates.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/CoreStartWatch.cpp")
target_include_directories(tst_IpcBusyStates PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_IpcBusyStates PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# Core address local vs remote: wildcards, own addresses, hostnames via a DNS seam.
emule_add_test(tst_CoreAddress FOLDER "Ipc"
    SOURCES tst_CoreAddress.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/CoreAttachment.cpp")
target_include_directories(tst_CoreAddress PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_CoreAddress PRIVATE eMule::Core Qt6::Widgets)

# GUI <-> core TLS: pinned certificate, token only inside TLS, plain loopback kept.
emule_add_test(tst_IpcTls FOLDER "Ipc"
    SOURCES tst_IpcTls.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp"
            "${CMAKE_SOURCE_DIR}/src/daemon/IpcTlsIdentity.cpp")
target_include_directories(tst_IpcTls PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/daemon"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_IpcTls PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# Daemon standby prevention — compiles the daemon source standalone.
emule_add_test(tst_PowerManager FOLDER "Daemon"
    SOURCES tst_PowerManager.cpp "${CMAKE_SOURCE_DIR}/src/daemon/PowerManager.cpp")
target_include_directories(tst_PowerManager PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
if(APPLE)
    target_link_libraries(tst_PowerManager PRIVATE "-framework IOKit" "-framework CoreFoundation")
elseif(LINUX)
    find_package(Qt6 REQUIRED COMPONENTS DBus)
    target_link_libraries(tst_PowerManager PRIVATE Qt6::DBus)
endif()

# BitTorrent module (libtorrent)
if(EMULE_BITTORRENT)
    emule_add_test(tst_BtSmoke      FOLDER "BitTorrent" LIBRARIES eMule::Bt)
    # anti-leech rules and the torrents-only IP list (#336)
    emule_add_test(tst_BtLeechRules FOLDER "BitTorrent" LIBRARIES eMule::Bt)
    emule_add_test(tst_BtUploadFilter FOLDER "BitTorrent"
        SOURCES tst_BtUploadFilter.cpp "${CMAKE_SOURCE_DIR}/src/daemon/BtUploadFilter.cpp"
        LIBRARIES eMule::Bt)
    target_include_directories(tst_BtUploadFilter PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    # default folder follows the incoming folder (#359)
    emule_add_test(tst_BtDownloadDir FOLDER "BitTorrent"
        SOURCES tst_BtDownloadDir.cpp "${CMAKE_SOURCE_DIR}/src/daemon/IpcClientHandler.cpp"
        LIBRARIES eMule::Bt)
    target_include_directories(tst_BtDownloadDir PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    # Torrent Creator (#191)
    emule_add_test(tst_BtTorrentCreator FOLDER "BitTorrent" LIBRARIES eMule::Bt)
    # two sessions on loopback: no network, so no "live" label
    emule_add_test(tst_BtLocalSwarm FOLDER "BitTorrent" LIBRARIES eMule::Bt)
    set_tests_properties(tst_BtLocalSwarm PROPERTIES TIMEOUT 240)
    # Locate Files: found files used in place (#224)
    emule_add_test(tst_BtLocateFiles FOLDER "BitTorrent" LIBRARIES eMule::Bt)
    # two torrents of one name: "Name (2)"
    emule_add_test(tst_BtRoots FOLDER "BitTorrent" LIBRARIES eMule::Bt)
    # unfinished torrents kept out of the share (#124)
    emule_add_test(tst_BtShareGuard FOLDER "BitTorrent"
        SOURCES tst_BtShareGuard.cpp "${CMAKE_SOURCE_DIR}/src/daemon/BtShareGuard.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/BtFileIndex.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/LandedCategories.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/LandedFiles.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/SharedFileOrigins.cpp"
        LIBRARIES eMule::Bt eMule::Core)
    target_include_directories(tst_BtShareGuard PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
endif()

# ed3k node (packmule): two nodes on loopback, no network needed
if(EMULE_ED3K)
    emule_add_test(tst_Ed3kSession FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    set_tests_properties(tst_Ed3kSession PROPERTIES TIMEOUT 180)
    # the daemon side: GetEd3kStatus (Ed3kBridge) and BandwidthCoordinator with the node
    emule_add_test(tst_Ed3kBridge FOLDER "Ed3k"
        SOURCES tst_Ed3kBridge.cpp
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kOwnSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kLinksBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kKadBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kFriendsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kNamesBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kRoomsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kCreditBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kHosterBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kFiltersBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kDownloadsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidSellerBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/BandwidthCoordinator.cpp"
        LIBRARIES eMule::Ed3k eMule::Ipc)
    target_include_directories(tst_Ed3kBridge PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    set_tests_properties(tst_Ed3kBridge PROPERTIES TIMEOUT 180)
    # friends and chat (Ed3kFriends) and their IPC (Ed3kFriendsBridge): two nodes on loopback
    emule_add_test(tst_Ed3kFriends FOLDER "Ed3k"
        SOURCES tst_Ed3kFriends.cpp
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kOwnSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kLinksBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kKadBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kFriendsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kNamesBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kRoomsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kCreditBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kHosterBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kFiltersBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kDownloadsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidSellerBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/BandwidthCoordinator.cpp"
        LIBRARIES eMule::Ed3k eMule::Ipc)
    target_include_directories(tst_Ed3kFriends PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    set_tests_properties(tst_Ed3kFriends PROPERTIES TIMEOUT 240)
    # readable names (Ed3kNames: DNS duty, a web name to a set) and the website server
    # (Ed3kSiteServer: gate, a page over loopback HTTP); their IPC (Ed3kNamesBridge)
    emule_add_test(tst_Ed3kNames FOLDER "Ed3k"
        SOURCES tst_Ed3kNames.cpp
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kOwnSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kLinksBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kKadBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kFriendsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kNamesBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kRoomsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kCreditBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kHosterBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kFiltersBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kDownloadsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidSellerBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/BandwidthCoordinator.cpp"
        LIBRARIES eMule::Ed3k eMule::Ipc)
    target_include_directories(tst_Ed3kNames PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    set_tests_properties(tst_Ed3kNames PROPERTIES TIMEOUT 240)
    # the media server (Ed3kMediaServer, chaintube.md §5.6): a pinned set version by path over
    # loopback HTTP, CORS, Host check, ranges, fetch policy
    emule_add_test(tst_Ed3kMedia FOLDER "Ed3k"
        SOURCES tst_Ed3kMedia.cpp
        LIBRARIES eMule::Ed3k)
    set_tests_properties(tst_Ed3kMedia PROPERTIES TIMEOUT 240)
    # credits (Ed3kCredit: key file, ledger config through a fake JSON-RPC server) and
    # their IPC (Ed3kCreditBridge)
    emule_add_test(tst_Ed3kCredit FOLDER "Ed3k"
        SOURCES tst_Ed3kCredit.cpp
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kOwnSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kLinksBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kKadBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kFriendsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kNamesBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kRoomsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kCreditBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kHosterBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kFiltersBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kDownloadsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidSellerBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/BandwidthCoordinator.cpp"
        LIBRARIES eMule::Ed3k eMule::Ipc)
    target_include_directories(tst_Ed3kCredit PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    set_tests_properties(tst_Ed3kCredit PROPERTIES TIMEOUT 180)
    # stake tokens (Ed3kCredit: burn, claim, stake-claims.json) through a fake ledger on the
    # session's RpcRequests, and their IPC (Ed3kCreditBridge)
    emule_add_test(tst_Ed3kStake FOLDER "Ed3k"
        SOURCES tst_Ed3kStake.cpp
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kOwnSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kLinksBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kKadBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kFriendsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kNamesBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kRoomsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kCreditBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kHosterBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kFiltersBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kDownloadsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidSellerBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kHosterBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/BandwidthCoordinator.cpp"
        LIBRARIES eMule::Ed3k eMule::Ipc)
    target_include_directories(tst_Ed3kStake PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    set_tests_properties(tst_Ed3kStake PROPERTIES TIMEOUT 240)
    # hiding (batch 15, hops.md §1): the global switch (Ed3kHide), keyed events, keys of files,
    # moving a file's key and the status over IPC (Ed3kHideBridge)
    emule_add_test(tst_Ed3kHide FOLDER "Ed3k"
        SOURCES tst_Ed3kHide.cpp
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kHideBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kOwnSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kLinksBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kKadBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kFriendsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kNamesBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kRoomsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kCreditBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kHosterBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kFiltersBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kDownloadsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidSellerBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/BandwidthCoordinator.cpp"
        LIBRARIES eMule::Ed3k eMule::Ipc)
    target_include_directories(tst_Ed3kHide PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    set_tests_properties(tst_Ed3kHide PROPERTIES TIMEOUT 240)
    # the upload queue view (Ed3kUploads) and its GetUploads rows (Ed3kUploadsBridge)
    emule_add_test(tst_Ed3kUploads FOLDER "Ed3k"
        SOURCES tst_Ed3kUploads.cpp
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kUploadsBridge.cpp"
        LIBRARIES eMule::Ed3k eMule::Ipc)
    target_include_directories(tst_Ed3kUploads PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    set_tests_properties(tst_Ed3kUploads PROPERTIES TIMEOUT 240)
    # PowerShare on ed3k: the lane, source counts by root, requesters and uploaded bytes
    emule_add_test(tst_Ed3kPowerShare FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    set_tests_properties(tst_Ed3kPowerShare PROPERTIES TIMEOUT 240)
    # endgame trim of ed3k downloads: slow and incomplete streams go (Ed3kJoinBase::endgameDrops)
    emule_add_test(tst_Ed3kEndgame FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    # filter lists (Ed3kFilters: follow, a FilterFetch answered, judging) and their IPC
    emule_add_test(tst_Ed3kFilters FOLDER "Ed3k"
        SOURCES tst_Ed3kFilters.cpp
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kOwnSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kLinksBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kKadBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kFriendsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kNamesBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kRoomsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kCreditBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kHosterBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kFiltersBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kDownloadsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidSellerBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kHosterBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/BandwidthCoordinator.cpp"
        LIBRARIES eMule::Ed3k eMule::Ipc)
    target_include_directories(tst_Ed3kFilters PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    set_tests_properties(tst_Ed3kFilters PROPERTIES TIMEOUT 240)
    # rooms (Ed3kRooms: create/join/post, a closed room's admit, ban, persistence) and their
    # IPC (Ed3kRoomsBridge): nodes on loopback
    # batch 13: the room tab (reply line, mute, the member key bar of #17) rides along
    emule_add_test(tst_Ed3kRooms FOLDER "Ed3k"
        SOURCES tst_Ed3kRooms.cpp
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kRoomsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/panels/Ed3kRoomTab.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/panels/Ed3kRoomMediaView.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/panels/ChatChannelView.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/LogTextView.cpp"
        LIBRARIES eMule::Ed3k eMule::Ipc Qt6::Widgets Qt6::Multimedia)
    target_include_directories(tst_Ed3kRooms PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon" "${CMAKE_SOURCE_DIR}/src/gui")
    set_tests_properties(tst_Ed3kRooms PROPERTIES TIMEOUT 240)
    # ed3k keyword search (Ed3kSearch): one node publishes a file, another finds it
    # archive contents records (hoster.md §6.1): reading, extracting chosen entries, Kad publish + lookup
    emule_add_test(tst_Ed3kArchiveContents FOLDER "Ed3k" LIBRARIES eMule::Ed3k eMule::Usenet)
    set_tests_properties(tst_Ed3kArchiveContents PROPERTIES TIMEOUT 120)
    # SET records of folder links (hoster.md §4)
    emule_add_test(tst_Ed3kFolderLinks FOLDER "Ed3k" LIBRARIES eMule::Ed3k eMule::Usenet)
    set_tests_properties(tst_Ed3kFolderLinks PROPERTIES TIMEOUT 180)
    # #224 ArchiveFill (daemon): a stored volume filled from its entry on disk via par2
    emule_add_test(tst_ArchiveFill FOLDER "Ed3k"
        SOURCES tst_ArchiveFill.cpp "${CMAKE_SOURCE_DIR}/src/daemon/ArchiveFill.cpp"
        LIBRARIES eMule::Ed3k eMule::Usenet)
    target_include_directories(tst_ArchiveFill PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    if(EMULE_USENET_PAR2 AND TARGET emule_par2)
        target_link_libraries(tst_ArchiveFill PRIVATE emule_par2)
    endif()
    set_tests_properties(tst_ArchiveFill PROPERTIES TIMEOUT 180)
    emule_add_test(tst_Ed3kSearch FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    set_tests_properties(tst_Ed3kSearch PROPERTIES TIMEOUT 180)
    # plain ed3k downloads (Ed3kDownloads) and their IPC (Ed3kDownloadsBridge): two nodes on loopback
    emule_add_test(tst_Ed3kDownloads FOLDER "Ed3k"
        SOURCES tst_Ed3kDownloads.cpp
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kDownloadsBridge.cpp"
        LIBRARIES eMule::Ed3k eMule::Ipc)
    target_include_directories(tst_Ed3kDownloads PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    set_tests_properties(tst_Ed3kDownloads PROPERTIES TIMEOUT 240)
    # followed sets (Ed3kSets) and their IPC (Ed3kSetsBridge): a signed set published and followed
    # on loopback, part downloads, new versions across restarts; the website server's 503/504
    emule_add_test(tst_Ed3kSets FOLDER "Ed3k"
        SOURCES tst_Ed3kSets.cpp
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kDownloadsBridge.cpp"
        LIBRARIES eMule::Ed3k eMule::Ipc OpenSSL::Crypto)
    target_include_directories(tst_Ed3kSets PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    set_tests_properties(tst_Ed3kSets PROPERTIES TIMEOUT 240)
    # live streams (Ed3kLive): a broadcast in the test watched and served over loopback HTTP
    emule_add_test(tst_Ed3kLive FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    set_tests_properties(tst_Ed3kLive PROPERTIES TIMEOUT 240)
    # paid subscriptions (Ed3kPaid, Ed3kPaidBridge): an offer, a pass from a fake seller over
    # HTTPS on loopback, keys from the publisher's node; kept across a restart
    emule_add_test(tst_Ed3kPaid FOLDER "Ed3k"
        SOURCES tst_Ed3kPaid.cpp
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidBridge.cpp"
        LIBRARIES eMule::Ed3k eMule::Ipc OpenSSL::Crypto)
    target_include_directories(tst_Ed3kPaid PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    set_tests_properties(tst_Ed3kPaid PROPERTIES TIMEOUT 240)
    # paid subscriptions, the seller's side (Ed3kPaidSeller, Ed3kPaidSellerBridge): an offer
    # sold, a buyer on loopback takes an issued pass link, keys, a sealed member opens; a paid
    # broadcast, a season after a leak, kept across a restart
    emule_add_test(tst_Ed3kPaidSeller FOLDER "Ed3k"
        SOURCES tst_Ed3kPaidSeller.cpp
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidSellerBridge.cpp"
        LIBRARIES eMule::Ed3k eMule::Ipc)
    target_include_directories(tst_Ed3kPaidSeller PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    set_tests_properties(tst_Ed3kPaidSeller PROPERTIES TIMEOUT 240)
    # My ed3k Sets (Ed3kOwnSets) and their IPC (Ed3kOwnSetsBridge; SellEd3k kind 2 through
    # Ed3kPaidSellerBridge): a folder published and followed on loopback, a new version, a
    # hidden set's link, a paid catalogue sealed and opened by a voucher holder, unpublish
    emule_add_test(tst_Ed3kOwnSets FOLDER "Ed3k"
        SOURCES tst_Ed3kOwnSets.cpp
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kOwnSetsBridge.cpp"
                "${CMAKE_SOURCE_DIR}/src/daemon/Ed3kPaidSellerBridge.cpp"
        LIBRARIES eMule::Ed3k eMule::Ipc)
    target_include_directories(tst_Ed3kOwnSets PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
    set_tests_properties(tst_Ed3kOwnSets PROPERTIES TIMEOUT 300)
    # hoster proxy (proxy.md §3, §10.1) without the engine: blob store and daily budget
    emule_add_test(tst_Ed3kProxyStore FOLDER "Ed3k"
        SOURCES tst_Ed3kProxyStore.cpp
                "${CMAKE_SOURCE_DIR}/src/ed3k/Ed3kProxyStore.cpp"
                "${CMAKE_SOURCE_DIR}/src/ed3k/Ed3kProxyStore.h"
                "${CMAKE_SOURCE_DIR}/src/ed3k/Ed3kProxyBudget.cpp")
    target_include_directories(tst_Ed3kProxyStore PRIVATE "${CMAKE_SOURCE_DIR}/src/ed3k")
    # hoster uploads (docs/hoster-upload.local.md §6): zip volumes, job rules; local builds only
    if(EMULE_HOSTER_UPLOAD)
        emule_add_test(tst_HosterUpload FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
        target_include_directories(tst_HosterUpload PRIVATE "${CMAKE_SOURCE_DIR}/src/ed3k")
    endif()
    # the hoster proxy service on a loopback node: no files while no hoster can proxy
    emule_add_test(tst_Ed3kProxy FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    set_tests_properties(tst_Ed3kProxy PROPERTIES TIMEOUT 120)
    # buying through hoster proxies: planner, the service on a fake engine, the join
    emule_add_test(tst_Ed3kProxyBuyer FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    set_tests_properties(tst_Ed3kProxyBuyer PROPERTIES TIMEOUT 120)
    # the same end to end: two nodes on loopback, a fake hoster, a fake ledger RPC
    emule_add_test(tst_Ed3kProxyLoopback FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    set_tests_properties(tst_Ed3kProxyLoopback PROPERTIES TIMEOUT 300)
    set_property(TEST tst_Ed3kProxyLoopback APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=300000")
    # usenet join: a fake news server, a fake queue, two nodes on loopback
    emule_add_test(tst_Ed3kUsenetJoin FOLDER "Ed3k" LIBRARIES eMule::Ed3k eMule::Usenet)
    set_tests_properties(tst_Ed3kUsenetJoin PROPERTIES TIMEOUT 180)
    # hoster links: the hoster join with a fake resolver on loopback, the JD resolver's parts
    emule_add_test(tst_Ed3kHoster FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    set_tests_properties(tst_Ed3kHoster PROPERTIES TIMEOUT 300)
    # over MSVC's 2^16 sections (C1128), as emuleed3k
    if(MSVC)
        target_compile_options(tst_Ed3kHoster PRIVATE /bigobj)
    endif()
    # the Link Grabber: crawls, grouping, edits, confirm, saving (fake resolver and join)
    emule_add_test(tst_LinkGrabber FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    # Add account dialogs: account plugins + favicons of the resolver, kept on disk (fake resolver)
    emule_add_test(tst_HosterCatalog FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    # JD's captcha solver plugins via the resolver: accounts + a test image (EMULE_HOSTER_LIVE=1, .env keys)
    if(EMULE_HOSTER_JD)
        emule_add_test(tst_HosterSolvers FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
        set_tests_properties(tst_HosterSolvers PROPERTIES LABELS "live" TIMEOUT 1800)
        # proxy download of a real hoster's file (EMULE_HOSTER_PROXY_LIVE=1, a premium login in .env)
        emule_add_test(tst_HosterProxyLive FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
        set_tests_properties(tst_HosterProxyLive PROPERTIES LABELS "live" TIMEOUT 5400)
        set_property(TEST tst_HosterProxyLive APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=5400000")
        # hoster speed over real HTTP: loopback mock hoster, JD DirectHTTP in the sidecar (skips w/o resolver.zip)
        emule_add_test(tst_HosterSpeed FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
        # measures throughput: alone on the machine
        set_tests_properties(tst_HosterSpeed PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)
    endif()
    # eMule shared files over ed3k: a fake share list, two nodes on loopback
    emule_add_test(tst_Ed3kShared FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    set_tests_properties(tst_Ed3kShared PROPERTIES TIMEOUT 180)
    # browsing shared files (browse.md): who may, what is shown, another node's list as a tab
    emule_add_test(tst_Ed3kBrowse FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    set_tests_properties(tst_Ed3kBrowse PROPERTIES TIMEOUT 120)
    # eD2K compat (§14.2, §14.4): an eD2K part file fed from ed3k, pair trust, hinted sources
    emule_add_test(tst_Ed3kEd2kJoin FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    set_tests_properties(tst_Ed3kEd2kJoin PROPERTIES TIMEOUT 300)
    # prefs → node: extensions, IPv6 source, filter state, LAN discovery, node list asks
    emule_add_test(tst_Ed3kPlumbing FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
    set_tests_properties(tst_Ed3kPlumbing PROPERTIES TIMEOUT 180)
    if(TARGET eMule::Bt)
        emule_add_test(tst_Ed3kTorrentJoin FOLDER "Ed3k" LIBRARIES eMule::Ed3k eMule::Bt)
        set_tests_properties(tst_Ed3kTorrentJoin PROPERTIES TIMEOUT 240)
        # candidate files: right and wrong ones of every network, recovery from the wrong
        emule_add_test(tst_Ed3kCandidates FOLDER "Ed3k" LIBRARIES eMule::Ed3k eMule::Bt)
        set_tests_properties(tst_Ed3kCandidates PROPERTIES TIMEOUT 240)
        # an ed3k download fed by the torrent/post/hoster links of its sets (loopback mocks)
        emule_add_test(tst_Ed3kAliasHelpers FOLDER "Ed3k" LIBRARIES eMule::Ed3k eMule::Bt eMule::Usenet)
        set_tests_properties(tst_Ed3kAliasHelpers PROPERTIES TIMEOUT 240)
        # candidates on the real networks (EMULE_CANDIDATE_LIVE=1 and more in .env)
        if(TARGET emulecored)
            emule_add_test(tst_Ed3kCandidatesLive FOLDER "Ed3k" LIBRARIES eMule::Ed3k eMule::Bt)
            add_dependencies(tst_Ed3kCandidatesLive emulecored)
            target_compile_definitions(tst_Ed3kCandidatesLive PRIVATE EMULECORED_PATH=$<TARGET_FILE:emulecored>)
            set_tests_properties(tst_Ed3kCandidatesLive PROPERTIES LABELS "live" TIMEOUT 6000)
            set_property(TEST tst_Ed3kCandidatesLive APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=3000000")
        endif()
    endif()
    # ed3k row of known eD2K hash → one eD2K download fed from ed3k, real networks (EMULE_ED3K_JOIN_LIVE=1)
    if(TARGET emulecored)
        emule_add_test(tst_Ed3kEd2kJoinLive FOLDER "Ed3k" LIBRARIES eMule::Ed3k)
        add_dependencies(tst_Ed3kEd2kJoinLive emulecored)
        target_compile_definitions(tst_Ed3kEd2kJoinLive PRIVATE EMULECORED_PATH=$<TARGET_FILE:emulecored>)
        set_tests_properties(tst_Ed3kEd2kJoinLive PROPERTIES LABELS "live" TIMEOUT 2400 RESOURCE_LOCK ed2k_port)
        set_property(TEST tst_Ed3kEd2kJoinLive APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=2100000")
        # live streams end to end: 3 cores on a private ed3k network, ffmpeg HLS, channel search,
        # ffprobe of the played stream (EMULE_ED3K_STREAM_LIVE=1)
        emule_add_test(tst_Ed3kLiveStreamLive FOLDER "Ed3k" LIBRARIES eMule::Ipc)
        add_dependencies(tst_Ed3kLiveStreamLive emulecored)
        target_compile_definitions(tst_Ed3kLiveStreamLive PRIVATE EMULECORED_PATH=$<TARGET_FILE:emulecored>)
        set_tests_properties(tst_Ed3kLiveStreamLive PROPERTIES LABELS "live" TIMEOUT 900)
        set_property(TEST tst_Ed3kLiveStreamLive APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=840000")
    endif()
endif()

# Usenet (NNTP) module
emule_add_test(tst_UsenetSmoke FOLDER "Usenet" LIBRARIES eMule::Usenet)
emule_add_test(tst_NntpSocket  FOLDER "Usenet" LIBRARIES eMule::Usenet OpenSSL::Crypto)
emule_add_test(tst_NntpServerPool FOLDER "Usenet" LIBRARIES eMule::Usenet)
emule_add_test(tst_UsenetPrefs FOLDER "Usenet" LIBRARIES eMule::Usenet yaml-cpp::yaml-cpp)
emule_add_test(tst_UsenetYenc FOLDER "Usenet" LIBRARIES eMule::Usenet)
emule_add_test(tst_UsenetNzbParse FOLDER "Usenet" LIBRARIES eMule::Usenet)
emule_add_test(tst_UsenetSubjectPatterns FOLDER "Usenet" LIBRARIES eMule::Usenet)
emule_add_test(tst_UsenetArticleFetch FOLDER "Usenet" LIBRARIES eMule::Usenet)
# usenetShareFiles switch (#177): LandedFiles from the daemon
emule_add_test(tst_UsenetSharing FOLDER "Usenet"
    SOURCES tst_UsenetSharing.cpp "${CMAKE_SOURCE_DIR}/src/daemon/LandedFiles.cpp"
    LIBRARIES eMule::Usenet)
target_include_directories(tst_UsenetSharing PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
emule_add_test(tst_UsenetQueue FOLDER "Usenet" LIBRARIES eMule::Usenet)
emule_add_test(tst_UsenetWatchFolder FOLDER "Usenet" LIBRARIES eMule::Usenet)
emule_add_test(tst_UsenetNzbUrl FOLDER "Usenet" LIBRARIES eMule::Usenet)
# yaml-cpp direct, so the sidecar can be asserted to hold an *absolute* figure
# rather than an increment.
emule_add_test(tst_UsenetUsage FOLDER "Usenet" LIBRARIES eMule::Usenet yaml-cpp::yaml-cpp)
emule_add_test(tst_UsenetHistory FOLDER "Usenet" LIBRARIES eMule::Usenet yaml-cpp::yaml-cpp)
# The ED2K/Usenet download split: pure arithmetic, no queue or socket.
emule_add_test(tst_UsenetBandwidthSplit FOLDER "Usenet" LIBRARIES eMule::Usenet)
# eD2K/Usenet/BitTorrent share of the global limits: pure arithmetic.
emule_add_test(tst_BandwidthSplit FOLDER "Transfer")
# eD2K + ed3k upload queues merged into one estimated order: pure arithmetic.
emule_add_test(tst_QueuePositions FOLDER "Transfer")
# emule-qt.org port test API (BitTorrent, ed3k): URL, reply, ed3k merge. No network.
emule_add_test(tst_PortTestApi FOLDER "Net")

# Port test result: peer proof vs a lost website packet (#216), summary over all networks (#377).
emule_add_test(tst_PortTestReport FOLDER "Gui"
    SOURCES tst_PortTestReport.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/PortTestDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc")
target_include_directories(tst_PortTestReport PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs"
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/ipc"
    "${CMAKE_SOURCE_DIR}/src/core")
target_link_libraries(tst_PortTestReport PRIVATE eMule::Core Qt6::Widgets)
# How engine events become Statistics window counters: no socket either.
emule_add_test(tst_UsenetStatistics FOLDER "Usenet" LIBRARIES eMule::Usenet)

# Phase 6a. Separate from tst_UsenetQueue because it asserts on the *order* the
# scheduler asks in, not on the file that comes out; the two would otherwise
# share fixtures whose part sizes each wants to choose for itself.
emule_add_test(tst_UsenetStream FOLDER "Usenet" LIBRARIES eMule::Usenet)
emule_add_test(tst_UsenetImagePreview FOLDER "Usenet" LIBRARIES eMule::Usenet)
emule_add_test(tst_RarReader FOLDER "Usenet" LIBRARIES eMule::Usenet)

# The par2 cases build their own recovery sets with Par2::par2create, so this one
# needs the par2 headers that emuleusenet keeps PRIVATE. Linking the interface
# target again is harmless and is what makes a checked-in binary fixture
# unnecessary.
emule_add_test(tst_UsenetDirectUnpack FOLDER "Usenet" LIBRARIES eMule::Usenet)
emule_add_test(tst_UsenetUnpack FOLDER "Usenet" LIBRARIES eMule::Usenet)
emule_add_test(tst_UsenetReleaseChecks FOLDER "Usenet" LIBRARIES eMule::Usenet)
emule_add_test(tst_UsenetPassword FOLDER "Usenet" LIBRARIES eMule::Usenet)
emule_add_test(tst_UsenetReleaseName FOLDER "Usenet" LIBRARIES eMule::Usenet)
set_tests_properties(tst_UsenetPassword PROPERTIES TIMEOUT 180)

# Phase 4 end to end: par2 fixtures are generated in-process, so this one needs
# the par2 headers too. The repair pass is real work, hence the raised timeout.
emule_add_test(tst_UsenetPostPipeline FOLDER "Usenet" LIBRARIES eMule::Usenet)
target_compile_definitions(tst_UsenetPostPipeline PRIVATE QTEST_FUNCTION_TIMEOUT=180000)
set_tests_properties(tst_UsenetPostPipeline PROPERTIES TIMEOUT 300)
emule_add_test(tst_UsenetPar2 FOLDER "Usenet" LIBRARIES eMule::Usenet)
if(EMULE_USENET_PAR2 AND TARGET emule_par2)
    target_link_libraries(tst_UsenetPar2 PRIVATE emule_par2)
endif()

# ---------------------------------------------------------------------------
# Indexer — the shared newznab / torznab search client
# ---------------------------------------------------------------------------

emule_add_test(tst_IndexerParse FOLDER "Indexer" LIBRARIES eMule::Indexer)
emule_add_test(tst_IndexerQuery FOLDER "Indexer" LIBRARIES eMule::Indexer)
emule_add_test(tst_IndexerSearch FOLDER "Indexer" LIBRARIES eMule::Indexer)
emule_add_test(tst_IndexerPrefs FOLDER "Indexer" LIBRARIES eMule::Indexer yaml-cpp::yaml-cpp)
emule_add_test(tst_IndexerFeedMatch FOLDER "Indexer" LIBRARIES eMule::Indexer)
# Links eMule::Indexer only, on purpose: the poller reaches the Usenet queue
# through an injected sink, and if it ever reached in directly this would
# stop linking.
emule_add_test(tst_IndexerFeedPoller FOLDER "Indexer" LIBRARIES eMule::Indexer)

# Whole recorded indexer answers from EMULE_NZB_DIR -- the same directory the
# live NZB download test takes releases from. Offline (it only reads files), so
# it is not a live test; it simply skips where that variable is unset.
emule_add_test(tst_IndexerFeed FOLDER "Indexer" LIBRARIES eMule::Indexer eMule::Usenet)

# Source-level GUI checks — no widgets, no linking of the GUI target
emule_add_test(tst_MenuIcons FOLDER "GUI")

# Toolbar strip + skin profile parsing (MFC *.eMuleToolbar.kad02 / *.eMuleSkin.ini)
emule_add_test(tst_ToolbarSkin FOLDER "GUI"
    SOURCES tst_ToolbarSkin.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinEngine.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/ToolbarSkin.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            # knownTypeColor() falls back to the theme's role colours
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ClientIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Smileys.cpp")
target_include_directories(tst_ToolbarSkin PRIVATE "${CMAKE_SOURCE_DIR}/src/gui")
target_link_libraries(tst_ToolbarSkin PRIVATE eMule::Core Qt6::Widgets)

# Manifest skins: download, sha256, unpack into skins/<id>/, auto-update (loopback HTTP)
emule_add_test(tst_SkinInstaller FOLDER "GUI"
    SOURCES tst_SkinInstaller.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinInstaller.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinEngine.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/VersionChecker.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/SkinBrowserDialog.cpp")
target_include_directories(tst_SkinInstaller PRIVATE "${CMAKE_SOURCE_DIR}/src/gui")
target_link_libraries(tst_SkinInstaller PRIVATE eMule::Core Qt6::Widgets Qt6::Network archive_static)

# Transfer header click cycles lists (#171)
emule_add_test(tst_TransferToolbar FOLDER "GUI"
    SOURCES tst_TransferToolbar.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/controls/TransferToolbar.cpp")
target_include_directories(tst_TransferToolbar PRIVATE "${CMAKE_SOURCE_DIR}/src/gui")
target_link_libraries(tst_TransferToolbar PRIVATE eMule::Core Qt6::Widgets)

# Windows tray icon: lost by the shell, put back (Windows-only API)
if(WIN32)
    emule_add_test(tst_TrayIconWin FOLDER "GUI"
        SOURCES tst_TrayIconWin.cpp
                "${CMAKE_SOURCE_DIR}/src/gui/utils/TrayIconWin.cpp")
    target_include_directories(tst_TrayIconWin PRIVATE "${CMAKE_SOURCE_DIR}/src/gui")
    target_link_libraries(tst_TrayIconWin PRIVATE eMule::Core Qt6::Widgets)
endif()

# Kad window: graph of one incoming request
emule_add_test(tst_KadIncomingGraph FOLDER "GUI"
    SOURCES tst_KadIncomingGraph.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/controls/KadIncomingGraph.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/KadLookupGraph.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/Ed3kKadModels.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp")
target_include_directories(tst_KadIncomingGraph PRIVATE "${CMAKE_SOURCE_DIR}/src/gui")
target_link_libraries(tst_KadIncomingGraph PRIVATE eMule::Core Qt6::Widgets)

# Data file integration tests — verify real server.met / nodes.dat / .part loading
emule_add_test(tst_ServerMetData  FOLDER "DataFiles")
emule_add_test(tst_KadNodesData   FOLDER "DataFiles")
emule_add_test(tst_PartFileData   FOLDER "DataFiles")
emule_add_test(tst_SharedFileData FOLDER "DataFiles")
emule_add_test(tst_WebServicesData FOLDER "DataFiles"
    SOURCES tst_WebServicesData.cpp "${CMAKE_SOURCE_DIR}/src/gui/utils/WebServices.cpp")
target_include_directories(tst_WebServicesData PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_WebServicesData PRIVATE Qt6::Widgets)

# eD2K link import skip policy — pulls in IpcClient, which Ed2kLinkImporter.cpp calls into,
# and HttpCacheLinkImporter, which it hands ed2k://|httpcache| links to.
emule_add_test(tst_Ed2kLinkImporter FOLDER "Ipc"
    SOURCES tst_Ed2kLinkImporter.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Ed2kLinkImporter.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/TorrentLinks.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/HttpCacheLinkImporter.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/StatusBarNotifier.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp")
target_include_directories(tst_Ed2kLinkImporter PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_Ed2kLinkImporter PRIVATE eMule::Core eMule::Ipc Qt6::Widgets)

# Prev/Next walker behind the detail dialogs' arrow buttons. Depends on nothing but
# Qt Widgets, so the real ViewNavigation.cpp compiles straight against the stub pch.
emule_add_test(tst_ViewNavigation FOLDER "Gui"
    SOURCES tst_ViewNavigation.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ViewNavigation.cpp")
target_include_directories(tst_ViewNavigation PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_ViewNavigation PRIVATE Qt6::Widgets)

# The chooser behind Preview on a multi-file Usenet archive set. Driven through
# applyListing() with hand-built CBOR, so it needs the real dialog but no daemon.
emule_add_test(tst_UsenetArchiveEntryDialog FOLDER "Gui"
    SOURCES tst_UsenetArchiveEntryDialog.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/UsenetArchiveEntryDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/RememberedSizeDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp")
target_include_directories(tst_UsenetArchiveEntryDialog PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_UsenetArchiveEntryDialog PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# Mass Rename dialog driven through its mask (MorphXT CMassRenameDialog)
emule_add_test(tst_MassRenameDialog FOLDER "Gui"
    SOURCES tst_MassRenameDialog.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/MassRenameDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/RememberedSizeDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/SimpleCleanupDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp")
target_include_directories(tst_MassRenameDialog PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_MassRenameDialog PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# "ed3k Sets" (followed sets, live streams) driven with hand-built CBOR, no daemon
emule_add_test(tst_Ed3kSetsDialog FOLDER "Gui"
    SOURCES tst_Ed3kSetsDialog.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kSetsDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/AddEd3kFolderDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kFolderDetailDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/PasteTextDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/Ed3kFolderFiles.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/TorrentFileTree.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Ed3kFolderFile.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/IpcFeedback.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/MenuUtils.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kSellDialogs.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/RememberedSizeDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FolderPickerDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/FileCheckButtons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/StatusBarNotifier.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/UsenetQueueModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/FolderTreeModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/TreeLoadSpinner.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FolderLister.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ClientIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/RatingIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DiskWaitWatch.cpp")
target_include_directories(tst_Ed3kSetsDialog PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_Ed3kSetsDialog PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# hoster proxy: the Proxy cache node's rows and menu (proxy.md §10.1)
emule_add_test(tst_Ed3kProxyCacheView FOLDER "Gui"
    SOURCES tst_Ed3kProxyCacheView.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/panels/Ed3kProxyCacheView.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ViewSelection.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/MenuUtils.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp")
target_include_directories(tst_Ed3kProxyCacheView PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_Ed3kProxyCacheView PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# Shared Files › Hashing: the hash queue rows with progress per file
emule_add_test(tst_SharedHashingView FOLDER "Gui"
    SOURCES tst_SharedHashingView.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/panels/SharedHashingView.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileMissingNotice.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/StatusBarNotifier.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/MenuUtils.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp")
target_include_directories(tst_SharedHashingView PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_SharedHashingView PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# My ed3k Sets in the GUI (batch 15): the Create ed3k Set dialog and the set rows with their menu
emule_add_test(tst_Ed3kOwnSetDialog FOLDER "Gui"
    SOURCES tst_Ed3kOwnSetDialog.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kOwnSetDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/panels/Ed3kOwnSetsView.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Ed3kFolderFile.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kSellDialogs.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kSetAuthorDialogs.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/RememberedSizeDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/MenuUtils.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/SharedFilesFetch.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp")
target_include_directories(tst_Ed3kOwnSetDialog PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_Ed3kOwnSetDialog PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# The nodes.dat / server.met URL inputs: empty falls back to the default.
emule_add_test(tst_UrlPrefField FOLDER "Gui"
    SOURCES tst_UrlPrefField.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp")
target_include_directories(tst_UrlPrefField PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_UrlPrefField PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# The release details view. Same shape as the chooser above: driven through
# applyDetails() with hand-built CBOR, so no daemon and no panel.
emule_add_test(tst_UsenetDetailsDialog FOLDER "Gui"
    SOURCES tst_UsenetDetailsDialog.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/UsenetDetailsDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileMissingNotice.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ArchivePreviewPage.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ArchivePreviewLoader.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ArchivePreviewFile.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ArchivePreviewPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ListActivation.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/IpcFeedback.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FindInListDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/RememberedSizeDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/UsenetQueueModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/UsenetFileCheckList.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/FileCheckButtons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/UsenetProgressDelegate.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/BarShader.cpp"
            # The model marks a password-protected release with menuIcon().
            "${CMAKE_SOURCE_DIR}/src/gui/utils/MenuUtils.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/RatingIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/PreviewLauncher.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/StatusBarNotifier.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp")
target_include_directories(tst_UsenetDetailsDialog PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_UsenetDetailsDialog PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# Archive Preview: a local core's files read here, a remote core's listed and fetched
emule_add_test(tst_ArchivePreviewLoader FOLDER "Gui"
    SOURCES tst_ArchivePreviewLoader.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ArchivePreviewLoader.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ArchivePreviewPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ArchivePreviewFile.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileMissingNotice.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp")
target_include_directories(tst_ArchivePreviewLoader PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_ArchivePreviewLoader PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# "Move to ... ed3k Key" of many files: one answer, no full list fetch per reply (report 99).
emule_add_test(tst_Ed3kKeyMove FOLDER "Gui"
    SOURCES tst_Ed3kKeyMove.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/SharedFilesFetch.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp")
target_include_directories(tst_Ed3kKeyMove PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_Ed3kKeyMove PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# The Usenet queue model's progress bars and file checkboxes, off hand-built rows.
emule_add_test(tst_UsenetQueueModel FOLDER "Gui"
    SOURCES tst_UsenetQueueModel.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/UsenetQueueModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/RatingIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/MenuUtils.cpp")
target_include_directories(tst_UsenetQueueModel PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_UsenetQueueModel PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# Torrents tab sources only build with BitTorrent
if(EMULE_BITTORRENT)
    # The Torrents tab's row model and piece-map colours, off hand-built CBOR rows.
    emule_add_test(tst_TorrentListModel FOLDER "Gui"
        SOURCES tst_TorrentListModel.cpp
                "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/TorrentListModel.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/TorrentProgressDelegate.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/BarShader.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp")
    target_include_directories(tst_TorrentListModel PRIVATE
        "${CMAKE_SOURCE_DIR}/src/gui"
        "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
    target_link_libraries(tst_TorrentListModel PRIVATE
        eMule::Core eMule::Ipc Qt6::Widgets)

    # State filter, Peers/Trackers/Files pane and the Info/Activity/Options inspector,
    # off hand-built GetTorrentDetails maps. No daemon: the IPC client stays null.
    emule_add_test(tst_TorrentDetailsGui FOLDER "Gui"
        SOURCES tst_TorrentDetailsGui.cpp
                "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/TorrentFilterProxy.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/TorrentListModel.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/TorrentListsPane.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/TorrentFilesView.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/ClientIcons.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/TorrentFileTree.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/TorrentPieceGrid.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/TorrentProgressDelegate.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/BarShader.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/dialogs/TorrentDetailsDialog.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/dialogs/EditTrackersDialog.cpp"
                # Torrent Creator (#191) and the folder picker it opens
                "${CMAKE_SOURCE_DIR}/src/gui/dialogs/TorrentCreatorDialog.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FolderPickerDialog.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/TreeLoadSpinner.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/FolderTreeModel.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/FolderLister.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/dialogs/TorrentOptionsDialog.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/TorrentOptionsForm.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/dialogs/DetailDialog.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/dialogs/RememberedSizeDialog.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
                # DetailDialog opens client sheets and reports IPC failures
                "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ClientDetailDialog.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/IpcFeedback.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/MenuUtils.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/PanelPoller.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/StatusBarNotifier.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/TorrentLinks.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp")
    target_include_directories(tst_TorrentDetailsGui PRIVATE
        "${CMAKE_SOURCE_DIR}/src/gui"
        "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
    target_link_libraries(tst_TorrentDetailsGui PRIVATE
        eMule::Core eMule::Ipc Qt6::Widgets)
endif()

# Edit Trackers for many torrents (#143): the list rules, no libtorrent
emule_add_test(tst_BtTrackerList FOLDER "BitTorrent"
    SOURCES tst_BtTrackerList.cpp "${CMAKE_SOURCE_DIR}/src/bt/BtTrackerList.cpp")
target_include_directories(tst_BtTrackerList PRIVATE "${CMAKE_SOURCE_DIR}/src/bt")

# Magnet routing (BitTorrent vs eD2K) and .torrent drops. Pure string work.
emule_add_test(tst_TorrentLinks FOLDER "Gui"
    SOURCES tst_TorrentLinks.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/TorrentLinks.cpp")
target_include_directories(tst_TorrentLinks PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_TorrentLinks PRIVATE Qt6::Widgets)

# The category tab's filter proxy. Pure model plumbing -- no daemon, no panel,
# no widgets beyond QAbstractItemModel -- which is the whole reason the proxy was
# lifted out of TransferPanel.cpp where none of it could be reached.
emule_add_test(tst_CategoryFilterProxy FOLDER "Gui"
    SOURCES tst_CategoryFilterProxy.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/controls/CategoryFilterProxy.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/FilterEdit.cpp")
target_include_directories(tst_CategoryFilterProxy PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_CategoryFilterProxy PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# Client list selection across a poll refresh: a leaving client must not make Qt
# select its neighbour (issue #253). Real ClientListModel, no panel.
emule_add_test(tst_ClientSelection FOLDER "Gui"
    SOURCES tst_ClientSelection.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ViewNavigation.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ClientListModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ClientIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/PriorityText.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc"
            "${CMAKE_SOURCE_DIR}/resources/flags.qrc")
target_include_directories(tst_ClientSelection PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_ClientSelection PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# The Forwarding list (ed3k hop traffic) and the buddy icon of the client lists.
emule_add_test(tst_ForwardingList FOLDER "Gui"
    SOURCES tst_ForwardingList.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ClientListModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ForwardingListModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ClientIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/PriorityText.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc"
            "${CMAKE_SOURCE_DIR}/resources/flags.qrc")
target_include_directories(tst_ForwardingList PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_ForwardingList PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets Qt6::Test)

# Any list (Kad contacts, friends, IRC nicks, ...): removing the current row
# selects nothing else, as MFC DeleteItem.
emule_add_test(tst_NoNeighbourSelect FOLDER "Gui"
    SOURCES tst_NoNeighbourSelect.cpp)
target_include_directories(tst_NoNeighbourSelect PRIVATE "${CMAKE_SOURCE_DIR}/src/gui")
target_link_libraries(tst_NoNeighbourSelect PRIVATE Qt6::Widgets)

# Shift ranges as in MFC lists, kept over a refresh; the keyboard focus frame (issue #368).
emule_add_test(tst_RangeSelect FOLDER "Gui"
    SOURCES tst_RangeSelect.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FocusMarker.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ViewSelection.cpp")
target_include_directories(tst_RangeSelect PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_RangeSelect PRIVATE eMule::Core Qt6::Widgets)

# Columns that hold numbers must sort like numbers. Covers both halves of the
# fix: the shared item classes in controls/SortableItems.h, and the Qt::UserRole
# answers the models feed a QSortFilterProxyModel, plus the MFC colour cues the
# same models carry. Same standalone-source trick as tst_DownloadStatusText --
# no daemon, no panel.
emule_add_test(tst_ListSorting FOLDER "Gui"
    SOURCES tst_ListSorting.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/UsenetQueueModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ServerListModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/DownloadListModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ClientListModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/SearchResultsModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/IndexerResultsModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/KadContactsModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/KadSearchesModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/UploadStatusDelegate.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/DownloadProgressDelegate.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/BarShader.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ClientIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            # The Usenet model marks a password-protected release with menuIcon().
            "${CMAKE_SOURCE_DIR}/src/gui/utils/MenuUtils.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/PriorityText.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/RatingIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp"
            # the source state icons are asserted to exist
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc")
target_include_directories(tst_ListSorting PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_ListSorting PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# Country flags (IP2Country): flag icons, the Country column default, the models' "cc"
# plumbing, and saved header layouts surviving an appended column.
emule_add_test(tst_CountryFlags FOLDER "Gui"
    SOURCES tst_CountryFlags.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ClientListModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ServerListModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/KadContactsModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ClientIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/PriorityText.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc"
            "${CMAKE_SOURCE_DIR}/resources/flags.qrc")
target_include_directories(tst_CountryFlags PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_CountryFlags PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# uistate.yml search/transfer keys and the one-time import from QSettings (issue #25).
emule_add_test(tst_UiState FOLDER "Gui"
    SOURCES tst_UiState.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp")
target_include_directories(tst_UiState PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_UiState PRIVATE
    eMule::Core Qt6::Widgets)

# Smiley pop-up: recently used row, emoji groups, spaces around classic codes
emule_add_test(tst_SmileyPicker FOLDER "Gui"
    SOURCES tst_SmileyPicker.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/controls/SmileyPicker.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Smileys.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp")
target_include_directories(tst_SmileyPicker PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_SmileyPicker PRIVATE
    eMule::Core Qt6::Widgets)

# First start wizard: line type presets and the limits derived from them.
emule_add_test(tst_ConnectionPresets FOLDER "Gui"
    SOURCES tst_ConnectionPresets.cpp)
target_include_directories(tst_ConnectionPresets PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core")
target_link_libraries(tst_ConnectionPresets PRIVATE eMule::Core)

# List header column menu (MFC CMuleListCtrl): hide/show, default-hidden, persistence.
emule_add_test(tst_ListHeaderMenu FOLDER "Gui"
    SOURCES tst_ListHeaderMenu.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp")
target_include_directories(tst_ListHeaderMenu PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_ListHeaderMenu PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# A torrent/Usenet search result's Details, off hand-built inspection maps.
emule_add_test(tst_MetaResultDetailDialog FOLDER "Gui"
    SOURCES tst_MetaResultDetailDialog.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/MetaResultDetailDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/PreviewImageView.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/PreviewNfoView.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/PreviewTabView.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/TorrentFileTree.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/UsenetFileCheckList.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/FileCheckButtons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/DetailDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/RememberedSizeDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            # DetailDialog opens client sheets and reports IPC failures
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ClientDetailDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/IpcFeedback.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/MenuUtils.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/StatusBarNotifier.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp")
target_include_directories(tst_MetaResultDetailDialog PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_MetaResultDetailDialog PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# eNode torrent/Usenet/web rows in the result list, the Meta API account dialog
# and a web row's links dialog.
emule_add_test(tst_MetaSearchGui FOLDER "Gui"
    SOURCES tst_MetaSearchGui.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/WebLinksDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/FileCheckButtons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/RememberedSizeDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Ed2kLinkImporter.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/TorrentLinks.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/HttpCacheLinkImporter.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/StatusBarNotifier.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/SearchResultsModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/SearchResultsProxy.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/FilterEdit.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/MetaAccountDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/RatingIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/MenuUtils.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ViewSelection.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc"
            "${CMAKE_SOURCE_DIR}/resources/flags.qrc")
target_include_directories(tst_MetaSearchGui PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_MetaSearchGui PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# IP Filter dialog column layout (ListTableView); no daemon.
emule_add_test(tst_IPFilterDialog FOLDER "Gui"
    SOURCES tst_IPFilterDialog.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/IPFilterDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FindInListDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/IpcFeedback.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/RememberedSizeDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/StatusBarNotifier.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp")
target_include_directories(tst_IPFilterDialog PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_IPFilterDialog PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# The Hoster tab: package rows from pushed items, folder links. Pushes are emitted
# on an unconnected IpcClient, so no daemon.
if(EMULE_HOSTER_JD)
    emule_add_test(tst_HosterPanel FOLDER "Gui"
        SOURCES tst_HosterPanel.cpp
                "${CMAKE_SOURCE_DIR}/src/gui/panels/HosterPanel.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/FileMissingNotice.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/panels/Ed3kProxyCacheView.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/ViewSelection.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/panels/LinkGrabberPanel.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/panels/HosterUploadsPanel.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/ActionSidebar.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/StatusFilterBar.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/CategoryTabBar.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/dialogs/HosterPuzzleDialog.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/ListActivation.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FindInListDialog.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/MenuUtils.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/ContainerDrop.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/app/ClickNLoadServer.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/HosterIcons.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/HosterHostsDelegate.cpp"
                "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
                "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc"
                "${CMAKE_SOURCE_DIR}/resources/flags.qrc")
    target_include_directories(tst_HosterPanel PRIVATE
        "${CMAKE_SOURCE_DIR}/src/gui"
        "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
    target_link_libraries(tst_HosterPanel PRIVATE
        eMule::Core eMule::Ipc Qt6::Widgets)
endif()
# Add account dialogs: the site combo with the core's account plugins and favicons
emule_add_test(tst_HosterCombo FOLDER "Gui"
    SOURCES tst_HosterCombo.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/controls/HosterCombo.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/HosterIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/resources/flags.qrc")
target_include_directories(tst_HosterCombo PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_HosterCombo PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# The add/edit category dialog. Constructed directly with a DownloadCategory, so
# it needs the real dialog and DialogSizing but no daemon and no panel.
# The MFC-style settings tree of the ed3k Extended page.
emule_add_test(tst_OptionsTree FOLDER "Gui"
    SOURCES tst_OptionsTree.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/controls/OptionsTree.cpp")
target_include_directories(tst_OptionsTree PRIVATE "${CMAKE_SOURCE_DIR}/src/gui")
target_link_libraries(tst_OptionsTree PRIVATE Qt6::Widgets)

# Category tabs: a drag reorder goes to the core once; downloads dropped on a tab.
emule_add_test(tst_CategoryTabBar FOLDER "Gui"
    SOURCES tst_CategoryTabBar.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/controls/CategoryTabBar.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp")
target_include_directories(tst_CategoryTabBar PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_CategoryTabBar PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

emule_add_test(tst_CategoryDialog FOLDER "Gui"
    SOURCES tst_CategoryDialog.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            "${CMAKE_SOURCE_DIR}/resources/flags.qrc"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/CategoryDialog.cpp"
            # the Add Friend dialog rides along: same shape, same dependencies
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/AddFriendDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/AddSourceDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/NetworkInfoDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/RememberedSizeDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp")
target_include_directories(tst_CategoryDialog PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_CategoryDialog PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# Core connect script: quoting, bash 3.2 run against a stub app, pwsh parse if present.
emule_add_test(tst_CoreConnectScript FOLDER "Gui"
    SOURCES tst_CoreConnectScript.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/CoreScriptDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/RememberedSizeDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp")
target_include_directories(tst_CoreConnectScript PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_CoreConnectScript PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# The Options window's height budget. QStackedLayout's minimum is the MAX over its
# pages, so one page without a scroll area sets the window height for all eighteen --
# and the sidebar's grouping must not drift from the Page enum that uistate.yml stores.
# Compiles the real dialog; IpcClient is nullptr, so no daemon is involved -- which also
# makes it the place to check what the offline load path puts on the pages.
emule_add_test(tst_OptionsDialogSizing FOLDER "Gui"
    SOURCES tst_OptionsDialogSizing.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/SpinBoxWidth.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/OptionsDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/CoreScriptDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/PhonePairDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/QrLinkDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/qrcodegen/qrcodegen.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/OptionsSearch.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/RememberedSizeDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kOptionsPages.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/HosterCombo.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/HosterIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/OptionsTree.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/BtI2pPage.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/BtSecurityPage.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/TextFileEditDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ClientIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kFilterPage.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kSellPage.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kSellDialogs.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kStakeGroup.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kHidingGroup.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/Ed3kNameOpener.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/Ed3kLinkActions.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FirstStartWizard.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/PortTestDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/panels/StatisticsPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/AccordionSidebar.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/BarShader.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/StatsGraph.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileAssociation.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileMissingNotice.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/CoreAttachment.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/PanelPoller.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/StatusBarNotifier.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/IpcFeedback.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/WebServices.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/AutoStart.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/Ed2kSchemeHandler.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc")
target_include_directories(tst_OptionsDialogSizing PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_OptionsDialogSizing PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)
if(WIN32)
    target_link_libraries(tst_OptionsDialogSizing PRIVATE shell32)  # SHChangeNotify
    # offscreen finds no fonts by itself here: text is measured far too wide
    file(TO_CMAKE_PATH "$ENV{SystemRoot}/Fonts" EMULE_WIN_FONTS)
    set_property(TEST tst_OptionsDialogSizing APPEND PROPERTY ENVIRONMENT "QT_QPA_FONTDIR=${EMULE_WIN_FONTS}")
endif()

# The Statistics window's Usenet branch, fed a GetUsenetStats reply in wire shape.
emule_add_test(tst_StatisticsPanel FOLDER "Gui"
    SOURCES tst_StatisticsPanel.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/panels/StatisticsPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/StatsGraph.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/PanelPoller.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc")
target_include_directories(tst_StatisticsPanel PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_StatisticsPanel PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# Visibility-gated panel polling. Depends on nothing but Qt Widgets, same as above.
emule_add_test(tst_PanelPoller FOLDER "Gui"
    SOURCES tst_PanelPoller.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/PanelPoller.cpp")
target_include_directories(tst_PanelPoller PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_PanelPoller PRIVATE Qt6::Widgets)

# What counts as a droppable .nzb. Pure mime inspection, so the real source
# compiles standalone against the stub pch, same as above.
emule_add_test(tst_NzbDrop FOLDER "Gui"
    SOURCES tst_NzbDrop.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/NzbDrop.cpp")
target_include_directories(tst_NzbDrop PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_NzbDrop PRIVATE Qt6::Widgets)

# Links and collections in a drop.
emule_add_test(tst_LinkDrop FOLDER "Gui"
    SOURCES tst_LinkDrop.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/LinkDrop.cpp")
target_include_directories(tst_LinkDrop PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_LinkDrop PRIVATE eMule::Core Qt6::Widgets)

# What waits for the daemon on a cold start. ExternalLinkHandler owns one of these
# but cannot be tested itself — it reaches MainWindow — so the waiting rules were
# split out into a header the test can compile against on its own.
emule_add_test(tst_PendingOpenQueue FOLDER "Gui"
    SOURCES tst_PendingOpenQueue.cpp)
target_include_directories(tst_PendingOpenQueue PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_PendingOpenQueue PRIVATE Qt6::Widgets)

# One GUI per install dir and profile (issue #29): lock, key and the hand-over.
emule_add_test(tst_SingleInstance FOLDER "Gui"
    SOURCES tst_SingleInstance.cpp "${CMAKE_SOURCE_DIR}/src/gui/app/SingleInstance.cpp")
target_include_directories(tst_SingleInstance PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs"
    "${CMAKE_SOURCE_DIR}/src/gui")
target_link_libraries(tst_SingleInstance PRIVATE eMule::Core Qt6::Network)

# The .nzb file-type registration. Only the two generators are exercised — the
# Windows and Linux writers compile on their own platform only, so this is the
# whole of what a developer machine can check.
emule_add_test(tst_FileAssociation FOLDER "Gui"
    SOURCES tst_FileAssociation.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileAssociation.cpp")
target_include_directories(tst_FileAssociation PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_FileAssociation PRIVATE Qt6::Widgets)
if(WIN32)
    target_link_libraries(tst_FileAssociation PRIVATE shell32 advapi32)  # SHChangeNotify, RegOverridePredefKey
elseif(APPLE)
    target_link_libraries(tst_FileAssociation PRIVATE "-framework CoreServices")  # LaunchServices
endif()

# Downloads Status column — the daemon sends the raw enum token ("ready", "empty") and
# the model turns it into MFC's wording. Pure string/int mapping, so the real source
# compiles standalone against the stub pch.
emule_add_test(tst_DownloadStatusText FOLDER "Gui"
    SOURCES tst_DownloadStatusText.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/DownloadListModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ClientIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/PriorityText.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/RatingIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp")
target_include_directories(tst_DownloadStatusText PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_DownloadStatusText PRIVATE Qt6::Widgets)

# The ed3k rows of the download list (Ed3kDownloadRows) from hand-built CBOR: block runs as the
# eD2K bar's gaps, pending, sources per piece; painted by the eD2K bar painter.
emule_add_test(tst_Ed3kDownloadRows FOLDER "Gui"
    SOURCES tst_Ed3kDownloadRows.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/Ed3kDownloadRows.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/DownloadListModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/DownloadInfoRows.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/CategoryFilterProxy.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/FilterEdit.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/DownloadProgressDelegate.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/BarShader.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ClientIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/PriorityText.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/RatingIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc")   # #320: the candidate icon's bases
target_include_directories(tst_Ed3kDownloadRows PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_Ed3kDownloadRows PRIVATE Qt6::Widgets)

# GetDownloads with a serial: rows changed since the last reply, both sides
emule_add_test(tst_DownloadDelta FOLDER "Gui"
    SOURCES tst_DownloadDelta.cpp
            "${CMAKE_SOURCE_DIR}/src/daemon/DownloadDelta.cpp"
    LIBRARIES eMule::Ipc)
target_include_directories(tst_DownloadDelta PRIVATE
    "${CMAKE_SOURCE_DIR}/src/daemon"
    "${CMAKE_SOURCE_DIR}/src/gui")
target_link_libraries(tst_DownloadDelta PRIVATE Qt6::Widgets)

# The same for lists without a change counter (ed3k downloads, Known Clients)
emule_add_test(tst_RowDelta FOLDER "Gui"
    SOURCES tst_RowDelta.cpp
            "${CMAKE_SOURCE_DIR}/src/daemon/KnownClientRows.cpp"
    LIBRARIES eMule::Ipc)
target_include_directories(tst_RowDelta PRIVATE
    "${CMAKE_SOURCE_DIR}/src/daemon"
    "${CMAKE_SOURCE_DIR}/src/gui")
target_link_libraries(tst_RowDelta PRIVATE Qt6::Widgets)

# The shared-files list updated in place: diff of a new list, single-row pushes.
emule_add_test(tst_SharedFilesModel FOLDER "Gui"
    SOURCES tst_SharedFilesModel.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/DownloadListModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/FilterEdit.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/HashProgressBar.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/SharedFilesModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ClientIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/PriorityText.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/RatingIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc")
target_include_directories(tst_SharedFilesModel PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_SharedFilesModel PRIVATE Qt6::Widgets)

# Column-0 marks: the rating icon and the red "not what it claims" exclamation.
# Same standalone-source trick as tst_DownloadStatusText above.
emule_add_test(tst_FileMarks FOLDER "Gui"
    SOURCES tst_FileMarks.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ColumnTooltip.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/DownloadListModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/FilterEdit.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/SharedFilesModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ClientIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/PriorityText.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/RatingIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc")
target_include_directories(tst_FileMarks PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_FileMarks PRIVATE Qt6::Widgets)

# The Comments page and its editable subclass. Both are plain widgets over a details
# CBOR map — no daemon, no panel — so the real sources compile standalone against the
# stub pch, same trick as tst_FileMarks above.
emule_add_test(tst_CommentsPanel FOLDER "Gui"
    SOURCES tst_CommentsPanel.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/CommentsPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ViewSelection.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/CommentEditPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/RatingIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ListActivation.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FindInListDialog.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc")
target_include_directories(tst_CommentsPanel PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_CommentsPanel PRIVATE Qt6::Widgets)

# File Details on an 800x600 screen, and the ED2K Link page's HTML format (issue #36).
emule_add_test(tst_FileDetailDialog FOLDER "Gui"
    SOURCES tst_FileDetailDialog.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FileDetailDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/MediaInfoPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/LinkPage.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ArchivePreviewLoader.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ArchivePreviewFile.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileMissingNotice.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/DetailDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/RememberedSizeDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ClientDetailDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/CommentsPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ViewSelection.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/CommentEditPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ArchivePreviewPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/MetadataPage.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FindInListDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/IpcFeedback.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/StatusBarNotifier.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ListActivation.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/RatingIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc")
target_include_directories(tst_FileDetailDialog PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_FileDetailDialog PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets Qt6::Concurrent)

# Every dialog on an 800x600 screen: fits, and its minimum is what it needs (issue #36).
emule_add_test(tst_SmallScreenDialogs FOLDER "Gui"
    SOURCES tst_SmallScreenDialogs.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/AddFriendDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/AddSourceDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ArchivePreviewPage.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ArchivePreviewLoader.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ArchivePreviewFile.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ArchivePreviewPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/BugReportDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/RememberedSizeDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FirstStartWizard.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/PortTestDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/MetaAccountDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/SpinBoxWidth.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/OptionsDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/CoreScriptDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/PhonePairDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/QrLinkDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/qrcodegen/qrcodegen.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/OptionsSearch.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kOptionsPages.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/HosterCombo.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/HosterIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/OptionsTree.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/BtI2pPage.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/BtSecurityPage.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/TextFileEditDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ClientIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kFilterPage.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kSellPage.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kSellDialogs.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kStakeGroup.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kHidingGroup.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/Ed3kNameOpener.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/Ed3kLinkActions.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/TorrentCreatorDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/CheckComboBox.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FolderPickerDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/TreeLoadSpinner.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FolderLister.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ToolbarCustomizeDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/AccordionSidebar.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/LogTextView.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/LogWidget.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/StatsGraph.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/panels/StatisticsPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileAssociation.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/CoreAttachment.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/FitTextTabBar.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/PanelPoller.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/WebServices.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/AutoStart.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/Ed2kSchemeHandler.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/CategoryDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ClientDetailDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/CollectionCreateDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/CollectionViewDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/CommentEditPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/CommentsPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ViewSelection.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/CoreConnectDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/DetailDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FileDetailDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/LinkPage.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FindInListDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/ImportDownloadsDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/MetadataPage.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/NetworkInfoDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/NzbFileChooserDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/PasteTextDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/SearchDetailDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/Ed3kFolderFiles.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/TorrentFileTree.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/Ed3kSetsDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/UsenetArchiveEntryDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/UsenetDetailsDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileMissingNotice.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/WebLinksDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Ed2kLinkImporter.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/TorrentLinks.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/HttpCacheLinkImporter.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/BarShader.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/UsenetFileCheckList.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/FileCheckButtons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/UsenetProgressDelegate.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/UsenetQueueModel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/CountryFlags.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FileTypeIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/IpcFeedback.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ListActivation.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/MenuUtils.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/PreviewLauncher.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/RatingIcons.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/SharedFilesFetch.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/StatusBarNotifier.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/UiState.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/IpcClient.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/KnownCores.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc")
target_include_directories(tst_SmallScreenDialogs PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_SmallScreenDialogs PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)
if(WIN32)
    target_link_libraries(tst_SmallScreenDialogs PRIVATE shell32)  # SHChangeNotify
endif()

# Which tab a log line lands in (the ed3k tabs, their fallback to Log/Verbose).
emule_add_test(tst_LogWidget FOLDER "Gui"
    SOURCES tst_LogWidget.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinColors.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/LogWidget.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/LogTextView.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/FitTextTabBar.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp")
target_include_directories(tst_LogWidget PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_SOURCE_DIR}/src/ipc"
    "${CMAKE_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_LogWidget PRIVATE eMule::Core Qt6::Widgets)

# MFC list accelerators (Del/⌫, F2, clipboard, find) and the find-next state — the
# event filter and dialog compile standalone against the stub pch.
emule_add_test(tst_ListKeys FOLDER "Gui"
    SOURCES tst_ListKeys.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/ListActivation.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FitDialog.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ContentScrollArea.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DialogSizing.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/dialogs/FindInListDialog.cpp")
target_include_directories(tst_ListKeys PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_ListKeys PRIVATE eMule::Core Qt6::Widgets)   # thePrefs: menu key hints

# Slow-disk hint (DiskWaitWatch, TreeLoadSpinner) and FolderLister's worker-thread path checks
emule_add_test(tst_DiskWaitWatch FOLDER "Gui"
    SOURCES tst_DiskWaitWatch.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/DiskWaitWatch.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/FolderLister.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/TreeLoadSpinner.cpp")
target_include_directories(tst_DiskWaitWatch PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_DiskWaitWatch PRIVATE
    eMule::Core eMule::Ipc Qt6::Widgets)

# Tray icon download meter — pure painting, so the real source compiles standalone.
emule_add_test(tst_TrayMeterIcon FOLDER "Gui"
    SOURCES tst_TrayMeterIcon.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/controls/TrayMeterIcon.cpp")
target_include_directories(tst_TrayMeterIcon PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_TrayMeterIcon PRIVATE Qt6::Widgets)

# App/tray donkey: Santa hat season, resources of every variant
emule_add_test(tst_AppIcon FOLDER "Gui"
    SOURCES tst_AppIcon.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/AppIcon.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/app/SkinIcons.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc")
target_include_directories(tst_AppIcon PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_AppIcon PRIVATE Qt6::Widgets)

# Taskbar / Dock download progress -- state rules, cache, Dock icon painting.
# Only the platform-free source; the native backends are not compiled in.
emule_add_test(tst_TaskbarProgress FOLDER "Gui"
    SOURCES tst_TaskbarProgress.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/utils/TaskbarProgress.cpp")
target_include_directories(tst_TaskbarProgress PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_TaskbarProgress PRIVATE Qt6::Widgets)
# Its numbers, summed over every network by the daemon
emule_add_test(tst_DownloadProgress FOLDER "Ipc"
    SOURCES tst_DownloadProgress.cpp "${CMAKE_SOURCE_DIR}/src/daemon/DownloadProgress.cpp"
            "${CMAKE_SOURCE_DIR}/src/daemon/UsenetBridge.cpp"
    LIBRARIES eMule::Core eMule::Usenet)
target_include_directories(tst_DownloadProgress PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
# Why a download is slow, and its sources summed per network
emule_add_test(tst_DownloadInsight FOLDER "Ipc"
    SOURCES tst_DownloadInsight.cpp "${CMAKE_SOURCE_DIR}/src/daemon/SourceSummary.cpp"
    LIBRARIES eMule::Core)
target_include_directories(tst_DownloadInsight PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
# The configured indexers in an "All Networks" search
emule_add_test(tst_IndexerBlend FOLDER "Indexer"
    SOURCES tst_IndexerBlend.cpp "${CMAKE_SOURCE_DIR}/src/daemon/IndexerBlend.cpp"
    LIBRARIES eMule::Core eMule::Indexer eMule::Usenet)
target_include_directories(tst_IndexerBlend PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")

# Link codec shared by the Server Info, chat and IRC panes — header-only, so nothing
# but the test itself is compiled. Widgets is for QTextDocument: one case replays the
# rich-text parse a QTextBrowser does.
# Chat tab colours: joins soft, someone's message red with the toolbar "!"
emule_add_test(tst_IrcTabActivity FOLDER "Gui"
    SOURCES tst_IrcTabActivity.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/panels/IrcPanel.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ChatFindBar.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Appearance.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc")
target_include_directories(tst_IrcTabActivity PRIVATE "${CMAKE_SOURCE_DIR}/src/gui")
target_link_libraries(tst_IrcTabActivity PRIVATE eMule::Core eMule::Ipc Qt6::Widgets)

# Search name box history: Del / Ctrl+Del in the drop-down, context menu, Options reset
emule_add_test(tst_SearchHistory FOLDER "Gui"
    SOURCES tst_SearchHistory.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/panels/SearchPanel.cpp"
            "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc")
target_include_directories(tst_SearchHistory PRIVATE "${CMAKE_SOURCE_DIR}/src/gui")
target_link_libraries(tst_SearchHistory PRIVATE eMule::Core eMule::Ipc Qt6::Widgets)

emule_add_test(tst_TextLinks FOLDER "Ipc"
    SOURCES tst_TextLinks.cpp
            "${CMAKE_SOURCE_DIR}/src/core/utils/SmileyCodes.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/utils/Smileys.cpp")
target_include_directories(tst_TextLinks PRIVATE "${CMAKE_SOURCE_DIR}/src/gui")
target_link_libraries(tst_TextLinks PRIVATE Qt6::Widgets)

# Tail-following log pane (Server Info, Log, IRC, chat) — the real source compiles
# standalone against the stub pch.
emule_add_test(tst_LogTextView FOLDER "Gui"
    SOURCES tst_LogTextView.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/controls/LogTextView.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/LogTextView.h")
target_include_directories(tst_LogTextView PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_LogTextView PRIVATE Qt6::Widgets)

# Find bar of the chat panes (Ctrl+F), over the real log pane
emule_add_test(tst_ChatFindBar FOLDER "Gui"
    SOURCES tst_ChatFindBar.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ChatFindBar.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/ChatFindBar.h"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/LogTextView.cpp"
            "${CMAKE_SOURCE_DIR}/src/gui/controls/LogTextView.h")
target_include_directories(tst_ChatFindBar PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_ChatFindBar PRIVATE Qt6::Widgets)

# Click'n'Load 2 on port 9666 of the GUI (hoster.md): real loopback sockets on a free
# port, a handler in place of the Hoster tab.
emule_add_test(tst_ClickNLoadServer FOLDER "Gui"
    SOURCES tst_ClickNLoadServer.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/ClickNLoadServer.cpp")
target_include_directories(tst_ClickNLoadServer PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_ClickNLoadServer PRIVATE eMule::Core Qt6::Network Qt6::Widgets)

# Version manifest parsing. VersionChecker's statics are pure, so no reply is needed.
# src/gui comes first on the include path, so VersionChecker.cpp picks up the real
# emuleqt pch.h — which pulls in QApplication, hence Widgets.
emule_add_test(tst_VersionChecker FOLDER "Ipc"
    SOURCES tst_VersionChecker.cpp
            "${CMAKE_SOURCE_DIR}/src/gui/app/VersionChecker.cpp")
target_include_directories(tst_VersionChecker PRIVATE
    "${CMAKE_SOURCE_DIR}/src/gui"
    "${CMAKE_CURRENT_SOURCE_DIR}/stubs")
target_link_libraries(tst_VersionChecker PRIVATE Qt6::Network Qt6::Widgets)

# core/app/VersionManifest: download entries (url, sha256, size) for the auto-updater
emule_add_test(tst_VersionManifest FOLDER "Ipc")

# emulecored --autoupdate: args, schedule, download + hand-over against a local server.
# Compiles the daemon source standalone.
emule_add_test(tst_AutoUpdater FOLDER "Daemon"
    SOURCES tst_AutoUpdater.cpp "${CMAKE_SOURCE_DIR}/src/daemon/AutoUpdater.cpp")
target_include_directories(tst_AutoUpdater PRIVATE "${CMAKE_SOURCE_DIR}/src/daemon")
target_link_libraries(tst_AutoUpdater PRIVATE Qt6::Network)

# emuleqt-updater (no Qt itself): archive overlay + rollback, pid wait, dmg swap,
# usage. Runs the built exe; EMULEQT_UPDATER env overrides the path.
emule_add_test(tst_Updater FOLDER "Daemon")
add_dependencies(tst_Updater emuleqt-updater)
target_compile_definitions(tst_Updater PRIVATE EMULEQT_UPDATER_PATH=$<TARGET_FILE:emuleqt-updater>)
set_tests_properties(tst_Updater PROPERTIES TIMEOUT 180)

# Live network integration tests (requires real network connectivity)
#
# Per-function budgets are set through the test's ENVIRONMENT, not as a compile
# definition: QtTest reads QTEST_FUNCTION_TIMEOUT from the environment at run
# time, so `target_compile_definitions(... QTEST_FUNCTION_TIMEOUT=N)` compiles
# cleanly and changes nothing — a long live case then dies at Qt's 300 s default
# with "Received a fatal error". APPEND, so emule_add_test's QT_QPA_PLATFORM
# survives.
if(EMULE_LIVE_TESTS)
    # RESOURCE_LOCK ed2k_port: these bind the fixed EMULE_TCP_PORT/EMULE_UDP_PORT from
    # .env, so under ctest -j only one at a time
    emule_add_test(tst_KadLiveNetwork FOLDER "LiveNetwork")
    set_tests_properties(tst_KadLiveNetwork PROPERTIES LABELS "live" TIMEOUT 360 RESOURCE_LOCK ed2k_port)

    # Runs every case once per cache server it can reach, and skips the rest:
    # EMULE_HTTPCACHE_URL / EMULE_HTTPCACHE_KEY name one that is already running,
    # HTTPCACHE_GO_CMD a binary the test starts itself. Unset, it skips entirely.
    #
    # Both backends together take ~1.2s against localhost. The budget is sized for
    # an EMULE_HTTPCACHE_URL pointing somewhere real instead: 60s per case still
    # moves the 9.28 MB part over a link an order of magnitude slower than a LAN.
    emule_add_test(tst_HttpCacheLive FOLDER "LiveNetwork")
    set_tests_properties(tst_HttpCacheLive PROPERTIES LABELS "live" TIMEOUT 120)
    set_property(TEST tst_HttpCacheLive APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=60000")

    emule_add_test(tst_FileDownloadLive FOLDER "LiveNetwork")
    set_tests_properties(tst_FileDownloadLive PROPERTIES LABELS "live" TIMEOUT 960 RESOURCE_LOCK ed2k_port)
    set_property(TEST tst_FileDownloadLive APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=960000")

    emule_add_test(tst_ServerDownloadLive FOLDER "LiveNetwork")
    set_tests_properties(tst_ServerDownloadLive PROPERTIES LABELS "live" TIMEOUT 120)
    set_property(TEST tst_ServerDownloadLive APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=120000")

    emule_add_test(tst_ServerGlobalSearchLive FOLDER "LiveNetwork")
    set_tests_properties(tst_ServerGlobalSearchLive PROPERTIES LABELS "live" TIMEOUT 120)
    set_property(TEST tst_ServerGlobalSearchLive APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=120000")

    emule_add_test(tst_ServerConnectLive FOLDER "LiveNetwork")
    set_tests_properties(tst_ServerConnectLive PROPERTIES LABELS "live" TIMEOUT 320 RESOURCE_LOCK ed2k_port)
    set_property(TEST tst_ServerConnectLive APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=240000")

    emule_add_test(tst_ServerLocalTest FOLDER "LiveNetwork")
    set_tests_properties(tst_ServerLocalTest PROPERTIES LABELS "live" TIMEOUT 180)
    set_property(TEST tst_ServerLocalTest APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=120000")

    emule_add_test(tst_IrcLiveConnect FOLDER "LiveNetwork")
    set_tests_properties(tst_IrcLiveConnect PROPERTIES LABELS "live" TIMEOUT 30)
    set_property(TEST tst_IrcLiveConnect APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=30000")

    # Proxy page vs a real proxy (report 34): HTTP, BitTorrent, IRC. Needs
    # EMULE_TEST_PROXY (socks5://user:pass@host:port) in .env, skips without it.
    emule_add_test(tst_ProxyLive FOLDER "LiveNetwork" LIBRARIES eMule::Bt)
    set_tests_properties(tst_ProxyLive PROPERTIES LABELS "live" TIMEOUT 400)
    set_property(TEST tst_ProxyLive APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=180000")

    # Needs EMULE_INDEXER_APIKEY / _URL / _QUERY, from .env or the environment,
    # and skips without them. Nothing about the account is checked in — no key,
    # and no indexer URL either; see the header comment in the test.
    # Gated like every other live test: a search spends the user's paid API
    # quota, so a default `ctest` must not be able to reach it.
    emule_add_test(tst_IndexerLiveSearch FOLDER "Indexer" LIBRARIES eMule::Indexer)
    set_tests_properties(tst_IndexerLiveSearch PROPERTIES LABELS "live" TIMEOUT 120)

    emule_add_test(tst_UsenetLiveConnect FOLDER "LiveNetwork" LIBRARIES eMule::Usenet)
    set_tests_properties(tst_UsenetLiveConnect PROPERTIES LABELS "live" TIMEOUT 120)
    set_property(TEST tst_UsenetLiveConnect APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=60000")

    emule_add_test(tst_UsenetLiveFetch FOLDER "LiveNetwork" LIBRARIES eMule::Usenet)
    set_tests_properties(tst_UsenetLiveFetch PROPERTIES LABELS "live" TIMEOUT 1200)
    set_property(TEST tst_UsenetLiveFetch APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=900000")

    # Every .nzb in EMULE_NZB_DIR, downloaded through the real queue and
    # unpacked. Skips without EMULE_NNTP_HOST / EMULE_NZB_DIR; see the header
    # comment. Sized for a multi-GB release on a slow line -- the test's own
    # per-release budget (EMULE_NZB_TIMEOUT_MIN) is what normally stops it.
    emule_add_test(tst_UsenetLiveDownload FOLDER "LiveNetwork" LIBRARIES eMule::Usenet)
    set_tests_properties(tst_UsenetLiveDownload PROPERTIES LABELS "live" TIMEOUT 7200)
    set_property(TEST tst_UsenetLiveDownload APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=3600000")

    # The same releases, previewed while they download. Cheap by comparison: it
    # fetches the head of one file, not the release.
    emule_add_test(tst_UsenetLivePreview FOLDER "LiveNetwork" LIBRARIES eMule::Usenet)
    set_tests_properties(tst_UsenetLivePreview PROPERTIES LABELS "live" TIMEOUT 1800)
    set_property(TEST tst_UsenetLivePreview APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=900000")

    # search Details › Images: posted images + video head frames per .nzb
    emule_add_test(tst_UsenetLivePreviewImages FOLDER "LiveNetwork" LIBRARIES eMule::Usenet)
    set_tests_properties(tst_UsenetLivePreviewImages PROPERTIES LABELS "live" TIMEOUT 1800)
    set_property(TEST tst_UsenetLivePreviewImages APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=900000")

    emule_add_test(tst_SmtpSendEmail FOLDER "LiveNetwork")
    set_tests_properties(tst_SmtpSendEmail PROPERTIES LABELS "live" TIMEOUT 60)
    set_property(TEST tst_SmtpSendEmail APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=60000")

    emule_add_test(tst_PortTestLive FOLDER "LiveNetwork")
    set_tests_properties(tst_PortTestLive PROPERTIES LABELS "live" TIMEOUT 60 RESOURCE_LOCK ed2k_port)
    set_property(TEST tst_PortTestLive APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=60000")

    emule_add_test(tst_PortMapLive FOLDER "LiveNetwork")
    set_tests_properties(tst_PortMapLive PROPERTIES LABELS "live" TIMEOUT 90)
    set_property(TEST tst_PortMapLive APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=60000")
endif()