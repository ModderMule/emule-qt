# emulecored — Headless daemon executable

TEMPLATE = app
CONFIG  += console c++2b
CONFIG  -= app_bundle
TARGET   = emulecored

QT += core network multimedia httpserver protobuf sql
QT -= gui

INCLUDEPATH += \
    $$PWD/.. \
    $$PWD/../core \
    $$PWD/../ipc \
    $$PWD/../indexer \
    $$PWD/../usenet \
    $$PWD/../bt

# Order matters for a single-pass linker: a static library must come before the
# ones it depends on. usenet and indexer both use core.
LIBS += \
    -L$$OUT_PWD/../bt      -lemulebt \
    -L$$OUT_PWD/../usenet  -lemuleusenet \
    -L$$OUT_PWD/../indexer -lemuleindexer \
    -L$$OUT_PWD/../core    -lemulecore \
    -L$$OUT_PWD/../ipc     -lemuleipc

# QUIC NAT-T: ngtcp2 + ngtcp2_crypto_ossl, OpenSSL >= 3.5
DEFINES += EMULE_HAVE_QUIC_NATT=1
# BitTorrent: always on, as CMake EMULE_BITTORRENT (libtorrent-rasterbar >= 2.1 installed)
DEFINES += EMULE_HAVE_BITTORRENT=1
# Hoster resolver: on by default, as CMake EMULE_HOSTER_JD. `qmake CONFIG+=no_emule_hoster_jd` turns it off
!no_emule_hoster_jd: DEFINES += EMULE_HAVE_HOSTER_JD=1

# ed3k (packmule): when libs/packmule exists, as CMake EMULE_ED3K. packmule_ffi from
# `cargo build --release -p packmule-ffi` in libs/packmule (target/release)
PACKMULE = $$PWD/../../libs/packmule
exists($$PACKMULE/Cargo.toml) {
    DEFINES += EMULE_HAVE_ED3K=1
    INCLUDEPATH += $$PWD/../ed3k $$PACKMULE/crates/packmule-ffi/include
    LIBS = -L$$OUT_PWD/../ed3k -lemuleed3k $$LIBS
    unix: LIBS += -L$$PACKMULE/target/release -lpackmule_ffi -liconv
    macx: LIBS += -framework Security
    win32: LIBS += -L$$PACKMULE/target/release -lpackmule_ffi -lbcrypt -ladvapi32 -lntdll -luserenv -ldbghelp -lole32 -lcrypt32
}

# Third-party libraries (system-installed or from CMake build)
unix {
    LIBS += -ltorrent-rasterbar -lngtcp2_crypto_ossl -lngtcp2 -lssl -lcrypto -lz -lminiupnpc -lyaml-cpp -larchive -lmaxminddb
}
macx {
    LIBS += -framework IOKit -framework CoreFoundation -framework CoreServices
}
linux {
    QT += dbus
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

    # an old libssl costs QUIC NAT-T only, not the start (cmake/Ngtcp2.cmake, #206)
    msvc: LIBS += -ldelayimp
    msvc: QMAKE_LFLAGS += /DELAYLOAD:ngtcp2_crypto_ossl.dll /IGNORE:4199
    LIBS += \
        -L"$$OPENSSL_DIR/lib" -ltorrent-rasterbar -lngtcp2_crypto_ossl -lngtcp2 -lssl -lcrypto \
        -L"$$ZLIB_DIR/lib" -lzlib \
        -L"$$MINIUPNPC_DIR/lib" -lminiupnpc \
        -L"$$YAMLCPP_DIR/lib" -lyaml-cpp \
        -L"$$LIBARCHIVE_DIR/lib" -larchive \
        -lmaxminddb \
        -lws2_32 -liphlpapi
}

