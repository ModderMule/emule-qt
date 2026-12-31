# emuleqt — GUI application

TEMPLATE = app
CONFIG  += c++2b
TARGET   = emuleqt

QT += core gui widgets network multimedia protobuf sql

INCLUDEPATH += \
    $$PWD/.. \
    $$PWD/../core \
    $$PWD/../ipc

LIBS += \
    -L$$OUT_PWD/../core -lemulecore \
    -L$$OUT_PWD/../ipc  -lemuleipc

# QUIC NAT-T: ngtcp2 + ngtcp2_crypto_ossl, OpenSSL >= 3.5
DEFINES += EMULE_HAVE_QUIC_NATT=1

# Third-party libraries
unix {
    LIBS += -lngtcp2_crypto_ossl -lngtcp2 -lssl -lcrypto -lz -lminiupnpc -lyaml-cpp -larchive -lmaxminddb
}
unix:!macx {
    QT += dbus
}
macx {
    LIBS += -framework IOKit -framework CoreFoundation -framework CoreServices -lobjc
    ICON = ../../resources/icons/eMule.icns
    QMAKE_INFO_PLIST = Info.plist.in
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
        -L"$$OPENSSL_DIR/lib" -lngtcp2_crypto_ossl -lngtcp2 -lssl -lcrypto \
        -L"$$ZLIB_DIR/lib" -lzlib \
        -L"$$MINIUPNPC_DIR/lib" -lminiupnpc \
        -L"$$YAMLCPP_DIR/lib" -lyaml-cpp \
        -L"$$LIBARCHIVE_DIR/lib" -larchive \
        -lmaxminddb \
        -lws2_32 -liphlpapi -lole32 -luuid
}

RESOURCES += ../../resources/emuleqt.qrc
RESOURCES += ../../resources/flags.qrc

TRANSLATIONS += \
    ../../lang/emuleqt_en.ts \
    ../../lang/emuleqt_de_DE.ts \
    ../../lang/emuleqt_es_ES.ts \
    ../../lang/emuleqt_fr_FR.ts \
    ../../lang/emuleqt_it_IT.ts \
    ../../lang/emuleqt_ja_JP.ts \
    ../../lang/emuleqt_ko_KR.ts \
    ../../lang/emuleqt_nl_NL.ts \
    ../../lang/emuleqt_pl_PL.ts \
    ../../lang/emuleqt_pt_BR.ts \
    ../../lang/emuleqt_ru_RU.ts \
    ../../lang/emuleqt_zh_CN.ts \
    ../../lang/emuleqt_zh_TW.ts

