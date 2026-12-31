# emuleed3k — the ed3k node (packmule) static library
# Needs libs/packmule and cargo: packmule_ffi is built by cargo (QMAKE_PRE_LINK of the
# daemon is not used; run `cargo build --release -p packmule-ffi` in libs/packmule
# first, or build with CMake). See docs/ed3k-module.md.

TEMPLATE = lib
CONFIG  += staticlib c++2b
TARGET   = emuleed3k

QT += core network httpserver
QT -= gui

PACKMULE = $$PWD/../../libs/packmule
INCLUDEPATH += $$PWD $$PWD/.. $$PWD/../core $$PWD/../usenet $$PWD/../bt $$PACKMULE/crates/packmule-ffi/include

DEFINES += EMULE_HAVE_ED3K=1
# BitTorrent: always on, as CMake EMULE_BITTORRENT (the torrent join links emulebt)
DEFINES += EMULE_HAVE_BITTORRENT=1 \
    TORRENT_USE_OPENSSL TORRENT_USE_LIBCRYPTO TORRENT_SSL_PEERS \
    BOOST_ASIO_NO_DEPRECATED BOOST_ASIO_ENABLE_CANCELIO BOOST_SYSTEM_USE_UTF8

unix: LIBS += -lcrypto
win32 {
    DEFINES += NOMINMAX WIN32_LEAN_AND_MEAN
    OPENSSL_DIR = $$(OPENSSL_DIR)
    isEmpty(OPENSSL_DIR): OPENSSL_DIR = "C:/Program Files/OpenSSL-Win64"
    INCLUDEPATH += "$$OPENSSL_DIR/include"
    LIBS += -L"$$OPENSSL_DIR/lib" -lcrypto
}

SOURCES += \
    Ed3kBootstrap.cpp \
    Ed3kBrowse.cpp \
    Ed3kCredit.cpp \
    Ed3kDownloads.cpp \
    Ed3kDownloadsWeb.cpp \
    Ed3kSearch.cpp \
    Ed3kChain.cpp \
    Ed3kDecline.cpp \
    Ed3kDeclineUrls.cpp \
    Ed3kFilters.cpp \
    Ed3kPowerShare.cpp \
    Ed3kCandidateFeeds.cpp \
    Ed3kCandidateSearch.cpp \
    Ed3kCandidates.cpp \
    Ed3kUploads.cpp \
    Ed3kFriends.cpp \
    Ed3kRoomMedia.cpp \
    Ed3kRooms.cpp \
    Ed3kSets.cpp \
    Ed3kPlainCopies.cpp \
    Ed3kOwnSets.cpp \
    Ed3kSealedOpener.cpp \
    Ed3kSetManifest.cpp \
    Ed3kLive.cpp \
    Ed3kLiveBroadcast.cpp \
    Ed3kBlobFiles.cpp \
    Ed3kLiveFiles.cpp \
    Ed3kRoomDirectory.cpp \
    Ed3kRoomList.cpp \
    Ed3kRoomFiles.cpp \
    Ed3kPaid.cpp \
    Ed3kPaidSeller.cpp \
    Ed3kProxy.cpp \
    Ed3kProxyBudget.cpp \
    Ed3kProxyBuyer.cpp \
    Ed3kProxyLinkFilter.cpp \
    Ed3kProxyPlan.cpp \
    Ed3kProxyStore.cpp \
    Ed3kHosterJoin.cpp \
    Ed3kHosterUpload.cpp \
    Ed3kHosterUploadJobs.cpp \
    Ed3kHosterCatalog.cpp \
    Ed3kLinkGrabber.cpp \
    Ed3kHosterUnpack.cpp \
    Ed3kArchiveContents.cpp \
    Ed3kAliasHelpers.cpp \
    Ed3kHttp.cpp \
    Ed3kHide.cpp \
    Ed3kJoinBase.cpp \
    Ed3kKeyFile.cpp \
    Ed3kLan.cpp \
    Ed3kNames.cpp \
    Ed3kPlumbing.cpp \
    Ed3kSession.cpp \
    Ed3kShared.cpp \
    Ed3kHttpServe.cpp \
    Ed3kMediaFiles.cpp \
    Ed3kMediaSeeds.cpp \
    Ed3kMediaServer.cpp \
    Ed3kSiteCache.cpp \
    Ed3kSiteServer.cpp \
    Ed3kStore.cpp \
    Ed3kTorrentJoin.cpp \
    Ed3kUsenetJoin.cpp

HEADERS += \
    Ed3kBootstrap.h \
    Ed3kBrowse.h \
    Ed3kCredit.h \
    Ed3kDownloads.h \
    Ed3kSearch.h \
    Ed3kChain.h \
    Ed3kCold.h \
    Ed3kDecline.h \
    Ed3kDeclineUrls.h \
    Ed3kFilters.h \
    Ed3kPowerShare.h \
    Ed3kCandidateFeeds.h \
    Ed3kCandidateSearch.h \
    Ed3kCandidates.h \
    Ed3kUploads.h \
    Ed3kFfi.h \
    Ed3kFriends.h \
    Ed3kRoomMedia.h \
    Ed3kRooms.h \
    Ed3kSets.h \
    Ed3kPlainCopies.h \
    Ed3kOwnSets.h \
    Ed3kSealedOpener.h \
    Ed3kSetManifest.h \
    Ed3kLive.h \
    Ed3kLiveBroadcast.h \
    Ed3kBlobFiles.h \
    Ed3kLiveFiles.h \
    Ed3kRoomDirectory.h \
    Ed3kRoomList.h \
    Ed3kRoomFiles.h \
    Ed3kPaid.h \
    Ed3kPaidSeller.h \
    Ed3kProxy.h \
    Ed3kProxyBudget.h \
    Ed3kProxyBuyer.h \
    Ed3kProxyLinkFilter.h \
    Ed3kProxyPlan.h \
    Ed3kProxyStore.h \
    Ed3kProto.h \
    Ed3kHosterJoin.h \
    Ed3kHosterUpload.h \
    Ed3kHosterUploadJobs.h \
    Ed3kHosterCatalog.h \
    Ed3kLinkGrabber.h \
    Ed3kHosterUnpack.h \
    Ed3kArchiveContents.h \
    Ed3kAliasHelpers.h \
    Ed3kHttp.h \
    Ed3kHide.h \
    Ed3kJoinBase.h \
    Ed3kKeyFile.h \
    Ed3kLan.h \
    Ed3kNames.h \
    Ed3kPlumbing.h \
    Ed3kSession.h \
    Ed3kShared.h \
    Ed3kHttpServe.h \
    Ed3kMediaFiles.h \
    Ed3kMediaSeeds.h \
    Ed3kMediaServer.h \
    Ed3kSiteCache.h \
    Ed3kSiteServer.h \
    Ed3kStore.h \
    Ed3kTorrentJoin.h \
    Ed3kResolver.h \
    Ed3kUsenetJoin.h

# Hoster resolver: on by default, as CMake EMULE_HOSTER_JD. `qmake CONFIG+=no_emule_hoster_jd` turns it off
!no_emule_hoster_jd {
    DEFINES += EMULE_HAVE_HOSTER_JD=1
    SOURCES += Ed3kFfmpegTool.cpp Ed3kJavaRuntime.cpp Ed3kJdResolver.cpp Ed3kResolverUpdater.cpp
    HEADERS += Ed3kFfmpegTool.h Ed3kJavaRuntime.h Ed3kJdResolver.h Ed3kResolverUpdater.h
}