SOURCES += \
    CliIpcClient.cpp \
    CommandLineExec.cpp \
    CoreNotifierBridge.cpp \
    DaemonApp.cpp \
    ApiEventFeeder.cpp \
    BtBridge.cpp \
    BtShareGuard.cpp \
    BtUploadFilter.cpp \
    DownloadDelta.cpp \
    KnownClientRows.cpp \
    BtCreateBridge.cpp \
    BtFileIndex.cpp \
    LandedCategories.cpp \
    MemoryLog.cpp \
    LandedFiles.cpp \
    SharedFileOrigins.cpp \
    Ed3kBridge.cpp \
    Ed3kFriendsBridge.cpp \
    Ed3kRoomsBridge.cpp \
    Ed3kNamesBridge.cpp \
    PortTestRunner.cpp \
    Ed3kCreditBridge.cpp \
    Ed3kDownloadsBridge.cpp \
    Ed3kSetsBridge.cpp \
    Ed3kPaidBridge.cpp \
    Ed3kPaidSellerBridge.cpp \
    Ed3kOwnSetsBridge.cpp \
    Ed3kProxyBridge.cpp \
    Ed3kHosterUploadBridge.cpp \
    Ed3kFiltersBridge.cpp \
    Ed3kUploadsBridge.cpp \
    SingleTransfer.cpp \
    DownloadProgress.cpp \
    Ed3kHideBridge.cpp \
    IpcStreamBridge.cpp \
    Ed3kTunnelBridge.cpp \
    Ed3kHosterBridge.cpp \
    ArchiveContentsBridge.cpp \
    ArchiveRecoveryJob.cpp \
    ArchiveListingBridge.cpp \
    ArchiveCopies.cpp \
    DaemonApiBackend.cpp \
    DownloadMover.cpp \
    DaemonHosterWebBackend.cpp \
    DaemonEd3kWebBackend.cpp \
    DaemonIndexerWebBackend.cpp \
    IndexerGrab.cpp \
    DaemonMetaGrabWebBackend.cpp \
    DaemonTorrentWebBackend.cpp \
    DaemonUsenetWebBackend.cpp \
    IpcClientHandler.cpp \
    IpcClientHandlerMeta.cpp \
    IpcListenWatch.cpp \
    IpcServer.cpp \
    IpcTlsIdentity.cpp \
    main.cpp \
    MetaRowFiles.cpp \
    MetaSearchService.cpp \
    AutoUpdater.cpp \
    PowerManager.cpp \
    UsenetBridge.cpp \
    UsenetRetryGrabber.cpp \
    BandwidthCoordinator.cpp \
    ScheduleNetworkBridge.cpp \
    CompletionRunner.cpp \
    WinShutdownHandler.cpp

HEADERS += \
    CliIpcClient.h \
    CommandLineExec.h \
    CoreNotifierBridge.h \
    DaemonApp.h \
    ApiEventFeeder.h \
    BtBridge.h \
    BtShareGuard.h \
    BtUploadFilter.h \
    DownloadDelta.h \
    KnownClientRows.h \
    RowDelta.h \
    BtCreateBridge.h \
    BtFileIndex.h \
    LandedCategories.h \
    MemoryLog.h \
    LandedFiles.h \
    SharedFileOrigins.h \
    Ed3kBridge.h \
    Ed3kOffGate.h \
    Ed3kFriendsBridge.h \
    Ed3kRoomsBridge.h \
    Ed3kNamesBridge.h \
    PortTestRunner.h \
    Ed3kCreditBridge.h \
    Ed3kDownloadsBridge.h \
    Ed3kSetsBridge.h \
    Ed3kPaidBridge.h \
    Ed3kPaidSellerBridge.h \
    Ed3kOwnSetsBridge.h \
    Ed3kProxyBridge.h \
    Ed3kHosterUploadBridge.h \
    Ed3kFiltersBridge.h \
    Ed3kUploadsBridge.h \
    SingleTransfer.h \
    DownloadProgress.h \
    Ed3kHideBridge.h \
    IpcStreamBridge.h \
    Ed3kTunnelBridge.h \
    Ed3kHosterBridge.h \
    ArchiveContentsBridge.h \
    DaemonApiBackend.h \
    DownloadMover.h \
    DaemonHosterWebBackend.h \
    DaemonEd3kWebBackend.h \
    BridgeAsk.h \
    DaemonIndexerWebBackend.h \
    IndexerGrab.h \
    DaemonMetaGrabWebBackend.h \
    DaemonTorrentWebBackend.h \
    DaemonUsenetWebBackend.h \
    IpcClientHandler.h \
    IpcListenWatch.h \
    IpcServer.h \
    IpcTlsIdentity.h \
    MetaRowFiles.h \
    MetaSearchService.h \
    AutoUpdater.h \
    PowerManager.h \
    UsenetBridge.h \
    UsenetRetryGrabber.h \
    BandwidthCoordinator.h \
    ScheduleNetworkBridge.h \
    CompletionRunner.h \
    WinShutdownHandler.h

# generated eNode Meta API messages (core.pro)
INCLUDEPATH += $$OUT_PWD/../core/enodemeta_proto