SOURCES += \
    app/AppIcon.cpp \
    app/AutoStart.cpp \
    app/CommandLineExec.cpp \
    app/Ed2kSchemeHandler.cpp \
    app/CoreAttachment.cpp \
    app/CoreStartWatch.cpp \
    app/SingleInstance.cpp \
    app/IpcClient.cpp \
    app/KnownCores.cpp \
    app/Ed3kLiveWatch.cpp \
    app/Ed3kNameOpener.cpp \
    app/main.cpp \
    app/MainWindow.cpp \
    app/MiniMuleWidget.cpp \
    controls/SpeedLimitPopup.cpp \
    controls/SpeedLimitWidget.cpp \
    utils/AppActivation.cpp \
    app/UiState.cpp \
    app/VersionChecker.cpp \
    app/ToolbarButtonSizer.cpp \
    app/SkinInstaller.cpp \
    dialogs/SkinBrowserDialog.cpp \
    app/ClickNLoadServer.cpp \
    controls/AccordionSidebar.cpp \
    controls/ActionSidebar.cpp \
    controls/ClientListModel.cpp \
    controls/ChatFindBar.cpp \
    controls/ForwardingListModel.cpp \
    controls/ContactsGraph.cpp \
    controls/ContentScrollArea.cpp \
    controls/CheckComboBox.cpp \
    controls/HosterCombo.cpp \
    utils/HosterIcons.cpp \
    controls/OptionsTree.cpp \
    controls/CategoryFilterProxy.cpp \
    controls/CategoryTabBar.cpp \
    controls/FitTextTabBar.cpp \
    controls/DownloadListModel.cpp \
    controls/FolderTreeModel.cpp \
    controls/TreeLoadSpinner.cpp \
    controls/BarShader.cpp \
    controls/DownloadProgressDelegate.cpp \
    controls/Ed3kDownloadRows.cpp \
    controls/PreviewImageView.cpp \
    controls/PreviewNfoView.cpp \
    controls/PreviewTabView.cpp \
    controls/UsenetFileCheckList.cpp \
    controls/UsenetProgressDelegate.cpp \
    controls/FriendListModel.cpp \
    controls/KadContactHistogram.cpp \
    controls/KadContactsModel.cpp \
    controls/KadIncomingGraph.cpp \
    controls/KadLookupGraph.cpp \
    controls/KadSearchesModel.cpp \
    controls/LogWidget.cpp \
    controls/IndexerResultsModel.cpp \
    controls/SearchResultsModel.cpp \
    controls/ServerListModel.cpp \
    controls/SharedFilesModel.cpp \
    controls/SharedPartsDelegate.cpp \
    controls/StatsGraph.cpp \
    controls/TransferToolbar.cpp \
    dialogs/AddFriendDialog.cpp \
    dialogs/IntegrationsPage.cpp \
    dialogs/UploadsPage.cpp \
    dialogs/AutomationPage.cpp \
    dialogs/Ed3kHosterUploadDialog.cpp \
    dialogs/Ed3kHosterUploadPage.cpp \
    dialogs/CategoryDialog.cpp \
    dialogs/ArchivePreviewPage.cpp \
    dialogs/MediaInfoDialog.cpp \
    dialogs/MediaInfoPage.cpp \
    dialogs/ArchivePreviewLoader.cpp \
    dialogs/ArchivePreviewPanel.cpp \
    dialogs/ClientDetailDialog.cpp \
    dialogs/CommentEditPanel.cpp \
    dialogs/CommentsPanel.cpp \
    dialogs/CoreConnectDialog.cpp \
    dialogs/CoreScriptDialog.cpp \
    dialogs/TextFileEditDialog.cpp \
    dialogs/PhonePairDialog.cpp \
    dialogs/QrLinkDialog.cpp \
    utils/qrcodegen/qrcodegen.cpp \
    utils/ArchivePreviewFile.cpp \
    dialogs/DetailDialog.cpp \
    dialogs/RememberedSizeDialog.cpp \
    dialogs/FitDialog.cpp \
    dialogs/FileDetailDialog.cpp \
    dialogs/FindInListDialog.cpp \
    dialogs/FirstStartWizard.cpp \
    dialogs/LegacyImportPage.cpp \
    dialogs/ImportDownloadsDialog.cpp \
    dialogs/IPFilterDialog.cpp \
    dialogs/MetadataPage.cpp \
    dialogs/NetworkInfoDialog.cpp \
    dialogs/OptionsDialog.cpp \
    dialogs/OptionsSearch.cpp \
    dialogs/Ed3kOptionsPages.cpp \
    dialogs/Ed3kFilterPage.cpp \
    dialogs/Ed3kDeclineDialog.cpp \
    dialogs/Ed3kOwnSetDialog.cpp \
    dialogs/Ed3kSetAuthorDialogs.cpp \
    dialogs/Ed3kSellDialogs.cpp \
    dialogs/Ed3kSellPage.cpp \
    dialogs/Ed3kStakeGroup.cpp \
    dialogs/Ed3kHidingGroup.cpp \
    dialogs/Ed3kSetsDialog.cpp \
    dialogs/AddNzbFilesDialog.cpp \
    dialogs/Ed3kJoinFilesDialog.cpp \
    dialogs/NzbFileChooserDialog.cpp \
    dialogs/AddNzbUrlDialog.cpp \
    dialogs/MetaAccountDialog.cpp \
    utils/ClientIcons.cpp \
    utils/CountryFlags.cpp \
    utils/MassRenameAction.cpp \
    utils/MoveDownloadsAction.cpp \
    utils/CreditDownloadMenu.cpp \
    utils/Ed3kLinkMenu.cpp \
    utils/DiskWaitWatch.cpp \
    utils/FolderLister.cpp \
    utils/MetaResultActions.cpp \
    utils/ArchiveContentsIpc.cpp \
    utils/TaskbarProgress.cpp \
    utils/TaskbarProgressMac.cpp \
    utils/TaskbarProgressUnity.cpp \
    utils/TaskbarProgressWin.cpp \
    dialogs/PasteLinksDialog.cpp \
    dialogs/MassRenameDialog.cpp \
    dialogs/FolderPickerDialog.cpp \
    dialogs/PasteTextDialog.cpp \
    dialogs/SimpleCleanupDialog.cpp \
    utils/TorrentLinks.cpp \
    utils/ContainerDrop.cpp \
    dialogs/WebLinksDialog.cpp \
    dialogs/ArchiveContentsDialog.cpp \
    dialogs/PeerPreviewDialog.cpp \
    dialogs/SearchDetailDialog.cpp \
    dialogs/MetaResultDetailDialog.cpp \
    controls/FileCheckButtons.cpp \
    controls/ArchiveContentsView.cpp \
    controls/TorrentFileTree.cpp \
    dialogs/UsenetArchiveEntryDialog.cpp \
    dialogs/UsenetDetailsDialog.cpp \
    panels/IrcPanel.cpp \
    panels/IrcPanelEd3k.cpp \
    panels/ChatChannelView.cpp \
    panels/Ed3kOwnSetsView.cpp \
    panels/Ed3kProxyCacheView.cpp \
    panels/Ed3kRoomMediaView.cpp \
    panels/Ed3kRoomTab.cpp \
    panels/Ed3kRoomFinder.cpp \
    panels/Ed3kRoomList.cpp \
    panels/KadPanel.cpp \
    panels/KadPanelBase.cpp \
    panels/Ed2kKadPanel.cpp \
    panels/Ed3kKadPanel.cpp \
    controls/Ed3kKadModels.cpp \
    panels/ChatNetwork.cpp \
    panels/MessagesPanel.cpp \
    panels/SearchPanel.cpp \
    panels/ServerPanel.cpp \
    panels/SharedFilesPanel.cpp \
    panels/StatisticsPanel.cpp \
    panels/TransferPanel.cpp

