# ---------------------------------------------------------------------------
# libemuleed3k — the ed3k node (packmule, Rust) in the daemon
#
# A peer of eMule::Core, eMule::Usenet and eMule::Bt. ed3k -> core is fine (Log,
# Preferences); core -> ed3k must never happen. Only emulecored links this; the
# GUI talks IPC. packmule::ffi comes from libs/packmule/crates/packmule-ffi
# (top-level EMULE_ED3K). See docs/ed3k-module.md.
# ---------------------------------------------------------------------------

file(GLOB_RECURSE ED3K_SOURCES CONFIGURE_DEPENDS "*.cpp" "*.h")
# MSBuild (.sln) output in debug/ release/: its moc_*.cpp clash with AUTOMOC
list(FILTER ED3K_SOURCES EXCLUDE REGEX "^${CMAKE_CURRENT_SOURCE_DIR}/(debug|release)/")
# EMULE_HOSTER_JD off: no JDownloader resolver and no Java runtime lookup
if(NOT EMULE_HOSTER_JD)
    list(FILTER ED3K_SOURCES EXCLUDE REGEX "/(Ed3kJdResolver|Ed3kJavaRuntime|Ed3kFfmpegTool|Ed3kResolverUpdater)\\.(cpp|h)$")
endif()
# EMULE_HOSTER_UPLOAD off: no uploads to hosters (the files are guarded too, for qmake/MSBuild)
if(NOT EMULE_HOSTER_UPLOAD)
    list(FILTER ED3K_SOURCES EXCLUDE REGEX "/Ed3kHosterUpload[A-Za-z]*\\.(cpp|h)$")
endif()

add_library(emuleed3k STATIC ${ED3K_SOURCES})
add_library(eMule::Ed3k ALIAS emuleed3k)

target_include_directories(emuleed3k
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/.."
)

target_link_libraries(emuleed3k
    PUBLIC
        Qt6::Core
        Qt6::Network
        # Ed3kSiteServer: the local website server (name.md §6.2)
        Qt6::HttpServer
        eMule::Core
        # Ed3kUsenetJoin: the usenet join (usenet-join-host.md); ed3k -> usenet only
        eMule::Usenet
        # PUBLIC: Ed3kSession.h hands out ed3k::Engine (E2: usenet join)
        packmule::ffi
    PRIVATE
        OpenSSL::Crypto
)

# ed3k.hpp: Event conversion + poll bodies only in Ed3kFfiImpl.cpp, not inline in every TU
target_compile_definitions(emuleed3k PUBLIC ED3K_HPP_EXTERN_EVENTS)

# Ed3kHosterUpload: the lockerup worker's Qt binding (libs/lockerup/bindings/qt)
if(EMULE_HOSTER_UPLOAD AND TARGET lockerup::qt)
    target_link_libraries(emuleed3k PUBLIC lockerup::qt)
endif()

# Ed3kTorrentJoin: the torrent join (torrent-join.md Part C); ed3k -> bt only
if(TARGET eMule::Bt)
    target_link_libraries(emuleed3k PUBLIC eMule::Bt)
endif()

# Ed3kKeyFile: the owner-only DACL of secret files (SetNamedSecurityInfoW)
if(WIN32)
    target_link_libraries(emuleed3k PRIVATE advapi32)
endif()

# ed3k.hpp's templates push Ed3kSession.cpp over MSVC's 2^16 sections (C1128)
if(MSVC)
    target_compile_options(emuleed3k PRIVATE /bigobj)
    # each TU needs GBs for ed3k.hpp; 5 at once hit C1060 (out of heap) on CI
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS emuleed3k_compile=2)
    set_property(TARGET emuleed3k PROPERTY JOB_POOL_COMPILE emuleed3k_compile)
endif()

# -- Precompiled header ---------------------------------------------------------
# Not under ccache: CI's ccache can't cache PCH TUs (MSVC: uncacheable), a cache hit beats it
if(NOT CMAKE_CXX_COMPILER_LAUNCHER MATCHES "ccache")
    target_precompile_headers(emuleed3k PRIVATE
        <algorithm>
        <array>
        <chrono>
        <cstdint>
        <functional>
        <memory>
        <optional>
        <span>
        <string>
        <vector>
        <QByteArray>
        <QDateTime>
        <QHash>
        <QList>
        <QObject>
        <QPointer>
        <QString>
        <QStringList>
        <QTimer>
        "${CMAKE_CURRENT_SOURCE_DIR}/Ed3kFfi.h"
    )
    # must read ed3k.hpp with ED3K_HPP_IMPLEMENTATION set
    set_source_files_properties(Ed3kFfiImpl.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
endif()

set_target_properties(emuleed3k PROPERTIES FOLDER "Libraries")
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" FILES ${ED3K_SOURCES})
