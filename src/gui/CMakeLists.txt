# ---------------------------------------------------------------------------
# emuleqt — GUI application executable
#
# Links against libemulecore + Qt6::Widgets.
#
# Everything but app/main.cpp lives in the static lib emulegui, so tests link
# the objects instead of compiling their own copies.
# ---------------------------------------------------------------------------

# -- Sub-module source lists ------------------------------------------------

# Module 21: Main application shell
file(GLOB_RECURSE APP_SOURCES      CONFIGURE_DEPENDS "app/*.cpp"      "app/*.h")

# Module 22: Tab/page panels
file(GLOB_RECURSE PANEL_SOURCES    CONFIGURE_DEPENDS "panels/*.cpp"   "panels/*.h")

# Module 23: Custom controls
file(GLOB_RECURSE CONTROL_SOURCES  CONFIGURE_DEPENDS "controls/*.cpp" "controls/*.h")

# Module 24: Dialogs
file(GLOB_RECURSE DIALOG_SOURCES   CONFIGURE_DEPENDS "dialogs/*.cpp"  "dialogs/*.h")

# Module 25: Graphics utilities
file(GLOB_RECURSE GFX_SOURCES      CONFIGURE_DEPENDS "graphics/*.cpp" "graphics/*.h")

# Module 26: GUI utilities
file(GLOB_RECURSE GUI_UTIL_SOURCES  CONFIGURE_DEPENDS "utils/*.cpp"    "utils/*.h")

# BitTorrent off: no Torrents tab, so its panel, model and dialogs stay out.
# TorrentLinks stays: the link classifiers still need to tell a BT magnet apart.
# TorrentListModel + TorrentProgressDelegate stay: the Hoster panel uses them.
if(NOT EMULE_BITTORRENT)
    set(_emule_bt_gui_files
        "panels/TorrentPanel"
        "controls/TorrentFilterProxy"
        "controls/TorrentFilesView"
        "controls/TorrentListsPane"
        "controls/TorrentPieceGrid"
        "controls/TorrentOptionsForm"
        "dialogs/AddTorrentDialog"
        "dialogs/BtI2pPage"
        "dialogs/BtSecurityPage"
        "dialogs/EditTrackersDialog"
        "dialogs/TorrentCreatorDialog"
        "dialogs/TorrentDetailsDialog"
        "dialogs/TorrentOptionsDialog"
        "utils/TorrentAdd")
    foreach(_f IN LISTS _emule_bt_gui_files)
        foreach(_list PANEL_SOURCES CONTROL_SOURCES DIALOG_SOURCES GUI_UTIL_SOURCES)
            list(REMOVE_ITEM ${_list}
                "${CMAKE_CURRENT_SOURCE_DIR}/${_f}.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/${_f}.h")
        endforeach()
    endforeach()
endif()

# Hoster resolver off (EMULE_HOSTER_JD): no Hoster tab and no puzzle dialog. The Hoster
# options page stays: it holds "publish hoster links", which applies without a resolver too.
if(NOT EMULE_HOSTER_JD)
    foreach(_f "panels/HosterPanel" "panels/LinkGrabberPanel" "panels/HosterPriority" "dialogs/HosterPuzzleDialog"
             "dialogs/HosterProxyDialog" "dialogs/AddLinksDialog")
        foreach(_list PANEL_SOURCES DIALOG_SOURCES)
            list(REMOVE_ITEM ${_list}
                "${CMAKE_CURRENT_SOURCE_DIR}/${_f}.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/${_f}.h")
        endforeach()
    endforeach()
endif()

# -- Qt resources -----------------------------------------------------------

set(RESOURCES
    "${CMAKE_SOURCE_DIR}/resources/emuleqt.qrc"
    "${CMAKE_SOURCE_DIR}/resources/flags.qrc"
)

# -- GUI library + executable ------------------------------------------------

set(GUI_MAIN "${CMAKE_CURRENT_SOURCE_DIR}/app/main.cpp")
set(GUI_LIB_SOURCES
    ${APP_SOURCES}
    ${PANEL_SOURCES}
    ${CONTROL_SOURCES}
    ${DIALOG_SOURCES}
    ${GFX_SOURCES}
    ${GUI_UTIL_SOURCES}
)
list(REMOVE_ITEM GUI_LIB_SOURCES "${GUI_MAIN}")