HEADERS += \
    app/AppIcon.h \
    app/AutoStart.h \
    app/CommandLineExec.h \
    app/Ed2kSchemeHandler.h \
    app/CoreAttachment.h \
    app/CoreStartWatch.h \
    app/SingleInstance.h \
    app/IpcClient.h \
    app/KnownCores.h \
    app/Ed3kLiveWatch.h \
    app/Ed3kNameOpener.h \
    app/MainWindow.h \
    app/MiniMuleWidget.h \
    controls/SpeedLimitPopup.h \
    controls/SpeedLimitWidget.h \
    utils/AppActivation.h \
    app/PendingOpenQueue.h \
    app/UiState.h \
    app/VersionChecker.h \
    app/ToolbarButtonSizer.h \
    app/SkinInstaller.h \
    dialogs/SkinBrowserDialog.h \
    app/ClickNLoadServer.h \
    controls/AccordionSidebar.h \
    controls/ActionSidebar.h \
    controls/AbstractListView.h \
    controls/ElidedLabel.h \
    controls/LocalTextBrowser.h \
    utils/PlainMessageBox.h \
    controls/HighSpeedCreditsLabel.h \
    controls/SortableItems.h \
    controls/ListSortClick.h \
    dialogs/FileDetailsMerge.h \
    controls/SortArrowStyle.h \
    controls/ClientListModel.h \
    controls/ChatFindBar.h \
    controls/ForwardingListModel.h \
    controls/ContactsGraph.h \
    controls/ContentScrollArea.h \
    controls/CheckComboBox.h \
    controls/HosterCombo.h \
    utils/HosterIcons.h \
    controls/OptionsTree.h \
    controls/CategoryFilterProxy.h \
    controls/CategoryTabBar.h \
    controls/FitTextTabBar.h \
    controls/DownloadListModel.h \
    controls/RowReply.h \
    controls/RowStore.h \
    controls/FolderTreeModel.h \
    controls/TreeLoadSpinner.h \
    controls/DownloadProgressDelegate.h \
    controls/Ed3kDownloadRows.h \
    controls/BarShader.h \
    controls/ChangedRows.h \
    controls/PartBarPainter.h \
    controls/PreviewImageView.h \
    controls/PreviewNfoView.h \
    controls/PreviewTabView.h \
    controls/UsenetFileCheckList.h \
    controls/UsenetProgressDelegate.h \
    controls/FriendListModel.h \
    controls/KadContactHistogram.h \
    controls/KadContactsModel.h \
    controls/KadIncomingGraph.h \
    controls/KadLookupGraph.h \
    controls/KadSearchesModel.h \
    controls/KnownTypeStyle.h \
    controls/LogWidget.h \
    controls/IndexerResultsModel.h \
    controls/SearchResultsModel.h \
    controls/ServerListModel.h \
    controls/SharedFilesModel.h \
    controls/SharedPartsDelegate.h \
    controls/StatsGraph.h \
    controls/TransferToolbar.h \
    dialogs/AddFriendDialog.h \
    dialogs/IntegrationsPage.h \
    dialogs/UploadsPage.h \
    dialogs/AutomationPage.h \
    dialogs/Ed3kHosterUploadDialog.h \
    dialogs/Ed3kHosterUploadPage.h \
    dialogs/CategoryDialog.h \
    dialogs/ArchivePreviewPage.h \
    dialogs/MediaInfoDialog.h \
    dialogs/MediaInfoPage.h \
    dialogs/ArchivePreviewLoader.h \
    dialogs/ArchivePreviewPanel.h \
    dialogs/ClientDetailDialog.h \
    dialogs/CommentEditPanel.h \
    dialogs/CommentsPanel.h \
    dialogs/CoreConnectDialog.h \
    dialogs/CoreScriptDialog.h \
    dialogs/TextFileEditDialog.h \
    dialogs/PhonePairDialog.h \
    dialogs/QrLinkDialog.h \
    utils/qrcodegen/qrcodegen.hpp \
    utils/ArchivePreviewFile.h \
    dialogs/DetailDialog.h \
    dialogs/RememberedSizeDialog.h \
    dialogs/FitDialog.h \
    dialogs/FileDetailDialog.h \
    dialogs/FindInListDialog.h \
    dialogs/ConnectionPresets.h \
    dialogs/PortChangeNotice.h \
    dialogs/PortMapStatusText.h \
    dialogs/FirstStartWizard.h \
    dialogs/LegacyImportPage.h \
    dialogs/ImportDownloadsDialog.h \
    dialogs/IPFilterDialog.h \
    dialogs/MetadataPage.h \
    dialogs/NetworkInfoDialog.h \
    dialogs/OptionsDialog.h \
    dialogs/OptionsSearch.h \
    dialogs/Ed3kOptionsPages.h \
    dialogs/Ed3kFilterPage.h \
    dialogs/Ed3kDeclineDialog.h \
    dialogs/Ed3kOwnSetDialog.h \
    dialogs/Ed3kSetAuthorDialogs.h \
    dialogs/Ed3kSellDialogs.h \
    dialogs/Ed3kSellPage.h \
    dialogs/Ed3kStakeGroup.h \
    dialogs/Ed3kHidingGroup.h \
    dialogs/Ed3kSetsDialog.h \
    dialogs/AddNzbFilesDialog.h \
    dialogs/Ed3kJoinFilesDialog.h \
    dialogs/NzbFileChooserDialog.h \
    dialogs/AddNzbUrlDialog.h \
    dialogs/MetaAccountDialog.h \
    utils/ClientIcons.h \
    utils/ClientIdentity.h \
    utils/BadgeIcons.h \
    utils/CountryFlags.h \
    utils/HexId.h \
    utils/StringPool.h \
    utils/DateTimeFormat.h \
    utils/InputHistory.h \
    utils/MassRenameAction.h \
    utils/MoveDownloadsAction.h \
    utils/CreditDownloadMenu.h \
    utils/Ed3kLinkMenu.h \
    utils/DiskWaitWatch.h \
    utils/FolderLister.h \
    utils/MetaResultActions.h \
    utils/ArchiveContentsIpc.h \
    utils/TaskbarProgress.h \
    utils/UrlPrefField.h \
    dialogs/PasteLinksDialog.h \
    dialogs/MassRenameDialog.h \
    dialogs/FolderPickerDialog.h \
    dialogs/PasteTextDialog.h \
    dialogs/RenameFileDialog.h \
    dialogs/SimpleCleanupDialog.h \
    utils/TorrentLinks.h \
    utils/ContainerDrop.h \
    dialogs/WebLinksDialog.h \
    dialogs/ArchiveContentsDialog.h \
    dialogs/PeerPreviewDialog.h \
    dialogs/SearchDetailDialog.h \
    dialogs/MetaResultDetailDialog.h \
    controls/FileCheckButtons.h \
    controls/ArchiveContentsView.h \
    controls/TorrentFileTree.h \
    dialogs/UsenetArchiveEntryDialog.h \
    dialogs/UsenetDetailsDialog.h \
    panels/IrcPanel.h \
    panels/ChatChannelView.h \
    panels/Ed3kOwnSetsView.h \
    panels/Ed3kProxyCacheView.h \
    panels/Ed3kRoomMediaView.h \
    panels/Ed3kRoomTab.h \
    panels/Ed3kRoomFinder.h \
    panels/Ed3kRoomList.h \
    panels/KadPanel.h \
    panels/KadPanelBase.h \
    panels/Ed2kKadPanel.h \
    panels/Ed3kKadPanel.h \
    controls/Ed3kKadModels.h \
    panels/ChatNetwork.h \
    panels/MessagesPanel.h \
    panels/SearchPanel.h \
    panels/ServerPanel.h \
    panels/SharedFilesPanel.h \
    panels/StatisticsPanel.h \
    panels/TransferPanel.h

# VPN referral links: shown by default. `qmake CONFIG+=no_promotions` drops them
no_promotions: DEFINES += NO_PROMOTIONS
# Transfers menu "Highspeed Download (Credits)": off by default. `qmake CONFIG+=credit_download_menu` adds it
credit_download_menu: DEFINES += EMULE_CREDIT_DOWNLOAD_MENU=1

# also without BitTorrent: the Hoster panel uses them
SOURCES += controls/TorrentListModel.cpp controls/TorrentProgressDelegate.cpp
HEADERS += controls/TorrentListModel.h controls/TorrentProgressDelegate.h

# BitTorrent: on by default, as in CMake (EMULE_BITTORRENT). `qmake CONFIG+=no_emule_bittorrent` turns it off
!no_emule_bittorrent {
    DEFINES += EMULE_HAVE_BITTORRENT=1
    SOURCES += \
        utils/TorrentAdd.cpp \
        controls/TorrentFilterProxy.cpp \
        controls/TorrentFilesView.cpp \
        controls/TorrentListsPane.cpp \
        controls/TorrentPieceGrid.cpp \
        controls/TorrentOptionsForm.cpp \
        dialogs/AddTorrentDialog.cpp \
        dialogs/BtI2pPage.cpp \
        dialogs/BtSecurityPage.cpp \
        dialogs/EditTrackersDialog.cpp \
        dialogs/TorrentCreatorDialog.cpp \
        dialogs/TorrentDetailsDialog.cpp \
        dialogs/TorrentOptionsDialog.cpp \
        panels/TorrentPanel.cpp
    HEADERS += \
        utils/TorrentAdd.h \
        controls/TorrentFilterProxy.h \
        controls/TorrentFilesView.h \
        controls/TorrentListsPane.h \
        controls/TorrentPieceGrid.h \
        controls/TorrentOptionsForm.h \
        dialogs/AddTorrentDialog.h \
        dialogs/BtI2pPage.h \
        dialogs/BtSecurityPage.h \
        dialogs/EditTrackersDialog.h \
        dialogs/TorrentCreatorDialog.h \
        dialogs/TorrentDetailsDialog.h \
        dialogs/TorrentOptionsDialog.h \
        panels/TorrentPanel.h
}

# Hoster resolver: on by default, as in CMake (EMULE_HOSTER_JD). `qmake CONFIG+=no_emule_hoster_jd` turns it off
!no_emule_hoster_jd {
    DEFINES += EMULE_HAVE_HOSTER_JD=1
    SOURCES += panels/HosterPanel.cpp panels/LinkGrabberPanel.cpp dialogs/AddLinksDialog.cpp dialogs/HosterPuzzleDialog.cpp dialogs/HosterProxyDialog.cpp
    HEADERS += panels/HosterPanel.h panels/LinkGrabberPanel.h dialogs/AddLinksDialog.h dialogs/HosterPuzzleDialog.h dialogs/HosterProxyDialog.h
}