add_library(emulegui STATIC ${GUI_LIB_SOURCES})
add_library(eMule::Gui ALIAS emulegui)

target_include_directories(emulegui
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

# EMULE_HAVE_BITTORRENT: inherited from the top-level switch; the GUI never links eMule::Bt

target_link_libraries(emulegui
    PUBLIC
        eMule::Core
        eMule::Ipc
        Qt6::Widgets
        Qt6::Multimedia
        Qt6::Network
        yaml-cpp::yaml-cpp
        eMule::CommonSettings
)

# Resources stay in the exe: rcc objects in a static lib need Q_INIT_RESOURCE
qt_add_executable(emuleqt
    "${GUI_MAIN}"
    ${RESOURCES}
)

# Whole archive: the exe keeps every object, as when it compiled them itself
target_link_libraries(emuleqt
    PRIVATE
        "$<LINK_LIBRARY:WHOLE_ARCHIVE,emulegui>"
        eMule::CommonSettings
)

if(APPLE)
    # objc: NSApp activation in utils/AppActivation.cpp
    target_link_libraries(emulegui PUBLIC "-framework IOKit" "-framework CoreFoundation" "-framework CoreServices" "-framework CoreGraphics" objc)
elseif(WIN32)
    # SHChangeNotify in FileAssociation.cpp -- Qt happens to drag shell32 in, but
    # not by contract. ole32/uuid: ITaskbarList3 in TaskbarProgressWin.cpp.
    target_link_libraries(emulegui PUBLIC shell32 ole32 uuid)

    # Explorer / taskbar icon + version info. Without it the exe has no icon of its own.
    emule_add_win_resources(emuleqt "${CMAKE_SOURCE_DIR}/resources/emuleqt.rc")
elseif(LINUX)
    # Launcher progress (TaskbarProgressUnity.cpp)
    find_package(Qt6 REQUIRED COMPONENTS DBus)
    target_link_libraries(emulegui PUBLIC Qt6::DBus)
endif()

# macOS bundle icon
if(APPLE)
    set(MULE_ICNS "${CMAKE_SOURCE_DIR}/resources/icons/Mule.icns")
    target_sources(emuleqt PRIVATE "${MULE_ICNS}")
    set_source_files_properties("${MULE_ICNS}" PROPERTIES
        MACOSX_PACKAGE_LOCATION Resources)
    # localized display name "eMuleQt" for the emuleqt.app bundle (Info.plist.in)
    set(MULE_INFOPLIST_STRINGS "${CMAKE_SOURCE_DIR}/resources/macos/en.lproj/InfoPlist.strings")
    target_sources(emuleqt PRIVATE "${MULE_INFOPLIST_STRINGS}")
    set_source_files_properties("${MULE_INFOPLIST_STRINGS}" PROPERTIES
        MACOSX_PACKAGE_LOCATION Resources/en.lproj)
endif()

# macOS bundle settings
# LSMinimumSystemVersion in Info.plist.in: the release workflows set the
# deployment target; a dev build has none and gets Qt's own floor.
set(EMULE_MACOS_MIN_VERSION "13.0")
if(CMAKE_OSX_DEPLOYMENT_TARGET)
    set(EMULE_MACOS_MIN_VERSION "${CMAKE_OSX_DEPLOYMENT_TARGET}")
endif()
set_target_properties(emuleqt PROPERTIES
    MACOSX_BUNDLE TRUE
    MACOSX_BUNDLE_BUNDLE_NAME "eMule Qt"
    MACOSX_BUNDLE_GUI_IDENTIFIER "org.emule.emuleqt"
    MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.in"
    MACOSX_BUNDLE_ICON_FILE "Mule.icns"
    MACOSX_BUNDLE_COPYRIGHT "Copyright (C) eMuleQt team. GPL-2.0"
    MACOSX_BUNDLE_INFO_STRING "eMule Qt ${PROJECT_VERSION}, eMuleQt team, https://emule-qt.org"
    WIN32_EXECUTABLE TRUE
)

# Dev builds: keep the helpers inside emuleqt.app current. The GUI launches the
# emulecored next to itself first, so a copy left by bundle-macos.sh went stale.
# Path built by hand: a genex naming emuleqt here would make it depend on itself.
if(APPLE)
    get_property(_emule_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    if(_emule_multi_config)
        set(_emule_bundle_dir "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/emuleqt.app/Contents")
    else()
        set(_emule_bundle_dir "${CMAKE_CURRENT_BINARY_DIR}/emuleqt.app/Contents")
    endif()
    set(_emule_bundle_cmds
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_emule_bundle_dir}/MacOS"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:emulecored> "${_emule_bundle_dir}/MacOS/emulecored")
    if(TARGET emuleqt-mcp)
        list(APPEND _emule_bundle_cmds
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:emuleqt-mcp> "${_emule_bundle_dir}/MacOS/emuleqt-mcp")
    endif()
    if(TARGET emuleqt-updater)
        list(APPEND _emule_bundle_cmds
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:emuleqt-updater> "${_emule_bundle_dir}/MacOS/emuleqt-updater")
    endif()
    if(TARGET specialdlp)
        list(APPEND _emule_bundle_cmds
            COMMAND ${CMAKE_COMMAND} -E make_directory "${_emule_bundle_dir}/Frameworks"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:specialdlp> "${_emule_bundle_dir}/Frameworks/libspecialdlp.dylib")
    endif()
    add_custom_target(emuleqt_bundle_helpers ${_emule_bundle_cmds}
        COMMENT "Refreshing helpers in emuleqt.app"
        VERBATIM)
    set_target_properties(emuleqt_bundle_helpers PROPERTIES FOLDER "Gui")
    if(TARGET emuleqt-updater)
        add_dependencies(emuleqt_bundle_helpers emuleqt-updater)
    endif()
    add_dependencies(emuleqt emuleqt_bundle_helpers)
endif()

# -- Precompiled header -------------------------------------------------------
# Independent PCH for the GUI — cannot REUSE_FROM emulecore because emuleqt
# links Qt6::Widgets (different include paths / compile flags).
target_precompile_headers(emulegui PRIVATE
    # C++ standard library
    <algorithm>
    <vector>
    # Qt Core
    <QByteArray>
    <QCborArray>
    <QCborMap>
    <QDateTime>
    <QList>
    <QObject>
    <QString>
    <QStringList>
    <QTimer>
    # Qt Widgets (GUI-specific, high frequency)
    <QAbstractTableModel>
    <QApplication>
    <QDialog>
    <QFont>
    <QHBoxLayout>
    <QHeaderView>
    <QIcon>
    <QLabel>
    <QLineEdit>
    <QMenu>
    <QPainter>
    <QPushButton>
    <QSortFilterProxyModel>
    <QSplitter>
    <QTreeView>
    <QVBoxLayout>
    <QWidget>
)

# -- Translations (i18n) ----------------------------------------------------
# Compile any .ts files found in lang/ into .qm. To extract strings or add
# languages, use: ./scripts/localize.sh
#
# lrelease writes the .qm flat into <build>/src/gui/. That is not one of the
# shipped layouts, so a locally-built binary finds them only through the absolute
# EMULE_DEV_LANG_DIR baked in by cmake/CompilerSettings.cmake -- keep the two in
# step. Relocating them here is not worth it: qt_standard_project_setup() creates
# the lrelease target in the *root* scope, so the OUTPUT_LOCATION source property
# set here is never read; the QM_OUTPUT_DIRECTORY argument (Qt 6.9+) would work.
#
# QM_FILES_OUTPUT_VARIABLE looks unused but must stay -- passing it is what stops
# qt_add_translations embedding the .qm into the binary at :/i18n/ instead of
# writing them out as files.

file(GLOB TS_FILES "${CMAKE_SOURCE_DIR}/lang/emuleqt_*.ts")
if(TS_FILES)
    find_package(Qt6 REQUIRED COMPONENTS LinguistTools)
    # SOURCES: the strings live in emulegui, the exe only has main.cpp
    qt_add_translations(emuleqt
        TS_FILES ${TS_FILES}
        SOURCES "${GUI_MAIN}" ${GUI_LIB_SOURCES}
        QM_FILES_OUTPUT_VARIABLE QM_FILES
    )
endif()

set_target_properties(emulegui PROPERTIES FOLDER "Gui")

# Source groups for IDE navigation
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" FILES
    ${APP_SOURCES} ${PANEL_SOURCES} ${CONTROL_SOURCES}
    ${DIALOG_SOURCES} ${GFX_SOURCES} ${GUI_UTIL_SOURCES}
)